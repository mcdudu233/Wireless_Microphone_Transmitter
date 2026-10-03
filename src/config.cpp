#include "logger.h"
#include "config.h"

#include "nvs_flash.h"
#include "Preferences.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

config::StatusValue config::status;
config::ConfigValue config::config;

static Preferences prefs;
static SemaphoreHandle_t configMutex;
static portMUX_TYPE developerMux = portMUX_INITIALIZER_UNLOCKED;
static DeveloperSettings activeDeveloper;
struct ConfigValueV0201 { struct { bool isCorrected; float bias; } battery; };
static_assert(sizeof(ConfigValueV0201) == 8, "Transmitter calibration layout changed");

void config::setup()
{
  LOGGER_INFO("Config is starting...");
  if (!configMutex) configMutex = xSemaphoreCreateMutex();

  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND)
  {
    const esp_partition_t *partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, NULL);
    if (partition != NULL)
    {
      err = esp_partition_erase_range(partition, 0, partition->size);
      if (!err)
      {
        err = nvs_flash_init();
      }
      else
      {
        LOGGER_ERROR("Config failed to format the broken NVS partition!");
      }
    }
    else
    {
      LOGGER_ERROR("Config could not find NVS partition");
    }
  }
  if (err)
  {
    LOGGER_ERROR("Config failed to initialize NVS! Error: %u", err);
  }

  prefs.begin(CONFIG_NAME);

  if (!prefs.isKey(CONFIG_VERSION_NAME))
  {
    // 不存则新建配置
    prefs.putUShort(CONFIG_VERSION_NAME, CONFIG_VERSION_VALUE);
    prefs.putBytes(CONFIG_DATA_NAME, &config, sizeof(ConfigValue));
  }
  else
  {
    const uint16_t stored_version = prefs.getUShort(CONFIG_VERSION_NAME);
    if (stored_version == 0x000A || stored_version == 0x0100 || stored_version == 0x0101 ||
        stored_version == 0x0102 || stored_version == 0x0103 || stored_version == 0x0104 ||
        stored_version == 0x0200 || stored_version == 0x0201)
    {
      ConfigValueV0201 old_config{};
      if (prefs.getBytesLength(CONFIG_DATA_NAME) == sizeof(old_config) &&
          prefs.getBytes(CONFIG_DATA_NAME, &old_config, sizeof(old_config)) == sizeof(old_config))
      {
        config.battery.isCorrected = old_config.battery.isCorrected;
        config.battery.bias = old_config.battery.bias;
      }
      prefs.putUShort(CONFIG_VERSION_NAME, CONFIG_VERSION_VALUE);
      prefs.putBytes(CONFIG_DATA_NAME, &config, sizeof(ConfigValue));
    }
    else if (stored_version == 0x0202)
    {
      // V2.3 与 V2.2 配置布局一致，保留电池校准与开发者参数。
      ConfigValue old_config{};
      if (prefs.getBytesLength(CONFIG_DATA_NAME) == sizeof(old_config) &&
          prefs.getBytes(CONFIG_DATA_NAME, &old_config, sizeof(old_config)) == sizeof(old_config))
      {
        config = old_config;
      }
      prefs.putUShort(CONFIG_VERSION_NAME, CONFIG_VERSION_VALUE);
      prefs.putBytes(CONFIG_DATA_NAME, &config, sizeof(ConfigValue));
    }
    else if (stored_version != CONFIG_VERSION_VALUE)
    {
      // 版本不一致重置配置
      prefs.clear();
      prefs.putUShort(CONFIG_VERSION_NAME, CONFIG_VERSION_VALUE);
      prefs.putBytes(CONFIG_DATA_NAME, &config, sizeof(ConfigValue));
    }
  }

  // 读取配置
  prefs.getBytes(CONFIG_DATA_NAME, &config, sizeof(ConfigValue));

  if (!developer_settings_valid(config.developer))
  {
    config.developer = DeveloperSettings{};
    prefs.putBytes(CONFIG_DATA_NAME, &config, sizeof(ConfigValue));
  }
  portENTER_CRITICAL(&developerMux);
  activeDeveloper = config.developer;
  portEXIT_CRITICAL(&developerMux);
  logger::apply_developer(config.developer);
  LOGGER_INFO("Config is started.");
}

void config::save()
{
  if (!configMutex || xSemaphoreTake(configMutex, portMAX_DELAY) != pdTRUE) return;
  prefs.putBytes(CONFIG_DATA_NAME, &config, sizeof(ConfigValue));
  xSemaphoreGive(configMutex);
}

DeveloperSettings config::developer_snapshot()
{
  portENTER_CRITICAL(&developerMux);
  const DeveloperSettings value = activeDeveloper;
  portEXIT_CRITICAL(&developerMux);
  return value;
}

bool config::apply_developer(const DeveloperSettings &value)
{
  if (!developer_settings_valid(value) || !configMutex) return false;
  xSemaphoreTake(configMutex, portMAX_DELAY);
  const bool changed = !developer_settings_equal(config.developer, value);
  ConfigValue candidate = config;
  candidate.developer = value;
  if (changed && prefs.putBytes(CONFIG_DATA_NAME, &candidate, sizeof(candidate)) != sizeof(candidate))
  { xSemaphoreGive(configMutex); return false; }
  config.developer = value;
  portENTER_CRITICAL(&developerMux);
  activeDeveloper = value;
  portEXIT_CRITICAL(&developerMux);
  xSemaphoreGive(configMutex);
  logger::apply_developer(value);
  return true;
}
