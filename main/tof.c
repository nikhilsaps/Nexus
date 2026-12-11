/* tof.c - VL53L0X time-of-flight sensor over the Grove I2C port.
 *
 * Target: ST VL53L0X breakout (GY-530 / generic), I2C address 0x29, 3V3.
 * Range ~30..1200 mm typical. Single-shot ranging (readRangeSingleMillimeters).
 *
 * This is a port of Pololu's VL53L0X Arduino library (MIT) to the new-style
 * ESP-IDF i2c_master driver. The register pokes, tuning blob and timing-budget
 * maths are ST's default API flow, reproduced verbatim - do not "simplify" the
 * tuning list, the sensor will not range without it.
 */
#include "tof.h"
#include <string.h>
#include "driver/i2c_master.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define TOF_SCL_GPIO   1       /* Grove G1 */
#define TOF_SDA_GPIO   2       /* Grove G2 */
#define TOF_ADDR       0x29
#define I2C_HZ         400000
#define IO_TIMEOUT_MS  100     /* cap every sensor spin loop */

/* ---- register map (subset used) ---- */
#define SYSRANGE_START                              0x00
#define SYSTEM_SEQUENCE_CONFIG                      0x01
#define SYSTEM_INTERRUPT_CONFIG_GPIO                0x0A
#define SYSTEM_INTERRUPT_CLEAR                      0x0B
#define GPIO_HV_MUX_ACTIVE_HIGH                     0x84
#define RESULT_INTERRUPT_STATUS                     0x13
#define RESULT_RANGE_STATUS                         0x14
#define MSRC_CONFIG_CONTROL                         0x60
#define FINAL_RANGE_CONFIG_MIN_COUNT_RATE_RTN_LIMIT 0x44
#define PRE_RANGE_CONFIG_VCSEL_PERIOD               0x50
#define PRE_RANGE_CONFIG_TIMEOUT_MACROP_HI          0x51
#define MSRC_CONFIG_TIMEOUT_MACROP                  0x46
#define FINAL_RANGE_CONFIG_VCSEL_PERIOD             0x70
#define FINAL_RANGE_CONFIG_TIMEOUT_MACROP_HI        0x71
#define GLOBAL_CONFIG_SPAD_ENABLES_REF_0            0xB0
#define GLOBAL_CONFIG_REF_EN_START_SELECT           0xB6
#define DYNAMIC_SPAD_NUM_REQUESTED_REF_SPAD         0x4E
#define DYNAMIC_SPAD_REF_EN_START_OFFSET            0x4F
#define VHV_CONFIG_PAD_SCL_SDA__EXTSUP_HV           0x89
#define IDENTIFICATION_MODEL_ID                     0xC0

static i2c_master_bus_handle_t s_bus = NULL;
static i2c_master_dev_handle_t s_dev = NULL;
static bool    s_ok   = false;
static uint8_t s_stop_variable = 0;
static uint32_t s_timing_budget_us = 0;

/* ---- low-level I2C ---- */
static bool wr(uint8_t reg, uint8_t val) {
  uint8_t b[2] = { reg, val };
  return i2c_master_transmit(s_dev, b, 2, 100) == ESP_OK;
}
static bool wr16(uint8_t reg, uint16_t val) {
  uint8_t b[3] = { reg, (uint8_t)(val >> 8), (uint8_t)(val & 0xFF) };
  return i2c_master_transmit(s_dev, b, 3, 100) == ESP_OK;
}
static bool wr_multi(uint8_t reg, const uint8_t* src, size_t n) {
  uint8_t b[16];
  if (n + 1 > sizeof(b)) return false;
  b[0] = reg;
  memcpy(&b[1], src, n);
  return i2c_master_transmit(s_dev, b, n + 1, 100) == ESP_OK;
}
static uint8_t rd(uint8_t reg) {
  uint8_t v = 0;
  i2c_master_transmit_receive(s_dev, &reg, 1, &v, 1, 100);
  return v;
}
static uint16_t rd16(uint8_t reg) {
  uint8_t v[2] = { 0, 0 };
  i2c_master_transmit_receive(s_dev, &reg, 1, v, 2, 100);
  return ((uint16_t)v[0] << 8) | v[1];
}
static bool rd_multi(uint8_t reg, uint8_t* dst, size_t n) {
  return i2c_master_transmit_receive(s_dev, &reg, 1, dst, n, 100) == ESP_OK;
}

