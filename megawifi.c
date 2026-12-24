#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>
#ifdef _WIN32
#define WINVER 0x501
#include <winsock2.h>
#include <ws2tcpip.h>
#include <sys/param.h>
#else
#include <sys/socket.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <netinet/in.h>
#endif
#include <fcntl.h>
#include <time.h>
#include "genesis.h"
#include "net.h"
#include "net_lookup.h"
#include "util.h"
#include "paths.h"

#if defined(_WIN32) || defined(__APPLE__)
#  if BYTE_ORDER == LITTLE_ENDIAN
#define htobe64(val)   ((((uint64_t)htonl((val)&0xFFFFFFFF))<<32) | htonl((val)>>32))
#  else
#define htobe64(val)	(val)
#  endif
#endif

enum {
	TX_IDLE,
	TX_LEN1,
	TX_LEN2,
	TX_PAYLOAD,
	TX_WAIT_ETX,
	TX_HELD /* a whole frame waits for the command before it */
};
#define STX 0x7E
#define ETX 0x7E
#define MAX_RECV_SIZE 1460
/* most data one reply holds: the largest frame less the command header */
#define MAX_REPLY_DATA (MAX_RECV_SIZE - 4)
/* room such a reply takes up, with its framing */
#define MAX_REPLY_FRAME (MAX_RECV_SIZE + 4)

#define E(N) N
enum {
#include "mw_commands.c"
	CMD_ERROR = 255
};
#undef E
#define E(N) #N
static const char *cmd_names[] = {
#include "mw_commands.c"
	[255] = "CMD_ERROR"
};

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

enum mw_state {
	STATE_IDLE=1,
	STATE_AP_JOIN,
	STATE_SCAN,
	STATE_READY,
	STATE_TRANSPARENT
};

enum {
	SOCKST_NONE = 0,
	SOCKST_TCP_LISTEN,
	SOCKST_TCP_EST,
	SOCKST_UDP_READY
};

// TCP/UDP address message
struct mw_addr_msg {
	char dst_port[6];
	char src_port[6];
	uint8_t channel;
	char host[];
};

#define NUM_AP_CFGS    3
#define NUM_GAMERTAGS  3
#define SSID_MAXLEN    32
#define PASS_MAXLEN    64
#define IP_CFG_LEN     20 //ip, mask, gateway, dns1, dns2
#define NTP_POOL_MAXLEN 144
#define SERVER_URL_MAXLEN 64
#define WIFI_ADV_LEN   24
#define GAMERTAG_LEN   964
#define FLASH_SIZE     0x200000 //user partition of the module flash
#define FLASH_SECT_LEN 0x1000
#define DEF_CFG_MAGIC  0xFEAA5501
#define PHY_11B        1
#define PHY_11BG       3
#define PHY_11BGN      7
#define FLAG_ONLINE    0x80
#define MAX_NTP_TOKENS 4 //timezone and three servers

//The module's non-volatile configuration. The firmware keeps it in RAM and
//only writes it to flash on NV_CFG_SAVE and FACTORY_RESET, so this does too.
typedef struct {
	char     ssid[NUM_AP_CFGS][SSID_MAXLEN];
	char     pass[NUM_AP_CFGS][PASS_MAXLEN];
	uint8_t  phy[NUM_AP_CFGS];
	uint8_t  ip_cfg[NUM_AP_CFGS][IP_CFG_LEN];
	uint8_t  default_ap; //0xFF when there is none
	uint8_t  ntp_pool_len[2];
	uint8_t  ntp_pool[NTP_POOL_MAXLEN];
	char     server_url[SERVER_URL_MAXLEN];
	uint8_t  wifi_adv[WIFI_ADV_LEN];
	uint8_t  gamertag[NUM_GAMERTAGS][GAMERTAG_LEN];
} mw_config;

#define CONFIG_MAGIC "BEMWCFG1"

#define RECEIVE_BUFFER_SIZE 4096
/* socket data leaves room for its own framing and for the reply to a command */
#define MAX_QUEUED_DATA (RECEIVE_BUFFER_SIZE - 4 - MAX_REPLY_FRAME)

typedef struct {
	const char *save_dir;  /* the system's, used when there is no storage prefix */
	uint8_t    *flash;     /* image of the user partition, loaded on first use */
	FILE       *flash_file;
	net_lookup *lookup;    /* the host of the TCP_CON or UDP_SET in progress */
	struct sockaddr_in connect_addr;
	int        connect_fd;
	uint32_t   flash_len;  /* bytes the file holds; the image is erased past them */
	uint32_t   reply_start;
	uint32_t transmit_bytes;
	uint32_t expected_bytes;
	uint32_t receive_bytes;
	uint32_t receive_read;
	int      sock_fds[15];
	uint16_t channel_flags;
	uint8_t  channel_state[15];
	uint8_t  scratchpad;
	uint8_t  transmit_channel;
	uint8_t  transmit_state;
	uint8_t  module_state;
	uint8_t  flags;
	uint8_t  connect_command;
	uint8_t  connect_channel; /* 0 when neither is in progress */
	uint8_t  transmit_buffer[4096];
	uint8_t  receive_buffer[RECEIVE_BUFFER_SIZE];
	struct sockaddr_in remote_addr[15];	// Needed for UDP sockets
	mw_config config;
} megawifi;

static char *storage_prefix;

void megawifi_set_storage_prefix(char *prefix)
{
	free(storage_prefix);
	storage_prefix = prefix;
}

static char *storage_path(megawifi *mw, const char *ext)
{
	char const *parts[4];
	if (storage_prefix) {
		return alloc_concat(storage_prefix, ext);
	}
	if (!mw->save_dir) {
		return NULL;
	}
	parts[0] = mw->save_dir;
	parts[1] = PATH_SEP;
	parts[2] = "megawifi";
	parts[3] = ext;
	return alloc_concat_m(4, parts);
}

