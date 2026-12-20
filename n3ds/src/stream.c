// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

/*
 * A streaming session: chiaki session, hardware video, audio and controls.
 *
 * Threads: chiaki calls the video/audio/event callbacks from its own threads.
 * Video is decoded right there (video.c). Everything touching the GPU
 * (citro2d/citro3d, not thread-safe) happens in n3ds_stream_frame() on the
 * main thread.
 */

#include "stream.h"
#include "audio.h"
#include "panel.h"
#include "video.h"

#include <chiaki/controller.h>
#include <chiaki/opusdecoder.h>
#include <chiaki/session.h>
#include <chiaki/videoreceiver.h>

#include <citro2d.h>
#include <citro3d.h>

#include <stdio.h>
#include <string.h>

#define STREAM_RESOLUTION CHIAKI_VIDEO_RESOLUTION_PRESET_360p

// The top screen runs in its 800x240 mode while streaming: twice the pixels
// across the same 400-pixel-wide panel, so each pixel is half as wide. The
// 640 pixel wide video then keeps all its columns instead of being squeezed
// into 400, which looks noticeably sharper.
#define TOP_PIXELS_W 800
// citro2d still lays out the top screen as 400x240 units in this mode (it
// reuses its cached 400-wide projection, verified on device), so drawing
// uses units while the GPU renders at the full 800 pixels across.
#define TOP_W 400 // units
#define TOP_H 240

#define QUIT_HOLD_MS 1000

typedef enum
{
	STREAM_OFF,
	STREAM_RUNNING,
} StreamState;

static ChiakiLog *mod_log;
static StreamState state = STREAM_OFF;
static ChiakiSession session;
static ChiakiOpusDecoder opus;
static bool audio_ok;
static char end_reason[128];
static bool ended_in_use;
static bool ended_frozen;

/*
 * When the link back to the console fails, its request for a fresh keyframe
 * never arrives and the picture stays frozen with the session still up. After
 * FREEZE_MS without a decoded frame (once the first one was shown), end the
 * stream so the caller can reconnect.
 */
#define FREEZE_MS 4000
static uint32_t freeze_frames;
static u64 freeze_since;

static volatile bool connected;
static volatile bool quit_received;
static ChiakiQuitReason quit_reason;
static char quit_reason_str[96];

// GPU
static C3D_RenderTarget *top_target;
static C3D_RenderTarget *bottom_target;
// two textures used in turns: the next frame is copied into the one the GPU
// isn't drawing from (one texture showed parts of two frames at 60 fps)
static C3D_Tex video_tex[2];
static int video_tex_cur;
static Tex3DS_SubTexture video_subtex;
static C2D_Image video_image;
static bool have_frame;
static uint32_t frames_displayed;

// input
static ChiakiControllerState controller;
static int8_t touch_id = -1;
static u64 quit_hold_start;

static u64 stats_last;
static uint32_t stats_last_frames;
static u64 status_last; // bottom screen status bar, once a second
static uint32_t status_last_frames;
static u64 stream_start_time;
static unsigned stream_bitrate;
static unsigned *volume_percent; // the config's, changed by the volume buttons

// Wi-Fi watch: when the 3DS drops off the network, end the stream instead of
// showing a frozen picture
#define WIFI_CHECK_MS 500
#define WIFI_LOST_MS 2000
static u64 wifi_last_check;
static u64 wifi_lost_since;
// highest packet loss seen since the last status / log update: chiaki measures
// it every 200 ms, and it's mostly 0 with short bursts
static float status_loss_max, stats_loss_max;

static void event_cb(ChiakiEvent *event, void *user)
{
	(void)user;
	switch(event->type)
	{
		case CHIAKI_EVENT_CONNECTED:
			CHIAKI_LOGI(mod_log, "Stream: connected");
			connected = true;
			break;
		case CHIAKI_EVENT_LOGIN_PIN_REQUEST:
			CHIAKI_LOGE(mod_log, "Stream: the console asks for its login passcode, which isn't supported yet");
			break;
		case CHIAKI_EVENT_QUIT:
			quit_reason = event->quit.reason;
			snprintf(quit_reason_str, sizeof(quit_reason_str), "%s", event->quit.reason_str ? event->quit.reason_str : "");
			CHIAKI_LOGI(mod_log, "Stream: quit: %s %s", chiaki_quit_reason_string(quit_reason), quit_reason_str);
			quit_received = true;
			break;
		default:
			break;
	}
}

