// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

/*
 * H.264 decoding with the New 3DS hardware decoder (MVD service).
 *
 * Frames from chiaki's network thread are copied into a small queue and
 * decoded on a thread of their own, so a slow decode never keeps the network
 * thread from reading packets (that made the 3DS drop them).
 *
 * MVD decodes into one of three linear BGR565 buffers. The decoder thread
 * never writes the buffer the main thread is displaying, nor the newest
 * finished one, so frames are never torn and the main thread never waits.
 *
 * MVD can't downscale: frames are decoded at stream resolution and scaled by
 * the GPU when drawn (see stream.c).
 */

#include "video.h"

#include <3ds.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FRAME_BUFS 5
#define QUEUED_MAX 3 // decoded frames waiting to be shown; older ones are dropped
// Frames held back after the one being shown. One still skipped about a frame
// a second at 60 fps (frames arrive from Wi-Fi in bunches); two costs up to
// one more refresh (~16 ms) of delay.
#define RESERVE_LIMIT 2
static volatile int reserve_max = 1;

void n3ds_video_set_reserve(int frames)
{
	reserve_max = frames < 0 ? 0 : frames > RESERVE_LIMIT ? RESERVE_LIMIT : frames;
}
#define NAL_BUF_INITIAL_SIZE (256 * 1024)
#define NO_BUF (-1)
#define QUEUE_SLOTS 4
#define DECODE_THREAD_STACK (32 * 1024)

static ChiakiLog *mod_log;
static bool mvd_ok;
static MVDSTD_Config mvd_config;
static unsigned int video_width, video_height;

static uint8_t *frame_bufs[FRAME_BUFS];
// buffer handoff, guarded by bufs_lock (held only for a few instructions):
// decoded frames wait in a small FIFO so the main thread can show exactly one
// per screen refresh, instead of only ever the newest (which skipped a frame
// whenever two arrived within one refresh, and repeated one after)
static LightLock bufs_lock;
static int queued[FRAME_BUFS];   // FIFO of decoded buffers, oldest first
static int queued_head, queued_count;
static int display_buf = NO_BUF; // taken by the main thread
static volatile uint32_t frames_skipped; // dropped to keep latency down

static uint8_t *nal_buf;
static size_t nal_buf_size;

static volatile uint32_t frames_decoded, decode_errors, last_decode_us;
static uint32_t frames_seen; // access units received, for logging the first few
static volatile uint32_t frames_no_picture; // access units MVD produced no picture for
static volatile uint32_t frames_dropped; // queue full: the decoder fell behind
static volatile uint32_t white_frames; // decoded frames that came out pure white

// queue between chiaki's network thread and the decoder thread
typedef struct
{
	uint8_t *data;
	size_t size, capacity;
} QueueSlot;
static QueueSlot queue[QUEUE_SLOTS];
static unsigned queue_head, queue_count; // guarded by queue_lock
static LightLock queue_lock;
static LightSemaphore queue_sem;
static volatile bool decoder_stop;
static Thread decoder_thread;

static void decoder_thread_func(void *arg);

/*
 * MVD writes nothing unless the picture height is a multiple of 16 (the
 * macroblock size), so 360p is decoded as 368 rows; the display crops to 360.
 * Rows are padded to N3DS_VIDEO_BUF_W to match the texture.
 */
static void apply_config(void)
{
	unsigned h = (video_height + 15) & ~15u;
	mvdstdGenerateDefaultConfig(&mvd_config, video_width, h, video_width, h, NULL, (u32 *)frame_bufs[0], NULL);
	mvd_config.flag_x104 = 1;
	mvd_config.output_width_override = N3DS_VIDEO_BUF_W;
	mvd_config.output_height_override = N3DS_VIDEO_BUF_H;
	MVDSTD_SetConfig(&mvd_config);
}

static bool ensure_nal_buf(size_t size)
{
	if(size <= nal_buf_size)
		return true;
	size_t new_size = nal_buf_size ? nal_buf_size : NAL_BUF_INITIAL_SIZE;
	while(new_size < size)
		new_size *= 2;
	uint8_t *b = linearAlloc(new_size);
	if(!b)
		return false;
	if(nal_buf)
		linearFree(nal_buf);
	nal_buf = b;
	nal_buf_size = new_size;
	return true;
}