static void default_config(mw_config *cfg)
{
	static const char ntp_pool[] = "GMT\0" "0.pool.ntp.org\0" "1.pool.ntp.org\0" "2.pool.ntp.org\0";
	//qos, ampdu rx, rx ba win, rx ampdu buf num, rx ampdu buf len, rx max single pkt len,
	//rx buf len, amsdu rx, rx buf num, rx pkt num, left continuous rx buf num, tx buf num
	static const uint8_t wifi_adv[WIFI_ADV_LEN] = {
		1, 1, 6, 5, 0, 0, 0x01, 0x00, 0, 0, 0x06, 0x40, 0, 0, 0x06, 0x40,
		0, 16, 7, 4, 6, 0, 0, 0
	};
	memset(cfg, 0, sizeof(*cfg));
	//A game can only get online through a configured access point, so slot 0
	//holds the network the host is already on and it is the default one.
	strcpy(cfg->ssid[0], "BlastEm");
	for (int i = 0; i < NUM_AP_CFGS; i++) {
		cfg->phy[i] = PHY_11BGN;
	}
	cfg->default_ap = 0;
	uint16_t pool_len = sizeof(ntp_pool);
	memcpy(cfg->ntp_pool, ntp_pool, pool_len);
	cfg->ntp_pool_len[0] = pool_len >> 8;
	cfg->ntp_pool_len[1] = pool_len;
	strcpy(cfg->server_url, "doragasu.com");
	memcpy(cfg->wifi_adv, wifi_adv, sizeof(wifi_adv));
	for (int i = 0; i < NUM_GAMERTAGS; i++) {
		uint8_t *tag = cfg->gamertag[i];
		tag[3] = i + 1; //id, big endian
		snprintf((char *)tag + 4, 32, "doragasu on Blastem!");
		snprintf((char *)tag + 36, 32, "My cool password");
		snprintf((char *)tag + 68, 32, "All your WiFi are belong to me!");
		//telegram token, avatar tiles and palette stay zeroed
	}
}

static void load_config(megawifi *mw)
{
	char magic[sizeof(CONFIG_MAGIC) - 1];
	uint8_t loaded = 0;
	char *path = storage_path(mw, ".mwcfg");
	FILE *f = path ? fopen(path, "rb") : NULL;
	free(path);
	if (f) {
		loaded = fread(magic, 1, sizeof(magic), f) == sizeof(magic)
			&& !memcmp(magic, CONFIG_MAGIC, sizeof(magic))
			&& fread(&mw->config, 1, sizeof(mw->config), f) == sizeof(mw->config);
		fclose(f);
	}
	if (loaded) {
		mw->config.server_url[SERVER_URL_MAXLEN - 1] = 0;
	} else {
		default_config(&mw->config);
	}
}

static uint8_t save_config(megawifi *mw)
{
	char *path = storage_path(mw, ".mwcfg");
	if (!path) {
		return 0;
	}
	FILE *f = fopen(path, "wb");
	if (!f) {
		warning("Failed to save MegaWiFi configuration to %s\n", path);
		free(path);
		return 0;
	}
	free(path);
	uint8_t ok = fwrite(CONFIG_MAGIC, 1, sizeof(CONFIG_MAGIC) - 1, f) == sizeof(CONFIG_MAGIC) - 1
		&& fwrite(&mw->config, 1, sizeof(mw->config), f) == sizeof(mw->config);
	return fclose(f) == 0 && ok;
}

static void close_channel(megawifi *mw, uint8_t channel)
{
	socket_close(mw->sock_fds[channel]);
	mw->sock_fds[channel] = -1;
	mw->channel_state[channel] = SOCKST_NONE;
}

static void close_all_channels(megawifi *mw)
{
	uint8_t i;
	for (i = 0; i < 15; i++)
	{
		if (mw->sock_fds[i] >= 0) {
			close_channel(mw, i);
		}
	}
}

static void megawifi_free(void *extra)
{
	megawifi *mw = extra;
	close_all_channels(mw);
	if (mw->connect_channel) {
		net_lookup_free(mw->lookup);
		socket_close(mw->connect_fd);
	}
	if (mw->flash_file) {
		fclose(mw->flash_file);
	}
	free(mw->flash);
	free(mw);
}

static megawifi *get_megawifi(void *context)
{
	m68k_context *m68k = context;
	genesis_context *gen = m68k->system;
	if (!gen->extra) {
		socket_init();
		gen->extra = calloc(1, sizeof(megawifi));
		gen->extra_free = megawifi_free;
		megawifi *mw = gen->extra;
		mw->module_state = STATE_IDLE;
		mw->flags = FLAG_ONLINE | 0x60; // cfg_ok, dt_ok
		for (int i = 0; i < 15; i++) {
			mw->sock_fds[i] = -1;
		}
		mw->save_dir = gen->header.save_dir;
		load_config(mw);
	}
	return gen->extra;
}

static void mw_putc(megawifi *mw, uint8_t v)
{
	if (mw->receive_bytes == sizeof(mw->receive_buffer)) {
		return;
	}
	mw->receive_buffer[mw->receive_bytes++] = v;
}

static void mw_set(megawifi *mw, uint8_t val, uint32_t count)
{
	if (count + mw->receive_bytes > sizeof(mw->receive_buffer)) {
		count = sizeof(mw->receive_buffer) - mw->receive_bytes;
	}
	memset(mw->receive_buffer + mw->receive_bytes, val, count);
	mw->receive_bytes += count;
}

static void mw_copy(megawifi *mw, const uint8_t *src, uint32_t count)
{
	if (count + mw->receive_bytes > sizeof(mw->receive_buffer)) {
		count = sizeof(mw->receive_buffer) - mw->receive_bytes;
	}
	memcpy(mw->receive_buffer + mw->receive_bytes, src, count);
	mw->receive_bytes += count;
}

static void mw_puts(megawifi *mw, const char *s)
{
	size_t len = strlen(s);
	mw_copy(mw, (uint8_t*)s, len);
}

static void udp_recv(megawifi *mw, uint8_t idx)
{
	ssize_t recvd;
	int s = mw->sock_fds[idx];
	struct sockaddr_in remote;
	socklen_t addr_len = sizeof(struct sockaddr_in);

	if (mw->remote_addr[idx].sin_addr.s_addr != htonl(INADDR_ANY)) {
		// Receive only from specified address
		recvd = recvfrom(s, (char*)mw->receive_buffer + 3, MAX_RECV_SIZE, 0,
				(struct sockaddr*)&remote, &addr_len);
		if (recvd > 0) {
			if (remote.sin_addr.s_addr != mw->remote_addr[idx].sin_addr.s_addr) {
				printf("Discarding UDP packet from unknown addr %s:%d\n",
						inet_ntoa(remote.sin_addr), ntohs(remote.sin_port));
				recvd = 0;
			}
		}
	} else {
		// Reuse mode, data is preceded by remote IPv4 and port
		recvd = recvfrom(s, (char*)mw->receive_buffer + 9, MAX_RECV_SIZE - 6,
				0, (struct sockaddr*)&remote, &addr_len);
		if (recvd > 0) {
			mw->receive_buffer[3] = remote.sin_addr.s_addr;
			mw->receive_buffer[4] = remote.sin_addr.s_addr>>8;
			mw->receive_buffer[5] = remote.sin_addr.s_addr>>16;
			mw->receive_buffer[6] = remote.sin_addr.s_addr>>24;
			mw->receive_buffer[7] = remote.sin_port;
			mw->receive_buffer[8] = remote.sin_port>>8;
			recvd += 6;
		}
	}

	if (recvd > 0) {
		mw_putc(mw, STX);
		mw_putc(mw, (recvd >> 8) | ((idx+1) << 4));
		mw_putc(mw, recvd);
		mw->receive_bytes += recvd;
		mw_putc(mw, ETX);
		//should this set the channel flag?
	} else if (recvd < 0 && !socket_error_is_wouldblock()) {
		close_channel(mw, idx);
		mw->channel_flags |= 1 << (idx + 1);
	}
}

