#ifndef STICKS3_BOOT_AUDIO_H
#define STICKS3_BOOT_AUDIO_H

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Enables StickS3 L3B, verifies the M5PM1, and plays a brief boot diagnostic. */
esp_err_t sticks3_boot_audio_init_and_play(void);

#ifdef __cplusplus
}
#endif

#endif
