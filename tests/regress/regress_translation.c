// What an engine that translates code has to get right: code that changes, code that is replaced at the
// same address, atomics between threads, where a fault is reported, accesses across pages.
// Passes on hardware; prints one line per check and "N passed, M failed".
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int ok) {
    printf("%-52s %s\n", what, ok ? "ok" : "FAIL");
    fflush(stdout);
    ok ? passed++ : failed++;
}
typedef int (*fn)(void);
static void *pages(int n, int prot) {
    void *p = mmap(NULL, n * 4096, prot, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) { perror("mmap"); exit(2); }
    return p;
}
static void put(uint32_t *code, int value) {   // mov w0, #value; ret
    code[0] = 0x52800000 | (value & 0xffff) << 5;
    code[1] = 0xd65f03c0;
    __builtin___clear_cache((char *) code, (char *) (code + 2));
}

static void self_modifying(void) {
    uint32_t *code = pages(1, PROT_READ | PROT_WRITE | PROT_EXEC);
    int ok = 1;
    for (int i = 0; i < 3000; i++) { put(code, i); ok &= ((fn) code)() == i; }
    check("code rewritten in place 3000 times", ok);
    // Data next to code in the page: writing it must not lose the code, nor the write
    volatile uint32_t *data = code + 512;
    put(code, 7);
    for (int i = 0; i < 3000; i++) { *data = i; ok &= ((fn) code)() == 7 && *data == (uint32_t) i; }
    check("data written in a page that holds code", ok);
}

static void replaced(void) {
    char a[] = "/tmp/codeA.XXXXXX", b[] = "/tmp/codeB.XXXXXX";
    int fa = mkstemp(a), fb = mkstemp(b);
    uint32_t page[1024] = {0x52800000 | 11 << 5, 0xd65f03c0};
    write(fa, page, 4096); page[0] = 0x52800000 | 22 << 5; write(fb, page, 4096);
    unlink(a); unlink(b);
    void *at = pages(1, PROT_NONE);
    int ok = 1;
    for (int i = 0; i < 50; i++) {
        ok &= mmap(at, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_FIXED, fa, 0) == at && ((fn) at)() == 11;
        ok &= mmap(at, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_FIXED, fb, 0) == at && ((fn) at)() == 22;
    }
    check("another file mapped over code", ok);
    munmap(at, 4096);
    mmap(at, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    put(at, 33);
    ok = ((fn) at)() == 33;
    for (int i = 0; i < 20; i++) {
        pid_t pid = fork();
        if (pid == 0) { int w = ((fn) at)() == 33; put(at, 40 + i); _exit(w && ((fn) at)() == 40 + i ? 0 : 1); }
        int st; waitpid(pid, &st, 0); ok &= st == 0 && ((fn) at)() == 33;
    }
    check("children change their copy of the code", ok);
}

#define THREADS 4
#define ROUNDS 100000
static uint64_t llsc, lse; static uint8_t bytes[8]; static __uint128_t pair __attribute__((aligned(16)));
static void *adder(void *arg) {
    int me = (int) (intptr_t) arg;
    for (int i = 0; i < ROUNDS; i++) {
        uint64_t t; uint32_t f;
        asm volatile("1: ldxr %0, %2; add %0, %0, #1; stxr %w1, %0, %2; cbnz %w1, 1b" : "=&r"(t), "=&r"(f), "+Q"(llsc));
        asm volatile(".arch armv8.1-a+lse\n ldadd %1, %0, %2" : "=r"(t) : "r"(1ul), "Q"(lse) : "memory");
        asm volatile(".arch armv8.1-a+lse\n ldaddb %w1, %w0, %2" : "=r"(t) : "r"(1), "Q"(bytes[me]) : "memory");
        if (i % 8 == 0) {
            uint64_t lo, hi;
            asm volatile("1: ldaxp %0, %1, %3; adds %0, %0, #1; adc %1, %1, xzr; stlxp %w2, %0, %1, %3; cbnz %w2, 1b"
                         : "=&r"(lo), "=&r"(hi), "=&r"(f), "+Q"(pair) :: "cc");
        }
    }
    return NULL;
}
static void atomics(void) {
    pthread_t t[THREADS];
    pair = ~0ull;
    for (int i = 0; i < THREADS; i++) pthread_create(&t[i], NULL, adder, (void *) (intptr_t) i);
    for (int i = 0; i < THREADS; i++) pthread_join(t[i], NULL);
    check("ldxr/stxr between threads", llsc == THREADS * ROUNDS);
    check("ldadd between threads", lse == THREADS * ROUNDS);
    int ok = 1; for (int i = 0; i < THREADS; i++) ok &= bytes[i] == (uint8_t) ROUNDS;
    check("ldaddb on neighbouring bytes", ok);
    check("ldaxp/stlxp between threads", pair == (__uint128_t) ~0ull + THREADS * (ROUNDS / 8));
    const uint64_t *ro = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); uint64_t v = 1;
    asm volatile("ldar %0, %1" : "=r"(v) : "Q"(*ro));
    check("ldar of a read-only page", v == 0);
}