static void udp_send(megawifi *mw, uint8_t idx)
{
	struct sockaddr_in remote;
	int s = mw->sock_fds[idx];
	int sent;
	char *data = (char*)mw->transmit_buffer;

	if (mw->remote_addr[idx].sin_addr.s_addr != htonl(INADDR_ANY)) {
		sent = sendto(s, data, mw->transmit_bytes, 0, (struct sockaddr*)&mw->remote_addr[idx],
				sizeof(struct sockaddr_in));
	} else if (mw->transmit_bytes < 6) {
		return;
	} else {
		// Reuse mode, extract address from leading bytes
		// NOTE: mw->remote_addr[idx].sin_addr.s_addr == INADDR_ANY
		remote.sin_addr.s_addr = *((int32_t*)data);
		remote.sin_port = *((int16_t*)(data + 4));
		remote.sin_family = AF_INET;
		memset(remote.sin_zero, 0, sizeof(remote.sin_zero));
		sent = sendto(s, data + 6, mw->transmit_bytes - 6, 0, (struct sockaddr*)&remote,
				sizeof(struct sockaddr_in)) + 6;
	}
	if (sent < 0 && !socket_error_is_wouldblock()) {
		close_channel(mw, idx);
		mw->channel_flags |= 1 << (idx + 1);
	} else if (sent < mw->transmit_bytes) {
		//TODO: save this data somewhere so it can be sent in poll_socket
		printf("Sent %d bytes on channel %d, but %d were requested\n", sent, idx + 1, mw->transmit_bytes);
	}
}

static void poll_socket(megawifi *mw, uint8_t channel)
{
	if (mw->sock_fds[channel] < 0) {
		return;
	}
	if (mw->channel_state[channel] == SOCKST_TCP_LISTEN) {
		int res = accept(mw->sock_fds[channel], NULL, NULL);
		if (res >= 0) {
			socket_close(mw->sock_fds[channel]);
			socket_blocking(res, 0);
			mw->sock_fds[channel] = res;
			mw->channel_state[channel] = SOCKST_TCP_EST;
			mw->channel_flags |= 1 << (channel + 1);
		} else if (!socket_error_is_wouldblock()) {
			close_channel(mw, channel);
			mw->channel_flags |= 1 << (channel + 1);
		}
	} else if (mw->channel_state[channel] == SOCKST_TCP_EST && mw->receive_bytes < MAX_QUEUED_DATA) {
		size_t max = MAX_QUEUED_DATA - mw->receive_bytes;
		if (max > MAX_RECV_SIZE) {
			max = MAX_RECV_SIZE;
		}
		int bytes = recv(mw->sock_fds[channel], (char*)(mw->receive_buffer + mw->receive_bytes + 3), max, 0);
		if (bytes > 0) {
			mw_putc(mw, STX);
			mw_putc(mw, bytes >> 8 | (channel+1) << 4);
			mw_putc(mw, bytes);
			mw->receive_bytes += bytes;
			mw_putc(mw, ETX);
			//should this set the channel flag?
		} else if (!bytes || !socket_error_is_wouldblock()) {
			close_channel(mw, channel);
			mw->channel_flags |= 1 << (channel + 1);
		}
	} else if (mw->channel_state[channel] == SOCKST_UDP_READY && !mw->receive_bytes) {
		udp_recv(mw, channel);
	}
}

static void poll_all_sockets(megawifi *mw)
{
	for (int i = 0; i < 15; i++)
	{
		poll_socket(mw, i);
	}
}


/* Moves unread data to the start of the buffer when the end of it is too close
   for a reply. Fails if the game has left too much unread. */
static uint8_t reserve_reply(megawifi *mw)
{
	if (sizeof(mw->receive_buffer) - mw->receive_bytes < MAX_REPLY_FRAME) {
		mw->receive_bytes -= mw->receive_read;
		memmove(mw->receive_buffer, mw->receive_buffer + mw->receive_read, mw->receive_bytes);
		mw->receive_read = 0;
	}
	return sizeof(mw->receive_buffer) - mw->receive_bytes >= MAX_REPLY_FRAME;
}

static void start_reply(megawifi *mw, uint8_t cmd)
{
	/* STX, frame length, command, data length; end_reply fills in the lengths */
	uint8_t *reply = mw->receive_buffer + mw->receive_bytes;
	mw->reply_start = mw->receive_bytes;
	mw->receive_bytes += 7;
	reply[0] = STX;
	reply[3] = 0;
	reply[4] = cmd;
}

static void end_reply(megawifi *mw)
{
	uint8_t *reply = mw->receive_buffer + mw->reply_start;
	uint32_t len = mw->receive_bytes - mw->reply_start - 3;
	//LSD packet length
	reply[1] = len >> 8;
	reply[2] = len;
	//command length
	len -= 4;
	reply[5] = len >> 8;
	reply[6] = len;
	mw_putc(mw, ETX);
}

static uint32_t read_be32(const uint8_t *src)
{
	return (uint32_t)src[0] << 24 | src[1] << 16 | src[2] << 8 | src[3];
}

static void reply_status(megawifi *mw, uint8_t ok)
{
	start_reply(mw, ok ? CMD_OK : CMD_ERROR);
	end_reply(mw);
}

static void cmd_ap_cfg(megawifi *mw, uint32_t size)
{
	uint8_t *data = mw->transmit_buffer + 4;
	uint8_t slot = data[0];
	uint8_t phy = data[1];
	if (size < 2 + SSID_MAXLEN + PASS_MAXLEN || slot >= NUM_AP_CFGS
		|| (phy != PHY_11B && phy != PHY_11BG && phy != PHY_11BGN)
	) {
		reply_status(mw, 0);
		return;
	}
	mw->config.phy[slot] = phy;
	memcpy(mw->config.ssid[slot], data + 2, SSID_MAXLEN);
	memcpy(mw->config.pass[slot], data + 2 + SSID_MAXLEN, PASS_MAXLEN);
	mw->config.default_ap = slot;
	reply_status(mw, 1);
}

