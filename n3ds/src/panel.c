// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#include "panel.h"

#include <chiaki/controller.h>

#include <stdio.h>
#include <string.h>

#define SCREEN_W 320
#define SCREEN_H 240

#define STATUS_H 18

#define PAD_X 10
#define PAD_Y 22
#define PAD_W 300
#define PAD_H 147 // keeps the 1920x942 aspect ratio
#define PAD_GRACE 6 // touches this close to the pad still count as on it

#define QUIT_HOLD_MS 1000

typedef enum
{
	BTN_L3,
	BTN_SHARE,
	BTN_PS,
	BTN_OPTIONS,
	BTN_R3,
	BTN_CLICK,
	BTN_VOL_DOWN,
	BTN_VOL_UP,
	BTN_SCREEN_OFF,
	BTN_QUIT,
	BTN_COUNT
} PanelButton;

#define TOUCH_NONE (-1)
#define TOUCH_PAD (-2)
#define TOUCH_SWALLOW (-3) // the touch that woke the screen, ignored until released

typedef struct
{
	const char *label;
	uint32_t chiaki_button; // 0: not a controller button
	float x, y, w, h;
} ButtonDef;

static ButtonDef buttons[BTN_COUNT] = {
	{ "L3", CHIAKI_CONTROLLER_BUTTON_L3 },
	{ "Share", CHIAKI_CONTROLLER_BUTTON_SHARE },
	{ "PS", CHIAKI_CONTROLLER_BUTTON_PS },
	{ "Options", CHIAKI_CONTROLLER_BUTTON_OPTIONS },
	{ "R3", CHIAKI_CONTROLLER_BUTTON_R3 },
	{ "Click", CHIAKI_CONTROLLER_BUTTON_TOUCHPAD },
	{ "Vol -", 0 },
	{ "Vol +", 0 },
	{ "Screen off", 0 },
	{ "Hold: quit", 0 },
};

static C2D_TextBuf static_buf;
static C2D_TextBuf status_buf;
static C2D_Text labels[BTN_COUNT];
static C2D_Text pad_label;
static C2D_Text status_text;
static C2D_Text time_text;
static u32 status_color;
static bool have_status;

static int active = TOUCH_NONE;
static u16 last_px, last_py;
static u64 quit_start;
static bool pad_touched;
static float dot_x, dot_y;

static bool lcd_ok;
static bool dark;
static aptHookCookie apt_cookie;

static void set_backlight(bool on)
{
	if(!lcd_ok)
		return;
	if(on)
		GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTTOM);
	else
		GSPLCD_PowerOffBacklight(GSPLCD_SCREEN_BOTTOM);
}

static void apt_hook(APT_HookType hook, void *param)
{
	(void)param;
	// never leave the HOME menu with a dark bottom screen
	if((hook == APTHOOK_ONSUSPEND || hook == APTHOOK_ONSLEEP || hook == APTHOOK_ONEXIT) && dark)
	{
		set_backlight(true);
		dark = false;
	}
}

static void layout(void)
{
	// row 1: five controller buttons; row 2: click, volume, screen off, quit
	for(int i = 0; i < 5; i++)
	{
		buttons[i].x = 2 + i * 64;
		buttons[i].y = 176;
		buttons[i].w = 60;
		buttons[i].h = 28;
	}
	static const float row2_w[] = { 52, 46, 46, 78, 78 };
	float x = 2;
	for(int i = 0; i < 5; i++)
	{
		buttons[5 + i].x = x;
		buttons[5 + i].y = 208;
		buttons[5 + i].w = row2_w[i];
		buttons[5 + i].h = 28;
		x += row2_w[i] + 4;
	}
}

bool n3ds_panel_init(void)
{
	static_buf = C2D_TextBufNew(128);
	status_buf = C2D_TextBufNew(96);
	if(!static_buf || !status_buf)
	{
		n3ds_panel_fini();
		return false;
	}
	layout();
	for(int i = 0; i < BTN_COUNT; i++)
	{
		C2D_TextParse(&labels[i], static_buf, buttons[i].label);
		C2D_TextOptimize(&labels[i]);
	}
	C2D_TextParse(&pad_label, static_buf, "Touchpad");
	C2D_TextOptimize(&pad_label);

	active = TOUCH_NONE;
	quit_start = 0;
	pad_touched = false;
	have_status = false;
	dark = false;
	lcd_ok = R_SUCCEEDED(gspLcdInit());
	aptHook(&apt_cookie, apt_hook, NULL);
	return true;
}