static volatile uint64_t f_pc, f_addr, f_x9, f_x10, f_sp; static volatile int f_count;
static void on_segv(int sig, siginfo_t *si, void *uc_) {
    ucontext_t *uc = uc_; (void) sig;
    f_pc = uc->uc_mcontext.pc; f_addr = (uint64_t) si->si_addr; f_x9 = uc->uc_mcontext.regs[9]; f_x10 = uc->uc_mcontext.regs[10];
    f_sp = uc->uc_mcontext.sp; f_count++;
    uc->uc_mcontext.regs[11] = 77;
    uc->uc_mcontext.pc += 4;
}
static void faults(void) {
    struct sigaction sa = {.sa_sigaction = on_segv, .sa_flags = SA_SIGINFO}; sigaction(SIGSEGV, &sa, NULL);
    char *hole = pages(2, PROT_NONE); uint64_t pc, r11, r9, sp;
    // x9 is set twice around the access: the handler has to see the first value, and the code goes on after it
    asm volatile("mov x9, #1; mov x9, #2; mov x10, #5; mov x11, #0; mov x12, sp; adr %0, 1f; mov %3, x12\n"
                 "1: ldr x11, [%4, #8]; add x9, x9, #40; mov x10, #6; mov %1, x11; mov %2, x9"
                 : "=&r"(pc), "=&r"(r11), "=&r"(r9), "=&r"(sp) : "r"(hole) : "x9", "x10", "x11", "x12", "memory");
    check("a load's fault: pc and address", f_count == 1 && f_pc == pc && f_addr == (uint64_t) hole + 8);
    check("a load's fault: registers before it, none after", f_x9 == 2 && f_x10 == 5 && f_sp == sp);
    check("the handler's registers and pc are used", r11 == 77 && r9 == 42);
    // A store across two pages of which the second cannot be written changes neither
    char *two = pages(2, PROT_READ | PROT_WRITE); memset(two, 1, 8192); mprotect(two + 4096, 4096, PROT_READ);
    f_count = 0; asm volatile("str %0, [%1]" :: "r"(0x2222222222222222ul), "r"(two + 4092) : "memory");
    check("a store into a read-only page across the border", f_count == 1 && f_addr == (uint64_t) two + 4096 && two[4096] == 1);
    mprotect(two, 8192, PROT_READ | PROT_WRITE); uint64_t v = 0x1122334455667788, w = 0; memcpy(two + 4093, &v, 8);
    asm volatile("ldr %0, [%1]" : "=r"(w) : "r"(two + 4093)); check("a load across the border", w == v);
    asm volatile("str %0, [%1]" :: "r"(~v), "r"(two + 4091) : "memory"); memcpy(&w, two + 4091, 8); check("a store across the border", w == ~v);
    uint64_t *tagged = (uint64_t *) ((uint64_t) two | 0xab00000000000000); *(volatile uint64_t *) tagged = 5; w = 0;
    asm volatile(".arch armv8.1-a+lse\n ldadd %1, %0, [%2]" : "=r"(w) : "r"(3ul), "r"(tagged) : "memory");
    check("the top byte of an address is ignored", w == 5 && *(uint64_t *) two == 8);
    munmap(two, 4096); f_count = 0; asm volatile("ldr x11, [%0]" :: "r"(two) : "x11", "memory"); check("a load after munmap", f_count == 1);
    // Go and Java look for a nil pointer with a load that nothing uses
    char *none = pages(1, PROT_NONE);
    f_count = 0; asm volatile("ldrb w11, [%0]\n mov w11, #1" :: "r"(none) : "x11", "memory"); check("a load whose value is not used", f_count == 1);
    f_count = 0; asm volatile("ldr xzr, [%0]" :: "r"(none) : "memory"); check("a load into the zero register", f_count == 1);
}

static volatile int stop; static uint32_t *shared_code;
static void *runner(void *bad) { while (!stop) { int v = ((fn) shared_code)(); if (v < 0 || v > 500) *(int *) bad = 1; } return NULL; }
static void other_thread(void) {
    shared_code = pages(1, PROT_READ | PROT_WRITE | PROT_EXEC); put(shared_code, 0);
    pthread_t t; int bad = 0; pthread_create(&t, NULL, runner, &bad);
    for (int i = 1; i <= 500; i++) { put(shared_code, i); usleep(20); }
    int seen = 0; for (int i = 0; i < 200 && !seen; i++) { usleep(1000); seen = ((fn) shared_code)() == 500; }
    stop = 1; pthread_join(t, NULL);
    check("code rewritten while another thread runs it", seen && !bad);
}

int main(void) {
    self_modifying(); replaced(); atomics(); faults(); other_thread();
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
