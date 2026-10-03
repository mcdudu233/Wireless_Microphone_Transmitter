#include "../../src/config.cpp"
#include <vector>
#include <cstdio>
namespace logger { void apply_developer(const DeveloperSettings &) {} }
static constexpr uint8_t PACKET_TYPE_SERVER_DEVELOPER=10;
using Bytes=std::vector<uint8_t>;
static Bytes acknowledgement;
static bool ble_send(const uint8_t *data,size_t size) { acknowledgement.assign(data,data+size);return true; }
struct netbuf { Bytes bytes; };
static netbuf *netbuf_new() { return new netbuf; }
static void *netbuf_alloc(netbuf *buf,size_t size) { buf->bytes.resize(size);return buf->bytes.data(); }
static void netbuf_delete(netbuf *buf) { delete buf; }
static bool wifi_send(netbuf *buf) { acknowledgement=buf->bytes;netbuf_delete(buf);return true; }
static bool receive(const uint8_t *data,size_t len,bool wifi) {
  if(!data || !len)return false;
  switch(data[0]) {
#include "developer_receive_case.h"
  default:return false;
  }
  return true;
}
static void send(const DeveloperSettings &settings,bool wifi) {
  DeveloperControlPacket packet{};packet.settings=settings;
  acknowledgement.clear();
  assert(receive(reinterpret_cast<const uint8_t *>(&packet),sizeof(packet),wifi));
  uint32_t hash=0;assert(developer_decode_ack(acknowledgement.data(),acknowledgement.size(),hash));
  assert(hash==developer_fingerprint(settings) && developer_settings_equal(config::developer_snapshot(),settings));
}
int main() {
  static_assert(CONFIG_VERSION_VALUE==0x0203 && CONFIG_VERSION_BCD==0x0203,"V2.3 firmware/USB version mismatch");
  for(uint16_t version:{uint16_t(0x0202),uint16_t(CONFIG_VERSION_VALUE)}) {
    prefs.clear();config::config=config::ConfigValue{};
    config::ConfigValue old{};old.battery.isCorrected=true;old.battery.bias=-0.123f;
    old.developer.enabled=true;old.developer.agcTarget=-24;old.developer.sleepMinutes=0;
    old.developer.ledBrightness=100;old.developer.wifiChannel=11;old.developer.diagnostics=false;
    prefs.putUShort(CONFIG_VERSION_NAME,version);prefs.putUShort("preserved_key",23);
    prefs.putBytes(CONFIG_DATA_NAME,&old,sizeof(old));
    for(unsigned boot=0;boot<2;++boot) {
      config::config=config::ConfigValue{};config::setup();
      assert(config::config.battery.isCorrected && config::config.battery.bias==old.battery.bias);
      assert(developer_settings_equal(config::config.developer,old.developer) &&
             developer_settings_equal(config::developer_snapshot(),old.developer));
      assert(prefs.getUShort(CONFIG_VERSION_NAME)==CONFIG_VERSION_VALUE &&
             prefs.getBytesLength(CONFIG_DATA_NAME)==sizeof(old) && prefs.getUShort("preserved_key")==23);
    }
  }
  for(uint16_t version:{uint16_t(0x0100),uint16_t(0x0200),uint16_t(0x0201)}) {
    prefs.clear();config::config=config::ConfigValue{};
    ConfigValueV0201 old{};old.battery.isCorrected=true;old.battery.bias=-0.123f;
    prefs.putUShort(CONFIG_VERSION_NAME,version);prefs.putBytes(CONFIG_DATA_NAME,&old,sizeof(old));config::setup();
    assert(config::config.battery.isCorrected && config::config.battery.bias==old.battery.bias);
    assert(developer_settings_equal(config::developer_snapshot(),DeveloperSettings{}));
    assert(prefs.getUShort(CONFIG_VERSION_NAME)==CONFIG_VERSION_VALUE);
  }
  DeveloperSettings settings{};settings.enabled=true;settings.agcTarget=-24;settings.sleepMinutes=0;settings.ledBrightness=100;
  for(bool wifi:{false,true}) {
    send(settings,wifi);const unsigned writes=fake::writes;
    send(settings,wifi);assert(fake::writes==writes); // Lost ACK retry never wears NVS.
  }
  config::config=config::ConfigValue{};config::setup();
  assert(developer_settings_equal(config::developer_snapshot(),settings));
  auto next=settings;next.agcTarget=-36;
  fake::nvs_write_fail=true;DeveloperControlPacket packet{};packet.settings=next;acknowledgement.clear();
  assert(!receive(reinterpret_cast<const uint8_t *>(&packet),sizeof(packet),true) && acknowledgement.empty());
  assert(developer_settings_equal(config::developer_snapshot(),settings));fake::nvs_write_fail=false;
  fake::during_nvs_write=[&] { assert(developer_settings_equal(config::developer_snapshot(),settings)); };
  send(next,true);fake::during_nvs_write={};
  packet.settings=next;const auto *wire=reinterpret_cast<const uint8_t *>(&packet);
  for(size_t size=0;size<sizeof(packet);++size)assert(!receive(wire,size,false));
  Bytes bad(wire,wire+sizeof(packet));bad.push_back(0);assert(!receive(bad.data(),bad.size(),true));
  bad.assign(wire,wire+sizeof(packet));bad[1]=2;assert(!receive(bad.data(),bad.size(),true));
  bad.assign(wire,wire+sizeof(packet));bad[2]=2;assert(!receive(bad.data(),bad.size(),true));
  packet.settings.wifiChannel=12;assert(!receive(wire,sizeof(packet),true));
  packet.settings=next;packet.settings.exitRssi=-90;assert(!receive(wire,sizeof(packet),true));
  packet.settings=next;packet.settings.gainRisePermille=0;assert(!receive(wire,sizeof(packet),true));
  packet.settings=next;packet.settings.prebufferFrames=2;packet.settings.rebufferFrames=20;assert(!receive(wire,sizeof(packet),true));
  packet.settings=next;Bytes unaligned(1,0);unaligned.insert(unaligned.end(),wire,wire+sizeof(packet));
  assert(receive(unaligned.data()+1,sizeof(packet),false));
  next.enabled=false;send(next,false);assert(config::config.developer.agcTarget==-36 && config::config.developer.sleepMinutes==0);
  std::puts("PASS: actual transmitter developer receive/ACK, wire bounds/version/bools/unaligned data, NVS migration/reboot/failed writes/idempotent retry");
}
