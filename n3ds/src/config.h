// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#ifndef CHIAKI_N3DS_CONFIG_H
#define CHIAKI_N3DS_CONFIG_H

#include <chiaki/log.h>
#include <chiaki/regist.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define N3DS_CONFIG_HOSTS_MAX 8
#define N3DS_BITRATE_MIN 500
#define N3DS_BITRATE_MAX 6000
#define N3DS_BITRATE_STEP 250 // up to N3DS_BITRATE_COARSE
#define N3DS_BITRATE_COARSE 2000
#define N3DS_BITRATE_STEP_COARSE 500 // above it
#define N3DS_BITRATE_DEFAULT 4000 // clean at 60 fps on a good network; 6000 was too much for the 3DS Wi-Fi

#define N3DS_VOLUME_MIN 100
#define N3DS_VOLUME_MAX 400
#define N3DS_VOLUME_STEP 50
#define N3DS_VOLUME_DEFAULT 200 // the stream audio is quiet on the 3DS speakers

// Packet loss reported to the console at most, in percent. chiaki's own
// default is 5; higher lets the console add error correction on lossy Wi-Fi,
// but its loss measurement spikes even on clean links.
#define N3DS_LOSS_REPORT_MIN 5
#define N3DS_LOSS_REPORT_MAX 100
#define N3DS_LOSS_REPORT_DEFAULT 30

#define N3DS_MAC_STR_SIZE 13 // 12 hex digits, same format as the discovery host_id

typedef struct
{
	char mac[N3DS_MAC_STR_SIZE];
	ChiakiRegisteredHost reg;
} N3dsRegisteredHost;

typedef struct
{
	char psn_account_id[32]; // base64 of the 8-byte PSN account id
	unsigned bitrate_kbps; // video bitrate requested from the console
	unsigned fps; // 30 or 60 (default 60)
	unsigned smoothing; // frames held in reserve: 0 (least delay) to 2 (smoothest, default)
	unsigned volume_percent; // software audio gain
	unsigned loss_report_max_percent;
	N3dsRegisteredHost hosts[N3DS_CONFIG_HOSTS_MAX];
	size_t hosts_count;
} N3dsConfig;

void n3ds_config_init(N3dsConfig *config);
/** Missing file is not an error: returns true with an empty config. */
bool n3ds_config_load(N3dsConfig *config, const char *path, ChiakiLog *log);
bool n3ds_config_save(const N3dsConfig *config, const char *path, ChiakiLog *log);

N3dsRegisteredHost *n3ds_config_find_host(N3dsConfig *config, const char *mac);
/** Adds the host, or replaces the registration of the same console. NULL if full. */
N3dsRegisteredHost *n3ds_config_put_host(N3dsConfig *config, const ChiakiRegisteredHost *reg);
bool n3ds_config_remove_host(N3dsConfig *config, const char *mac);

/** Decodes psn_account_id. False if unset or not 8 bytes of base64. */
bool n3ds_config_psn_account_id(const N3dsConfig *config, uint8_t out[CHIAKI_PSN_ACCOUNT_ID_SIZE]);
bool n3ds_psn_account_id_valid(const char *base64);
/**
 * Trims spaces and adds missing '=' padding in place (the 3DS keyboard makes
 * '=' hard to type). Returns false if the result doesn't fit in size.
 */
bool n3ds_psn_account_id_normalize(char *base64, size_t size);

void n3ds_mac_to_str(const uint8_t mac[6], char out[N3DS_MAC_STR_SIZE]);

#endif // CHIAKI_N3DS_CONFIG_H