static bool video_cb(uint8_t *buf, size_t buf_size, int32_t frames_lost, bool frame_recovered, void *user)
{
	(void)frames_lost;
	(void)frame_recovered;
	(void)user;
	return n3ds_video_decode(buf, buf_size);
}

static bool gfx_init(void)
{
	// citro2d screen targets output RGB8, while the text consoles leave the
	// framebuffers in RGB565; switch them (this reallocates the framebuffers).
	// The caller must stop printing to the consoles until they are re-created.
	// The top screen is RGB565 because its framebuffers hold 400x240 pixels
	// at up to 4 bytes: the 800x240 mode only fits at 2 bytes per pixel (at
	// RGB8 the last third of the picture was missing). The video is RGB565
	// anyway.
	gfxSetScreenFormat(GFX_TOP, GSP_RGB565_OES);
	gfxSetDoubleBuffering(GFX_TOP, true);
	gfxSetWide(true);
	gfxSetScreenFormat(GFX_BOTTOM, GSP_BGR8_OES);
	gfxSetDoubleBuffering(GFX_BOTTOM, true);
	if(!C3D_Init(C3D_DEFAULT_CMDBUF_SIZE))
		return false;
	if(!C2D_Init(C2D_DEFAULT_MAX_OBJECTS))
	{
		C3D_Fini();
		return false;
	}
	C2D_Prepare();
	// C2D_CreateScreenTarget always outputs RGB8: make the top target by hand,
	// with citro2d's transfer settings but RGB565 output
	top_target = C3D_RenderTargetCreate(GSP_SCREEN_WIDTH, TOP_PIXELS_W, GPU_RB_RGBA8, GPU_RB_DEPTH16);
	if(top_target)
		C3D_RenderTargetSetOutput(top_target, GFX_TOP, GFX_LEFT,
			GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0)
			| GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565)
			| GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));
	bottom_target = C2D_CreateScreenTarget(GFX_BOTTOM, GFX_LEFT);
	if(!top_target || !bottom_target || !n3ds_panel_init())
	{
		C2D_Fini();
		C3D_Fini();
		return false;
	}
	if(!C3D_TexInitVRAM(&video_tex[0], N3DS_VIDEO_BUF_W, N3DS_VIDEO_BUF_H, GPU_RGB565))
	{
		n3ds_panel_fini();
		C2D_Fini();
		C3D_Fini();
		return false;
	}
	if(!C3D_TexInitVRAM(&video_tex[1], N3DS_VIDEO_BUF_W, N3DS_VIDEO_BUF_H, GPU_RGB565))
	{
		C3D_TexDelete(&video_tex[0]);
		n3ds_panel_fini();
		C2D_Fini();
		C3D_Fini();
		return false;
	}
	for(int i = 0; i < 2; i++)
		C3D_TexSetFilter(&video_tex[i], GPU_LINEAR, GPU_LINEAR);
	video_tex_cur = 0;

	ChiakiConnectVideoProfile profile;
	chiaki_connect_video_profile_preset(&profile, STREAM_RESOLUTION, CHIAKI_VIDEO_FPS_PRESET_30); // only the size is used
	// the decoded picture fills the top-left of the texture, top row at t = 1
	video_subtex.width = profile.width;
	video_subtex.height = profile.height;
	video_subtex.left = 0.0f;
	video_subtex.top = 1.0f;
	video_subtex.right = (float)profile.width / N3DS_VIDEO_BUF_W;
	video_subtex.bottom = 1.0f - (float)profile.height / N3DS_VIDEO_BUF_H;
	video_image.tex = &video_tex[0];
	video_image.subtex = &video_subtex;
	have_frame = false;
	frames_displayed = 0;
	return true;
}

