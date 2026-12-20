// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#ifndef CHIAKI_N3DS_STREAM_H
#define CHIAKI_N3DS_STREAM_H

#include "config.h"

#include <chiaki/log.h>

#include <3ds.h>

#include <stdbool.h>

/**
 * Starts streaming from the console at host_addr. Takes over the top screen
 * (citro2d) until the stream ends. False if it couldn't start; the reason is
 * then in n3ds_stream_end_reason().
 */
bool n3ds_stream_start(ChiakiLog *log, const char *host_addr, const N3dsRegisteredHost *host,
	const uint8_t psn_account_id[CHIAKI_PSN_ACCOUNT_ID_SIZE], unsigned fps, unsigned bitrate_kbps,
	unsigned *volume_percent, unsigned loss_report_max_percent);

/**
 * Call once per frame while streaming, instead of the normal UI.
 * Returns false once the stream has ended and everything is torn down; the
 * caller then owns the top screen again.
 */
bool n3ds_stream_frame(u32 held, u32 down);

/**
 * Ends a running stream right away, without drawing: for when the app is
 * closing (drawing after the system asked the app to quit crashed the 3DS).
 */
void n3ds_stream_stop(void);

/** True if the last stream ended because the console was still busy with a previous Remote Play session. */
bool n3ds_stream_ended_in_use(void);

/** True if the last stream was ended because no picture arrived for a few seconds. */
bool n3ds_stream_ended_frozen(void);

const char *n3ds_stream_end_reason(void);

#endif // CHIAKI_N3DS_STREAM_H