static int64_t s_t0;
static void    to_start(void) { s_t0 = esp_timer_get_time(); }
static bool    to_expired(void) {
  return (esp_timer_get_time() - s_t0) > (int64_t)IO_TIMEOUT_MS * 1000;
}

/* ---- timing-budget helpers (ST default flow) ---- */
#define calcMacroPeriod(vcsel) ((((uint32_t)2304 * (vcsel) * 1655) + 500) / 1000)
#define decodeVcselPeriod(reg) (((reg) + 1) << 1)

typedef struct { bool tcc, msrc, dss, pre_range, final_range; } SeqEnables;
typedef struct {
  uint16_t pre_range_vcsel_period_pclks, final_range_vcsel_period_pclks;
  uint16_t msrc_dss_tcc_mclks, pre_range_mclks, final_range_mclks;
  uint32_t msrc_dss_tcc_us, pre_range_us, final_range_us;
} SeqTimeouts;

static uint16_t decodeTimeout(uint16_t v) {
  return (uint16_t)((v & 0x00FF) << (uint16_t)((v & 0xFF00) >> 8)) + 1;
}
static uint16_t encodeTimeout(uint32_t mclks) {
  uint32_t ls = 0; uint16_t ms = 0;
  if (mclks > 0) {
    ls = mclks - 1;
    while ((ls & 0xFFFFFF00) > 0) { ls >>= 1; ms++; }
    return (ms << 8) | (ls & 0xFF);
  }
  return 0;
}
static uint32_t timeoutMclksToUs(uint16_t mclks, uint8_t vcsel) {
  uint32_t mp = calcMacroPeriod(vcsel);
  return ((mclks * mp) + 500) / 1000;
}
static uint32_t timeoutUsToMclks(uint32_t us, uint8_t vcsel) {
  uint32_t mp = calcMacroPeriod(vcsel);
  return (((us * 1000) + (mp / 2)) / mp);
}
static uint8_t getVcselPulsePeriod_pre(void) {
  return decodeVcselPeriod(rd(PRE_RANGE_CONFIG_VCSEL_PERIOD));
}
static uint8_t getVcselPulsePeriod_final(void) {
  return decodeVcselPeriod(rd(FINAL_RANGE_CONFIG_VCSEL_PERIOD));
}
static void getSeqEnables(SeqEnables* e) {
  uint8_t s = rd(SYSTEM_SEQUENCE_CONFIG);
  e->tcc         = (s >> 4) & 1;
  e->dss         = (s >> 3) & 1;
  e->msrc        = (s >> 2) & 1;
  e->pre_range   = (s >> 6) & 1;
  e->final_range = (s >> 7) & 1;
}
static void getSeqTimeouts(const SeqEnables* e, SeqTimeouts* t) {
  t->pre_range_vcsel_period_pclks = getVcselPulsePeriod_pre();
  t->msrc_dss_tcc_mclks = rd(MSRC_CONFIG_TIMEOUT_MACROP) + 1;
  t->msrc_dss_tcc_us = timeoutMclksToUs(t->msrc_dss_tcc_mclks, t->pre_range_vcsel_period_pclks);
  t->pre_range_mclks = decodeTimeout(rd16(PRE_RANGE_CONFIG_TIMEOUT_MACROP_HI));
  t->pre_range_us = timeoutMclksToUs(t->pre_range_mclks, t->pre_range_vcsel_period_pclks);
  t->final_range_vcsel_period_pclks = getVcselPulsePeriod_final();
  t->final_range_mclks = decodeTimeout(rd16(FINAL_RANGE_CONFIG_TIMEOUT_MACROP_HI));
  if (e->pre_range) t->final_range_mclks -= t->pre_range_mclks;
  t->final_range_us = timeoutMclksToUs(t->final_range_mclks, t->final_range_vcsel_period_pclks);
}
static uint32_t getMeasurementTimingBudget(void) {
  SeqEnables e; SeqTimeouts t;
  const uint16_t Start = 1910, End = 960, Msrc = 660, Tcc = 590, Dss = 690, Pre = 660, Final = 550;
  uint32_t budget = Start + End;
  getSeqEnables(&e); getSeqTimeouts(&e, &t);
  if (e.tcc)  budget += t.msrc_dss_tcc_us + Tcc;
  if (e.dss)  budget += 2 * (t.msrc_dss_tcc_us + Dss);
  else if (e.msrc) budget += t.msrc_dss_tcc_us + Msrc;
  if (e.pre_range)   budget += t.pre_range_us + Pre;
  if (e.final_range) budget += t.final_range_us + Final;
  s_timing_budget_us = budget;
  return budget;
}
static bool setMeasurementTimingBudget(uint32_t budget_us) {
  SeqEnables e; SeqTimeouts t;
  const uint16_t Start = 1320, End = 960, Msrc = 660, Tcc = 590, Dss = 690, Pre = 660, Final = 550;
  const uint32_t MinBudget = 20000;
  if (budget_us < MinBudget) return false;
  uint32_t used = Start + End;
  getSeqEnables(&e); getSeqTimeouts(&e, &t);
  if (e.tcc)  used += t.msrc_dss_tcc_us + Tcc;
  if (e.dss)  used += 2 * (t.msrc_dss_tcc_us + Dss);
  else if (e.msrc) used += t.msrc_dss_tcc_us + Msrc;
  if (e.pre_range) used += t.pre_range_us + Pre;
  if (e.final_range) {
    used += Final;
    if (used > budget_us) return false;
    uint32_t final_us = budget_us - used;
    uint16_t final_mclks = timeoutUsToMclks(final_us, t.final_range_vcsel_period_pclks);
    if (e.pre_range) final_mclks += t.pre_range_mclks;
    wr16(FINAL_RANGE_CONFIG_TIMEOUT_MACROP_HI, encodeTimeout(final_mclks));
    s_timing_budget_us = budget_us;
  }
  return true;
}
static bool setSignalRateLimit(float mcps) {
  if (mcps < 0 || mcps > 511.99f) return false;
  return wr16(FINAL_RANGE_CONFIG_MIN_COUNT_RATE_RTN_LIMIT, (uint16_t)(mcps * (1 << 7)));
}
static bool getSpadInfo(uint8_t* count, bool* aperture) {
  uint8_t tmp;
  wr(0x80, 0x01); wr(0xFF, 0x01); wr(0x00, 0x00);
  wr(0xFF, 0x06); wr(0x83, rd(0x83) | 0x04);
  wr(0xFF, 0x07); wr(0x81, 0x01);
  wr(0x80, 0x01);
  wr(0x94, 0x6b); wr(0x83, 0x00);
  to_start();
  while (rd(0x83) == 0x00) { if (to_expired()) return false; }
  wr(0x83, 0x01);
  tmp = rd(0x92);
  *count = tmp & 0x7f;
  *aperture = (tmp >> 7) & 0x01;
  wr(0x81, 0x00); wr(0xFF, 0x06); wr(0x83, rd(0x83) & ~0x04);
  wr(0xFF, 0x01); wr(0x00, 0x01);
  wr(0xFF, 0x00); wr(0x80, 0x00);
  return true;
}
static bool performSingleRefCalibration(uint8_t vhv_init_byte) {
  wr(SYSRANGE_START, 0x01 | vhv_init_byte);
  to_start();
  while ((rd(RESULT_INTERRUPT_STATUS) & 0x07) == 0) { if (to_expired()) return false; }
  wr(SYSTEM_INTERRUPT_CLEAR, 0x01);
  wr(SYSRANGE_START, 0x00);
  return true;
}

