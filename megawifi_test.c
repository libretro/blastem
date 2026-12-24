/*
 Drives the emulated MegaWiFi module through its UART registers, the way the
 68000 does, and checks its replies, its files and its handling of malformed
 frames. Build and run it with

	make -f Makefile.libretro megawifi_test && ./megawifi_test

 where CC="gcc -fsanitize=address,undefined" makes the malformed frame checks
 strict. It writes megawifi_test.mwcfg and megawifi_test.mwflash in
 the current directory and removes them again.
*/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "genesis.h"
#include "megawifi.h"

#define UART_DATA   1
#define UART_STATUS 11
#define FRAME_FLAG  0x7E
#define REPLY_ERROR 255
#define NO_REPLY    -1
#define MAX_POLLS   100000000
#define FLASH_BYTES 0x200000

enum {
	VERSION = 1, ECHO = 2, AP_SCAN = 3, AP_CFG = 4, AP_CFG_GET = 5, IP_CURRENT = 6, IP_CFG = 8,
	IP_CFG_GET = 9, DEF_AP_CFG = 10, DEF_AP_CFG_GET = 11, AP_JOIN = 12, AP_LEAVE = 13,
	TCP_CON = 14, TCP_BIND = 15, CLOSE = 17, UDP_SET = 18, SOCK_STAT = 20, PING = 21, SNTP_CFG = 22, SNTP_CFG_GET = 23,
	FLASH_WRITE = 26, FLASH_READ = 27, FLASH_ERASE = 28, FLASH_ID = 29, SYS_STAT = 30,
	HRNG_GET = 32, GAMERTAG_SET = 34, GAMERTAG_GET = 35, FACTORY_RESET = 37, HTTP_URL_SET = 39,
	HTTP_CLEANUP = 47, SERVER_URL_GET = 49, SERVER_URL_SET = 50, NV_CFG_SAVE = 53,
	UPGRADE_PERFORM = 55, GAME_REQUEST = 58
};

static const char cfg_name[] = "megawifi_test.mwcfg";
static const char flash_name[] = "megawifi_test.mwflash";
static genesis_context *gen;
static m68k_context *m68k;
static uint8_t reply[4096];
static int reply_len;
static int failures;

#define CHECK(cond) check((cond) != 0, #cond, __LINE__)

static void check(int ok, const char *what, int line)
{
	if (!ok) {
		fprintf(stderr, "FAIL line %d: %s\n", line, what);
		failures++;
	}
}

/* the core's, which util.c calls on a fatal error */
void lib_fatal_error(void)
{
	fputs("FAIL: fatal error\n", stderr);
	exit(1);
}

static void module_start(void)
{
	char *prefix = malloc(sizeof("megawifi_test"));
	strcpy(prefix, "megawifi_test");
	megawifi_set_storage_prefix(prefix);
	gen = calloc(1, sizeof(*gen));
	m68k = calloc(1, sizeof(*m68k));
	m68k->system = gen;
}

static void module_stop(void)
{
	if (gen->extra_free) {
		gen->extra_free(gen->extra);
	}
	free(m68k);
	free(gen);
	megawifi_set_storage_prefix(NULL);
}

static void put(uint8_t value)
{
	megawifi_write_b(UART_DATA, m68k, value);
}

static int ready(void)
{
	return megawifi_read_b(UART_STATUS, m68k) & 1;
}

static uint8_t get(void)
{
	return megawifi_read_b(UART_DATA, m68k);
}

static void send_frame(uint8_t channel, const uint8_t *data, uint32_t len)
{
	uint32_t i;
	put(FRAME_FLAG);
	put(channel << 4 | len >> 8);
	put(len);
	for (i = 0; i < len; i++)
	{
		put(data[i]);
	}
	put(FRAME_FLAG);
}

static void send_command(uint16_t cmd, const void *data, uint32_t len)
{
	uint8_t frame[4096];
	frame[0] = cmd >> 8;
	frame[1] = cmd;
	frame[2] = len >> 8;
	frame[3] = len;
	if (len) {
		memcpy(frame + 4, data, len);
	}
	send_frame(0, frame, len + 4);
}

