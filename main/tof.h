#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Grove VL53L0X time-of-flight sensor on the Cardputer Grove port.
 * Same wiring as the OLED (HARDWARE.md sec 10): SCL = G1 (GPIO1), SDA = G2
 * (GPIO2), I2C address 0x29. Shares the Grove port with Servo and OLED, so only
 * one is plugged in at a time. Lazy: tof_begin() installs the I2C bus + boots
 * the sensor, tof_end() frees it.
 *
 * Driver is a self-contained port of Pololu's VL53L0X library onto the new-style
 * ESP-IDF i2c_master driver (esp_driver_i2c, IDF >=5.2). Single-shot ranging. */

#ifdef __cplusplus
extern "C" {
#endif

bool     tof_begin(void);   /* install I2C + init the sensor. false on fail. */
void     tof_end(void);     /* free the bus (idempotent).                    */
bool     tof_ok(void);      /* true between a good begin and end.            */
uint8_t  tof_addr(void);    /* 7-bit I2C address (0x29, or 0 if none).       */

/* One single-shot measurement. Returns distance in millimetres. Sets *valid to
 * false on timeout or an out-of-range reading (the returned mm is then junk). */
uint16_t tof_read_mm(bool* valid);

#ifdef __cplusplus
}
#endif