static void cmd_ap_cfg_get(megawifi *mw)
{
	uint8_t slot = mw->transmit_buffer[4];
	if (slot >= NUM_AP_CFGS) {
		reply_status(mw, 0);
		return;
	}
	start_reply(mw, CMD_OK);
	mw_putc(mw, slot);
	mw_putc(mw, mw->config.phy[slot]);
	mw_copy(mw, (uint8_t*)mw->config.ssid[slot], SSID_MAXLEN);
	mw_copy(mw, (uint8_t*)mw->config.pass[slot], PASS_MAXLEN);
	end_reply(mw);
}

static void cmd_ap_scan(megawifi *mw)
{
	//There is a single network to be found: the host's own connection
	static const char ssid[] = "BlastEm";
	start_reply(mw, CMD_OK);
	mw_putc(mw, 1); //number of access points
	mw_putc(mw, 0); //auth mode: open
	mw_putc(mw, 1); //channel
	mw_putc(mw, (uint8_t)-40); //RSSI in dBm
	mw_putc(mw, sizeof(ssid) - 1);
	mw_puts(mw, ssid);
	end_reply(mw);
}

static void cmd_ip_cfg(megawifi *mw, uint32_t size)
{
	uint8_t slot = mw->transmit_buffer[4];
	if (size < 4 + IP_CFG_LEN || slot >= NUM_AP_CFGS) {
		reply_status(mw, 0);
		return;
	}
	memcpy(mw->config.ip_cfg[slot], mw->transmit_buffer + 8, IP_CFG_LEN);
	reply_status(mw, 1);
}

static void cmd_ip_cfg_get(megawifi *mw)
{
	uint8_t slot = mw->transmit_buffer[4];
	if (slot >= NUM_AP_CFGS) {
		reply_status(mw, 0);
		return;
	}
	start_reply(mw, CMD_OK);
	mw_putc(mw, slot);
	mw_set(mw, 0, 3);
	mw_copy(mw, mw->config.ip_cfg[slot], IP_CFG_LEN);
	end_reply(mw);
}

static void cmd_sntp_cfg(megawifi *mw, uint32_t size)
{
	//timezone, then at least one server, each one null terminated, then an empty string
	uint8_t *data = mw->transmit_buffer + 4;
	uint32_t tokens = 0, pos = 0;
	while (pos < size && data[pos])
	{
		uint8_t *end = memchr(data + pos, 0, size - pos);
		if (!end) {
			break;
		}
		if (!tokens && end - (data + pos) < 3) {
			//timezone is at least 3 characters long
			break;
		}
		tokens++;
		pos = end - data + 1;
	}
	if (tokens < 2 || tokens > MAX_NTP_TOKENS || pos >= size || data[pos] || pos + 1 != size || size > NTP_POOL_MAXLEN) {
		reply_status(mw, 0);
		return;
	}
	memcpy(mw->config.ntp_pool, data, size);
	mw->config.ntp_pool_len[0] = size >> 8;
	mw->config.ntp_pool_len[1] = size;
	reply_status(mw, 1);
}

static void cmd_sntp_cfg_get(megawifi *mw)
{
	uint16_t len = mw->config.ntp_pool_len[0] << 8 | mw->config.ntp_pool_len[1];
	if (len > NTP_POOL_MAXLEN) {
		len = NTP_POOL_MAXLEN;
	}
	start_reply(mw, CMD_OK);
	mw_copy(mw, mw->config.ntp_pool, len);
	end_reply(mw);
}

/* The user partition of the module's flash is an image in memory, backed by a
   file that is only as long as the last byte programmed: whatever lies past its
   end is erased. */
static uint8_t flash_load(megawifi *mw)
{
	char *path;
	if (mw->flash) {
		return 1;
	}
	mw->flash = malloc(FLASH_SIZE);
	if (!mw->flash) {
		return 0;
	}
	path = storage_path(mw, ".mwflash");
	mw->flash_file = path ? fopen(path, "r+b") : NULL;
	free(path);
	if (mw->flash_file) {
		mw->flash_len = fread(mw->flash, 1, FLASH_SIZE, mw->flash_file);
	}
	memset(mw->flash + mw->flash_len, 0xFF, FLASH_SIZE - mw->flash_len);
	return 1;
}

static uint8_t flash_range(megawifi *mw, uint32_t addr, uint32_t len)
{
	return addr < FLASH_SIZE && len <= FLASH_SIZE - addr && flash_load(mw);
}

static uint8_t flash_create(megawifi *mw)
{
	char *path;
	if (mw->flash_file) {
		return 1;
	}
	path = storage_path(mw, ".mwflash");
	if (!path) {
		return 0;
	}
	mw->flash_file = fopen(path, "w+b");
	if (!mw->flash_file) {
		warning("Failed to create MegaWiFi flash file %s\n", path);
	}
	free(path);
	return mw->flash_file != NULL;
}

/* Writes a changed part of the image to the file, along with any erased bytes
   between it and the end of the file. */
static uint8_t flash_store(megawifi *mw, uint32_t addr, uint32_t len)
{
	uint32_t end = addr + len;
	uint32_t start = addr < mw->flash_len ? addr : mw->flash_len;
	if (fseek(mw->flash_file, start, SEEK_SET)
		|| fwrite(mw->flash + start, 1, end - start, mw->flash_file) != end - start
		|| fflush(mw->flash_file)
	) {
		warning("Failed to write MegaWiFi flash file\n");
		return 0;
	}
	if (end > mw->flash_len) {
		mw->flash_len = end;
	}
	return 1;
}

/* programming can only clear bits, like on the real chip */
static uint8_t flash_write(megawifi *mw, uint32_t addr, uint32_t len, const uint8_t *src)
{
	uint8_t *dst;
	uint32_t i;
	if (!flash_range(mw, addr, len)) {
		return 0;
	}
	if (!len) {
		return 1;
	}
	if (!flash_create(mw)) {
		return 0;
	}
	dst = mw->flash + addr;
	for (i = 0; i < len; i++)
	{
		dst[i] &= src[i];
	}
	return flash_store(mw, addr, len);
}