/* Reads one control channel frame; returns its command code, or NO_REPLY when
   nothing is there or the frame is not well formed. */
static int get_reply(void)
{
	int len, i, code;
	uint8_t head[4];
	reply_len = 0;
	if (!ready() || get() != FRAME_FLAG) {
		return NO_REPLY;
	}
	len = get();
	len = len << 8 | get();
	if (len < 4 || len > 1460) {
		return NO_REPLY;
	}
	for (i = 0; i < 4; i++)
	{
		head[i] = get();
	}
	code = head[0] << 8 | head[1];
	reply_len = head[2] << 8 | head[3];
	if (reply_len != len - 4) {
		return NO_REPLY;
	}
	for (i = 0; i < reply_len; i++)
	{
		if (!ready()) {
			return NO_REPLY;
		}
		reply[i] = get();
	}
	return get() == FRAME_FLAG ? code : NO_REPLY;
}

static int command(uint16_t cmd, const void *data, uint32_t len)
{
	send_command(cmd, data, len);
	return get_reply();
}

/* for a command the module takes its time over */
static int wait_reply(void)
{
	long i;
	for (i = 0; i < MAX_POLLS && !ready(); i++)
	{
	}
	return get_reply();
}

static int command1(uint16_t cmd, uint8_t arg)
{
	return command(cmd, &arg, 1);
}

static void drain(void)
{
	while (ready())
	{
		get();
	}
}

static int flash_write(uint32_t addr, const uint8_t *data, uint32_t len)
{
	uint8_t msg[2048];
	msg[0] = addr >> 24;
	msg[1] = addr >> 16;
	msg[2] = addr >> 8;
	msg[3] = addr;
	if (len) {
		memcpy(msg + 4, data, len);
	}
	return command(FLASH_WRITE, msg, len + 4);
}

static void flash_read_msg(uint8_t *msg, uint32_t addr, uint16_t len)
{
	msg[0] = addr >> 24;
	msg[1] = addr >> 16;
	msg[2] = addr >> 8;
	msg[3] = addr;
	msg[4] = len >> 8;
	msg[5] = len;
}

static int flash_read(uint32_t addr, uint16_t len)
{
	uint8_t msg[6];
	flash_read_msg(msg, addr, len);
	return command(FLASH_READ, msg, sizeof(msg));
}

static int flash_erase(uint16_t sector)
{
	uint8_t msg[2];
	msg[0] = sector >> 8;
	msg[1] = sector;
	return command(FLASH_ERASE, msg, sizeof(msg));
}

static int reply_is_filled(uint8_t value, int len)
{
	int i;
	for (i = 0; i < len; i++)
	{
		if (reply[i] != value) {
			return 0;
		}
	}
	return reply_len == len;
}

static long file_length(const char *name)
{
	long len = -1;
	FILE *f = fopen(name, "rb");
	if (f) {
		fseek(f, 0, SEEK_END);
		len = ftell(f);
		fclose(f);
	}
	return len;
}

