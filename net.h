#ifndef NET_H_
#define NET_H_
#include <stdint.h>

#ifdef IS_LIB
//RetroArch's libretro-common has its own socket_init,
//socket_close and socket_connect. A static link (the emscripten build) has
//no version script to keep ours private, so the two
//would collide.
#define socket_init blastem_socket_init
#define socket_close blastem_socket_close
#define socket_connect blastem_socket_connect
#define socket_connect_status blastem_socket_connect_status
#endif

typedef struct {
	uint8_t ip[4];
	uint8_t net_mask[4];
} iface_info;

uint8_t get_host_address(iface_info *out);
//Initializes the socket library on platforms that need it
void socket_init(void);
//Sets a sockt to blocking or non-blocking mode
int socket_blocking(int sock, int should_block);
//Starts connecting a non-blocking socket. Returns 1 when it is connected, 0
//while it is in progress and -1 when it failed, with the error as the last one.
struct sockaddr;
int socket_connect(int sock, const struct sockaddr *addr, int addr_len);
//The same for a connection socket_connect() left in progress, without waiting
int socket_connect_status(int sock);
//Close a socket
void socket_close(int sock);
//Return the last error on a socket operation
int socket_last_error(void);
//Returns if the last socket error was EAGAIN/EWOULDBLOCK
int socket_error_is_wouldblock(void);

#endif //NET_H_
