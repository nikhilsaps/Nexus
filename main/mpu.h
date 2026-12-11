#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Grove MPU6050 6-axis IMU (accel + gyro) on the Cardputer Grove port.
 * Same wiring as the OLED/ToF (HARDWARE.md sec 10): SCL = G1 (GPIO1),
 * SDA = G2 (GPIO2). I2C address 0x68 (AD0 low) or 0x69 (AD0 high). Shares the
 * Grove port with Servo/OLED/ToF - one plugged in at a time. Lazy begin/end.
 *
 * New-style ESP-IDF i2c_master driver (esp_driver_i2c, IDF >=5.2). */

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  float ax, ay, az;   /* accel, g           */
  float gx, gy, gz;   /* gyro, deg/s        */
  float temp_c;       /* die temperature, C */
} mpu_sample_t;

bool    mpu_begin(void);   /* install I2C + wake sensor. false on fail. */
void    mpu_end(void);     /* free the bus (idempotent).               */
bool    mpu_ok(void);      /* true between a good begin and end.        */
uint8_t mpu_addr(void);    /* 7-bit I2C address (0x68/0x69, 0 if none). */
uint8_t mpu_whoami(void);  /* WHO_AM_I byte (0x68 on a genuine part).   */
const char* mpu_err(void); /* last mpu_begin() failure stage, or "".    */

bool    mpu_read(mpu_sample_t* s);  /* one 14-byte burst read. */

/* Diagnostic: probe every 7-bit addr on G1/G2, write found ones into out
 * ("0x68 0x3C" or "none"). Returns count, or -1 if the bus failed to init.
 * Creates and frees its own temporary bus - call only when not begun. */
int     mpu_scan(char* out, int n);

#ifdef __cplusplus
}
#endif