bool n3ds_video_init(ChiakiLog *log_, unsigned int width, unsigned int height)
{
	mod_log = log_;
	video_width = width;
	video_height = height;
	LightLock_Init(&bufs_lock);
	queued_head = queued_count = 0;
	display_buf = NO_BUF;
	frames_skipped = 0;
	frames_decoded = decode_errors = last_decode_us = 0;
	frames_seen = 0;
	frames_no_picture = 0;
	frames_dropped = 0;
	white_frames = 0;
	queue_head = queue_count = 0;
	LightLock_Init(&queue_lock);
	LightSemaphore_Init(&queue_sem, 0, QUEUE_SLOTS);
	decoder_stop = false;

	bool new_3ds = false;
	APT_CheckNew3DS(&new_3ds);
	if(!new_3ds)
	{
		CHIAKI_LOGE(mod_log, "Video: the hardware decoder needs a New 3DS");
		return false;
	}
	if(width > N3DS_VIDEO_BUF_W || height > N3DS_VIDEO_BUF_H)
	{
		CHIAKI_LOGE(mod_log, "Video: %ux%u is too large", width, height);
		return false;
	}

	MVDSTD_CalculateWorkBufSizeConfig calc;
	memset(&calc, 0, sizeof(calc));
	calc.level.enable = 1;
	calc.level.flag = MVD_CALC_WITH_LEVEL_FLAG_ENABLE_CALC | MVD_CALC_WITH_LEVEL_FLAG_ENABLE_EXTRA_OP | MVD_CALC_WITH_LEVEL_FLAG_UNK;
	calc.level.level = MVD_H264_LEVEL_4_2;
	calc.width = width;
	calc.height = height;
	u32 work_size = 0;
	Result rc = mvdstdCalculateBufferSize(&calc, &work_size);
	if(R_FAILED(rc) || work_size == 0)
	{
		CHIAKI_LOGW(mod_log, "Video: mvdstdCalculateBufferSize failed (0x%08lx), using the default size", rc);
		work_size = MVD_DEFAULT_WORKBUF_SIZE;
	}

	rc = mvdstdInit(MVDMODE_VIDEOPROCESSING, MVD_INPUT_H264, MVD_OUTPUT_BGR565, work_size, NULL);
	if(R_FAILED(rc))
	{
		CHIAKI_LOGE(mod_log, "Video: mvdstdInit failed: 0x%08lx", rc);
		return false;
	}
	mvd_ok = true;

	for(int i = 0; i < FRAME_BUFS; i++)
	{
		frame_bufs[i] = linearAlloc(N3DS_VIDEO_BUF_W * N3DS_VIDEO_BUF_H * 2);
		if(!frame_bufs[i])
		{
			CHIAKI_LOGE(mod_log, "Video: out of linear memory");
			n3ds_video_fini();
			return false;
		}
		memset(frame_bufs[i], 0, N3DS_VIDEO_BUF_W * N3DS_VIDEO_BUF_H * 2);
		GSPGPU_FlushDataCache(frame_bufs[i], N3DS_VIDEO_BUF_W * N3DS_VIDEO_BUF_H * 2);
	}
	if(!ensure_nal_buf(NAL_BUF_INITIAL_SIZE))
	{
		CHIAKI_LOGE(mod_log, "Video: out of linear memory");
		n3ds_video_fini();
		return false;
	}

	apply_config();

	// below the main thread, above chiaki's threads; on the New 3DS's spare
	// third core if we may use it
	s32 prio = 0x30;
	svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
	int core = 2;
	decoder_thread = threadCreate(decoder_thread_func, NULL, DECODE_THREAD_STACK, prio + 1, core, false);
	if(!decoder_thread)
	{
		core = -2;
		decoder_thread = threadCreate(decoder_thread_func, NULL, DECODE_THREAD_STACK, prio + 1, core, false);
	}
	if(!decoder_thread)
	{
		CHIAKI_LOGE(mod_log, "Video: can't start the decoder thread");
		n3ds_video_fini();
		return false;
	}

	CHIAKI_LOGI(mod_log, "Video: MVD ready for %ux%u (work buffer %lu KiB), decoding on %s", width, height, work_size / 1024,
		core == 2 ? "core 2" : "the app core");
	return true;
}

void n3ds_video_fini(void)
{
	if(decoder_thread)
	{
		decoder_stop = true;
		LightSemaphore_Release(&queue_sem, 1);
		threadJoin(decoder_thread, U64_MAX);
		threadFree(decoder_thread);
		decoder_thread = NULL;
	}
	for(int i = 0; i < QUEUE_SLOTS; i++)
	{
		free(queue[i].data);
		queue[i].data = NULL;
		queue[i].size = queue[i].capacity = 0;
	}
	queue_head = queue_count = 0;
	if(mvd_ok)
	{
		mvdstdExit();
		mvd_ok = false;
	}
	for(int i = 0; i < FRAME_BUFS; i++)
	{
		if(frame_bufs[i])
			linearFree(frame_bufs[i]);
		frame_bufs[i] = NULL;
	}
	if(nal_buf)
		linearFree(nal_buf);
	nal_buf = NULL;
	nal_buf_size = 0;
	queued_head = queued_count = 0;
	display_buf = NO_BUF;
	frames_skipped = 0;
}