static bool sensor_init(void) {
  if (rd(IDENTIFICATION_MODEL_ID) != 0xEE) return false;   /* not a VL53L0X */

  /* DataInit: 2V8 I/O mode (3V3 breakouts) */
  wr(VHV_CONFIG_PAD_SCL_SDA__EXTSUP_HV, rd(VHV_CONFIG_PAD_SCL_SDA__EXTSUP_HV) | 0x01);
  wr(0x88, 0x00);
  wr(0x80, 0x01); wr(0xFF, 0x01); wr(0x00, 0x00);
  s_stop_variable = rd(0x91);
  wr(0x00, 0x01); wr(0xFF, 0x00); wr(0x80, 0x00);

  wr(MSRC_CONFIG_CONTROL, rd(MSRC_CONFIG_CONTROL) | 0x12);
  setSignalRateLimit(0.25f);
  wr(SYSTEM_SEQUENCE_CONFIG, 0xFF);

  /* StaticInit: SPAD map */
  uint8_t spad_count; bool spad_aperture;
  if (!getSpadInfo(&spad_count, &spad_aperture)) return false;
  uint8_t ref_spad_map[6];
  rd_multi(GLOBAL_CONFIG_SPAD_ENABLES_REF_0, ref_spad_map, 6);
  wr(0xFF, 0x01);
  wr(DYNAMIC_SPAD_REF_EN_START_OFFSET, 0x00);
  wr(DYNAMIC_SPAD_NUM_REQUESTED_REF_SPAD, 0x2C);
  wr(0xFF, 0x00);
  wr(GLOBAL_CONFIG_REF_EN_START_SELECT, 0xB4);
  uint8_t first = spad_aperture ? 12 : 0;
  uint8_t enabled = 0;
  for (uint8_t i = 0; i < 48; i++) {
    if (i < first || enabled == spad_count) ref_spad_map[i / 8] &= ~(1 << (i % 8));
    else if ((ref_spad_map[i / 8] >> (i % 8)) & 1) enabled++;
  }
  wr_multi(GLOBAL_CONFIG_SPAD_ENABLES_REF_0, ref_spad_map, 6);

  /* load_tuning_settings - ST default tuning blob (verbatim) */
  static const uint8_t tuning[] = {
    0xFF,0x01, 0x00,0x00, 0xFF,0x00, 0x09,0x00, 0x10,0x00, 0x11,0x00,
    0x24,0x01, 0x25,0xFF, 0x75,0x00, 0xFF,0x01, 0x4E,0x2C, 0x48,0x00,
    0x30,0x20, 0xFF,0x00, 0x30,0x09, 0x54,0x00, 0x31,0x04, 0x32,0x03,
    0x40,0x83, 0x46,0x25, 0x60,0x00, 0x27,0x00, 0x50,0x06, 0x51,0x00,
    0x52,0x96, 0x56,0x08, 0x57,0x30, 0x61,0x00, 0x62,0x00, 0x64,0x00,
    0x65,0x00, 0x66,0xA0, 0xFF,0x01, 0x22,0x32, 0x47,0x14, 0x49,0xFF,
    0x4A,0x00, 0xFF,0x00, 0x7A,0x0A, 0x7B,0x00, 0x78,0x21, 0xFF,0x01,
    0x23,0x34, 0x42,0x00, 0x44,0xFF, 0x45,0x26, 0x46,0x05, 0x40,0x40,
    0x0E,0x06, 0x20,0x1A, 0x43,0x40, 0xFF,0x00, 0x34,0x03, 0x35,0x44,
    0xFF,0x01, 0x31,0x04, 0x4B,0x09, 0x4C,0x05, 0x4D,0x04, 0xFF,0x00,
    0x44,0x00, 0x45,0x20, 0x47,0x08, 0x48,0x28, 0x67,0x00, 0x70,0x04,
    0x71,0x01, 0x72,0xFE, 0x76,0x00, 0x77,0x00, 0xFF,0x01, 0x0D,0x01,
    0xFF,0x00, 0x80,0x01, 0x01,0xF8, 0xFF,0x01, 0x8E,0x01, 0x00,0x01,
    0xFF,0x00, 0x80,0x00,
  };
  for (unsigned i = 0; i < sizeof(tuning); i += 2) wr(tuning[i], tuning[i + 1]);

  /* interrupt config */
  wr(SYSTEM_INTERRUPT_CONFIG_GPIO, 0x04);
  wr(GPIO_HV_MUX_ACTIVE_HIGH, rd(GPIO_HV_MUX_ACTIVE_HIGH) & ~0x10);
  wr(SYSTEM_INTERRUPT_CLEAR, 0x01);

  s_timing_budget_us = getMeasurementTimingBudget();
  wr(SYSTEM_SEQUENCE_CONFIG, 0xE8);
  setMeasurementTimingBudget(s_timing_budget_us);

  /* reference calibration */
  wr(SYSTEM_SEQUENCE_CONFIG, 0x01);
  if (!performSingleRefCalibration(0x40)) return false;
  wr(SYSTEM_SEQUENCE_CONFIG, 0x02);
  if (!performSingleRefCalibration(0x00)) return false;
  wr(SYSTEM_SEQUENCE_CONFIG, 0xE8);
  return true;
}

