// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

/*
 * The bottom screen while streaming: a status bar, the PS touchpad and
 * buttons for what the 3DS has no button for (PS, Share, Options, L3, R3,
 * touchpad click), plus screen off and quit. Main thread only.
 */

#ifndef CHIAKI_N3DS_PANEL_H
#define CHIAKI_N3DS_PANEL_H

#include <3ds.h>
#include <citro2d.h>

#include <stdbool.h>
#include <stdint.h>

#define N3DS_PANEL_PAD_W 1920 // touchpad coordinate range sent to the console
#define N3DS_PANEL_PAD_H 942

typedef struct
{
	uint32_t buttons;  // CHIAKI_CONTROLLER_BUTTON_* held on the panel
	bool pad_touched;  // a finger is on the touchpad
	uint16_t pad_x, pad_y;
	bool quit;         // the quit button was held long enough
	int volume_step;   // -1 / +1 when a volume button was just pressed
} N3dsPanelInput;

typedef struct
{
	float fps;
	float packet_loss; // 0..1
	unsigned bitrate_kbps;   // the ceiling asked for
	unsigned target_kbps;    // what the console says it aims for, 0 if unknown
	unsigned volume_percent;
	uint32_t seconds;  // since the stream started
} N3dsPanelStatus;

/** After C2D_Init. Turns the backlight handling on. */
bool n3ds_panel_init(void);
/** Turns the backlight back on. */
void n3ds_panel_fini(void);

void n3ds_panel_input(u32 held, u32 down, N3dsPanelInput *out);
void n3ds_panel_set_status(const N3dsPanelStatus *status);
/** Call between C3D_FrameBegin and C3D_FrameEnd. Draws nothing while the screen is off. */
void n3ds_panel_draw(C3D_RenderTarget *target);

#endif // CHIAKI_N3DS_PANEL_H
