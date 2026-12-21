// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

/*
 * chiaki-ng for New Nintendo 3DS.
 *
 * Top screen: the consoles found on the local network. Bottom screen: the
 * chiaki log, also written to sdmc:/3ds/chiaki-ng/log.txt and, when started
 * with "3dslink -s", mirrored to the PC.
 *
 * Controls: Up/Down select a console, A registers it (PIN) or wakes it up,
 * X sets the PSN account id, holding SELECT for 2 s forgets a registration,
 * START quits.
 */

#include <3ds.h>

#include <chiaki/common.h>
#include <chiaki/discovery.h>
#include <chiaki/discoveryservice.h>
#include <chiaki/log.h>
#include <chiaki/regist.h>
#include <chiaki/stoppipe.h>

#include "config.h"
#include "stream.h"
#include "video.h"

#include <arpa/inet.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define SOC_ALIGN 0x1000
#define SOC_BUFFER_SIZE 0x100000 // larger made the socket service return corrupted datagrams

#define DATA_DIR "sdmc:/3ds/chiaki-ng"
#define CONFIG_PATH DATA_DIR "/config.ini"
#define HOSTS_MAX 8

typedef struct
{
	char name[64];
	char addr[INET_ADDRSTRLEN];
	char host_id[N3DS_MAC_STR_SIZE];
	char app[64];
	ChiakiTarget target;
	ChiakiDiscoveryHostState state;
} HostEntry;

typedef enum
{
	REGIST_IDLE,
	REGIST_RUNNING,
	REGIST_DONE // result waiting for the main loop
} RegistState;

static PrintConsole top_console, bottom_console;
static LightLock print_lock;
static FILE *log_file;
static bool link_stderr; // log mirrored to the PC when started via 3dslink -s
static int link_sock = -1;
static ChiakiLog log_ctx;

static LightLock hosts_lock;
static HostEntry hosts[HOSTS_MAX];
static size_t hosts_count;
static volatile bool redraw = true;

static N3dsConfig config;
static size_t selected;
static char status[128];

static bool streaming;

static ChiakiRegist regist;
static volatile RegistState regist_state = REGIST_IDLE;
static ChiakiRegistEventType regist_result;
static ChiakiRegisteredHost regist_host;

/*
 * False while streaming: the stream draws both screens with the GPU in another
 * pixel format, so the consoles must not write to the framebuffers. The log
 * still goes to the SD card and 3dslink. Written under print_lock.
 */
static bool console_log = true;

static void log_cb(ChiakiLogLevel level, const char *msg, void *user)
{
	(void)user;
	char c = 'I';
	switch(level)
	{
		case CHIAKI_LOG_DEBUG: c = 'D'; break;
		case CHIAKI_LOG_VERBOSE: c = 'V'; break;
		case CHIAKI_LOG_WARNING: c = 'W'; break;
		case CHIAKI_LOG_ERROR: c = 'E'; break;
		default: break;
	}
	LightLock_Lock(&print_lock);
	if(console_log)
	{
		consoleSelect(&bottom_console);
		printf("[%c] %s\n", c, msg);
	}
	if(log_file)
	{
		fprintf(log_file, "[%c] %s\n", c, msg);
		fflush(log_file);
	}
	if(link_stderr)
		fprintf(stderr, "[%c] %s\n", c, msg);
	LightLock_Unlock(&print_lock);
}

static void set_status(const char *fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	vsnprintf(status, sizeof(status), fmt, args);
	va_end(args);
	CHIAKI_LOGI(&log_ctx, "%s", status);
	redraw = true;
}

