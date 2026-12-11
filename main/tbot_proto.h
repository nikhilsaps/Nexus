/* tbot_proto.h - ESP-NOW link protocol shared by the tiny bot (XIAO C3) and
 * the Cardputer remote (Nexus S3). IDENTICAL copy must live in both projects.
 *
 * Transport: ESP-NOW, broadcast address, fixed WiFi channel. No router, no
 * pairing - power both on and they talk. MACs are printed at boot so the link
 * can be locked to unicast later.
 */
#pragma once
#include <stdint.h>

#define TBOT_MAGIC    0xB7
#define TBOT_CHANNEL  1          /* both ends must match */

/* command: remote -> bot */
enum {
  TB_DRIVE = 1,   /* w[4] = wheel speeds -100..100 (FL,FR,RL,RR)  */
  TB_SET_US,      /* wheel + us: live jog / trim one wheel        */
  TB_SAVE,        /* persist current trims to the bot's NVS       */
  TB_STOP,        /* all wheels neutral                           */
  TB_PING,        /* ask the bot for a telemetry packet           */
  TB_EMOTE,       /* force a face emotion (emote field) for a few s */
  TB_TELEM = 0x80 /* bot -> remote (uses tbot_telem_t)            */
};

/* face emotions. EMO_AUTO = let the bot pick from its sensors.
 * These travel in TB_EMOTE.emote and come back in tbot_telem_t.mood. */
enum {
  EMO_AUTO = 0,   /* remote: resume sensor-driven mood            */
  EMO_NEUTRAL,
  EMO_HAPPY,
  EMO_SURPRISED,
  EMO_SLEEPY,
  EMO_LOVE,
  EMO_CURIOUS,
  EMO_COUNT
};

/* TB_EMOTE sentinel (not a face): toggle autonomous wander on the bot */
#define EMO_WANDER_TOGGLE 250
#define EMO_FOLLOW_TOGGLE 251   /* TB_EMOTE sentinel: toggle follow/spacing */

typedef struct __attribute__((packed)) {
  uint8_t  magic;      /* TBOT_MAGIC */
  uint8_t  type;       /* TB_DRIVE / TB_SET_US / TB_SAVE / TB_STOP / TB_PING / TB_EMOTE */
  int16_t  w[4];       /* DRIVE: FL,FR,RL,RR speeds -100..100 */
  uint8_t  wheel;      /* SET_US: 0=FL 1=FR 2=RL 3=RR */
  int16_t  us;         /* SET_US: raw pulse 500..2500 */
  uint8_t  emote;      /* EMOTE: one of EMO_* */
} tbot_cmd_t;

typedef struct __attribute__((packed)) {
  uint8_t  magic;      /* TBOT_MAGIC */
  uint8_t  type;       /* TB_TELEM */
  int16_t  tof_mm;     /* -1 = invalid / no target */
  int16_t  pitch_d;    /* degrees (tilt fwd/back)  */
  int16_t  roll_d;     /* degrees (tilt left/right)*/
  int16_t  us[4];      /* current live trims FL,FR,RL,RR */
  uint16_t vbat_mv;    /* battery mV (0 if unknown) */
  uint8_t  present;    /* bit0 oled, bit1 mpu, bit2 tof */
  uint8_t  mood;       /* face emotion the bot is showing (EMO_*) */
} tbot_telem_t;