static void test_config(void)
{
	static const char sntp[] = "CET\0a.example\0";
	static const char sntp_long[] = "CET\0a\0b\0c\0d\0";
	uint8_t ap[98];
	uint8_t ip[24];
	uint8_t tag[968];
	module_start();
	CHECK(command1(DEF_AP_CFG_GET, 0) == 0 && reply_len == 1 && reply[0] == 0);
	memset(ap, 0, sizeof(ap));
	ap[0] = 1;
	ap[1] = 7;
	strcpy((char *)ap + 2, "net");
	strcpy((char *)ap + 34, "secret");
	CHECK(command(AP_CFG, ap, sizeof(ap)) == 0);
	CHECK(command1(AP_CFG_GET, 1) == 0 && reply_len == 98 && !memcmp(reply, ap, 98));
	CHECK(command1(DEF_AP_CFG_GET, 0) == 0 && reply[0] == 1);
	ap[1] = 2;
	CHECK(command(AP_CFG, ap, sizeof(ap)) == REPLY_ERROR);
	ap[0] = 3;
	ap[1] = 7;
	CHECK(command(AP_CFG, ap, sizeof(ap)) == REPLY_ERROR);
	/* the firmware ignores an index out of range but acknowledges it */
	CHECK(command1(DEF_AP_CFG, 3) == 0);
	CHECK(command1(DEF_AP_CFG_GET, 0) == 0 && reply[0] == 1);

	memset(ip, 0, sizeof(ip));
	ip[0] = 2;
	ip[4] = 10;
	ip[23] = 53;
	CHECK(command(IP_CFG, ip, sizeof(ip)) == 0);
	CHECK(command1(IP_CFG_GET, 2) == 0 && reply_len == 24 && !memcmp(reply, ip, 24));

	/* sizeof counts the terminator that closes the list */
	CHECK(command(SNTP_CFG, sntp, sizeof(sntp)) == 0);
	CHECK(command(SNTP_CFG, sntp_long, sizeof(sntp_long)) == REPLY_ERROR);
	CHECK(command(SNTP_CFG, sntp, sizeof(sntp) - 1) == REPLY_ERROR);
	CHECK(command(SNTP_CFG_GET, NULL, 0) == 0 && reply_len == (int)sizeof(sntp) && !memcmp(reply, sntp, sizeof(sntp)));

	CHECK(command(SERVER_URL_SET, "example.org", 12) == 0);
	memset(tag, 0x5A, sizeof(tag));
	tag[0] = 2;
	CHECK(command(GAMERTAG_SET, tag, sizeof(tag)) == 0);
	CHECK(command(NV_CFG_SAVE, NULL, 0) == 0);
	module_stop();

	module_start();
	CHECK(command1(AP_CFG_GET, 1) == 0 && !strcmp((char *)reply + 2, "net"));
	CHECK(command(SERVER_URL_GET, NULL, 0) == 0 && reply_len == 12 && !strcmp((char *)reply, "example.org"));
	CHECK(command1(GAMERTAG_GET, 2) == 0 && reply_is_filled(0x5A, 964));
	CHECK(command(FACTORY_RESET, NULL, 0) == 0);
	CHECK(command(SERVER_URL_GET, NULL, 0) == 0 && !strcmp((char *)reply, "doragasu.com"));
	module_stop();
}

/* a truncated file gives the defaults, and one with every byte set must not
   make the module read past a string */
static void test_config_damaged(void)
{
	static uint8_t data[8192];
	long len = file_length(cfg_name);
	FILE *f = fopen(cfg_name, "wb");
	CHECK(f && len > 8 && len < (long)sizeof(data));
	memset(data, 'x', sizeof(data));
	memcpy(data, "BEMWCFG1", 8);
	fwrite(data, 1, len / 2, f);
	fclose(f);
	module_start();
	CHECK(command(SERVER_URL_GET, NULL, 0) == 0 && !strcmp((char *)reply, "doragasu.com"));
	module_stop();
	f = fopen(cfg_name, "wb");
	fwrite(data, 1, len, f);
	fclose(f);
	module_start();
	CHECK(command(SERVER_URL_GET, NULL, 0) == 0 && reply_len == 64);
	CHECK(command(SNTP_CFG_GET, NULL, 0) == 0 && reply_len == 144);
	module_stop();
	remove(cfg_name);
}