static void gfx_fini(void)
{
	C3D_TexDelete(&video_tex[0]);
	C3D_TexDelete(&video_tex[1]);
	n3ds_panel_fini();
	C2D_Fini();
	C3D_Fini();
	top_target = bottom_target = NULL;
	gfxSetWide(false); // the text console expects the normal 400x240 mode
}

static void teardown(void)
{
	chiaki_session_stop(&session);
	chiaki_session_join(&session);
	chiaki_session_fini(&session);
	chiaki_opus_decoder_fini(&opus);
	n3ds_video_fini();
	if(audio_ok)
		n3ds_audio_fini();
	audio_ok = false;
	gfx_fini();
	state = STREAM_OFF;
}

bool n3ds_stream_start(ChiakiLog *log_, const char *host_addr, const N3dsRegisteredHost *host,
	const uint8_t psn_account_id[CHIAKI_PSN_ACCOUNT_ID_SIZE], unsigned fps, unsigned bitrate_kbps,
	unsigned *volume_percent_, unsigned loss_report_max_percent)
{
	volume_percent = volume_percent_;
	mod_log = log_;
	end_reason[0] = '\0';
	ended_in_use = false;
	ended_frozen = false;
	freeze_frames = 0;
	freeze_since = 0;
	connected = false;
	quit_received = false;
	quit_reason = CHIAKI_QUIT_REASON_NONE;
	quit_reason_str[0] = '\0';
	quit_hold_start = 0;
	touch_id = -1;
	chiaki_controller_state_set_idle(&controller);

	ChiakiConnectInfo info;
	memset(&info, 0, sizeof(info));
	info.ps5 = chiaki_target_is_ps5(host->reg.target);
	info.host = host_addr;
	memcpy(info.regist_key, host->reg.rp_regist_key, sizeof(info.regist_key));
	memcpy(info.morning, host->reg.rp_key, sizeof(info.morning));
	chiaki_connect_video_profile_preset(&info.video_profile, STREAM_RESOLUTION,
		fps == 60 ? CHIAKI_VIDEO_FPS_PRESET_60 : CHIAKI_VIDEO_FPS_PRESET_30);
	info.video_profile.codec = CHIAKI_CODEC_H264; // the only codec the hardware decodes
	info.video_profile.bitrate = bitrate_kbps;
	info.video_profile_auto_downgrade = true;
	info.enable_keyboard = false;
	info.enable_dualsense = false;
	info.audio_video_disabled = CHIAKI_NONE_DISABLED;
	info.auto_regist = false;
	info.holepunch_session = NULL;
	info.rudp_sock = NULL;
	memcpy(info.psn_account_id, psn_account_id, sizeof(info.psn_account_id));
	info.packet_loss_max = loss_report_max_percent / 100.0;
	info.enable_idr_on_fec_failure = true;
	info.enable_idr_on_frame_loss = true;

	if(!n3ds_video_init(mod_log, info.video_profile.width, info.video_profile.height))
	{
		snprintf(end_reason, sizeof(end_reason), "The hardware video decoder failed to start");
		return false;
	}
	audio_ok = n3ds_audio_init(mod_log);
	n3ds_audio_set_gain(*volume_percent);

	if(!gfx_init())
	{
		snprintf(end_reason, sizeof(end_reason), "Could not set up the GPU");
		n3ds_video_fini();
		if(audio_ok)
			n3ds_audio_fini();
		return false;
	}

	chiaki_opus_decoder_init(&opus, mod_log);
	chiaki_opus_decoder_set_cb(&opus, n3ds_audio_settings_cb, n3ds_audio_frame_cb, NULL);

	ChiakiErrorCode err = chiaki_session_init(&session, &info, mod_log);
	if(err != CHIAKI_ERR_SUCCESS)
	{
		snprintf(end_reason, sizeof(end_reason), "Session init failed: %s", chiaki_error_string(err));
		chiaki_opus_decoder_fini(&opus);
		n3ds_video_fini();
		if(audio_ok)
			n3ds_audio_fini();
		gfx_fini();
		return false;
	}
	ChiakiAudioSink sink;
	chiaki_opus_decoder_get_sink(&opus, &sink);
	chiaki_session_set_audio_sink(&session, &sink);
	chiaki_session_set_video_sample_cb(&session, video_cb, NULL);
	chiaki_session_set_event_cb(&session, event_cb, NULL);

	err = chiaki_session_start(&session);
	if(err != CHIAKI_ERR_SUCCESS)
	{
		snprintf(end_reason, sizeof(end_reason), "Session start failed: %s", chiaki_error_string(err));
		chiaki_session_fini(&session);
		chiaki_opus_decoder_fini(&opus);
		n3ds_video_fini();
		if(audio_ok)
			n3ds_audio_fini();
		gfx_fini();
		return false;
	}

	state = STREAM_RUNNING;
	stats_last = status_last = stream_start_time = osGetTime();
	stats_last_frames = status_last_frames = 0;
	stream_bitrate = bitrate_kbps;
	wifi_last_check = wifi_lost_since = 0;
	status_loss_max = stats_loss_max = 0.0f;
	CHIAKI_LOGI(mod_log, "Stream: starting %ux%u@%u H.264 at %u kbps from %s, reporting at most %u%% packet loss",
		info.video_profile.width, info.video_profile.height, info.video_profile.max_fps,
		info.video_profile.bitrate, host_addr, loss_report_max_percent);
	return true;
}

