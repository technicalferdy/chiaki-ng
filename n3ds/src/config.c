// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

/*
 * Settings and console registrations, stored as a small INI-style text file:
 *
 *   psn_account_id = <base64>
 *
 *   [host 001122334455]
 *   nickname = PS5-123
 *   target = 1000100
 *   rp_regist_key = <base64 of 16 bytes>
 *   rp_key_type = 0
 *   rp_key = <base64 of 16 bytes>
 */

#include "config.h"

#include <chiaki/base64.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

void n3ds_config_init(N3dsConfig *config)
{
	memset(config, 0, sizeof(*config));
	config->bitrate_kbps = N3DS_BITRATE_DEFAULT;
	config->fps = 60;
	config->smoothing = 2; // with less, frames that arrive in bunches show as hitches
	config->volume_percent = N3DS_VOLUME_DEFAULT;
	config->loss_report_max_percent = N3DS_LOSS_REPORT_DEFAULT;
}

void n3ds_mac_to_str(const uint8_t mac[6], char out[N3DS_MAC_STR_SIZE])
{
	snprintf(out, N3DS_MAC_STR_SIZE, "%02X%02X%02X%02X%02X%02X",
		mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static bool mac_from_str(const char *s, uint8_t mac[6])
{
	if(strlen(s) != 12)
		return false;
	for(int i = 0; i < 6; i++)
	{
		char byte[3] = { s[i * 2], s[i * 2 + 1], 0 };
		if(!isxdigit((unsigned char)byte[0]) || !isxdigit((unsigned char)byte[1]))
			return false;
		mac[i] = (uint8_t)strtoul(byte, NULL, 16);
	}
	return true;
}

static bool decode_fixed(const char *b64, uint8_t *out, size_t size)
{
	uint8_t buf[64];
	size_t buf_size = sizeof(buf);
	if(chiaki_base64_decode(b64, strlen(b64), buf, &buf_size) != CHIAKI_ERR_SUCCESS || buf_size != size)
		return false;
	memcpy(out, buf, size);
	return true;
}

bool n3ds_psn_account_id_normalize(char *base64, size_t size)
{
	char *start = base64;
	while(isspace((unsigned char)*start))
		start++;
	size_t len = strlen(start);
	while(len > 0 && isspace((unsigned char)start[len - 1]))
		len--;
	memmove(base64, start, len);
	base64[len] = '\0';
	while(len % 4 != 0)
	{
		if(len + 1 >= size)
			return false;
		base64[len++] = '=';
		base64[len] = '\0';
	}
	return true;
}

bool n3ds_psn_account_id_valid(const char *base64)
{
	uint8_t id[CHIAKI_PSN_ACCOUNT_ID_SIZE];
	return base64 && base64[0] && decode_fixed(base64, id, sizeof(id));
}

bool n3ds_config_psn_account_id(const N3dsConfig *config, uint8_t out[CHIAKI_PSN_ACCOUNT_ID_SIZE])
{
	return config->psn_account_id[0] && decode_fixed(config->psn_account_id, out, CHIAKI_PSN_ACCOUNT_ID_SIZE);
}

N3dsRegisteredHost *n3ds_config_find_host(N3dsConfig *config, const char *mac)
{
	if(!mac)
		return NULL;
	for(size_t i = 0; i < config->hosts_count; i++)
		if(strcasecmp(config->hosts[i].mac, mac) == 0)
			return &config->hosts[i];
	return NULL;
}

N3dsRegisteredHost *n3ds_config_put_host(N3dsConfig *config, const ChiakiRegisteredHost *reg)
{
	char mac[N3DS_MAC_STR_SIZE];
	n3ds_mac_to_str(reg->server_mac, mac);
	N3dsRegisteredHost *h = n3ds_config_find_host(config, mac);
	if(!h)
	{
		if(config->hosts_count >= N3DS_CONFIG_HOSTS_MAX)
			return NULL;
		h = &config->hosts[config->hosts_count++];
	}
	memset(h, 0, sizeof(*h));
	memcpy(h->mac, mac, sizeof(h->mac));
	h->reg = *reg;
	return h;
}

bool n3ds_config_remove_host(N3dsConfig *config, const char *mac)
{
	N3dsRegisteredHost *h = n3ds_config_find_host(config, mac);
	if(!h)
		return false;
	size_t i = h - config->hosts;
	memmove(&config->hosts[i], &config->hosts[i + 1], (config->hosts_count - i - 1) * sizeof(*h));
	config->hosts_count--;
	return true;
}

static char *trim(char *s)
{
	while(isspace((unsigned char)*s))
		s++;
	char *end = s + strlen(s);
	while(end > s && isspace((unsigned char)end[-1]))
		*--end = '\0';
	// optional quotes
	if(end - s >= 2 && s[0] == '"' && end[-1] == '"')
	{
		end[-1] = '\0';
		s++;
	}
	return s;
}

// a [host] section is kept only if it has all the keys needed to connect
typedef struct
{
	N3dsRegisteredHost host;
	bool active, has_regist_key, has_key, has_target;
} HostParse;

static void finish_host(N3dsConfig *config, HostParse *p, ChiakiLog *log)
{
	if(!p->active)
		return;
	p->active = false;
	if(!p->has_regist_key || !p->has_key || !p->has_target)
	{
		CHIAKI_LOGW(log, "Config: ignoring incomplete host %s", p->host.mac);
		return;
	}
	N3dsRegisteredHost *h = n3ds_config_put_host(config, &p->host.reg);
	if(!h)
		CHIAKI_LOGW(log, "Config: too many hosts, ignoring %s", p->host.mac);
}

bool n3ds_config_load(N3dsConfig *config, const char *path, ChiakiLog *log)
{
	n3ds_config_init(config);
	FILE *f = fopen(path, "r");
	if(!f)
	{
		// a save interrupted between removing the old file and the rename
		// leaves only the temp file, which is complete at that point
		char tmp_path[256];
		snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
		f = fopen(tmp_path, "r");
		if(f)
			CHIAKI_LOGW(log, "Config: recovering from %s", tmp_path);
	}
	if(!f)
	{
		CHIAKI_LOGI(log, "Config: no config file yet at %s", path);
		return true;
	}

	HostParse p = { 0 };
	char line[256];
	int line_no = 0;
	while(fgets(line, sizeof(line), f))
	{
		line_no++;
		char *s = trim(line);
		if(!s[0] || s[0] == '#' || s[0] == ';')
			continue;

		if(s[0] == '[')
		{
			finish_host(config, &p, log);
			char mac[32];
			if(sscanf(s, "[host %31[0-9A-Fa-f]]", mac) == 1 && mac_from_str(mac, p.host.reg.server_mac))
			{
				memset(&p, 0, sizeof(p));
				mac_from_str(mac, p.host.reg.server_mac);
				n3ds_mac_to_str(p.host.reg.server_mac, p.host.mac);
				p.active = true;
			}
			else
				CHIAKI_LOGW(log, "Config line %d: unknown section %s", line_no, s);
			continue;
		}

		char *eq = strchr(s, '=');
		if(!eq)
		{
			CHIAKI_LOGW(log, "Config line %d: expected key = value", line_no);
			continue;
		}
		*eq = '\0';
		char *key = trim(s);
		char *value = trim(eq + 1);

		if(!p.active)
		{
			if(strcmp(key, "psn_account_id") == 0)
			{
				snprintf(config->psn_account_id, sizeof(config->psn_account_id), "%s", value);
				n3ds_psn_account_id_normalize(config->psn_account_id, sizeof(config->psn_account_id));
			}
			else if(strcmp(key, "packet_loss_report_max_percent") == 0)
			{
				unsigned long v = strtoul(value, NULL, 10);
				if(v >= N3DS_LOSS_REPORT_MIN && v <= N3DS_LOSS_REPORT_MAX)
					config->loss_report_max_percent = (unsigned)v;
				else
					CHIAKI_LOGW(log, "Config line %d: packet_loss_report_max_percent must be %d to %d", line_no, N3DS_LOSS_REPORT_MIN, N3DS_LOSS_REPORT_MAX);
			}
			else if(strcmp(key, "volume_percent") == 0)
			{
				unsigned long v = strtoul(value, NULL, 10);
				if(v >= N3DS_VOLUME_MIN && v <= N3DS_VOLUME_MAX)
					config->volume_percent = (unsigned)v;
				else
					CHIAKI_LOGW(log, "Config line %d: volume_percent must be %d to %d", line_no, N3DS_VOLUME_MIN, N3DS_VOLUME_MAX);
			}
			else if(strcmp(key, "smoothing") == 0)
			{
				unsigned long v = strtoul(value, NULL, 10);
				if(v <= 2)
					config->smoothing = (unsigned)v;
				else
					CHIAKI_LOGW(log, "Config line %d: smoothing must be 0 to 2", line_no);
			}
			else if(strcmp(key, "fps") == 0)
			{
				unsigned long v = strtoul(value, NULL, 10);
				if(v == 30 || v == 60)
					config->fps = (unsigned)v;
				else
					CHIAKI_LOGW(log, "Config line %d: fps must be 30 or 60", line_no);
			}
			else if(strcmp(key, "bitrate_kbps") == 0)
			{
				unsigned long v = strtoul(value, NULL, 10);
				if(v >= N3DS_BITRATE_MIN && v <= N3DS_BITRATE_MAX)
					config->bitrate_kbps = (unsigned)v;
				else
					CHIAKI_LOGW(log, "Config line %d: bitrate_kbps must be %d to %d", line_no, N3DS_BITRATE_MIN, N3DS_BITRATE_MAX);
			}
			else
				CHIAKI_LOGW(log, "Config line %d: unknown key %s", line_no, key);
			continue;
		}

		ChiakiRegisteredHost *r = &p.host.reg;
		if(strcmp(key, "nickname") == 0)
			snprintf(r->server_nickname, sizeof(r->server_nickname), "%s", value);
		else if(strcmp(key, "target") == 0)
		{
			r->target = (ChiakiTarget)strtol(value, NULL, 10);
			p.has_target = true;
		}
		else if(strcmp(key, "rp_regist_key") == 0)
			p.has_regist_key = decode_fixed(value, (uint8_t *)r->rp_regist_key, sizeof(r->rp_regist_key));
		else if(strcmp(key, "rp_key_type") == 0)
			r->rp_key_type = (uint32_t)strtoul(value, NULL, 10);
		else if(strcmp(key, "rp_key") == 0)
			p.has_key = decode_fixed(value, r->rp_key, sizeof(r->rp_key));
		else if(strcmp(key, "console_pin") == 0)
			r->console_pin = (uint32_t)strtoul(value, NULL, 10);
		else
			CHIAKI_LOGW(log, "Config line %d: unknown host key %s", line_no, key);
	}
	finish_host(config, &p, log);
	fclose(f);
	CHIAKI_LOGI(log, "Config: loaded %u registered console(s)", (unsigned)config->hosts_count);
	return true;
}

bool n3ds_config_save(const N3dsConfig *config, const char *path, ChiakiLog *log)
{
	// write a temp file and rename it over the old one, so a crash or power
	// loss mid-write can't leave a truncated config behind
	char tmp_path[256];
	snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
	FILE *f = fopen(tmp_path, "w");
	if(!f)
	{
		CHIAKI_LOGE(log, "Config: can't write %s", tmp_path);
		return false;
	}

	fprintf(f, "# chiaki-ng for New 3DS\n");
	if(config->psn_account_id[0])
		fprintf(f, "psn_account_id = %s\n", config->psn_account_id);
	fprintf(f, "bitrate_kbps = %u\n", config->bitrate_kbps);
	fprintf(f, "fps = %u\n", config->fps);
	fprintf(f, "smoothing = %u\n", config->smoothing);
	fprintf(f, "volume_percent = %u\n", config->volume_percent);
	fprintf(f, "packet_loss_report_max_percent = %u\n", config->loss_report_max_percent);

	for(size_t i = 0; i < config->hosts_count; i++)
	{
		const N3dsRegisteredHost *h = &config->hosts[i];
		char regist_key[32] = { 0 }, key[32] = { 0 };
		if(chiaki_base64_encode((const uint8_t *)h->reg.rp_regist_key, sizeof(h->reg.rp_regist_key), regist_key, sizeof(regist_key)) != CHIAKI_ERR_SUCCESS
			|| chiaki_base64_encode(h->reg.rp_key, sizeof(h->reg.rp_key), key, sizeof(key)) != CHIAKI_ERR_SUCCESS)
		{
			CHIAKI_LOGE(log, "Config: failed to encode keys for %s", h->mac);
			continue;
		}
		fprintf(f, "\n[host %s]\n", h->mac);
		fprintf(f, "nickname = %s\n", h->reg.server_nickname);
		fprintf(f, "target = %d\n", (int)h->reg.target);
		fprintf(f, "rp_regist_key = %s\n", regist_key);
		fprintf(f, "rp_key_type = %lu\n", (unsigned long)h->reg.rp_key_type);
		fprintf(f, "rp_key = %s\n", key);
		if(h->reg.console_pin)
			fprintf(f, "console_pin = %lu\n", (unsigned long)h->reg.console_pin);
	}

	bool ok = fflush(f) == 0;
	ok = (fclose(f) == 0) && ok;
	if(!ok)
	{
		CHIAKI_LOGE(log, "Config: write to %s failed", tmp_path);
		remove(tmp_path);
		return false;
	}
	remove(path); // rename() on the SD card does not replace an existing file
	if(rename(tmp_path, path) != 0)
	{
		CHIAKI_LOGE(log, "Config: can't rename %s to %s", tmp_path, path);
		return false;
	}
	CHIAKI_LOGI(log, "Config: saved");
	return true;
}