static bool is_queued(int buf)
{
	for(int i = 0; i < queued_count; i++)
		if(queued[(queued_head + i) % FRAME_BUFS] == buf)
			return true;
	return false;
}

static void drop_oldest(void)
{
	queued_head = (queued_head + 1) % FRAME_BUFS;
	queued_count--;
	frames_skipped++;
}

// called with bufs_lock held
static int pick_write_buf(void)
{
	for(int i = 0; i < FRAME_BUFS; i++)
		if(i != display_buf && !is_queued(i))
			return i;
	// can't happen with FRAME_BUFS > QUEUED_MAX + 1, but stay safe
	int oldest = queued[queued_head];
	drop_oldest();
	return oldest;
}

/** Finds the next Annex B start code at or after pos. Sets *code_len to 3 or 4. */
static size_t find_start_code(const uint8_t *buf, size_t size, size_t pos, size_t *code_len)
{
	for(size_t i = pos; i + 3 <= size; i++)
	{
		if(buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1)
		{
			if(i > pos && buf[i - 1] == 0)
			{
				*code_len = 4;
				return i - 1;
			}
			*code_len = 3;
			return i;
		}
	}
	*code_len = 0;
	return size;
}

/** True if every sampled pixel of the picture is pure white. */
static bool frame_is_white(const uint8_t *frame)
{
	const uint16_t *px = (const uint16_t *)frame;
	for(unsigned row = 1; row < 8; row++)
	{
		unsigned y = video_height * row / 8;
		const uint16_t *line = px + y * N3DS_VIDEO_BUF_W;
		GSPGPU_InvalidateDataCache((void *)line, video_width * 2);
		for(unsigned col = 1; col < 8; col++)
			if(line[video_width * col / 8] != 0xffff)
				return false;
	}
	return true;
}

/*
 * MVD takes one NAL unit per call, starting with a 3-byte 00 00 01 prefix
 * (as in the devkitPro mvd example), and reports a finished picture with a
 * status other than PARAMSET or INCOMPLETEPROCESSING. (Whole access units
 * with flag 1, as Moonlight-N3DS does it, took longer per call and returned
 * FRAMEREADY for pictures here.)
 */
static void decode_access_unit(const uint8_t *buf, size_t buf_size)
{
	if(!ensure_nal_buf(buf_size + 3))
	{
		CHIAKI_LOGE(mod_log, "Video: out of linear memory for a %u byte frame", (unsigned)buf_size);
		decode_errors++;
		return;
	}
	u64 start = svcGetSystemTick();
	bool log_nals = frames_seen < 3;
	frames_seen++;

	// "type:status" of each NAL unit, for logging odd frames
	char trace[96];
	size_t trace_len = 0;
	trace[0] = '\0';

	bool picture = false;
	size_t code_len;
	size_t pos = find_start_code(buf, buf_size, 0, &code_len);
	while(pos < buf_size)
	{
		size_t payload = pos + code_len;
		size_t next_len;
		size_t next = find_start_code(buf, buf_size, payload, &next_len);
		size_t payload_size = next - payload;
		pos = next;
		code_len = next_len;
		if(payload_size == 0)
			continue;

		nal_buf[0] = 0;
		nal_buf[1] = 0;
		nal_buf[2] = 1;
		memcpy(nal_buf + 3, buf + payload, payload_size);
		GSPGPU_FlushDataCache(nal_buf, payload_size + 3);

		unsigned nal_type = buf[payload] & 0x1f;
		Result rc = mvdstdProcessVideoFrame(nal_buf, payload_size + 3, 0, NULL);
		if(trace_len < sizeof(trace) - 8)
			trace_len += snprintf(trace + trace_len, sizeof(trace) - trace_len, "%u:%lx ", nal_type, rc & 0xf);
		if(log_nals)
			CHIAKI_LOGI(mod_log, "Video: NAL type %u, %u bytes -> 0x%05lx", nal_type, (unsigned)payload_size, rc);
		if(!MVD_CHECKNALUPROC_SUCCESS(rc))
		{
			decode_errors++;
			if(decode_errors <= 5 || decode_errors % 100 == 0)
				CHIAKI_LOGW(mod_log, "Video: decode error 0x%08lx on NAL type %u (%lu so far)",
					rc, nal_type, (unsigned long)decode_errors);
			return;
		}
		if(rc != MVD_STATUS_PARAMSET && rc != MVD_STATUS_INCOMPLETEPROCESSING)
			picture = true;
	}

	if(!picture)
	{
		frames_no_picture++;
		return;
	}

	// Writing into a buffer that is neither ready nor displayed is safe without
	// holding the lock: the main thread only ever takes the ready buffer.
	LightLock_Lock(&bufs_lock);
	int target = pick_write_buf();
	LightLock_Unlock(&bufs_lock);
	mvd_config.physaddr_outdata0 = osConvertVirtToPhys(frame_bufs[target]);
	Result rc = mvdstdRenderVideoFrame(&mvd_config, true);
	if(rc != MVD_STATUS_OK)
	{
		decode_errors++;
		if(decode_errors <= 5 || decode_errors % 100 == 0)
			CHIAKI_LOGW(mod_log, "Video: render error 0x%08lx", rc);
		return;
	}
	if(frame_is_white(frame_bufs[target]))
	{
		white_frames++;
		if(white_frames <= 20)
			CHIAKI_LOGW(mod_log, "Video: white frame #%lu (%u bytes, NAL type:status %s)",
				(unsigned long)white_frames, (unsigned)buf_size, trace);
	}
	LightLock_Lock(&bufs_lock);
	if(queued_count == QUEUED_MAX)
		drop_oldest();
	queued[(queued_head + queued_count) % FRAME_BUFS] = target;
	queued_count++;
	LightLock_Unlock(&bufs_lock);
	frames_decoded++;
	last_decode_us = (uint32_t)((svcGetSystemTick() - start) * 1000000ULL / SYSCLOCK_ARM11);
	if(frames_decoded == 1)
		CHIAKI_LOGI(mod_log, "Video: first frame decoded");
}