static uint8_t flash_erase(megawifi *mw, uint32_t addr, uint32_t len)
{
	if (!flash_range(mw, addr, len)) {
		return 0;
	}
	if (addr >= mw->flash_len) {
		return 1;
	}
	if (len > mw->flash_len - addr) {
		len = mw->flash_len - addr;
	}
	memset(mw->flash + addr, 0xFF, len);
	return flash_store(mw, addr, len);
}

static void cmd_flash_write(megawifi *mw, uint32_t size)
{
	uint8_t *data = mw->transmit_buffer + 4;
	reply_status(mw, size >= 4 && flash_write(mw, read_be32(data), size - 4, data + 4));
}

static void cmd_flash_read(megawifi *mw)
{
	uint8_t *data = mw->transmit_buffer + 4;
	uint32_t addr = read_be32(data);
	uint32_t len = data[4] << 8 | data[5];
	if (len > MAX_REPLY_DATA || !flash_range(mw, addr, len)) {
		reply_status(mw, 0);
		return;
	}
	start_reply(mw, CMD_OK);
	mw_copy(mw, mw->flash + addr, len);
	end_reply(mw);
}

static void cmd_flash_erase(megawifi *mw)
{
	uint32_t sector = mw->transmit_buffer[4] << 8 | mw->transmit_buffer[5];
	reply_status(mw, flash_erase(mw, sector * FLASH_SECT_LEN, FLASH_SECT_LEN));
}

static void cmd_gamertag_set(megawifi *mw, uint32_t size)
{
	//slot, 3 reserved bytes, gamertag
	uint8_t slot = mw->transmit_buffer[4];
	if (size != 4 + GAMERTAG_LEN || slot >= NUM_GAMERTAGS) {
		reply_status(mw, 0);
		return;
	}
	memcpy(mw->config.gamertag[slot], mw->transmit_buffer + 8, GAMERTAG_LEN);
	reply_status(mw, 1);
}

static void cmd_server_url_set(megawifi *mw, uint32_t size)
{
	char *url = (char *)mw->transmit_buffer + 4;
	if (!size || size > SERVER_URL_MAXLEN || !memchr(url, 0, size)) {
		reply_status(mw, 0);
		return;
	}
	strcpy(mw->config.server_url, url);
	reply_status(mw, 1);
}

static void cmd_wifi_adv_set(megawifi *mw, uint32_t size)
{
	uint8_t *adv = mw->transmit_buffer + 4;
	//left continuous rx buf num, rx ba win, rx buf num, rx pkt num and tx buf num
	//have to be in range, and the block ack window needs AMPDU
	if (size < WIFI_ADV_LEN || adv[19] > 16 || adv[2] > 16
		|| adv[17] < 14 || adv[17] > 28 || adv[18] < 4 || adv[18] > 16
		|| adv[20] < 4 || adv[20] > 16 || (!adv[1] && adv[2])
	) {
		reply_status(mw, 0);
		return;
	}
	memcpy(mw->config.wifi_adv, adv, WIFI_ADV_LEN);
	reply_status(mw, 1);
}

/* Ends the TCP_CON or UDP_SET in progress and answers it. The socket goes to
   the channel, or is closed if the command failed. */
static void finish_connect(megawifi *mw, uint8_t ok)
{
	uint8_t channel = mw->connect_channel - 1;
	uint8_t state = mw->connect_command == CMD_TCP_CON ? SOCKST_TCP_EST : SOCKST_UDP_READY;
	net_lookup_free(mw->lookup);
	mw->lookup = NULL;
	mw->connect_channel = 0;
	if (ok) {
		mw->sock_fds[channel] = mw->connect_fd;
		mw->channel_state[channel] = state;
		mw->channel_flags |= 1 << (channel + 1);
		printf("%s ready on ch %d\n", state == SOCKST_TCP_EST ? "TCP connection" : "UDP socket", channel + 1);
	} else if (mw->connect_fd >= 0) {
		socket_close(mw->connect_fd);
	}
	mw->connect_fd = -1;
	reply_status(mw, ok);
}

/* Moves the command in progress along as far as it goes without waiting */
static void poll_connect(megawifi *mw)
{
	struct sockaddr_in *remote = &mw->connect_addr;
	int status;
	if (mw->lookup) {
		status = net_lookup_poll(mw->lookup, remote);
		if (status == NET_PENDING) {
			return;
		}
		if (status == NET_FAILED) {
			printf("Host lookup for ch %d failed\n", mw->connect_channel);
			finish_connect(mw, 0);
			return;
		}
		if (mw->connect_command == CMD_UDP_SET) {
			mw->remote_addr[mw->connect_channel - 1] = *remote;
			finish_connect(mw, 1);
			return;
		}
		net_lookup_free(mw->lookup);
		mw->lookup = NULL;
		status = socket_connect(mw->connect_fd, (struct sockaddr *)remote, sizeof(*remote));
	} else {
		status = socket_connect_status(mw->connect_fd);
	}
	if (status == NET_FAILED) {
		printf("Connection on ch %d failed, error %d\n", mw->connect_channel, socket_last_error());
	}
	if (status != NET_PENDING) {
		finish_connect(mw, status == NET_DONE);
	}
}

static void start_connect(megawifi *mw, uint8_t command, struct mw_addr_msg *addr, int sock)
{
	memset(&mw->connect_addr, 0, sizeof(mw->connect_addr));
	mw->connect_addr.sin_port = htons(atoi(addr->dst_port));
	mw->connect_command = command;
	mw->connect_channel = addr->channel;
	mw->connect_fd = sock;
	mw->lookup = net_lookup_start(addr->host);
	if (mw->lookup) {
		poll_connect(mw);
	} else {
		finish_connect(mw, 0);
	}
}

static void cmd_tcp_con(megawifi *mw)
{
	struct mw_addr_msg *addr = (struct mw_addr_msg*)(mw->transmit_buffer + 4);
	uint8_t channel = addr->channel;
	int s;
	if (!channel || channel > 15 || mw->sock_fds[channel - 1] >= 0 || !atoi(addr->dst_port)) {
		reply_status(mw, 0);
		return;
	}
	s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0) {
		printf("Stream socket creation failed, error %d\n", socket_last_error());
		reply_status(mw, 0);
		return;
	}
	socket_blocking(s, 0);
	printf("Connecting ch %d to %s:%s\n", channel, addr->host, addr->dst_port);
	start_connect(mw, CMD_TCP_CON, addr, s);
}