static void test_flash(void)
{
	uint8_t data[1452];
	unsigned i;
	module_start();
	CHECK(command(FLASH_ID, NULL, 0) == 0 && reply_len == 3);
	/* reading an unused flash gives erased bytes and leaves no file behind */
	CHECK(flash_read(0x1000, 256) == 0 && reply_is_filled(0xFF, 256));
	CHECK(flash_erase(3) == 0);
	CHECK(file_length(flash_name) == -1);
	for (i = 0; i < sizeof(data); i++)
	{
		data[i] = i * 7;
	}
	/* across a sector boundary, and past the end of what was written */
	CHECK(flash_write(0x4F00, data, sizeof(data)) == 0);
	CHECK(flash_read(0x4F00, sizeof(data)) == 0 && reply_len == (int)sizeof(data) && !memcmp(reply, data, sizeof(data)));
	CHECK(flash_read(0x4E00, 256) == 0 && reply_is_filled(0xFF, 256));
	CHECK(flash_read(0x6000, 256) == 0 && reply_is_filled(0xFF, 256));
	/* programming only clears bits */
	data[0] = 0xF0;
	CHECK(flash_write(0x8000, data, 1) == 0);
	data[0] = 0x3C;
	CHECK(flash_write(0x8000, data, 1) == 0);
	CHECK(flash_read(0x8000, 1) == 0 && reply[0] == 0x30);
	CHECK(flash_write(0x8000, NULL, 0) == 0);
	CHECK(flash_erase(5) == 0);
	/* limits */
	CHECK(flash_write(FLASH_BYTES - 1, data, 2) == REPLY_ERROR);
	CHECK(flash_write(0xFFFFFFFF, data, 2) == REPLY_ERROR);
	CHECK(flash_read(FLASH_BYTES - 1, 2) == REPLY_ERROR);
	CHECK(flash_erase(0x200) == REPLY_ERROR);
	CHECK(flash_read(0, 1456) == 0 && reply_len == 1456);
	/* one more would not fit the largest frame the module sends */
	CHECK(flash_read(0, 1457) == REPLY_ERROR);
	module_stop();

	module_start();
	CHECK(flash_read(0x4F00, 0x100) == 0 && reply_len == 0x100 && reply[1] == 7 && reply[2] == 14);
	CHECK(flash_read(0x5000, 0x100) == 0 && reply_is_filled(0xFF, 0x100));
	CHECK(flash_read(0x8000, 1) == 0 && reply[0] == 0x30);
	CHECK(flash_write(FLASH_BYTES - 1, data, 1) == 0);
	module_stop();
	CHECK(file_length(flash_name) == FLASH_BYTES);
	module_start();
	CHECK(flash_read(FLASH_BYTES - 1, 1) == 0 && reply[0] == 0x3C);
	CHECK(flash_read(0x100000, 256) == 0 && reply_is_filled(0xFF, 256));
	module_stop();
}

static void test_state(void)
{
	uint8_t bind_msg[7];
	unsigned i;
	module_start();
	CHECK(command(ECHO, "ping", 4) == 0 && reply_len == 4 && !memcmp(reply, "ping", 4));
	CHECK(command1(AP_SCAN, 7) == 0 && reply[0] == 1);
	CHECK(command1(AP_JOIN, 2) == REPLY_ERROR);
	CHECK(command1(AP_JOIN, 0) == 0);
	CHECK(command(SYS_STAT, NULL, 0) == 0 && reply[0] == 4 && (reply[1] & 0x80));
	/* any free port */
	memset(bind_msg, 0, sizeof(bind_msg));
	bind_msg[6] = 1;
	CHECK(command(TCP_BIND, bind_msg, sizeof(bind_msg)) == 0);
	CHECK(command1(SOCK_STAT, 1) == 0 && reply[0] == 1);
	CHECK(command1(CLOSE, 0) == REPLY_ERROR);
	CHECK(command1(CLOSE, 16) == REPLY_ERROR);
	CHECK(command1(SOCK_STAT, 1) == 0 && reply[0] == 1);
	CHECK(command(AP_LEAVE, NULL, 0) == 0);
	CHECK(command(SYS_STAT, NULL, 0) == 0 && reply[0] == 1 && !(reply[1] & 0x80));
	CHECK(command1(CLOSE, 1) == REPLY_ERROR);
	/* requests the module cannot carry out fail, they do not hang the game */
	for (i = HTTP_URL_SET; i <= HTTP_CLEANUP; i++)
	{
		CHECK(command(i, NULL, 0) == REPLY_ERROR);
	}
	for (i = UPGRADE_PERFORM; i <= GAME_REQUEST; i++)
	{
		CHECK(command(i, NULL, 0) == REPLY_ERROR);
	}
	/* and the firmware leaves this one unanswered */
	CHECK(command(PING, NULL, 0) == NO_REPLY);
	module_stop();
}

