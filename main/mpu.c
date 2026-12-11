/* mpu.c - MPU6050 6-axis IMU over the Grove I2C port.
 *
 * Target: InvenSense MPU6050 breakout (GY-521 etc), I2C 0x68 (or 0x69), 3V3.
 * Config: accel +/-2g (16384 LSB/g), gyro +/-250 deg/s (131 LSB/deg/s),
 * DLPF 44 Hz, sample rate 200 Hz. Single 14-byte burst read per sample.
 */
#include "mpu.h"
#include <stdio.h>
#include "driver/i2c_master.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define MPU_SCL_GPIO   1       /* Grove G1 */
#define MPU_SDA_GPIO   2       /* Grove G2 */
#define I2C_HZ         100000    /* clones are flaky at 400k on weak pullups */

/* registers */
#define REG_SMPLRT_DIV    0x19
#define REG_CONFIG        0x1A
#define REG_GYRO_CONFIG   0x1B
#define REG_ACCEL_CONFIG  0x1C
#define REG_ACCEL_XOUT_H  0x3B
#define REG_PWR_MGMT_1    0x6B
#define REG_WHO_AM_I      0x75

#define ACCEL_LSB_PER_G   16384.0f   /* +/-2g  */
#define GYRO_LSB_PER_DPS  131.0f     /* +/-250 */

static i2c_master_bus_handle_t s_bus = NULL;
static i2c_master_dev_handle_t s_dev = NULL;
static bool    s_ok     = false;
static uint8_t s_addr   = 0;
static uint8_t s_whoami = 0;
static char    s_err[64] = "";

static bool wr(uint8_t reg, uint8_t val) {
  uint8_t b[2] = { reg, val };
  return i2c_master_transmit(s_dev, b, 2, 100) == ESP_OK;
}
static uint8_t rd(uint8_t reg) {
  uint8_t v = 0;
  i2c_master_transmit_receive(s_dev, &reg, 1, &v, 1, 100);
  return v;
}
static bool rd_burst(uint8_t reg, uint8_t* dst, size_t n) {
  return i2c_master_transmit_receive(s_dev, &reg, 1, dst, n, 100) == ESP_OK;
}

bool mpu_read(mpu_sample_t* s) {
  if (!s_ok || !s) return false;
  uint8_t b[14];
  if (!rd_burst(REG_ACCEL_XOUT_H, b, 14)) return false;
  int16_t ax = (int16_t)((b[0]  << 8) | b[1]);
  int16_t ay = (int16_t)((b[2]  << 8) | b[3]);
  int16_t az = (int16_t)((b[4]  << 8) | b[5]);
  int16_t t  = (int16_t)((b[6]  << 8) | b[7]);
  int16_t gx = (int16_t)((b[8]  << 8) | b[9]);
  int16_t gy = (int16_t)((b[10] << 8) | b[11]);
  int16_t gz = (int16_t)((b[12] << 8) | b[13]);
  s->ax = ax / ACCEL_LSB_PER_G;
  s->ay = ay / ACCEL_LSB_PER_G;
  s->az = az / ACCEL_LSB_PER_G;
  s->gx = gx / GYRO_LSB_PER_DPS;
  s->gy = gy / GYRO_LSB_PER_DPS;
  s->gz = gz / GYRO_LSB_PER_DPS;
  s->temp_c = t / 340.0f + 36.53f;
  return true;
}

static bool probe_addr(void) {
  if (i2c_master_probe(s_bus, 0x68, 50) == ESP_OK) { s_addr = 0x68; return true; }
  if (i2c_master_probe(s_bus, 0x69, 50) == ESP_OK) { s_addr = 0x69; return true; }
  return false;
}

