/* tbot_link.cpp - ESP-NOW link (Cardputer -> tiny bot) + telemetry back.
 * See tbot_proto.h for the packet format. Broadcast, fixed channel, no router.
 */
#include "tbot_link.h"
#include <string.h>
#include "esp_wifi.h"
#include "esp_now.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "wifi_net.h"

static const char* TAG = "tbot";
static const uint8_t BCAST[6] = { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF };

static bool          s_ok   = false;
static tbot_telem_t  s_tele = {0};
static bool          s_have_tele = false;
static int64_t       s_tele_us = 0;

static void on_recv(const esp_now_recv_info_t* info, const uint8_t* data, int len) {
  (void)info;
  if (len < 2 || data[0] != TBOT_MAGIC) return;
  if (data[1] == TB_TELEM && len >= (int)sizeof(tbot_telem_t)) {
    memcpy(&s_tele, data, sizeof(s_tele));
    s_have_tele = true;
    s_tele_us = esp_timer_get_time();
  }
}

static void send(const void* p, int n) {
  if (s_ok) esp_now_send(BCAST, (const uint8_t*)p, n);
}

bool tbot_link_begin(void) {
  if (s_ok) return true;
  if (!wifi_net_start()) { ESP_LOGE(TAG, "wifi_net_start failed"); return false; }

  esp_wifi_set_mode(WIFI_MODE_STA);
  esp_wifi_start();
  esp_wifi_set_channel(TBOT_CHANNEL, WIFI_SECOND_CHAN_NONE);

  if (esp_now_init() != ESP_OK) { ESP_LOGE(TAG, "esp_now_init failed"); return false; }
  esp_now_register_recv_cb(on_recv);

  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, BCAST, 6);
  peer.channel = TBOT_CHANNEL;
  peer.ifidx   = WIFI_IF_STA;
  peer.encrypt = false;
  esp_now_add_peer(&peer);

  s_ok = true;
  s_have_tele = false;

  uint8_t mac[6] = {0};
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  ESP_LOGI(TAG, "link up ch%d mac=%02X:%02X:%02X:%02X:%02X:%02X",
           TBOT_CHANNEL, mac[0],mac[1],mac[2],mac[3],mac[4],mac[5]);
  return true;
}

void tbot_link_end(void) {
  if (!s_ok) return;
  esp_now_unregister_recv_cb();
  esp_now_del_peer(BCAST);
  esp_now_deinit();
  s_ok = false;
  wifi_net_stop();
}

bool tbot_link_ok(void) { return s_ok; }

void tbot_link_mac(char* out, int n) {
  uint8_t mac[6] = {0};
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  snprintf(out, n, "%02X:%02X:%02X:%02X:%02X:%02X",
           mac[0],mac[1],mac[2],mac[3],mac[4],mac[5]);
}

void tbot_send_drive(int fl, int fr, int rl, int rr) {
  tbot_cmd_t c = {}; c.magic = TBOT_MAGIC; c.type = TB_DRIVE;
  c.w[0]=fl; c.w[1]=fr; c.w[2]=rl; c.w[3]=rr;
  send(&c, sizeof(c));
}
void tbot_send_set_us(int wheel, int us) {
  tbot_cmd_t c = {}; c.magic = TBOT_MAGIC; c.type = TB_SET_US;
  c.wheel = (uint8_t)wheel; c.us = (int16_t)us;
  send(&c, sizeof(c));
}
void tbot_send_save(void) { tbot_cmd_t c = {}; c.magic=TBOT_MAGIC; c.type=TB_SAVE; send(&c,sizeof(c)); }
void tbot_send_stop(void) { tbot_cmd_t c = {}; c.magic=TBOT_MAGIC; c.type=TB_STOP; send(&c,sizeof(c)); }
void tbot_send_ping(void) { tbot_cmd_t c = {}; c.magic=TBOT_MAGIC; c.type=TB_PING; send(&c,sizeof(c)); }
void tbot_send_emote(int emo) { tbot_cmd_t c = {}; c.magic=TBOT_MAGIC; c.type=TB_EMOTE; c.emote=(uint8_t)emo; send(&c,sizeof(c)); }

bool tbot_telem_get(tbot_telem_t* out) {
  if (!s_have_tele || !out) return false;
  memcpy(out, &s_tele, sizeof(*out));
  return true;
}
uint32_t tbot_telem_age_ms(void) {
  if (!s_have_tele) return 0xFFFFFFFF;
  return (uint32_t)((esp_timer_get_time() - s_tele_us) / 1000);
}
