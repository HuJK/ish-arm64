#include "fs/vsock.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "fs/devices.h"
#include "fs/fd.h"
#include "fs/poll.h"
#include "fs/sock.h"
#include "kernel/errno.h"
#include "kernel/task.h"
#include "util/list.h"
#include "util/sync.h"

#define IOCTL_VM_SOCKETS_GET_LOCAL_CID_ 0x7b9
#define FIRST_FREE_PORT 49152
#define VSOCK_BACKLOG 16

struct vsock_name {
    int container;
    uint32_t port;
    struct list links;
    // Of the listener's pair the end that says somebody waits; -1 until it listens.
    int bell;
    unsigned backlog, count;
    int waiting[VSOCK_BACKLOG];
};

static struct list names = LIST_INITIALIZER(names);
static lock_t names_lock = LOCK_INITIALIZER;

uint32_t vsock_own_cid(void) { return 3 + (uint32_t) current->container; }

static struct vsock_name *find(int container, uint32_t port) {
    struct vsock_name *name;
    list_for_each_entry(&names, name, links) {
        if (name->container == container && name->port == port)
            return name;
    }
    return NULL;
}

static int make_pair(int pair[2]) {
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) < 0)
        return errno_map();
    for (int i = 0; i < 2; i++) {
        fcntl(pair[i], F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
        int on = 1;
        setsockopt(pair[i], SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
    }
    return 0;
}

int vsock_socket(void) {
    // Until it listens, one that is not connected: any call for data fails.
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    return fd < 0 ? errno_map() : fd;
}

int vsock_bind(struct fd *sock, const struct sockaddr_vm_ *addr, size_t len) {
    if (len < sizeof(*addr) || sock->socket.vsock != NULL)
        return _EINVAL;
    if (addr->cid != VSOCK_CID_ANY && addr->cid != vsock_own_cid())
        return _EADDRNOTAVAIL;
    struct vsock_name *name = malloc(sizeof(*name));
    if (name == NULL)
        return _ENOMEM;
    *name = (struct vsock_name) {.container = current->container, .port = addr->port, .bell = -1};
    lock(&names_lock);
    if (name->port == VSOCK_PORT_ANY) {
        name->port = FIRST_FREE_PORT;
        while (find(name->container, name->port) != NULL)
            name->port++;
    }
    int err = find(name->container, name->port) != NULL ? _EADDRINUSE : 0;
    if (err == 0) {
        list_add(&names, &name->links);
        sock->socket.vsock_port = name->port;
        sock->socket.vsock = name;
    }
    unlock(&names_lock);
    if (err < 0)
        free(name);
    return err;
}

int vsock_listen(struct fd *sock, int backlog) {
    struct vsock_name *name = sock->socket.vsock;
    if (name == NULL)
        return _EINVAL;
    int err = 0;
    lock(&names_lock);
    if (name->bell < 0) {
        int pair[2], flags = fcntl(sock->real_fd, F_GETFL);
        err = make_pair(pair);
        // Under the number it has: somebody may be waiting for it already.
        if (err == 0 && dup2(pair[0], sock->real_fd) < 0) {
            err = errno_map();
            close(pair[0]);
            close(pair[1]);
        } else if (err == 0) {
            close(pair[0]);
            fcntl(sock->real_fd, F_SETFD, FD_CLOEXEC);
            fcntl(sock->real_fd, F_SETFL, flags);
            name->bell = pair[1];
        }
    }
    name->backlog = backlog < 1 ? 1 : backlog > VSOCK_BACKLOG ? VSOCK_BACKLOG : (unsigned) backlog;
    unlock(&names_lock);
    if (err == 0)
        poll_refresh_real_fd(sock);
    return err;
}

int vsock_accept(struct fd *sock) {
    struct vsock_name *name = sock->socket.vsock;
    if (name == NULL || name->bell < 0) {
        errno = EINVAL;
        return -1;
    }
    char byte;
    ssize_t n = read(sock->real_fd, &byte, 1);
    if (n != 1) {
        if (n == 0)
            errno = EINVAL;
        return -1;
    }
    lock(&names_lock);
    int fd = name->waiting[0];
    memmove(name->waiting, name->waiting + 1, --name->count * sizeof(int));
    unlock(&names_lock);
    return fd;
}

void vsock_release(struct fd *sock) {
    struct vsock_name *name = sock->socket.vsock;
    if (name == NULL)
        return;
    lock(&names_lock);
    list_remove(&name->links);
    unlock(&names_lock);
    for (unsigned i = 0; i < name->count; i++)
        close(name->waiting[i]);
    if (name->bell >= 0)
        close(name->bell);
    free(name);
    sock->socket.vsock = NULL;
}

// The app's end, in its own system's terms, and the guest's.
#if defined(_WIN32)
static int make_app_pair(int pair[2]) { return px_app_pair(&pair[0], &pair[1]) < 0 ? errno_map() : 0; }
static void close_app(int app) { px_app_close(app); }
#else
static int make_app_pair(int pair[2]) { return make_pair(pair); }
static void close_app(int app) { close(app); }
#endif

int vsock_connect(int container, uint32_t port) {
    int pair[2], err = make_app_pair(pair);
    if (err < 0)
        return err;
    lock(&names_lock);
    struct vsock_name *name = find(container, port);
    if (name == NULL || name->bell < 0)
        err = _ECONNREFUSED;
    else if (name->count == name->backlog)
        err = _EAGAIN;
    else if (write(name->bell, "", 1) != 1)
        err = _ECONNREFUSED;
    else
        name->waiting[name->count++] = pair[1];
    unlock(&names_lock);
    if (err < 0) {
        close_app(pair[0]);
        close(pair[1]);
        return err;
    }
    return pair[0];
}

static ssize_t vsock_ioctl_size(int cmd) { return cmd == IOCTL_VM_SOCKETS_GET_LOCAL_CID_ ? (ssize_t) sizeof(uint32_t) : -1; }

static int vsock_ioctl(struct fd *UNUSED(fd), int UNUSED(cmd), void *arg) {
    *(uint32_t *) arg = vsock_own_cid();
    return 0;
}

static int vsock_open(int UNUSED(major), int minor, struct fd *UNUSED(fd)) { return minor == DEV_VSOCK_MINOR ? 0 : _ENXIO; }

struct dev_ops vsock_dev = {
    .open = vsock_open,
    .fd = {.ioctl_size = vsock_ioctl_size, .ioctl = vsock_ioctl},
};
