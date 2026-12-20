// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

/*
 * Audio output through the DSP (ndsp). chiaki's Opus decoder delivers
 * interleaved 16-bit PCM; each packet is copied into a free wave buffer.
 * The console's clock and the DSP's never match exactly, so the queue slowly
 * grows or shrinks. Instead of dropping packets (an audible gap each time,
 * about 3% of them before), the playback rate is nudged by 0.5% to keep the
 * queue between QUEUE_LOW_MS and QUEUE_HIGH_MS. Packets are only dropped
 * beyond MAX_QUEUED_MS, after a burst from the network.
 */

#include "audio.h"

#include <3ds.h>

#include <string.h>

#define CHANNEL 0
#define WAVE_BUFS 24
#define WAVE_BUF_MAX_SAMPLES 1024 // per channel; chiaki sends 480 (10 ms)
#define MAX_QUEUED_MS 200
#define QUEUE_LOW_MS 40
#define QUEUE_HIGH_MS 90
#define RATE_NUDGE 0.005f

static ChiakiLog *mod_log;
static bool ndsp_ok;
static uint32_t channels = 2, rate = 48000;
static ndspWaveBuf wave_bufs[WAVE_BUFS];
static int16_t *pcm; // linear memory backing all wave buffers
static int next_buf;
static uint32_t dropped;
static int rate_adjust; // -1 slower, 0 nominal, +1 faster playback

bool n3ds_audio_init(ChiakiLog *log_)
{
	mod_log = log_;
	dropped = 0;
	next_buf = 0;
	Result rc = ndspInit();
	if(R_FAILED(rc))
	{
		CHIAKI_LOGW(mod_log, "Audio: ndspInit failed (0x%08lx). Dump the DSP firmware to sdmc:/3ds/dspfirm.cdc for sound", rc);
		return false;
	}
	ndsp_ok = true;

	pcm = linearAlloc(WAVE_BUFS * WAVE_BUF_MAX_SAMPLES * 2 * sizeof(int16_t));
	if(!pcm)
	{
		CHIAKI_LOGE(mod_log, "Audio: out of linear memory");
		n3ds_audio_fini();
		return false;
	}
	memset(wave_bufs, 0, sizeof(wave_bufs));
	for(int i = 0; i < WAVE_BUFS; i++)
	{
		wave_bufs[i].data_pcm16 = pcm + i * WAVE_BUF_MAX_SAMPLES * 2;
		wave_bufs[i].status = NDSP_WBUF_DONE;
	}

	ndspSetOutputMode(NDSP_OUTPUT_STEREO);
	n3ds_audio_settings_cb(channels, rate, NULL);
	return true;
}

void n3ds_audio_fini(void)
{
	if(ndsp_ok)
	{
		ndspChnReset(CHANNEL);
		ndspExit();
		ndsp_ok = false;
	}
	if(pcm)
		linearFree(pcm);
	pcm = NULL;
	if(dropped)
		CHIAKI_LOGI(mod_log, "Audio: dropped %lu packets to keep latency down", (unsigned long)dropped);
}

void n3ds_audio_settings_cb(uint32_t channels_, uint32_t rate_, void *user)
{
	(void)user;
	channels = channels_ == 1 ? 1 : 2;
	rate = rate_ ? rate_ : 48000;
	if(!ndsp_ok)
		return;
	ndspChnReset(CHANNEL);
	ndspChnSetInterp(CHANNEL, NDSP_INTERP_LINEAR);
	ndspChnSetRate(CHANNEL, (float)rate);
	rate_adjust = 0;
	ndspChnSetFormat(CHANNEL, channels == 1 ? NDSP_FORMAT_MONO_PCM16 : NDSP_FORMAT_STEREO_PCM16);
	float mix[12] = { 0 };
	mix[0] = mix[1] = 1.0f; // front left / right
	ndspChnSetMix(CHANNEL, mix);
	for(int i = 0; i < WAVE_BUFS; i++)
		wave_bufs[i].status = NDSP_WBUF_DONE;
	CHIAKI_LOGI(mod_log, "Audio: %lu channel(s) at %lu Hz", (unsigned long)channels, (unsigned long)rate);
}

static volatile int32_t gain_q8 = 256; // gain in 1/256 steps

void n3ds_audio_set_gain(unsigned percent)
{
	gain_q8 = (int32_t)(percent * 256 / 100);
}

/** Copies samples with the gain applied, clipped to the 16-bit range. */
static void copy_with_gain(int16_t *dst, const int16_t *src, size_t count)
{
	int32_t g = gain_q8;
	if(g == 256)
	{
		memcpy(dst, src, count * sizeof(int16_t));
		return;
	}
	for(size_t i = 0; i < count; i++)
	{
		int32_t v = (src[i] * g) >> 8;
		dst[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
	}
}

void n3ds_audio_frame_cb(int16_t *buf, size_t samples_count, void *user)
{
	(void)user;
	if(!ndsp_ok || !pcm)
		return;

	// samples_count is per channel
	while(samples_count > 0)
	{
		size_t n = samples_count > WAVE_BUF_MAX_SAMPLES ? WAVE_BUF_MAX_SAMPLES : samples_count;

		size_t queued_samples = 0;
		for(int i = 0; i < WAVE_BUFS; i++)
			if(wave_bufs[i].status == NDSP_WBUF_QUEUED || wave_bufs[i].status == NDSP_WBUF_PLAYING)
				queued_samples += wave_bufs[i].nsamples;
		ndspWaveBuf *wb = &wave_bufs[next_buf];
		bool free = wb->status == NDSP_WBUF_DONE || wb->status == NDSP_WBUF_FREE;
		uint32_t queued_ms = queued_samples * 1000 / rate;
		int adjust = queued_ms > QUEUE_HIGH_MS ? 1 : queued_ms < QUEUE_LOW_MS ? -1 : 0;
		if(adjust != rate_adjust)
		{
			rate_adjust = adjust;
			ndspChnSetRate(CHANNEL, (float)rate * (1.0f + adjust * RATE_NUDGE));
		}
		if(!free || queued_ms > MAX_QUEUED_MS)
		{
			dropped++;
			return;
		}

		copy_with_gain(wb->data_pcm16, buf, n * channels);
		DSP_FlushDataCache(wb->data_pcm16, n * channels * sizeof(int16_t));
		wb->nsamples = n;
		ndspChnWaveBufAdd(CHANNEL, wb);
		next_buf = (next_buf + 1) % WAVE_BUFS;

		buf += n * channels;
		samples_count -= n;
	}
}