static int16_t stick_axis(int v, int range, bool invert)
{
	int r = v * 32767 / range;
	if(r > 32767)
		r = 32767;
	if(r < -32767)
		r = -32767;
	return (int16_t)(invert ? -r : r);
}

static void update_controller(u32 held, const N3dsPanelInput *panel)
{
	ChiakiControllerState s;
	chiaki_controller_state_set_idle(&s);

	bool select = held & KEY_SELECT;
	bool combo_ps = select && (held & KEY_R);
	bool combo_quit = select && (held & KEY_START);

	if(held & KEY_B) s.buttons |= CHIAKI_CONTROLLER_BUTTON_CROSS;
	if(held & KEY_A) s.buttons |= CHIAKI_CONTROLLER_BUTTON_MOON;
	if(held & KEY_Y) s.buttons |= CHIAKI_CONTROLLER_BUTTON_BOX;
	if(held & KEY_X) s.buttons |= CHIAKI_CONTROLLER_BUTTON_PYRAMID;
	if(held & KEY_DLEFT) s.buttons |= CHIAKI_CONTROLLER_BUTTON_DPAD_LEFT;
	if(held & KEY_DRIGHT) s.buttons |= CHIAKI_CONTROLLER_BUTTON_DPAD_RIGHT;
	if(held & KEY_DUP) s.buttons |= CHIAKI_CONTROLLER_BUTTON_DPAD_UP;
	if(held & KEY_DDOWN) s.buttons |= CHIAKI_CONTROLLER_BUTTON_DPAD_DOWN;
	if(held & KEY_L) s.buttons |= CHIAKI_CONTROLLER_BUTTON_L1;
	if((held & KEY_R) && !combo_ps) s.buttons |= CHIAKI_CONTROLLER_BUTTON_R1;
	if((held & KEY_START) && !combo_quit) s.buttons |= CHIAKI_CONTROLLER_BUTTON_OPTIONS;
	if(select && !combo_ps && !combo_quit) s.buttons |= CHIAKI_CONTROLLER_BUTTON_SHARE;
	if(combo_ps) s.buttons |= CHIAKI_CONTROLLER_BUTTON_PS;
	if(held & KEY_ZL) s.l2_state = 0xff;
	if(held & KEY_ZR) s.r2_state = 0xff;

	circlePosition cp;
	hidCircleRead(&cp);
	s.left_x = stick_axis(cp.dx, 150, false);
	s.left_y = stick_axis(cp.dy, 150, true); // 3DS: up is positive, PS: up is negative
	circlePosition cs;
	hidCstickRead(&cs);
	s.right_x = stick_axis(cs.dx, 145, false);
	s.right_y = stick_axis(cs.dy, 145, true);

	// bottom screen panel: touchpad and the buttons the 3DS doesn't have
	s.buttons |= panel->buttons;
	s.touch_id_next = controller.touch_id_next;
	memcpy(s.touches, controller.touches, sizeof(s.touches));
	if(panel->pad_touched)
	{
		if(touch_id < 0)
			touch_id = chiaki_controller_state_start_touch(&s, panel->pad_x, panel->pad_y);
		else
			chiaki_controller_state_set_touch_pos(&s, (uint8_t)touch_id, panel->pad_x, panel->pad_y);
	}
	else if(touch_id >= 0)
	{
		chiaki_controller_state_stop_touch(&s, (uint8_t)touch_id);
		touch_id = -1;
	}

	if(!chiaki_controller_state_equals(&s, &controller))
	{
		controller = s;
		chiaki_session_set_controller_state(&session, &controller);
	}
}