bool mpu_begin(void) {
  if (s_ok) return true;
  s_err[0] = 0;
  i2c_master_bus_config_t bc = {
    .clk_source                   = I2C_CLK_SRC_DEFAULT,
    .i2c_port                     = I2C_NUM_0,
    .scl_io_num                   = MPU_SCL_GPIO,
    .sda_io_num                   = MPU_SDA_GPIO,
    .glitch_ignore_cnt            = 7,
    .flags.enable_internal_pullup = true,
  };
  if (i2c_new_master_bus(&bc, &s_bus) != ESP_OK) {
    s_bus = NULL; snprintf(s_err, sizeof(s_err), "bus init fail"); return false;
  }
  if (!probe_addr()) {
    i2c_del_master_bus(s_bus); s_bus = NULL;
    snprintf(s_err, sizeof(s_err), "probe fail"); return false;
  }

  i2c_device_config_t dc = {
    .dev_addr_length = I2C_ADDR_BIT_LEN_7,
    .device_address  = s_addr,
    .scl_speed_hz    = I2C_HZ,
  };
  if (i2c_master_bus_add_device(s_bus, &dc, &s_dev) != ESP_OK) {
    i2c_del_master_bus(s_bus); s_bus = NULL; s_addr = 0;
    snprintf(s_err, sizeof(s_err), "add dev fail"); return false;
  }

  s_whoami = rd(REG_WHO_AM_I);          /* 0x68 genuine; clones vary - informational only */

  wr(REG_PWR_MGMT_1, 0x80);             /* device reset */
  vTaskDelay(pdMS_TO_TICKS(100));
  wr(REG_PWR_MGMT_1, 0x01);             /* wake, clock = PLL w/ X gyro */
  vTaskDelay(pdMS_TO_TICKS(50));        /* let PLL settle */
  wr(REG_CONFIG,       0x03);           /* DLPF ~44 Hz */
  wr(REG_SMPLRT_DIV,   0x04);           /* 1 kHz / (1+4) = 200 Hz */
  wr(REG_GYRO_CONFIG,  0x00);           /* +/-250 deg/s */
  wr(REG_ACCEL_CONFIG, 0x00);           /* +/-2g */

  /* sanity: a woken MPU answers a burst read. Retry a few times - a just-woken
   * clone can NAK the first read or two. Accept regardless of WHO_AM_I. */
  s_ok = true;                /* mpu_read() gates on this, so set before sanity */
  mpu_sample_t tmp;
  bool read_ok = false;
  for (int i = 0; i < 8; i++) {
    if (mpu_read(&tmp)) { read_ok = true; break; }
    vTaskDelay(pdMS_TO_TICKS(20));
  }
  if (!read_ok) {
    s_ok = false;
    snprintf(s_err, sizeof(s_err), "read fail id=%02X", s_whoami);
    i2c_master_bus_rm_device(s_dev); i2c_del_master_bus(s_bus);
    s_dev = NULL; s_bus = NULL; s_addr = 0; return false;
  }
  return true;
}

void mpu_end(void) {
  if (s_dev) { wr(REG_PWR_MGMT_1, 0x40); i2c_master_bus_rm_device(s_dev); s_dev = NULL; }  /* sleep */
  if (s_bus) { i2c_del_master_bus(s_bus); s_bus = NULL; }
  s_ok = false; s_addr = 0;
}

bool        mpu_ok(void)     { return s_ok; }
uint8_t     mpu_addr(void)   { return s_addr; }
uint8_t     mpu_whoami(void) { return s_whoami; }
const char* mpu_err(void)    { return s_err; }

int mpu_scan(char* out, int n) {
  if (n > 0) out[0] = 0;
  i2c_master_bus_handle_t bus = NULL;
  i2c_master_bus_config_t bc = {
    .clk_source                   = I2C_CLK_SRC_DEFAULT,
    .i2c_port                     = I2C_NUM_0,
    .scl_io_num                   = MPU_SCL_GPIO,
    .sda_io_num                   = MPU_SDA_GPIO,
    .glitch_ignore_cnt            = 7,
    .flags.enable_internal_pullup = true,
  };
  if (i2c_new_master_bus(&bc, &bus) != ESP_OK) {
    if (n > 0) snprintf(out, n, "bus init fail");
    return -1;
  }
  int cnt = 0, off = 0;
  for (uint8_t a = 0x08; a < 0x78; a++) {
    if (i2c_master_probe(bus, a, 20) == ESP_OK) {
      cnt++;
      if (off < n) off += snprintf(out + off, n - off, "%s0x%02X", off ? " " : "", a);
    }
  }
  if (cnt == 0 && n > 0) snprintf(out, n, "none");
  i2c_del_master_bus(bus);
  return cnt;
}