static void decoder_thread_func(void *arg)
{
	(void)arg;
	while(true)
	{
		LightSemaphore_Acquire(&queue_sem, 1);
		if(decoder_stop)
			break;
		LightLock_Lock(&queue_lock);
		QueueSlot *slot = &queue[queue_head];
		LightLock_Unlock(&queue_lock);

		// the slot stays counted, so the network thread won't reuse it
		decode_access_unit(slot->data, slot->size);

		LightLock_Lock(&queue_lock);
		queue_head = (queue_head + 1) % QUEUE_SLOTS;
		queue_count--;
		LightLock_Unlock(&queue_lock);
	}
}

/* chiaki's network thread: queue the frame and return right away. */
bool n3ds_video_decode(const uint8_t *buf, size_t buf_size)
{
	if(!mvd_ok || !decoder_thread)
		return false;
	LightLock_Lock(&queue_lock);
	if(queue_count == QUEUE_SLOTS)
	{
		LightLock_Unlock(&queue_lock);
		frames_dropped++;
		if(frames_dropped <= 5 || frames_dropped % 100 == 0)
			CHIAKI_LOGW(mod_log, "Video: decoder fell behind, dropped a frame (%lu so far)", (unsigned long)frames_dropped);
		return false;
	}
	QueueSlot *slot = &queue[(queue_head + queue_count) % QUEUE_SLOTS];
	LightLock_Unlock(&queue_lock);

	// this slot isn't counted yet, so only this thread touches it
	if(slot->capacity < buf_size)
	{
		size_t cap = buf_size < 64 * 1024 ? 64 * 1024 : buf_size * 2;
		uint8_t *d = realloc(slot->data, cap);
		if(!d)
		{
			decode_errors++;
			return false;
		}
		slot->data = d;
		slot->capacity = cap;
	}
	memcpy(slot->data, buf, buf_size);
	slot->size = buf_size;

	LightLock_Lock(&queue_lock);
	queue_count++;
	LightLock_Unlock(&queue_lock);
	LightSemaphore_Release(&queue_sem, 1);
	return true;
}

void *n3ds_video_acquire_frame(void)
{
	LightLock_Lock(&bufs_lock);
	int frame = NO_BUF;
	if(queued_count > 0)
	{
		frame = queued[queued_head];
		queued_head = (queued_head + 1) % FRAME_BUFS;
		queued_count--;
		// keep at most reserve_max frames in reserve: smooths out arrival
		// jitter without letting the delay build up
		while(queued_count > reserve_max)
		{
			frame = queued[queued_head];
			drop_oldest();
		}
		display_buf = frame;
	}
	LightLock_Unlock(&bufs_lock);
	return frame == NO_BUF ? NULL : frame_bufs[frame];
}

void n3ds_video_get_stats(N3dsVideoStats *stats)
{
	stats->frames_decoded = frames_decoded;
	stats->decode_errors = decode_errors;
	stats->last_decode_us = last_decode_us;
	stats->frames_no_picture = frames_no_picture;
	stats->frames_dropped = frames_dropped;
	stats->white_frames = white_frames;
	stats->frames_skipped = frames_skipped;
}