uint16_t tof_read_mm(bool* valid) {
  if (valid) *valid = false;
  if (!s_ok) return 0;
  wr(0x80, 0x01); wr(0xFF, 0x01); wr(0x00, 0x00);
  wr(0x91, s_stop_variable);
  wr(0x00, 0x01); wr(0xFF, 0x00); wr(0x80, 0x00);
  wr(SYSRANGE_START, 0x01);
  to_start();
  while (rd(SYSRANGE_START) & 0x01) { if (to_expired()) return 0; }
  to_start();
  while ((rd(RESULT_INTERRUPT_STATUS) & 0x07) == 0) { if (to_expired()) return 0; }
  uint16_t range = rd16(RESULT_RANGE_STATUS + 10);
  wr(SYSTEM_INTERRUPT_CLEAR, 0x01);
  /* 8190/8191 = no target / out of range */
  if (valid) *valid = (range != 0 && range < 8000);
  return range;
}

bool tof_begin(void) {
  if (s_ok) return true;
  i2c_master_bus_config_t bc = {
    .clk_source                   = I2C_CLK_SRC_DEFAULT,
    .i2c_port                     = I2C_NUM_0,
    .scl_io_num                   = TOF_SCL_GPIO,
    .sda_io_num                   = TOF_SDA_GPIO,
    .glitch_ignore_cnt            = 7,
    .flags.enable_internal_pullup = true,
  };
  if (i2c_new_master_bus(&bc, &s_bus) != ESP_OK) { s_bus = NULL; return false; }
  if (i2c_master_probe(s_bus, TOF_ADDR, 50) != ESP_OK) {
    i2c_del_master_bus(s_bus); s_bus = NULL; return false;
  }
  i2c_device_config_t dc = {
    .dev_addr_length = I2C_ADDR_BIT_LEN_7,
    .device_address  = TOF_ADDR,
    .scl_speed_hz    = I2C_HZ,
  };
  if (i2c_master_bus_add_device(s_bus, &dc, &s_dev) != ESP_OK) {
    i2c_del_master_bus(s_bus); s_bus = NULL; return false;
  }
  if (!sensor_init()) {
    i2c_master_bus_rm_device(s_dev); i2c_del_master_bus(s_bus);
    s_dev = NULL; s_bus = NULL; return false;
  }
  s_ok = true;
  return true;
}

void tof_end(void) {
  if (s_dev) { i2c_master_bus_rm_device(s_dev); s_dev = NULL; }
  if (s_bus) { i2c_del_master_bus(s_bus); s_bus = NULL; }
  s_ok = false;
}

bool    tof_ok(void)   { return s_ok; }
uint8_t tof_addr(void) { return s_ok ? TOF_ADDR : 0; }
