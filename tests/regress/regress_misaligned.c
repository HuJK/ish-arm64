// Atomics that are not aligned: within 16 bytes they work (or raise SIGBUS, on processors without FEAT_LSE2), across they
// raise SIGBUS with BUS_ADRALN, in the program that did it and nowhere else. In plain memory and in a mapped file.
// Passes on hardware; prints one line per check and "N passed, M failed".
#define _GNU_SOURCE
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *where, const char *what, int ok) {
    printf("%-6s %-52s %s\n", where, what, ok ? "ok" : "FAIL");
    fflush(stdout);
    ok ? passed++ : failed++;
}
static sigjmp_buf back;
static volatile int code;
static void *volatile where_at;
static void on_bus(int sig, siginfo_t *info, void *context) { (void) sig, (void) context; code = info->si_code; where_at = info->si_addr; siglongjmp(back, 1); }

#define LSE ".arch armv8.1-a+lse\n"
static uint64_t add(void *p, uint64_t v) { uint64_t old; asm volatile(LSE "ldaddal %2, %0, [%1]" : "=r"(old) : "r"(p), "r"(v) : "memory"); return old; }
static uint32_t smax(void *p, uint32_t v) { uint32_t old; asm volatile(LSE "ldsmaxal %w2, %w0, [%1]" : "=r"(old) : "r"(p), "r"(v) : "memory"); return old; }
static uint64_t cas(void *p, uint64_t e, uint64_t d) { asm volatile(LSE "casal %0, %2, [%1]" : "+r"(e) : "r"(p), "r"(d) : "memory"); return e; }
static uint16_t swp(void *p, uint16_t v) { uint32_t old; asm volatile(LSE "swpalh %w2, %w0, [%1]" : "=r"(old) : "r"(p), "r"(v) : "memory"); return old; }
static int exclusive(void *p) { uint64_t t; uint32_t f; asm volatile("1: ldaxr %0, [%2]\n add %0, %0, #1\n stlxr %w1, %0, [%2]\n cbnz %w1, 1b" : "=&r"(t), "=&r"(f) : "r"(p) : "memory"); return 0; }

static char *shared;
static void *adder(void *at) { for (int i = 0; i < 20000; i++) add(at, 1); return NULL; }

static void in(const char *where, char *m) {
    uint64_t v;
    if (sigsetjmp(back, 1) == 0) {
        memset(m, 0, 64);
        v = 41; memcpy(m + 3, &v, 8); m[2] = 'x'; m[11] = 'y';
        int ok = add(m + 3, 1) == 41;
        memcpy(&v, m + 3, 8);
        check(where, "add, not aligned, within 16 bytes", ok && v == 42 && m[2] == 'x' && m[11] == 'y');
        ok = cas(m + 3, 7, 9) == 42; memcpy(&v, m + 3, 8); ok &= v == 42;
        ok &= cas(m + 3, 42, 9) == 42; memcpy(&v, m + 3, 8); ok &= v == 9;
        check(where, "compare and swap", ok && m[2] == 'x' && m[11] == 'y');
        int32_t w = -5; memcpy(m + 17, &w, 4);
        ok = (int32_t) smax(m + 17, (uint32_t) -9) == -5; memcpy(&w, m + 17, 4); ok &= w == -5;
        ok &= (int32_t) smax(m + 17, 3) == -5; memcpy(&w, m + 17, 4); ok &= w == 3;
        check(where, "signed maximum", ok);
        m[33] = 1; m[34] = 2;
        check(where, "swap of two bytes", swp(m + 33, 0x0403) == 0x0201 && m[33] == 3 && m[34] == 4 && m[32] == 0 && m[35] == 0);
        memset(m + 48, 0, 16);
        pthread_t t[4];
        for (int i = 0; i < 4; i++) pthread_create(&t[i], NULL, adder, m + 48 + (i & 1 ? 8 : 0) + (i & 1 ? 0 : 0));
        for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
        uint64_t a, b; memcpy(&a, m + 48, 8); memcpy(&b, m + 56, 8);
        check(where, "aligned ones next to them stay right", a == 40000 && b == 40000);
    } else {
        check(where, "refused within 16 bytes (no FEAT_LSE2)", code == BUS_ADRALN);
    }
    struct { const char *what; int kind, at; } wrong[] = {{"add across 16 bytes: SIGBUS", 0, 12}, {"compare and swap across", 1, 28}, {"exclusive pair, not aligned", 2, 12}};
    for (int i = 0; i < 3; i++) {
        code = 0; where_at = NULL;
        m[wrong[i].at + 1] = 77;
        if (sigsetjmp(back, 1) == 0) {
            wrong[i].kind == 0 ? (void) add(m + wrong[i].at, 1) : wrong[i].kind == 1 ? (void) cas(m + wrong[i].at, 1, 2) : (void) exclusive(m + wrong[i].at);
            check(where, wrong[i].what, 0);
        } else {
            check(where, wrong[i].what, code == BUS_ADRALN && where_at == m + wrong[i].at && m[wrong[i].at + 1] == 77);
        }
    }
    // Without a handler the program ends, alone.
    pid_t pid = fork();
    if (pid == 0) { signal(SIGBUS, SIG_DFL); add(m + 12, 1); _exit(0); }
    int status; waitpid(pid, &status, 0);
    check(where, "a program without a handler ends", WIFSIGNALED(status) && WTERMSIG(status) == SIGBUS);
}

int main(void) {
    struct sigaction a = {.sa_sigaction = on_bus, .sa_flags = SA_SIGINFO};
    sigaction(SIGBUS, &a, NULL);
    in("memory", mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    char name[] = "/tmp/misaligned.XXXXXX";
    int fd = mkstemp(name); unlink(name); ftruncate(fd, 200000);
    shared = mmap(NULL, 200000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    in("file", shared);
    char byte; pwrite(fd, "Q", 1, 100); pread(fd, &byte, 1, 100);
    check("file", "the mapping is still the file's", shared[100] == 'Q' && byte == 'Q');
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
