#define WINVER 0x501
#include <winsock2.h>
#include <windows.h>
#include "net.h"

uint8_t get_host_address(iface_info *out)
{
	out->ip[0] = 127;
	out->ip[1] = 0;
	out->ip[2] = 0;
	out->ip[3] = 1;
	out->net_mask[0] = 255;
	out->net_mask[1] = 255;
	out->net_mask[2] = 255;
	out->net_mask[3] = 0;
	return 1;
}

static WSADATA wsa_data;
static void socket_cleanup(void)
{
	WSACleanup();
}

void socket_init(void)
{
	static uint8_t started;
	if (!started) {
		started = 1;
		WSAStartup(MAKEWORD(2,2), &wsa_data);
		atexit(socket_cleanup);
	}
}

int socket_blocking(int sock, int should_block)
{
	u_long param = !should_block;
	if (ioctlsocket(sock, FIONBIO, &param)) {
		return WSAGetLastError();
	}
	return 0;
}

int socket_connect(int sock, const struct sockaddr *addr, int addr_len)
{
	if (!connect(sock, addr, addr_len)) {
		return 1;
	}
	return WSAGetLastError() == WSAEWOULDBLOCK ? 0 : -1;
}

int socket_connect_status(int sock)
{
	/* a failed connection is reported as an exception, not as writable */
	struct timeval now;
	fd_set connected, failed;
	int err = 0;
	int len = sizeof(err);
	now.tv_sec = 0;
	now.tv_usec = 0;
	FD_ZERO(&connected);
	FD_ZERO(&failed);
	FD_SET((SOCKET)sock, &connected);
	FD_SET((SOCKET)sock, &failed);
	if (select(0, NULL, &connected, &failed, &now) <= 0) {
		return 0;
	}
	if (FD_ISSET((SOCKET)sock, &connected)) {
		return 1;
	}
	getsockopt(sock, SOL_SOCKET, SO_ERROR, (char *)&err, &len);
	WSASetLastError(err);
	return -1;
}

void socket_close(int sock)
{
	closesocket(sock);
}

int socket_last_error(void)
{
	return WSAGetLastError();
}

int socket_error_is_wouldblock(void)
{
	return WSAGetLastError() == WSAEWOULDBLOCK;
}
