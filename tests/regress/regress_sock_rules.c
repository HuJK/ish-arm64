// The command line's firewall (fs/sockrules.h). Run it as
//   ish -p '+127.0.0.1:47001,-127.0.0.1:47002,-[::1],+127.0.0.0/30,-127.0.0.0/8:47003,-*:47004' ... regress_sock_rules
// Prints "N passed, M failed".
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int ok) { printf("%-52s %s\n", what, ok ? "ok" : "FAIL"); fflush(stdout); ok ? passed++ : failed++; }
static socklen_t address(struct sockaddr_storage *to, const char *text, int port) {
    struct sockaddr_in *in = (void *) to; struct sockaddr_in6 *in6 = (void *) to;
    memset(to, 0, sizeof(*to));
    if (strchr(text, ':') == NULL) { in->sin_family = AF_INET; in->sin_port = htons(port); inet_pton(AF_INET, text, &in->sin_addr); return sizeof(*in); }
    in6->sin6_family = AF_INET6; in6->sin6_port = htons(port); inet_pton(AF_INET6, text, &in6->sin6_addr); return sizeof(*in6);
}
// 0, or the error of a connection there.
static int reach(const char *text, int port) {
    struct sockaddr_storage to; socklen_t length = address(&to, text, port);
    int s = socket(to.ss_family, SOCK_STREAM, 0), result = connect(s, (void *) &to, length) == 0 ? 0 : errno;
    close(s);
    return result;
}
static int listener(const char *text, int port, int type) {
    struct sockaddr_storage to; socklen_t length = address(&to, text, port);
    int s = socket(to.ss_family, type, 0), on = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    if (bind(s, (void *) &to, length) != 0 || (type == SOCK_STREAM && listen(s, 8) != 0)) perror(text);
    return s;
}
int main(void) {
    for (int port = 47001; port <= 47004; port++) listener("127.0.0.1", port, SOCK_STREAM);
    int six = listener("::", 47005, SOCK_STREAM);
    check("allowed by name", reach("127.0.0.1", 47001) == 0);
    check("refused by name", reach("127.0.0.1", 47002) == ECONNREFUSED);
    check("the first that fits counts", reach("127.0.0.1", 47003) == 0 && reach("127.0.0.1", 47004) == 0);
    check("an IPv6 address", six >= 0 && reach("::1", 47005) == ECONNREFUSED);
    check("an IPv4 one written as IPv6", reach("::ffff:127.0.0.1", 47001) == 0 && reach("::ffff:127.0.0.1", 47002) == ECONNREFUSED);
    int s = socket(AF_INET, SOCK_DGRAM, 0), r = listener("127.0.0.1", 47001, SOCK_DGRAM);
    struct sockaddr_storage to; socklen_t length = address(&to, "127.0.0.1", 47002);
    check("a datagram refused", sendto(s, "x", 1, 0, (void *) &to, length) == -1 && errno == EPERM);
    length = address(&to, "127.0.0.1", 47001);
    struct pollfd p = {r, POLLIN, 0}; char c;
    check("one allowed", sendto(s, "x", 1, 0, (void *) &to, length) == 1 && poll(&p, 1, 2000) == 1 && read(r, &c, 1) == 1);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