static void cmd_close(megawifi *mw)
{
	int channel = mw->transmit_buffer[4] - 1;

	if (channel < 0 || channel >= 15 || mw->sock_fds[channel] < 0) {
		start_reply(mw, CMD_ERROR);
		end_reply(mw);
		return;
	}

	close_channel(mw, channel);
	mw->channel_flags |= 1 << (channel + 1);
	start_reply(mw, CMD_OK);
	end_reply(mw);
}

static void cmd_udp_set(megawifi *mw)
{
	struct mw_addr_msg *addr = (struct mw_addr_msg*)(mw->transmit_buffer + 4);
	unsigned int local_port, remote_port;
	int s = -1;
	struct sockaddr_in local;

	uint8_t channel = addr->channel;
	if (!channel || channel > 15 || mw->sock_fds[channel - 1] >= 0) {
		goto err;
	}
	channel--;
	local_port = atoi(addr->src_port);
	remote_port = atoi(addr->dst_port);

	if ((s = socket(PF_INET, SOCK_DGRAM, 0)) < 0) {
		printf("Datagram socket creation failed\n");
		goto err;
	}

	memset(local.sin_zero, 0, sizeof(local.sin_zero));
	local.sin_family = AF_INET;
	local.sin_addr.s_addr = htonl(INADDR_ANY);
	local.sin_port = htons(local_port);
	if (!local_port && !(remote_port && addr->host[0])) {
		printf("Invalid UDP socket data\n");
		goto err;
	}
	if (bind(s, (struct sockaddr*)&local, sizeof(struct sockaddr_in)) < 0) {
		printf("bind to port %d failed\n", local_port);
		goto err;
	}
	socket_blocking(s, 0);
	if (remote_port && addr->host[0]) {
		// Communication with remote peer
		printf("Set UDP ch %d, port %d to addr %s:%d\n", addr->channel,
				local_port, addr->host, remote_port);
		start_connect(mw, CMD_UDP_SET, addr, s);
		return;
	}
	// Server in reuse mode
	printf("Set UDP ch %d, src port %d\n", addr->channel, local_port);
	mw->remote_addr[channel] = local;
	mw->sock_fds[channel] = s;
	mw->channel_state[channel] = SOCKST_UDP_READY;
	mw->channel_flags |= 1 << (channel + 1);

	start_reply(mw, CMD_OK);
	end_reply(mw);

	return;

err:
	if (s >= 0) {
		socket_close(s);
	}
	start_reply(mw, CMD_ERROR);
	end_reply(mw);
}

static void cmd_gamertag_get(megawifi *mw)
{
	uint8_t slot = mw->transmit_buffer[4];
	if (slot >= NUM_GAMERTAGS) {
		reply_status(mw, 0);
		return;
	}
	start_reply(mw, CMD_OK);
	mw_copy(mw, mw->config.gamertag[slot], GAMERTAG_LEN);
	end_reply(mw);
}

static void cmd_hrng_get(megawifi *mw)
{
	uint16_t len = (mw->transmit_buffer[4]<<8) + mw->transmit_buffer[5];
	if (len > MAX_REPLY_DATA) {
		start_reply(mw, CMD_ERROR);
		end_reply(mw);
		return;
	}
	// Pseudo-random, but who cares
	start_reply(mw, CMD_OK);
	srand(time(NULL));
	for (uint16_t i = 0; i < len; i++) {
		mw_putc(mw, rand());
	}
	end_reply(mw);
}

static void cmd_datetime(megawifi *mw)
{
	start_reply(mw, CMD_OK);
#ifdef _WIN32
	__time64_t t = _time64(NULL);
	int64_t t_be = htobe64(t);
	mw_copy(mw, (uint8_t*)&t_be, sizeof(int64_t));
	mw_puts(mw, _ctime64(&t));
#else
	time_t t = time(NULL);
	int64_t t_be = htobe64(t);
	mw_copy(mw, (uint8_t*)&t_be, sizeof(int64_t));
	mw_puts(mw, ctime(&t));
#endif

	mw_putc(mw, '\0');
	end_reply(mw);
}

