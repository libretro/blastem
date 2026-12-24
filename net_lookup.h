#ifndef NET_LOOKUP_H_
#define NET_LOOKUP_H_

/* Resolves a host name to an IPv4 address without making the caller wait.
   Include after the platform's socket headers. */

enum {
	NET_FAILED = -1,
	NET_PENDING,
	NET_DONE
};

typedef struct net_lookup net_lookup;

/* NULL if out of memory. A numeric address is done when this returns. */
net_lookup *net_lookup_start(const char *host);
/* NET_DONE fills in the family and address of out, and nothing else in it */
int net_lookup_poll(net_lookup *lookup, struct sockaddr_in *out);
/* A lookup still in progress is waited for: its thread runs code that may be
   about to be unloaded. */
void net_lookup_free(net_lookup *lookup);

#endif /* NET_LOOKUP_H_ */