void n3ds_panel_fini(void)
{
	if(lcd_ok)
	{
		set_backlight(true);
		gspLcdExit();
		lcd_ok = false;
		aptUnhook(&apt_cookie);
	}
	dark = false;
	if(static_buf)
		C2D_TextBufDelete(static_buf);
	if(status_buf)
		C2D_TextBufDelete(status_buf);
	static_buf = status_buf = NULL;
}

static bool in_rect(u16 px, u16 py, float x, float y, float w, float h, float grace)
{
	return px >= x - grace && px < x + w + grace && py >= y - grace && py < y + h + grace;
}

static int hit_test(u16 px, u16 py)
{
	if(in_rect(px, py, PAD_X, PAD_Y, PAD_W, PAD_H, PAD_GRACE))
		return TOUCH_PAD;
	for(int i = 0; i < BTN_COUNT; i++)
		if(in_rect(px, py, buttons[i].x, buttons[i].y, buttons[i].w, buttons[i].h, 1))
			return i;
	return TOUCH_NONE;
}

static int clampi(int v, int lo, int hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

void n3ds_panel_input(u32 held, u32 down, N3dsPanelInput *out)
{
	memset(out, 0, sizeof(*out));
	bool touching = held & KEY_TOUCH;

	if(down & KEY_TOUCH)
	{
		touchPosition t;
		hidTouchRead(&t);
		last_px = t.px;
		last_py = t.py;
		if(dark)
		{
			set_backlight(true);
			dark = false;
			active = TOUCH_SWALLOW;
		}
		else
			active = hit_test(t.px, t.py);
		if(active == BTN_QUIT)
			quit_start = osGetTime();
		else if(active == BTN_VOL_DOWN)
			out->volume_step = -1;
		else if(active == BTN_VOL_UP)
			out->volume_step = 1;
	}

	if(!touching)
	{
		// released: screen off acts on release, if the finger is still on it
		const ButtonDef *b = &buttons[BTN_SCREEN_OFF];
		if(active == BTN_SCREEN_OFF && lcd_ok && in_rect(last_px, last_py, b->x, b->y, b->w, b->h, 4))
		{
			set_backlight(false);
			dark = true;
		}
		active = TOUCH_NONE;
		quit_start = 0;
		pad_touched = false;
		return;
	}

	touchPosition t;
	hidTouchRead(&t);
	last_px = t.px;
	last_py = t.py;

	if(active == TOUCH_PAD)
	{
		int x = clampi(t.px - PAD_X, 0, PAD_W - 1);
		int y = clampi(t.py - PAD_Y, 0, PAD_H - 1);
		out->pad_touched = true;
		out->pad_x = (uint16_t)(x * (N3DS_PANEL_PAD_W - 1) / (PAD_W - 1));
		out->pad_y = (uint16_t)(y * (N3DS_PANEL_PAD_H - 1) / (PAD_H - 1));
		pad_touched = true;
		dot_x = PAD_X + x;
		dot_y = PAD_Y + y;
	}
	else if(active >= 0)
	{
		out->buttons = buttons[active].chiaki_button;
		if(active == BTN_QUIT && quit_start && osGetTime() - quit_start >= QUIT_HOLD_MS)
			out->quit = true;
	}
}

void n3ds_panel_set_status(const N3dsPanelStatus *status)
{
	if(!status_buf)
		return;
	char s[64];
	C2D_TextBufClear(status_buf);
	char rate[24];
	if(status->target_kbps)
		snprintf(rate, sizeof(rate), "%u/%u", status->target_kbps, status->bitrate_kbps);
	else
		snprintf(rate, sizeof(rate), "%u", status->bitrate_kbps);
	snprintf(s, sizeof(s), "%.0f fps  loss %.0f%%  %s kbps  vol %u%%", status->fps,
		status->packet_loss * 100.0f, rate, status->volume_percent);
	C2D_TextParse(&status_text, status_buf, s);
	C2D_TextOptimize(&status_text);
	snprintf(s, sizeof(s), "%lu:%02lu", (unsigned long)(status->seconds / 60), (unsigned long)(status->seconds % 60));
	C2D_TextParse(&time_text, status_buf, s);
	C2D_TextOptimize(&time_text);
	if(status->packet_loss < 0.05f)
		status_color = C2D_Color32(0x9c, 0xe0, 0x9c, 0xff);
	else if(status->packet_loss < 0.15f)
		status_color = C2D_Color32(0xf0, 0xd0, 0x70, 0xff);
	else
		status_color = C2D_Color32(0xf0, 0x80, 0x70, 0xff);
	have_status = true;
}

static void draw_text_centered(const C2D_Text *text, float x, float y, float w, float h, float scale, u32 color)
{
	float tw, th;
	C2D_TextGetDimensions(text, scale, scale, &tw, &th);
	C2D_DrawText(text, C2D_WithColor | C2D_AlignCenter, x + w / 2.0f, y + (h - th) / 2.0f, 0.5f, scale, scale, color);
}

static void draw_outline(float x, float y, float w, float h, u32 color)
{
	C2D_DrawRectSolid(x, y, 0.5f, w, 1, color);
	C2D_DrawRectSolid(x, y + h - 1, 0.5f, w, 1, color);
	C2D_DrawRectSolid(x, y, 0.5f, 1, h, color);
	C2D_DrawRectSolid(x + w - 1, y, 0.5f, 1, h, color);
}

void n3ds_panel_draw(C3D_RenderTarget *target)
{
	if(dark || !static_buf)
		return;
	const u32 bg = C2D_Color32(0x1c, 0x1c, 0x22, 0xff);
	const u32 text = C2D_Color32(0xe8, 0xe8, 0xf0, 0xff);
	const u32 dim = C2D_Color32(0x70, 0x70, 0x80, 0xff);
	const u32 face = C2D_Color32(0x3a, 0x3a, 0x46, 0xff);
	const u32 pressed = C2D_Color32(0x4a, 0x6c, 0xc8, 0xff);

	C2D_TargetClear(target, bg);
	C2D_SceneBegin(target);

	// status bar
	C2D_DrawRectSolid(0, 0, 0.5f, SCREEN_W, STATUS_H, C2D_Color32(0x10, 0x10, 0x14, 0xff));
	if(have_status)
	{
		C2D_DrawText(&status_text, C2D_WithColor, 6, 2, 0.5f, 0.45f, 0.45f, status_color);
		C2D_DrawText(&time_text, C2D_WithColor | C2D_AlignRight, SCREEN_W - 6, 2, 0.5f, 0.45f, 0.45f, dim);
	}

	// touchpad
	C2D_DrawRectSolid(PAD_X, PAD_Y, 0.5f, PAD_W, PAD_H, C2D_Color32(0x2a, 0x2a, 0x34, 0xff));
	draw_outline(PAD_X, PAD_Y, PAD_W, PAD_H, C2D_Color32(0x58, 0x58, 0x68, 0xff));
	if(pad_touched)
		C2D_DrawCircleSolid(dot_x, dot_y, 0.5f, 9.0f, pressed);
	else
		draw_text_centered(&pad_label, PAD_X, PAD_Y, PAD_W, PAD_H, 0.55f, dim);

	// buttons
	for(int i = 0; i < BTN_COUNT; i++)
	{
		const ButtonDef *b = &buttons[i];
		bool down = active == i;
		u32 color = down ? pressed : face;
		if(i == BTN_QUIT)
			color = C2D_Color32(0x5a, 0x2c, 0x30, 0xff);
		C2D_DrawRectSolid(b->x, b->y, 0.5f, b->w, b->h, color);
		if(i == BTN_QUIT && down && quit_start)
		{
			float p = (float)(osGetTime() - quit_start) / QUIT_HOLD_MS;
			if(p > 1.0f)
				p = 1.0f;
			C2D_DrawRectSolid(b->x, b->y, 0.5f, b->w * p, b->h, C2D_Color32(0xc0, 0x40, 0x40, 0xff));
		}
		draw_text_centered(&labels[i], b->x, b->y, b->w, b->h, 0.5f, text);
	}
}