static void process_command(megawifi *mw)
{
	uint32_t command, size;
	if (mw->transmit_bytes < 4) {
		printf("MegaWiFi command frame of %u bytes has no header\n", (unsigned)mw->transmit_bytes);
		return;
	}
	if (!reserve_reply(mw)) {
		printf("MegaWiFi command dropped, earlier replies are still unread\n");
		return;
	}
	/* strings sent without a terminator end with the frame */
	mw->transmit_buffer[mw->transmit_bytes] = 0;
	command = mw->transmit_buffer[0] << 8 | mw->transmit_buffer[1];
	size = mw->transmit_buffer[2] << 8 | mw->transmit_buffer[3];
	if (size > mw->transmit_bytes - 4) {
		size = mw->transmit_bytes - 4;
	}
	switch (command)
	{
	case CMD_VERSION:
		start_reply(mw, CMD_OK);
		mw_putc(mw, 1);
		mw_putc(mw, 3);
		mw_putc(mw, 0);
		mw_puts(mw, "blastem");
		mw_putc(mw, '\0');
		end_reply(mw);
		break;
	case CMD_ECHO:
		if (size > MAX_REPLY_DATA) {
			reply_status(mw, 0);
			break;
		}
		start_reply(mw, CMD_OK);
		mw_copy(mw, mw->transmit_buffer + 4, size);
		end_reply(mw);
		break;
	case CMD_AP_SCAN:
		cmd_ap_scan(mw);
		break;
	case CMD_AP_CFG:
		cmd_ap_cfg(mw, size);
		break;
	case CMD_AP_CFG_GET:
		cmd_ap_cfg_get(mw);
		break;
	case CMD_IP_CURRENT: {
		iface_info i;
		if (get_host_address(&i)) {
			start_reply(mw, CMD_OK);
			//config number and reserved bytes
			mw_set(mw, 0, 4);
			//ip
			mw_copy(mw, i.ip, sizeof(i.ip));
			//net mask
			mw_copy(mw, i.net_mask, sizeof(i.net_mask));
			//gateway guess
			mw_putc(mw, i.ip[0] & i.net_mask[0]);
			mw_putc(mw, i.ip[1] & i.net_mask[1]);
			mw_putc(mw, i.ip[2] & i.net_mask[2]);
			mw_putc(mw, (i.ip[3] & i.net_mask[3]) + 1);
			//dns
			static const uint8_t localhost[] = {127,0,0,1};
			mw_copy(mw, localhost, sizeof(localhost));
			mw_copy(mw, localhost, sizeof(localhost));
			
		} else {
			start_reply(mw, CMD_ERROR);
		}
		end_reply(mw);
		break;
	}
	case CMD_IP_CFG:
		cmd_ip_cfg(mw, size);
		break;
	case CMD_IP_CFG_GET:
		cmd_ip_cfg_get(mw);
		break;
	case CMD_DEF_AP_CFG:
		if (mw->transmit_buffer[4] < NUM_AP_CFGS) {
			mw->config.default_ap = mw->transmit_buffer[4];
		}
		/* the firmware acknowledges an index it ignores too */
		reply_status(mw, 1);
		break;
	case CMD_DEF_AP_CFG_GET:
		start_reply(mw, CMD_OK);
		mw_putc(mw, mw->config.default_ap);
		end_reply(mw);
		break;
	case CMD_AP_JOIN: {
		uint8_t slot = mw->transmit_buffer[4];
		if (slot >= NUM_AP_CFGS || !mw->config.ssid[slot][0]) {
			reply_status(mw, 0);
			break;
		}
		mw->module_state = STATE_READY;
		mw->flags |= FLAG_ONLINE;
		reply_status(mw, 1);
		break;
	}
	case CMD_AP_LEAVE:
		close_all_channels(mw);
		mw->module_state = STATE_IDLE;
		mw->flags &= ~FLAG_ONLINE;
		reply_status(mw, 1);
		break;
	case CMD_TCP_CON:
		cmd_tcp_con(mw);
		break;
	case CMD_TCP_BIND:{
		if (size < 7){
			start_reply(mw, CMD_ERROR);
			end_reply(mw);
			break;
		}
		uint8_t channel = mw->transmit_buffer[10];
		if (!channel || channel > 15) {
			start_reply(mw, CMD_ERROR);
			end_reply(mw);
			break;
		}
		channel--;
		if (mw->sock_fds[channel] >= 0) {
			socket_close(mw->sock_fds[channel]);
		}
		mw->sock_fds[channel] = socket(AF_INET, SOCK_STREAM, 0);
		if (mw->sock_fds[channel] < 0) {
			start_reply(mw, CMD_ERROR);
			end_reply(mw);
			break;
		}
		int value = 1;
		setsockopt(mw->sock_fds[channel], SOL_SOCKET, SO_REUSEADDR, (char*)&value, sizeof(value));
		struct sockaddr_in bind_addr;
		memset(&bind_addr, 0, sizeof(bind_addr));
		bind_addr.sin_family = AF_INET;
		bind_addr.sin_port = htons(mw->transmit_buffer[8] << 8 | mw->transmit_buffer[9]);
		if (bind(mw->sock_fds[channel], (struct sockaddr *)&bind_addr, sizeof(bind_addr)) != 0) {
			socket_close(mw->sock_fds[channel]);
			mw->sock_fds[channel] = -1;
			start_reply(mw, CMD_ERROR);
			end_reply(mw);
			break;
		}
		int res = listen(mw->sock_fds[channel], 2);
		start_reply(mw, res ? CMD_ERROR : CMD_OK);
		if (res) {
			socket_close(mw->sock_fds[channel]);
			mw->sock_fds[channel] = -1;
		} else {
			mw->channel_flags |= 1 << (channel + 1);
			mw->channel_state[channel] = SOCKST_TCP_LISTEN;
			socket_blocking(mw->sock_fds[channel], 0);
		}
		end_reply(mw);
		break;
	}
	case CMD_CLOSE:
		cmd_close(mw);
		break;
	case CMD_UDP_SET:
		cmd_udp_set(mw);
		break;
	case CMD_SOCK_STAT: {
		uint8_t channel = mw->transmit_buffer[4];
		if (!channel || channel > 15) {
			start_reply(mw, CMD_ERROR);
			end_reply(mw);
			break;
		}
		mw->channel_flags &= ~(1 << channel);
		channel--;
		poll_socket(mw, channel);
		start_reply(mw, CMD_OK);
		mw_putc(mw, mw->channel_state[channel]);
		end_reply(mw);
		break;
	}
	case CMD_SNTP_CFG:
		cmd_sntp_cfg(mw, size);
		break;
	case CMD_SNTP_CFG_GET:
		cmd_sntp_cfg_get(mw);
		break;
	case CMD_DATETIME:
		cmd_datetime(mw);
		break;
	case CMD_FLASH_WRITE:
		cmd_flash_write(mw, size);
		break;
	case CMD_FLASH_READ:
		cmd_flash_read(mw);
		break;
	case CMD_FLASH_ERASE:
		cmd_flash_erase(mw);
		break;
	case CMD_FLASH_ID:
		//Winbond W25Q32, the 4 MiB part on ESP-12 modules
		start_reply(mw, CMD_OK);
		mw_putc(mw, 0x40);
		mw_putc(mw, 0x16);
		mw_putc(mw, 0xEF);
		end_reply(mw);
		break;
	case CMD_DEF_CFG_SET: {
		uint8_t *data = mw->transmit_buffer + 4;
		if (size == 4 && read_be32(data) == DEF_CFG_MAGIC) {
			default_config(&mw->config);
			reply_status(mw, save_config(mw));
		} else {
			reply_status(mw, 0);
		}
		break;
	}
	case CMD_BSSID_GET: {
		//locally administered address, last byte tells station and AP interfaces apart
		static const uint8_t mac[] = {0x02, 0xB1, 0xA5, 0x7E, 0x40, 0x00};
		start_reply(mw, CMD_OK);
		mw_copy(mw, mac, sizeof(mac) - 1);
		mw_putc(mw, mac[5] | (mw->transmit_buffer[4] & 1));
		end_reply(mw);
		break;
	}
	case CMD_GAMERTAG_SET:
		cmd_gamertag_set(mw, size);
		break;
	case CMD_SYS_STAT:
		poll_all_sockets(mw);
		start_reply(mw, CMD_OK);
		mw_putc(mw, mw->module_state);
		mw_putc(mw, mw->flags);
		mw_putc(mw, mw->channel_flags >> 8);
		mw_putc(mw, mw->channel_flags);
		end_reply(mw);
		break;
	case CMD_GAMERTAG_GET:
		cmd_gamertag_get(mw);
		break;
	case CMD_LOG:
		start_reply(mw, CMD_OK);
		puts((char*)&mw->transmit_buffer[4]);
		end_reply(mw);
		break;
	case CMD_HRNG_GET:
		cmd_hrng_get(mw);
		break;
	case CMD_FACTORY_RESET:
		default_config(&mw->config);
		reply_status(mw, save_config(mw));
		break;
	case CMD_SERVER_URL_GET:
		start_reply(mw, CMD_OK);
		mw_puts(mw, mw->config.server_url);
		mw_putc(mw,'\0');
		end_reply(mw);
		break;
	case CMD_SERVER_URL_SET:
		cmd_server_url_set(mw, size);
		break;
	case CMD_WIFI_ADV_GET:
		start_reply(mw, CMD_OK);
		mw_copy(mw, mw->config.wifi_adv, WIFI_ADV_LEN);
		end_reply(mw);
		break;
	case CMD_WIFI_ADV_SET:
		cmd_wifi_adv_set(mw, size);
		break;
	case CMD_NV_CFG_SAVE:
		reply_status(mw, save_config(mw));
		break;
	case CMD_UPGRADE_LIST:
		//no firmware upgrades on offer
		reply_status(mw, 1);
		break;
	case CMD_HTTP_URL_SET:
	case CMD_HTTP_METHOD_SET:
	case CMD_HTTP_CERT_QUERY:
	case CMD_HTTP_CERT_SET:
	case CMD_HTTP_HDR_ADD:
	case CMD_HTTP_HDR_DEL:
	case CMD_HTTP_OPEN:
	case CMD_HTTP_FINISH:
	case CMD_HTTP_CLEANUP:
	case CMD_UPGRADE_PERFORM:
	case CMD_GAME_ENDPOINT_SET:
	case CMD_GAME_KEYVAL_ADD:
	case CMD_GAME_REQUEST:
		/* not emulated; the firmware answers these with an error when they fail */
		reply_status(mw, 0);
		break;
	default:
		printf("Unhandled MegaWiFi command %s(%u) with length %X\n",
			command < sizeof(cmd_names) / sizeof(*cmd_names) && cmd_names[command] ? cmd_names[command] : "unknown",
			(unsigned)command, (unsigned)size);
		break;
	}
}