/* polls until the channel is in the given state, for a bounded number of tries */
static int wait_state(uint8_t channel, uint8_t state)
{
	long i;
	for (i = 0; i < 1000000; i++)
	{
		if (command1(SOCK_STAT, channel) != 0) {
			return 0;
		}
		if (reply[0] == state) {
			return 1;
		}
	}
	return 0;
}

static int channel_receives(uint8_t channel, const char *data, int len)
{
	long i;
	int n;
	for (i = 0; i < 1000000 && !ready(); i++)
	{
	}
	if (!ready() || get() != FRAME_FLAG || get() != channel << 4 || get() != len) {
		return 0;
	}
	for (n = 0; n < len; n++)
	{
		if (get() != (uint8_t)data[n]) {
			return 0;
		}
	}
	return get() == FRAME_FLAG;
}

/* two channels of the module talk to each other over the loopback interface */
static void test_tcp(void)
{
	uint8_t bind_msg[7];
	uint8_t con_msg[23];
	unsigned port;
	int bound = 0;
	module_start();
	CHECK(command1(AP_JOIN, 0) == 0);
	memset(bind_msg, 0, sizeof(bind_msg));
	bind_msg[6] = 1;
	for (port = 41870; port < 41970 && !bound; port++)
	{
		bind_msg[4] = port >> 8;
		bind_msg[5] = port;
		bound = command(TCP_BIND, bind_msg, sizeof(bind_msg)) == 0;
	}
	port--;
	CHECK(bound);
	/* polling with nobody connecting leaves the channel listening */
	CHECK(command1(SOCK_STAT, 1) == 0 && reply[0] == 1);
	CHECK(command1(SOCK_STAT, 1) == 0 && reply[0] == 1);
	memset(con_msg, 0, sizeof(con_msg));
	sprintf((char *)con_msg, "%u", port);
	con_msg[12] = 2;
	strcpy((char *)con_msg + 13, "127.0.0.1");
	send_command(TCP_CON, con_msg, sizeof(con_msg));
	CHECK(wait_reply() == 0);
	CHECK(wait_state(1, 2));
	CHECK(wait_state(2, 2));
	send_frame(2, (const uint8_t *)"hello", 5);
	CHECK(channel_receives(1, "hello", 5));
	send_frame(1, (const uint8_t *)"back", 4);
	CHECK(channel_receives(2, "back", 4));
	/* the other end closing frees the channel */
	CHECK(command1(CLOSE, 2) == 0);
	CHECK(wait_state(1, 0));
	CHECK(command1(CLOSE, 1) == REPLY_ERROR);
	/* and nobody listens any more */
	send_command(TCP_CON, con_msg, sizeof(con_msg));
	CHECK(wait_reply() == REPLY_ERROR);
#ifdef _WIN32
	{
		static const uint8_t address[8] = {127, 0, 0, 1, 255, 255, 255, 0};
		CHECK(command(IP_CURRENT, NULL, 0) == 0 && reply_len == 24 && !memcmp(reply + 4, address, 8));
	}
#endif
	module_stop();
}