// called from the discovery service thread
static void discovery_cb(ChiakiDiscoveryHost *found, size_t count, void *user)
{
	(void)user;
	LightLock_Lock(&hosts_lock);
	hosts_count = count < HOSTS_MAX ? count : HOSTS_MAX;
	for(size_t i = 0; i < hosts_count; i++)
	{
		HostEntry *e = &hosts[i];
		ChiakiDiscoveryHost *h = &found[i];
		snprintf(e->name, sizeof(e->name), "%s", h->host_name ? h->host_name : "?");
		snprintf(e->addr, sizeof(e->addr), "%s", h->host_addr ? h->host_addr : "");
		snprintf(e->host_id, sizeof(e->host_id), "%s", h->host_id ? h->host_id : "");
		snprintf(e->app, sizeof(e->app), "%s", h->running_app_name ? h->running_app_name : "");
		e->target = chiaki_discovery_host_system_version_target(h);
		if(chiaki_discovery_host_is_ps5(h) && !chiaki_target_is_ps5(e->target))
			e->target = CHIAKI_TARGET_PS5_1;
		e->state = h->state;
	}
	if(selected >= hosts_count)
		selected = hosts_count ? hosts_count - 1 : 0;
	redraw = true;
	LightLock_Unlock(&hosts_lock);
}

// called from the regist thread
static void regist_cb(ChiakiRegistEvent *event, void *user)
{
	(void)user;
	regist_result = event->type;
	if(event->type == CHIAKI_REGIST_EVENT_TYPE_FINISHED_SUCCESS && event->registered_host)
		regist_host = *event->registered_host;
	__atomic_store_n(&regist_state, REGIST_DONE, __ATOMIC_RELEASE);
}

static void draw(void)
{
	LightLock_Lock(&print_lock);
	consoleSelect(&top_console);
	consoleClear();
	printf("\x1b[1;1H\x1b[1mchiaki-ng\x1b[0m for New 3DS\n");
	if(n3ds_psn_account_id_valid(config.psn_account_id))
		printf("PSN account id: %s\n\n", config.psn_account_id);
	else
		printf("PSN account id: \x1b[33mnot set (press X)\x1b[0m\n\n");

	LightLock_Lock(&hosts_lock);
	if(hosts_count == 0)
		printf("Searching the local network...\n");
	for(size_t i = 0; i < hosts_count; i++)
	{
		HostEntry *e = &hosts[i];
		bool registered = n3ds_config_find_host(&config, e->host_id) != NULL;
		const char *state = e->state == CHIAKI_DISCOVERY_HOST_STATE_READY ? "\x1b[32mready\x1b[0m"
			: e->state == CHIAKI_DISCOVERY_HOST_STATE_STANDBY ? "\x1b[33mstandby\x1b[0m" : "unknown";
		printf("%s %s %-24.24s\n", i == selected ? ">" : " ", chiaki_target_is_ps5(e->target) ? "PS5" : "PS4", e->name);
		printf("      %-15s %s  %s\n", e->addr, state, registered ? "registered" : "\x1b[2mnot registered\x1b[0m");
		if(e->app[0])
			printf("      playing: %.38s\n", e->app);
	}

	const char *hint = "";
	if(hosts_count > 0)
	{
		HostEntry *e = &hosts[selected];
		bool registered = n3ds_config_find_host(&config, e->host_id) != NULL;
		if(!registered)
			hint = "A: register";
		else if(e->state == CHIAKI_DISCOVERY_HOST_STATE_STANDBY)
			hint = "A: wake up   hold SELECT: forget";
		else
			hint = "A: stream   hold SELECT: forget";
	}
	LightLock_Unlock(&hosts_lock);

	printf("\x1b[25;1H%-50.50s", status);
	printf("\x1b[27;1H%s\n", regist_state == REGIST_RUNNING ? "Registering... B: cancel" : hint);
	printf("\x1b[28;1HX: PSN account id   START: quit");
	static const char *smoothing_names[] = { "off", "low", "high" };
	printf("\x1b[29;1HLeft/Right: %u kbps  Y: %u fps  L: smooth %s  ", config.bitrate_kbps, config.fps,
		smoothing_names[config.smoothing % 3]);
	LightLock_Unlock(&print_lock);
}

/** Shows the system keyboard. Returns false if the user cancelled. */
static bool keyboard_input(SwkbdType type, int max_len, const char *hint, const char *initial, char *out, size_t out_size)
{
	SwkbdState kb;
	swkbdInit(&kb, type, 2, max_len);
	swkbdSetHintText(&kb, hint);
	if(initial)
		swkbdSetInitialText(&kb, initial);
	if(type == SWKBD_TYPE_NUMPAD)
		swkbdSetValidation(&kb, SWKBD_FIXEDLEN, 0, 0);
	else
		swkbdSetValidation(&kb, SWKBD_NOTEMPTY_NOTBLANK, 0, 0);
	SwkbdButton button = swkbdInputText(&kb, out, out_size);
	redraw = true;
	return button == SWKBD_BUTTON_RIGHT;
}