static void draw_frame(void)
{
	void *frame = n3ds_video_acquire_frame();
	if(frame)
	{
		int next = video_tex_cur ^ 1; // not the texture the last frame drew from
		// linear -> tiled texture; no vertical flip: the picture's top row
		// must land at t = 1, where the subtexture samples it (verified on device)
		C3D_SyncDisplayTransfer((u32 *)frame, GX_BUFFER_DIM(N3DS_VIDEO_BUF_W, N3DS_VIDEO_BUF_H),
			(u32 *)video_tex[next].data, GX_BUFFER_DIM(N3DS_VIDEO_BUF_W, N3DS_VIDEO_BUF_H),
			GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(1) | GX_TRANSFER_RAW_COPY(0)
			| GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB565) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565)
			| GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));
		video_tex_cur = next;
		video_image.tex = &video_tex[next];
		have_frame = true;
		frames_displayed++;
	}

	C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
	C2D_TargetClear(top_target, C2D_Color32(0, 0, 0, 0xff));
	C2D_SceneBegin(top_target);
	if(have_frame)
	{
		// fit to the screen width, keeping the aspect ratio: 640x360 becomes
		// 400x225 units, rendered as 800x225 pixels
		float scale = (float)TOP_W / video_subtex.width;
		float y = (TOP_H - video_subtex.height * scale) / 2.0f;
		C2D_DrawImageAt(video_image, 0.0f, y, 0.5f, NULL, scale, scale);
	}
	n3ds_panel_draw(bottom_target);
	C3D_FrameEnd(0);
}

static void sample_packet_loss(void)
{
	float loss = (float)session.stream_connection.congestion_control.packet_loss;
	if(loss > status_loss_max)
		status_loss_max = loss;
	if(loss > stats_loss_max)
		stats_loss_max = loss;
}

static void update_status(void)
{
	u64 now = osGetTime();
	if(now - status_last < 1000)
		return;
	N3dsVideoStats st;
	n3ds_video_get_stats(&st);
	N3dsPanelStatus ps;
	ps.fps = (st.frames_decoded - status_last_frames) * 1000.0f / (float)(now - status_last);
	ps.packet_loss = status_loss_max;
	status_loss_max = 0.0f;
	ps.bitrate_kbps = stream_bitrate;
	ps.target_kbps = session.stream_connection.target_bitrate > 0 ? (unsigned)session.stream_connection.target_bitrate : 0;
	ps.volume_percent = *volume_percent;
	ps.seconds = (uint32_t)((now - stream_start_time) / 1000);
	n3ds_panel_set_status(&ps);
	status_last = now;
	status_last_frames = st.frames_decoded;
}

static void log_stats(void)
{
	u64 now = osGetTime();
	if(now - stats_last < 5000)
		return;
	N3dsVideoStats st;
	n3ds_video_get_stats(&st);
	float fps = (st.frames_decoded - stats_last_frames) * 1000.0f / (float)(now - stats_last);

	CHIAKI_LOGI(mod_log, "Stream: %.1f fps, decode %lu us, %lu decode errors, %lu dropped, %lu skipped for pacing, %ld lost in transit, peak packet loss %.1f%%", fps,
		(unsigned long)st.last_decode_us, (unsigned long)st.decode_errors, (unsigned long)st.frames_dropped,
		(unsigned long)st.frames_skipped,
		(long)(session.stream_connection.video_receiver ? chiaki_video_receiver_get_frames_lost_total(session.stream_connection.video_receiver) : 0),
		stats_loss_max * 100.0f);
	stats_loss_max = 0.0f;
	stats_last = now;
	stats_last_frames = st.frames_decoded;

}

