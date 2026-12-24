#include <sys/types.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>
#include <poll.h>
#include <sys/socket.h>
#include "net.h"

static uint8_t is_loopback(struct sockaddr_in *addr)
{
	return (addr->sin_addr.s_addr & 0xFF) == 127;
}

static void format_address(uint8_t *dst, struct sockaddr_in *addr)
{
	long ip = addr->sin_addr.s_addr;
	dst[0] = ip;
	dst[1] = ip >> 8;
	dst[2] = ip >> 16;
	dst[3] = ip >> 24;
}

uint8_t get_host_address(iface_info *out)
{
#ifdef __ANDROID__
	//TODO: write an implementation for Android
	return 0;
#else
	struct ifaddrs *entries, *current, *localhost = NULL;
	if (getifaddrs(&entries)) {
		return 0;
	}
	
	for (current = entries; current; current = current->ifa_next)
	{
		if (current->ifa_addr && current->ifa_addr->sa_family == AF_INET) {
			struct sockaddr_in *addr = (struct sockaddr_in *)current->ifa_addr;
			if (is_loopback(addr)) {
				localhost = current;
			} else {
				break;
			}
		}
	}
	if (!current && localhost) {
		current = localhost;
	}
	uint8_t ret = 0;
	if (current) {
		ret = 1;
		format_address(out->ip, (struct sockaddr_in *)current->ifa_addr);
		format_address(out->net_mask, (struct sockaddr_in *)current->ifa_netmask);
	}
	freeifaddrs(entries);
	return ret;
#endif
}



void socket_init(void)
{
	//SIGPIPE on network sockets is not desired
	//would be better to do this in a more limited way,
	//but the alternatives are not portable
	signal(SIGPIPE, SIG_IGN);
}

int socket_blocking(int sock, int should_block)
{
	if (fcntl(sock, F_SETFL, should_block ? 0 : O_NONBLOCK)) {
		return errno;
	}
	return 0;
}

int socket_connect(int sock, const struct sockaddr *addr, int addr_len)
{
	if (!connect(sock, addr, addr_len)) {
		return 1;
	}
	return errno == EINPROGRESS || errno == EINTR ? 0 : -1;
}

int socket_connect_status(int sock)
{
	struct pollfd p;
	int err = 0;
	socklen_t len = sizeof(err);
	p.fd = sock;
	p.events = POLLOUT;
	p.revents = 0;
	if (poll(&p, 1, 0) <= 0) {
		return 0;
	}
	if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &err, &len)) {
		return -1;
	}
	errno = err;
	return err ? -1 : 1;
}

void socket_close(int sock)
{
	close(sock);
}

int socket_last_error(void)
{
	return errno;
}

int socket_error_is_wouldblock(void)
{
	return errno == EAGAIN || errno == EWOULDBLOCK;
}