static void edit_psn_account_id(void)
{
	char buf[32];
	if(!keyboard_input(SWKBD_TYPE_QWERTY, 16, "PSN account id (the = at the end is optional)", config.psn_account_id, buf, sizeof(buf)))
		return;
	char *s = buf;
	if(!n3ds_psn_account_id_normalize(buf, sizeof(buf)) || !n3ds_psn_account_id_valid(s))
	{
		set_status("Not a valid account id (8 bytes of base64)");
		return;
	}
	snprintf(config.psn_account_id, sizeof(config.psn_account_id), "%s", s);
	if(n3ds_config_save(&config, CONFIG_PATH, &log_ctx))
		set_status("PSN account id saved");
	else
		set_status("Could not save the config to the SD card");
}

static void start_regist(const HostEntry *host)
{
	uint8_t account_id[CHIAKI_PSN_ACCOUNT_ID_SIZE];
	if(!n3ds_config_psn_account_id(&config, account_id))
	{
		set_status("Set your PSN account id first (X)");
		return;
	}

	char pin_str[16];
	if(!keyboard_input(SWKBD_TYPE_NUMPAD, 8, "PIN shown on the console", NULL, pin_str, sizeof(pin_str)))
		return;

	ChiakiRegistInfo info;
	memset(&info, 0, sizeof(info));
	info.target = host->target;
	info.host = host->addr;
	info.broadcast = false;
	info.psn_online_id = NULL;
	memcpy(info.psn_account_id, account_id, sizeof(account_id));
	info.pin = (uint32_t)strtoul(pin_str, NULL, 10);
	info.console_pin = 0;
	info.holepunch_info = NULL;
	info.rudp = NULL;

	regist_state = REGIST_RUNNING;
	ChiakiErrorCode err = chiaki_regist_start(&regist, &log_ctx, &info, regist_cb, NULL);
	if(err != CHIAKI_ERR_SUCCESS)
	{
		regist_state = REGIST_IDLE;
		set_status("Registration failed to start: %s", chiaki_error_string(err));
		return;
	}
	set_status("Registering with %s...", host->name);
}

static void finish_regist(void)
{
	chiaki_regist_fini(&regist);
	regist_state = REGIST_IDLE;
	switch(regist_result)
	{
		case CHIAKI_REGIST_EVENT_TYPE_FINISHED_SUCCESS:
		{
			N3dsRegisteredHost *h = n3ds_config_put_host(&config, &regist_host);
			if(!h)
			{
				set_status("Registered, but too many consoles to save");
				break;
			}
			if(n3ds_config_save(&config, CONFIG_PATH, &log_ctx))
				set_status("Registered %s", regist_host.server_nickname);
			else
				set_status("Registered, but saving to the SD card failed");
			break;
		}
		case CHIAKI_REGIST_EVENT_TYPE_FINISHED_CANCELED:
			set_status("Registration cancelled");
			break;
		default:
			set_status("Registration failed: check the PIN and account id");
			break;
	}
}

static void wake_up(const HostEntry *host, const N3dsRegisteredHost *reg)
{
	// the wakeup credential is the regist key interpreted as a hex number
	char key[CHIAKI_SESSION_AUTH_SIZE + 1];
	memcpy(key, reg->reg.rp_regist_key, CHIAKI_SESSION_AUTH_SIZE);
	key[CHIAKI_SESSION_AUTH_SIZE] = '\0';
	uint64_t credential = (uint64_t)strtoull(key, NULL, 16);
	ChiakiErrorCode err = chiaki_discovery_wakeup(&log_ctx, NULL, host->addr, credential, chiaki_target_is_ps5(reg->reg.target));
	if(err == CHIAKI_ERR_SUCCESS)
		set_status("Wake-up sent to %s", host->name);
	else
		set_status("Wake-up failed: %s", chiaki_error_string(err));
}

