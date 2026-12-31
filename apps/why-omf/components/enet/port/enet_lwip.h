// ENet on lwIP.
// lwIP has no reverse DNS: enet_address_get_host() then gives the address as text.
// lwIP's sendmsg/recvmsg refuse MSG_NOSIGNAL (EOPNOTSUPP), and there are no signals anyway: ENet sends with flags 0.
#pragma once
#include <stddef.h>
#include <netdb.h>
#include <sys/socket.h>
#undef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
static inline struct hostent *gethostbyaddr(const void *addr, socklen_t len, int type) { return NULL; }
