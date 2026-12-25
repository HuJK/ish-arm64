#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fs/sock.h"
#include "fs/sockrules.h"
#include "kernel/errno.h"

struct rule {
    bool allows;
    int bytes;          // of the address: 4, 16, or 0 for any
    int bits;
    int port;           // 0: any
    uint8_t address[16];
};
static struct rule *rules;
static size_t count;

static bool fits(const struct rule *rule, const uint8_t *address, int bytes, int port) {
    if (rule->port != 0 && rule->port != port)
        return false;
    if (rule->bytes != 0 && rule->bytes != bytes)
        return false;
    for (int bit = 0; bit < rule->bits; bit += 8) {
        int mask = rule->bits - bit >= 8 ? 0xff : 0xff00 >> (rule->bits - bit) & 0xff;
        if ((rule->address[bit / 8] ^ address[bit / 8]) & mask)
            return false;
    }
    return true;
}

static int check(enum sock_policy_op op, int UNUSED(type), struct sockaddr *addr, socklen_t UNUSED(len), int UNUSED(host_fd), uint32_t UNUSED(mark)) {
    if (op == SOCK_POLICY_BIND) // that is this side; who comes is asked about then
        return 0;
    const uint8_t *address;
    int bytes, port;
    if (addr->sa_family == AF_INET) {
        const struct sockaddr_in *in = (const struct sockaddr_in *) addr;
        address = (const uint8_t *) &in->sin_addr;
        bytes = 4;
        port = ntohs(in->sin_port);
    } else {
        const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *) addr;
        address = (const uint8_t *) &in6->sin6_addr;
        bytes = 16;
        port = ntohs(in6->sin6_port);
        if (IN6_IS_ADDR_V4MAPPED(&in6->sin6_addr)) {
            address += 12;
            bytes = 4;
        }
    }
    for (size_t i = 0; i < count; i++) {
        if (fits(&rules[i], address, bytes, port))
            return rules[i].allows ? 0 : op == SOCK_POLICY_SEND ? _EPERM : _ECONNREFUSED;
    }
    return 0;
}

static bool number(const char **p, int most, int *out) {
    char *end;
    long value = strtol(*p, &end, 10);
    if (end == *p || **p < '0' || **p > '9' || value > most)
        return false;
    *p = end;
    *out = (int) value;
    return true;
}

static bool read_rule(const char **p, struct rule *rule) {
    *rule = (struct rule) {.allows = **p == '+'};
    if (**p != '+' && **p != '-')
        return false;
    (*p)++;
    if (**p == '*') {
        (*p)++;
    } else {
        bool in6 = **p == '[';
        *p += in6;
        char text[64];
        size_t length = strcspn(*p, in6 ? "]" : "/:,");
        if (length >= sizeof(text) || (in6 && (*p)[length] != ']'))
            return false;
        memcpy(text, *p, length);
        text[length] = '\0';
        *p += length + in6;
        if (inet_pton(in6 ? AF_INET6 : AF_INET, text, rule->address) != 1)
            return false;
        rule->bytes = in6 ? 16 : 4;
        rule->bits = rule->bytes * 8;
        if (**p == '/') {
            (*p)++;
            if (!number(p, rule->bits, &rule->bits))
                return false;
        }
    }
    if (**p == ':') {
        (*p)++;
        if (!number(p, 65535, &rule->port))
            return false;
    }
    return **p == ',' || **p == '\0';
}

int sock_rules_set(const char *text, const char **wrong) {
    for (const char *p = text; *p != '\0'; p += *p == ',') {
        *wrong = p;
        struct rule rule, *more = realloc(rules, (count + 1) * sizeof(*rules));
        if (more == NULL)
            return _ENOMEM;
        rules = more;
        if (!read_rule(&p, &rule))
            return _EINVAL;
        rules[count++] = rule;
    }
    sock_policy_hook = check;
    return 0;
}
