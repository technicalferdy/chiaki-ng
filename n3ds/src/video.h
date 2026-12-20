// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#ifndef CHIAKI_N3DS_VIDEO_H
#define CHIAKI_N3DS_VIDEO_H

#include <chiaki/log.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Decoded frames are BGR565 in a linear buffer of this size (texture-sized,
// so the GPU can tile it in one display transfer); the picture sits top-left.
#define N3DS_VIDEO_BUF_W 1024
#define N3DS_VIDEO_BUF_H 512

bool n3ds_video_init(ChiakiLog *log, unsigned int width, unsigned int height);
void n3ds_video_fini(void);

/**
 * Queue one access unit (Annex B, as chiaki delivers it) for decoding. Called
 * from the chiaki session's video thread only. False if it couldn't be queued.
 */
bool n3ds_video_decode(const uint8_t *buf, size_t buf_size);

/**
 * Main thread, once per screen refresh: take the next decoded frame in order,
 * if there is one. The buffer stays valid until the next call.
 */
void *n3ds_video_acquire_frame(void);

typedef struct
{
	uint32_t frames_decoded;
	uint32_t decode_errors;
	uint32_t last_decode_us;
	uint32_t frames_no_picture;
	uint32_t frames_dropped;
	uint32_t white_frames;
	uint32_t frames_skipped;
} N3dsVideoStats;

void n3ds_video_get_stats(N3dsVideoStats *stats);

/**
 * Decoded frames held back after the one on screen (0-2): more smooths out
 * frames that arrive in bunches, each costs up to one refresh of delay.
 */
void n3ds_video_set_reserve(int frames);

#endif // CHIAKI_N3DS_VIDEO_H
