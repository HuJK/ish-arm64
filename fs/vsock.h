#ifndef FS_VSOCK_H
#define FS_VSOCK_H

#include <stdint.h>
#include "fs/dev.h"
#include "misc.h"

// AF_VSOCK, for what the embedding app talks to in a container: a program listens on a port, the app connects to it. There is
// one device, the "host"; a guest's own connections to it are refused, as when nothing listens there, and so nobody but the
// app reaches a port. Each container has ports of its own.
//
// Underneath a connection is a pair of the host's sockets, one end for each side. A socket that listens has a pair, too: a byte
// comes for each connection that waits, so that waiting for one is waiting for something to read.

#define AF_VSOCK_ 40
#define VSOCK_CID_HOST 2
#define VSOCK_CID_ANY UINT32_MAX
#define VSOCK_PORT_ANY UINT32_MAX

struct sockaddr_vm_ {
    uint16_t family;
    uint16_t reserved;
    uint32_t port;
    uint32_t cid;
    uint8_t flags;
    uint8_t zero[3];
};

// The number of the container that asks, as a VM's.
uint32_t vsock_own_cid(void);

struct fd;
// The host socket of a new one, or -errno.
int vsock_socket(void);
// Takes a port for a socket. A negative errno: EADDRINUSE, EADDRNOTAVAIL, EINVAL.
int vsock_bind(struct fd *sock, const struct sockaddr_vm_ *addr, size_t len);
int vsock_listen(struct fd *sock, int backlog);
// The next connection's host socket, or -1 with errno, as the host's accept.
int vsock_accept(struct fd *sock);
// Its socket is closed.
void vsock_release(struct fd *sock);

// The app's side: a stream to a port that a container's program listens on, as a socket of the host's. -errno when nobody does.
int vsock_connect(int container, uint32_t port);

// /dev/vsock: programs ask it for their own number.
extern struct dev_ops vsock_dev;

#endif