/** Gives both screens back to the text consoles after streaming used the GPU. */
static void restore_consoles(void)
{
	LightLock_Lock(&print_lock);
	gfxSetWide(false); // streaming uses the 800x240 mode
	consoleInit(GFX_TOP, &top_console);
	consoleInit(GFX_BOTTOM, &bottom_console);
	console_log = true;
	LightLock_Unlock(&print_lock);
	redraw = true;
}

static unsigned volume_at_stream_start;

/*
 * Right after a stream ends, the console still counts the old session for a
 * few seconds and answers "Remote Play is already in use": retry by itself.
 */
#define IN_USE_RETRIES 5
#define IN_USE_RETRY_MS 2000
static HostEntry retry_host;
static int retries_left;
static u64 retry_at; // 0: no retry pending
#define FREEZE_RECONNECTS 3 // in a row, per stream started with A
static int freeze_reconnects_left;
static u64 stream_started_at;

static void start_stream(const HostEntry *host, const N3dsRegisteredHost *reg)
{
	volume_at_stream_start = config.volume_percent;
	stream_started_at = osGetTime();
	uint8_t account_id[CHIAKI_PSN_ACCOUNT_ID_SIZE];
	if(!n3ds_config_psn_account_id(&config, account_id))
	{
		set_status("Set your PSN account id first (X)");
		return;
	}
	set_status("Connecting to %s...", host->name);
	draw();
	LightLock_Lock(&print_lock);
	console_log = false;
	LightLock_Unlock(&print_lock);
	n3ds_video_set_reserve((int)config.smoothing);
	if(n3ds_stream_start(&log_ctx, host->addr, reg, account_id, config.fps, config.bitrate_kbps, &config.volume_percent,
		config.loss_report_max_percent))
	{
		streaming = true;
		aptSetSleepAllowed(false); // sleep (closing the lid) would cut the Wi-Fi mid-stream
	}
	else
	{
		restore_consoles();
		set_status("%s", n3ds_stream_end_reason());
	}
}

static u64 list_shown_at;

static void stream_ended(void)
{
	list_shown_at = osGetTime();
	aptSetSleepAllowed(true);
	streaming = false;
	restore_consoles();
	if(config.volume_percent != volume_at_stream_start)
		n3ds_config_save(&config, CONFIG_PATH, &log_ctx);
	// a stream that played for a while earns its reconnects back
	if(osGetTime() - stream_started_at > 60000)
		freeze_reconnects_left = FREEZE_RECONNECTS;
	if(n3ds_stream_ended_frozen() && freeze_reconnects_left > 0)
	{
		freeze_reconnects_left--;
		retries_left = IN_USE_RETRIES; // the console may still hold the frozen session
		retry_at = osGetTime() + IN_USE_RETRY_MS;
		set_status("The picture froze, reconnecting to %s...", retry_host.name);
	}
	else if(n3ds_stream_ended_in_use() && retries_left > 0)
	{
		retries_left--;
		retry_at = osGetTime() + IN_USE_RETRY_MS;
		set_status("%s is still closing the last session, retrying...", retry_host.name);
	}
	else
		set_status("%s", n3ds_stream_end_reason());
	redraw = true;
}

static void forget_on_hold(const HostEntry *host);

