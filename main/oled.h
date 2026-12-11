#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Grove I2C mini-OLED (SSD1306) on the Cardputer Grove port.
 * Default wiring (HARDWARE.md sec 10): SCL = G1 (GPIO1), SDA = G2 (GPIO2).
 * Lazy: oled_begin() installs the I2C bus + panel, oled_end() frees it.
 * All drawing goes to an off-screen framebuffer; oled_show() pushes it. */

#ifdef __cplusplus
extern "C" {
#endif

bool    oled_begin(void);   /* install I2C + init panel. false on fail.    */
void    oled_end(void);     /* panel off + free bus (idempotent).          */
bool    oled_ok(void);      /* true between a good begin and end.          */
uint8_t oled_addr(void);    /* 7-bit I2C address found (0 if none).        */
int     oled_width(void);   /* pixels                                       */
int     oled_height(void);  /* pixels                                       */

void    oled_clear(void);                               /* blank framebuffer      */
void    oled_px(int x, int y, bool on);                 /* one pixel              */
void    oled_text(int x, int y, const char* s);         /* 6x8 cells, y = top px  */
void    oled_text2x(int x, int y, const char* s);       /* double size            */
void    oled_rect(int x, int y, int w, int h, bool on); /* outline                */
void    oled_fill(int x, int y, int w, int h, bool on); /* solid block            */
void    oled_show(void);                                /* flush to the panel     */

#ifdef __cplusplus
}
#endif
