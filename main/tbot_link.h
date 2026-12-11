/* tbot_link.h - Cardputer side of the ESP-NOW link to the tiny bot.
 * Brings WiFi up in STA + ESP-NOW on TBOT_CHANNEL, broadcast peer. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "tbot_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

bool     tbot_link_begin(void);      /* wifi+espnow up. false on fail.        */
void     tbot_link_end(void);        /* espnow down + wifi stack torn down.   */
bool     tbot_link_ok(void);

void     tbot_link_mac(char* out, int n);   /* this radio's STA MAC as text   */

void     tbot_send_drive(int fl, int fr, int rl, int rr);
void     tbot_send_set_us(int wheel, int us);
void     tbot_send_save(void);
void     tbot_send_stop(void);
void     tbot_send_ping(void);
void     tbot_send_emote(int emo);     /* force a face emotion EMO_* */

/* last telemetry heard from the bot. returns false if none yet. */
bool     tbot_telem_get(tbot_telem_t* out);
uint32_t tbot_telem_age_ms(void);    /* ms since last telem (big if never)    */

#ifdef __cplusplus
}
#endif