/* host names are looked up while the 68000 keeps running */
static void test_lookup(void)
{
	uint8_t msg[32];
	uint8_t data[9];
	unsigned port;
	int bound = 0;
	int i;
	module_start();
	CHECK(command1(AP_JOIN, 0) == 0);
	for (port = 41970; port < 42070 && !bound; port++)
	{
		memset(msg, 0, sizeof(msg));
		sprintf((char *)msg + 6, "%u", port);
		msg[12] = 1;
		bound = command(UDP_SET, msg, 14) == 0;
	}
	port--;
	CHECK(bound);
	memset(msg, 0, sizeof(msg));
	sprintf((char *)msg, "%u", port);
	msg[12] = 2;
	strcpy((char *)msg + 13, "localhost");
	/* a second command waits for the first: both answers come, in order */
	send_command(UDP_SET, msg, 23);
	send_command(DEF_AP_CFG_GET, NULL, 0);
	CHECK(wait_reply() == 0 && reply_len == 0);
	CHECK(wait_reply() == 0 && reply_len == 1);
	CHECK(megawifi_read_b(UART_STATUS, m68k) == 0x60);
	CHECK(command1(SOCK_STAT, 2) == 0 && reply[0] == 3);
	send_frame(2, (const uint8_t *)"abc", 3);
	for (i = 0; i < MAX_POLLS / 100 && !ready(); i++)
	{
	}
	CHECK(get() == FRAME_FLAG && get() == 1 << 4 && get() == 9);
	for (i = 0; i < 9; i++)
	{
		data[i] = get();
	}
	CHECK(data[0] == 127 && !memcmp(data + 6, "abc", 3) && get() == FRAME_FLAG);
	/* nobody listens on that port for TCP */
	msg[12] = 3;
	send_command(TCP_CON, msg, 23);
	CHECK(wait_reply() == REPLY_ERROR);
	CHECK(command1(SOCK_STAT, 3) == 0 && reply[0] == 0);
	module_stop();

	/* the game is unloaded with a command in progress */
	for (i = 0; i < 20; i++)
	{
		module_start();
		send_command(i & 1 ? TCP_CON : UDP_SET, msg, 23);
		send_command(VERSION, NULL, 0);
		module_stop();
	}
}

static void test_malformed(void)
{
	static uint8_t filler[4095];
	uint8_t msg[6];
	unsigned i;
	int answered;

	/* a frame too short for a command header, after one whose length field
	   stays behind in the buffer */
	module_start();
	memset(filler, 0xFF, sizeof(filler));
	filler[0] = 0;
	filler[1] = PING;
	send_frame(0, filler, 1024);
	filler[1] = FLASH_WRITE;
	memset(filler + 4, 0, 4);
	send_frame(0, filler, 2);
	filler[1] = PING;
	send_frame(0, filler, 1024);
	filler[1] = SNTP_CFG;
	send_frame(0, filler, 2);
	drain();
	CHECK(command(VERSION, NULL, 0) == 0);
	module_stop();

	/* no payload at all: the next frame is still understood */
	module_start();
	send_frame(0, NULL, 0);
	CHECK(command(VERSION, NULL, 0) == 0);
	module_stop();

	/* the largest frame, and codes that are not commands */
	module_start();
	memset(filler, 'x', sizeof(filler));
	filler[0] = 0;
	filler[1] = SERVER_URL_SET;
	filler[2] = 0xFF;
	send_frame(0, filler, sizeof(filler));
	CHECK(get_reply() == REPLY_ERROR);
	filler[1] = ECHO;
	send_frame(0, filler, sizeof(filler));
	CHECK(get_reply() == REPLY_ERROR);
	CHECK(command(200, NULL, 0) == NO_REPLY);
	CHECK(command(0x7FFF, NULL, 0) == NO_REPLY);
	module_stop();

	/* commands sent without reading: whole replies or none */
	module_start();
	flash_read_msg(msg, 0, 1456);
	for (i = 0; i < 16; i++)
	{
		send_command(FLASH_READ, msg, sizeof(msg));
	}
	answered = 0;
	while (ready())
	{
		CHECK(get_reply() == 0 && reply_len == 1456);
		if (++answered > 16) {
			break;
		}
	}
	CHECK(answered == 2);
	/* two replies queued behind each other each keep their own length */
	send_command(FLASH_ID, NULL, 0);
	send_command(DEF_AP_CFG_GET, NULL, 0);
	CHECK(get_reply() == 0 && reply_len == 3);
	CHECK(get_reply() == 0 && reply_len == 1);
	CHECK(!ready());
	module_stop();
}

int main(int argc, char **argv)
{
	remove(cfg_name);
	remove(flash_name);
	test_config();
	test_config_damaged();
	test_flash();
	test_state();
	test_tcp();
	test_lookup();
	test_malformed();
	remove(cfg_name);
	remove(flash_name);
	if (failures) {
		fprintf(stderr, "%d failed\n", failures);
		return 1;
	}
	puts("megawifi: all passed");
	return 0;
}
