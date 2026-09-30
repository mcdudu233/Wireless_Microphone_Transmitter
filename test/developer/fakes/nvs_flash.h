#pragma once
#include <cstddef>
using esp_err_t=int;
enum { ESP_OK=0,ESP_ERR_NVS_NO_FREE_PAGES=-10,ESP_ERR_NVS_NEW_VERSION_FOUND=-11,ESP_PARTITION_TYPE_DATA=1,ESP_PARTITION_SUBTYPE_DATA_NVS=2 };
struct esp_partition_t { size_t size=16384; };
inline int nvs_flash_init() { return ESP_OK; }
inline const esp_partition_t *esp_partition_find_first(int,int,void *) { static esp_partition_t p;return &p; }
inline int esp_partition_erase_range(const esp_partition_t *,size_t,size_t) { return ESP_OK; }