static void handle_input(u32 down)
{
	if(regist_state == REGIST_RUNNING)
	{
		if(down & KEY_B)
		{
			chiaki_regist_stop(&regist);
			set_status("Cancelling registration...");
		}
		return;
	}

	if(down & KEY_X)
	{
		edit_psn_account_id();
		return;
	}

	if(down & KEY_L)
	{
		config.smoothing = (config.smoothing + 1) % 3;
		n3ds_config_save(&config, CONFIG_PATH, &log_ctx);
		redraw = true;
		return;
	}

	if(down & KEY_Y)
	{
		config.fps = config.fps == 60 ? 30 : 60;
		n3ds_config_save(&config, CONFIG_PATH, &log_ctx);
		redraw = true;
		return;
	}

	if(down & (KEY_LEFT | KEY_RIGHT))
	{
		unsigned b = config.bitrate_kbps;
		if(down & KEY_RIGHT)
		{
			unsigned step = b >= N3DS_BITRATE_COARSE ? N3DS_BITRATE_STEP_COARSE : N3DS_BITRATE_STEP;
			if(b + step <= N3DS_BITRATE_MAX)
				b += step;
		}
		if(down & KEY_LEFT)
		{
			unsigned step = b > N3DS_BITRATE_COARSE ? N3DS_BITRATE_STEP_COARSE : N3DS_BITRATE_STEP;
			if(b >= N3DS_BITRATE_MIN + step)
				b -= step;
		}
		if(b != config.bitrate_kbps)
		{
			config.bitrate_kbps = b;
			n3ds_config_save(&config, CONFIG_PATH, &log_ctx);
			redraw = true;
		}
		return;
	}

	LightLock_Lock(&hosts_lock);
	if(hosts_count > 0)
	{
		if(down & KEY_DOWN && selected + 1 < hosts_count)
		{
			selected++;
			redraw = true;
		}
		if(down & KEY_UP && selected > 0)
		{
			selected--;
			redraw = true;
		}
	}
	bool have_host = hosts_count > 0;
	HostEntry host = have_host ? hosts[selected] : (HostEntry){ 0 };
	LightLock_Unlock(&hosts_lock);
	if(!have_host)
		return;

	N3dsRegisteredHost *reg = n3ds_config_find_host(&config, host.host_id);
	if(down & KEY_A)
	{
		if(!reg)
			start_regist(&host);
		else if(host.state == CHIAKI_DISCOVERY_HOST_STATE_STANDBY)
			wake_up(&host, reg);
		else
		{
			retry_host = host;
			retries_left = IN_USE_RETRIES;
			freeze_reconnects_left = FREEZE_RECONNECTS;
			retry_at = 0;
			start_stream(&host, reg);
		}
	}
	else if(reg)
		forget_on_hold(&host);
}

/*
 * Forgetting a registration takes a 2 s hold of SELECT, started on this
 * screen: SELECT is also half of the quit combo, and a single press right
 * after a stream once deleted the registration.
 */
#define FORGET_HOLD_MS 2000
#define AFTER_STREAM_IGNORE_MS 1000
static u64 forget_hold_start; // 0: not holding

static void forget_on_hold(const HostEntry *host)
{
	u32 held = hidKeysHeld();
	u32 down = hidKeysDown();
	u64 now = osGetTime();
	if(!(held & KEY_SELECT))
	{
		if(forget_hold_start)
		{
			forget_hold_start = 0;
			set_status("Kept the registration of %s", host->name);
		}
		return;
	}
	if(!forget_hold_start)
	{
		// only a press made on this screen counts
		if(!(down & KEY_SELECT) || now - list_shown_at < AFTER_STREAM_IGNORE_MS)
			return;
		forget_hold_start = now;
		set_status("Keep holding SELECT to forget %s...", host->name);
		return;
	}
	if(now - forget_hold_start < FORGET_HOLD_MS)
		return;
	forget_hold_start = 0;
	n3ds_config_remove_host(&config, host->host_id);
	n3ds_config_save(&config, CONFIG_PATH, &log_ctx);
	set_status("Forgot the registration of %s", host->name);
}

/*
 * The core lib stops its network threads through a stop pipe, which on 3DS is
 * a flag polled by chiaki_stop_pipe_select_single. Check that a stop is seen.
 */
static void stop_pipe_self_test(ChiakiLog *log)
{
	ChiakiStopPipe pipe;
	ChiakiErrorCode err = chiaki_stop_pipe_init(&pipe);
	if(err != CHIAKI_ERR_SUCCESS)
	{
		CHIAKI_LOGE(log, "stop pipe test: init failed: %s", chiaki_error_string(err));
		return;
	}
	chiaki_stop_pipe_stop(&pipe);
	u64 start = osGetTime();
	err = chiaki_stop_pipe_select_single(&pipe, CHIAKI_INVALID_SOCKET, false, 1000);
	u64 took = osGetTime() - start;
	if(err == CHIAKI_ERR_CANCELED)
		CHIAKI_LOGI(log, "stop pipe test: OK (woke after %llu ms)", took);
	else
		CHIAKI_LOGE(log, "stop pipe test: FAILED, select returned %s after %llu ms", chiaki_error_string(err), took);
	chiaki_stop_pipe_fini(&pipe);
}

