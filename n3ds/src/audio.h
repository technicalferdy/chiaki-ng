// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#ifndef CHIAKI_N3DS_AUDIO_H
#define CHIAKI_N3DS_AUDIO_H

#include <chiaki/log.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/** Needs the DSP firmware dump (sdmc:/3ds/dspfirm.cdc). False without it. */
bool n3ds_audio_init(ChiakiLog *log);
void n3ds_audio_fini(void);

// ChiakiOpusDecoder callbacks
void n3ds_audio_settings_cb(uint32_t channels, uint32_t rate, void *user);
void n3ds_audio_frame_cb(int16_t *buf, size_t samples_count, void *user);

/** Software gain in percent (100 = unchanged), applied with clipping. */
void n3ds_audio_set_gain(unsigned percent);

#endif // CHIAKI_N3DS_AUDIO_H
