#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#ifdef _WIN32
#define WINVER 0x501
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#ifndef __EMSCRIPTEN__
#include <pthread.h>
#endif
#endif
#include <retro_atomic.h>
#include "net_lookup.h"

struct net_lookup {
	struct in_addr     address;
#ifdef _WIN32
	HANDLE             thread;
#elif !defined(__EMSCRIPTEN__)
	pthread_t          thread;
#endif
	/* the thread's only store to it publishes address */
	retro_atomic_int_t status;
	int                threaded;
	char               host[1];
};

static int resolve(net_lookup *lookup, int flags)
{
	struct addrinfo hints;
	struct addrinfo *res = NULL;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_flags = flags;
	if (getaddrinfo(lookup->host, NULL, &hints, &res) || !res) {
		return NET_FAILED;
	}
	lookup->address = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
	freeaddrinfo(res);
	return NET_DONE;
}

#ifdef _WIN32
static DWORD WINAPI lookup_thread(LPVOID data)
{
	net_lookup *lookup = data;
	int status = resolve(lookup, 0);
	retro_atomic_store_release_int(&lookup->status, status);
	return 0;
}
#elif !defined(__EMSCRIPTEN__)
static void *lookup_thread(void *data)
{
	net_lookup *lookup = data;
	int status = resolve(lookup, 0);
	retro_atomic_store_release_int(&lookup->status, status);
	return NULL;
}
#endif

net_lookup *net_lookup_start(const char *host)
{
	size_t len = strlen(host);
	net_lookup *lookup = calloc(1, sizeof(net_lookup) + len);
	int status;
	if (!lookup) {
		return NULL;
	}
	memcpy(lookup->host, host, len + 1);
	status = resolve(lookup, AI_NUMERICHOST);
	if (status == NET_DONE) {
		retro_atomic_int_init(&lookup->status, status);
		return lookup;
	}
	retro_atomic_int_init(&lookup->status, NET_PENDING);
#ifdef _WIN32
	lookup->thread = CreateThread(NULL, 0, lookup_thread, lookup, 0, NULL);
	lookup->threaded = lookup->thread != NULL;
#elif !defined(__EMSCRIPTEN__)
	lookup->threaded = !pthread_create(&lookup->thread, NULL, lookup_thread, lookup);
#endif
	if (!lookup->threaded) {
		status = resolve(lookup, 0);
		retro_atomic_store_release_int(&lookup->status, status);
	}
	return lookup;
}

int net_lookup_poll(net_lookup *lookup, struct sockaddr_in *out)
{
	int status = retro_atomic_load_acquire_int(&lookup->status);
	if (status == NET_DONE) {
		out->sin_family = AF_INET;
		out->sin_addr = lookup->address;
	}
	return status;
}

void net_lookup_free(net_lookup *lookup)
{
	if (!lookup) {
		return;
	}
	if (lookup->threaded) {
#ifdef _WIN32
		WaitForSingleObject(lookup->thread, INFINITE);
		CloseHandle(lookup->thread);
#elif !defined(__EMSCRIPTEN__)
		pthread_join(lookup->thread, NULL);
#endif
	}
	free(lookup);
}