int main(int argc, char **argv)
{
	(void)argc;
	(void)argv;

	osSetSpeedupEnable(true); // 804 MHz + L2 cache on New 3DS
	gfxInitDefault();
	consoleInit(GFX_TOP, &top_console);
	consoleInit(GFX_BOTTOM, &bottom_console);
	LightLock_Init(&print_lock);
	LightLock_Init(&hosts_lock);

	mkdir("sdmc:/3ds", 0777);
	mkdir(DATA_DIR, 0777);
	log_file = fopen(DATA_DIR "/log.txt", "w");

	// info and up: debug output costs CPU time and Wi-Fi airtime while streaming
	chiaki_log_init(&log_ctx, CHIAKI_LOG_ALL & ~(CHIAKI_LOG_VERBOSE | CHIAKI_LOG_DEBUG), log_cb, NULL);

	bool model_ok = false;
	APT_CheckNew3DS(&model_ok);
	if(!model_ok)
		CHIAKI_LOGW(&log_ctx, "This is not a New 3DS: streaming will not work (no hardware video decoder)");

	u32 *soc_buffer = memalign(SOC_ALIGN, SOC_BUFFER_SIZE);
	acInit(); // Wi-Fi status, to notice when the connection drops mid-stream
	irrstInit(); // the New 3DS C-stick (hidCstickRead) is read through this service

	// Keep the 3DS's background networking (StreetPass, SpotPass, access point
	// scans) off the radio while the app runs: it takes the Wi-Fi off-channel
	// for a moment every so often, and the stream loses whole bursts of
	// packets. Moonlight-N3DS does the same.
	bool ndm_ok = R_SUCCEEDED(ndmuInit());
	if(ndm_ok)
	{
		Result ndm_rc = NDMU_EnterExclusiveState(NDM_EXCLUSIVE_STATE_INFRASTRUCTURE);
		if(R_SUCCEEDED(ndm_rc))
			ndm_rc = NDMU_LockState();
		if(R_FAILED(ndm_rc))
			CHIAKI_LOGW(&log_ctx, "Could not keep background networking off (0x%08lx)", ndm_rc);
		else
			CHIAKI_LOGI(&log_ctx, "Background networking paused while the app runs");
	}
	Result rc = soc_buffer ? socInit(soc_buffer, SOC_BUFFER_SIZE) : -1;
	bool soc_ok = R_SUCCEEDED(rc);
	if(!soc_ok)
		CHIAKI_LOGE(&log_ctx, "socInit failed: 0x%08lx", rc);

	// mbedtls on 3DS gets its entropy from sslcGenerateRandomData(), which only
	// works with the SSL service running (and the failure is silently ignored)
	Result ssl_rc = sslcInit(0);
	bool ssl_ok = R_SUCCEEDED(ssl_rc);
	if(!ssl_ok)
		CHIAKI_LOGE(&log_ctx, "sslcInit failed: 0x%08lx, random numbers are not secure", ssl_rc);

	// started via "3dslink -s": mirror the log to the PC (stderr only, stdout stays on screen)
	if(soc_ok && __3dslink_host.s_addr != 0)
	{
		link_sock = link3dsConnectToHost(false, true);
		link_stderr = link_sock >= 0;
	}

	n3ds_config_load(&config, CONFIG_PATH, &log_ctx);

	ChiakiErrorCode err = chiaki_lib_init();
	if(err != CHIAKI_ERR_SUCCESS)
		CHIAKI_LOGE(&log_ctx, "chiaki_lib_init failed: %s", chiaki_error_string(err));

	if(soc_ok)
		stop_pipe_self_test(&log_ctx);

	ChiakiDiscoveryService discovery;
	bool discovery_ok = false;
	struct sockaddr_storage send_addr, broadcast_addr;
	if(soc_ok && err == CHIAKI_ERR_SUCCESS)
	{
		struct in_addr ip = {0}, netmask = {0}, broadcast = {0};
		if(SOCU_GetIPInfo(&ip, &netmask, &broadcast) != 0)
			broadcast.s_addr = 0xffffffff;
		char ip_str[INET_ADDRSTRLEN], bc_str[INET_ADDRSTRLEN];
		inet_ntop(AF_INET, &ip, ip_str, sizeof(ip_str));
		inet_ntop(AF_INET, &broadcast, bc_str, sizeof(bc_str));
		CHIAKI_LOGI(&log_ctx, "IP %s, broadcast %s", ip_str, bc_str);

		struct sockaddr_in *sin = (struct sockaddr_in *)&send_addr;
		memset(&send_addr, 0, sizeof(send_addr));
		sin->sin_family = AF_INET;
		sin->sin_addr.s_addr = 0xffffffff;

		sin = (struct sockaddr_in *)&broadcast_addr;
		memset(&broadcast_addr, 0, sizeof(broadcast_addr));
		sin->sin_family = AF_INET;
		sin->sin_addr = broadcast;

		ChiakiDiscoveryServiceOptions options = {0};
		options.hosts_max = HOSTS_MAX;
		options.host_drop_pings = 10; // 5 s: the PS5 sometimes skips a few pings
		options.ping_ms = 500;
		options.ping_initial_ms = 500;
		options.send_addr = &send_addr;
		options.send_addr_size = sizeof(struct sockaddr_in);
		options.broadcast_addrs = &broadcast_addr;
		options.broadcast_num = 1;
		options.send_host = NULL;
		options.cb = discovery_cb;
		options.cb_user = NULL;

		err = chiaki_discovery_service_init(&discovery, &options, &log_ctx);
		discovery_ok = err == CHIAKI_ERR_SUCCESS;
		if(!discovery_ok)
			CHIAKI_LOGE(&log_ctx, "Discovery failed to start: %s", chiaki_error_string(err));
	}

	while(aptMainLoop())
	{
		hidScanInput();
		u32 down = hidKeysDown();

		if(streaming)
		{
			// the stream module draws the top screen and swaps buffers itself
			if(!n3ds_stream_frame(hidKeysHeld(), down))
				stream_ended();
			continue;
		}

		if(down & KEY_START)
			break;

		if(retry_at && osGetTime() >= retry_at)
		{
			retry_at = 0;
			N3dsRegisteredHost *reg = n3ds_config_find_host(&config, retry_host.host_id);
			if(reg)
				start_stream(&retry_host, reg);
			if(streaming)
				continue;
		}
		if(retry_at && (down & KEY_B))
		{
			retry_at = 0;
			set_status("Stopped retrying");
		}

		if(__atomic_load_n(&regist_state, __ATOMIC_ACQUIRE) == REGIST_DONE)
			finish_regist();
		handle_input(down);

		if(redraw)
		{
			redraw = false;
			draw();
		}
		gfxFlushBuffers();
		gfxSwapBuffers();
		gspWaitForVBlank();
	}

	CHIAKI_LOGI(&log_ctx, "Exiting");
	if(streaming)
	{
		// closed from the HOME menu mid-stream: stop without drawing
		n3ds_stream_stop();
		streaming = false;
		aptSetSleepAllowed(true);
	}
	if(regist_state != REGIST_IDLE)
	{
		chiaki_regist_stop(&regist);
		chiaki_regist_fini(&regist);
	}
	if(discovery_ok)
		chiaki_discovery_service_fini(&discovery);
	CHIAKI_LOGI(&log_ctx, "Exit: shutting down services");

	// Same order as Moonlight-N3DS: give the radio back before the sockets go.
	if(ndm_ok)
	{
		NDMU_UnlockState();
		NDMU_LeaveExclusiveState();
		ndmuExit();
	}
	// Stop mirroring the log before the socket service goes away: stderr is a
	// socket then, and any write to it after socExit() would fault.
	LightLock_Lock(&print_lock);
	if(link_stderr)
	{
		fflush(stderr);
		link_stderr = false;
	}
	LightLock_Unlock(&print_lock);
	if(link_sock >= 0)
	{
		shutdown(link_sock, SHUT_RDWR);
		close(link_sock);
		close(STDERR_FILENO);
		link_sock = -1;
	}
	if(ssl_ok)
		sslcExit();
	if(soc_ok)
		socExit();
	irrstExit();
	acExit();
	free(soc_buffer);
	if(log_file)
		fclose(log_file);
	gfxExit();
	return 0;
}