/** True once the 3DS has been off Wi-Fi for WIFI_LOST_MS. */
static bool wifi_lost(void)
{
	u64 now = osGetTime();
	if(now - wifi_last_check < WIFI_CHECK_MS)
		return false;
	wifi_last_check = now;
	u32 status = 1;
	if(R_FAILED(ACU_GetWifiStatus(&status)))
		return false; // can't tell: assume connected
	if(status != 0)
	{
		wifi_lost_since = 0;
		return false;
	}
	if(!wifi_lost_since)
	{
		wifi_lost_since = now;
		CHIAKI_LOGW(mod_log, "Stream: Wi-Fi is down");
	}
	return now - wifi_lost_since >= WIFI_LOST_MS;
}

bool n3ds_stream_frame(u32 held, u32 down)
{
	if(state != STREAM_RUNNING)
		return false;

	if(quit_received)
	{
		ended_in_use = quit_reason == CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_IN_USE;
		if(chiaki_quit_reason_is_error(quit_reason))
			snprintf(end_reason, sizeof(end_reason), "Stream ended: %s", chiaki_quit_reason_string(quit_reason));
		else
			snprintf(end_reason, sizeof(end_reason), "Stream ended");
		teardown();
		return false;
	}

	if(wifi_lost())
	{
		CHIAKI_LOGE(mod_log, "Stream: the 3DS lost its Wi-Fi connection");
		snprintf(end_reason, sizeof(end_reason), "Wi-Fi connection lost");
		teardown();
		return false;
	}

	{
		N3dsVideoStats st;
		n3ds_video_get_stats(&st);
		u64 now = osGetTime();
		if(st.frames_decoded != freeze_frames || !freeze_since)
		{
			freeze_frames = st.frames_decoded;
			freeze_since = now;
		}
		else if(st.frames_decoded > 0 && now - freeze_since > FREEZE_MS)
		{
			CHIAKI_LOGE(mod_log, "Stream: no picture for %u s, reconnecting", FREEZE_MS / 1000);
			snprintf(end_reason, sizeof(end_reason), "The picture froze");
			ended_frozen = true;
			teardown();
			return false;
		}
	}

	N3dsPanelInput panel;
	n3ds_panel_input(held, down, &panel);
	if(panel.volume_step)
	{
		int v = (int)*volume_percent + panel.volume_step * N3DS_VOLUME_STEP;
		if(v >= N3DS_VOLUME_MIN && v <= N3DS_VOLUME_MAX)
		{
			*volume_percent = (unsigned)v;
			n3ds_audio_set_gain(*volume_percent);
			status_last = 0; // show it right away
		}
	}
	if(panel.quit)
	{
		snprintf(end_reason, sizeof(end_reason), "Stream closed");
		teardown();
		return false;
	}

	// hold SELECT+START to quit
	if((held & KEY_SELECT) && (held & KEY_START))
	{
		if(!quit_hold_start)
			quit_hold_start = osGetTime();
		else if(osGetTime() - quit_hold_start >= QUIT_HOLD_MS)
		{
			snprintf(end_reason, sizeof(end_reason), "Stream closed");
			teardown();
			return false;
		}
	}
	else
		quit_hold_start = 0;

	if(connected)
		update_controller(held, &panel);
	sample_packet_loss();
	update_status();
	draw_frame();
	log_stats();
	return true;
}

bool n3ds_stream_ended_frozen(void)
{
	return ended_frozen;
}

bool n3ds_stream_ended_in_use(void)
{
	return ended_in_use;
}

void n3ds_stream_stop(void)
{
	if(state != STREAM_RUNNING)
		return;
	snprintf(end_reason, sizeof(end_reason), "Stream closed");
	teardown();
}

const char *n3ds_stream_end_reason(void)
{
	return end_reason;
}