static void process_packet(megawifi *mw)
{
	if (mw->transmit_channel == 0) {
		process_command(mw);
	} else {
		uint8_t channel = mw->transmit_channel - 1;
		int channel_state = mw->channel_state[channel];
		int sock_fd = mw->sock_fds[channel];
		if (sock_fd >= 0 && channel_state == SOCKST_TCP_EST) {
			int sent = send(sock_fd, (char*)mw->transmit_buffer, mw->transmit_bytes, 0);
			if (sent < 0 && !socket_error_is_wouldblock()) {
				socket_close(sock_fd);
				mw->sock_fds[channel] = -1;
				mw->channel_state[channel] = SOCKST_NONE;
				mw->channel_flags |= 1 << mw->transmit_channel;
			} else if (sent < mw->transmit_bytes) {
				//TODO: save this data somewhere so it can be sent in poll_socket
				printf("Sent %d bytes on channel %d, but %d were requested\n", sent, mw->transmit_channel, mw->transmit_bytes);
			}
		} else if (sock_fd >= 0 && channel_state == SOCKST_UDP_READY) {
			udp_send(mw, channel);
		} else {
			printf("Unhandled receive of MegaWiFi data on channel %d\n", mw->transmit_channel);
		}
	}
	mw->transmit_bytes = mw->expected_bytes = 0;
}

/* The module runs one command at a time. A frame that arrives in the meantime
   is held in the transmit buffer and processed once the reply is out. */
static void poll_module(megawifi *mw)
{
	if (mw->connect_channel) {
		poll_connect(mw);
	}
	if (mw->transmit_state == TX_HELD && !mw->connect_channel) {
		mw->transmit_state = TX_IDLE;
		process_packet(mw);
	}
	poll_all_sockets(mw);
}

void *megawifi_write_b(uint32_t address, void *context, uint8_t value)
{
	if (!(address & 1)) {
		return context;
	}
	megawifi *mw = get_megawifi(context);
	address = address >> 1 & 7;
	switch (address)
	{
	case 0:
		switch (mw->transmit_state)
		{
		case TX_IDLE:
			if (value == STX) {
				mw->transmit_state = TX_LEN1;
			}
			break;
		case TX_LEN1:
			mw->transmit_channel = value >> 4;
			mw->expected_bytes = value << 8 & 0xF00;
			mw->transmit_state = TX_LEN2;
			break;
		case TX_LEN2:
			mw->expected_bytes |= value;
			mw->transmit_state = mw->expected_bytes ? TX_PAYLOAD : TX_WAIT_ETX;
			break;
		case TX_PAYLOAD:
			mw->transmit_buffer[mw->transmit_bytes++] = value;
			if (mw->transmit_bytes == mw->expected_bytes) {
				mw->transmit_state = TX_WAIT_ETX;
			}
			break;
		case TX_WAIT_ETX:
			if (value == ETX) {
				if (mw->connect_channel) {
					mw->transmit_state = TX_HELD;
				} else {
					mw->transmit_state = TX_IDLE;
					process_packet(mw);
				}
			}
			break;
		case TX_HELD:
			printf("MegaWiFi UART write of %X lost, the transmitter is not ready\n", value);
			break;
		}
		break;
	case 7:
		mw->scratchpad = value;
		break;
	default:
		printf("Unhandled write to MegaWiFi UART register %X: %X\n", address, value);
	}
	return context;
}

void *megawifi_write_w(uint32_t address, void *context, uint16_t value)
{
	return megawifi_write_b(address | 1, context, value);
}

uint8_t megawifi_read_b(uint32_t address, void *context)
{
	
	if (!(address & 1)) {
		return 0xFF;
	}
	megawifi *mw = get_megawifi(context);
	address = address >> 1 & 7;
	switch (address)
	{
	case 0:
		poll_module(mw);
		if (mw->receive_read < mw->receive_bytes) {
			uint8_t ret = mw->receive_buffer[mw->receive_read++];
			if (mw->receive_read == mw->receive_bytes) {
				mw->receive_read = mw->receive_bytes = 0;
			}
			return ret;
		}
		return 0xFF;
	case 5:
		poll_module(mw);
		//line status; the transmitter is not ready while a frame is held
		return (mw->transmit_state == TX_HELD ? 0 : 0x60) | (mw->receive_read < mw->receive_bytes);
	case 7:
		return mw->scratchpad;
	default:
		printf("Unhandled read from MegaWiFi UART register %X\n", address);
		return 0xFF;
	}
}

uint16_t megawifi_read_w(uint32_t address, void *context)
{
	return 0xFF00 | megawifi_read_b(address | 1, context);
}
