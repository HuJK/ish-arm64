// Vector instructions that saturate and that few programs use, FFmpeg's HEVC decoder among them: SUQADD, USQADD, SQABS,
// SQNEG, SQRSHL, UQRSHL, SQDMLAL and SQDMLSL. Compared with the same in C.
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int bad;
static uint64_t seed = 88172645463325252ull;
static uint64_t next(void) { seed ^= seed << 13, seed ^= seed >> 7, seed ^= seed << 17; return seed; }
static __int128 fit(__int128 v, int bits, int is_signed) {
    __int128 most = is_signed ? ((__int128) 1 << (bits - 1)) - 1 : ((__int128) 1 << bits) - 1, least = is_signed ? -most - 1 : 0;
    return v > most ? most : v < least ? least : v;
}
static __int128 lane(const uint8_t *at, int bytes, int is_signed) {
    uint64_t v = 0;
    memcpy(&v, at, (size_t) bytes);
    if (!is_signed)
        return v;
    return (int64_t) (v << (64 - 8 * bytes)) >> (64 - 8 * bytes);
}
static void compare(const char *name, int op, int bytes, int size, const uint8_t *d, const uint8_t *n, const uint8_t *got) {
    uint8_t want[16] = {0};
    for (int at = 0; at < size; at += bytes) {
        __int128 sn = lane(n + at, bytes, 1), r = op == 0 ? fit(lane(d + at, bytes, 1) + lane(n + at, bytes, 0), 8 * bytes, 1) :
            op == 1 ? fit(lane(d + at, bytes, 0) + sn, 8 * bytes, 0) : fit(op == 3 || sn < 0 ? -sn : sn, 8 * bytes, 1);
        uint64_t v = (uint64_t) r;
        memcpy(want + at, &v, (size_t) bytes);
    }
    if (memcmp(want, got, 16) != 0 && bad++ < 10)
        printf("%s is wrong\n", name);
}
#define ONE(op, insn, T, bytes, size) do { uint8_t got[16]; asm volatile("ldr q0, [%0]\n ldr q1, [%1]\n " insn " v0." T ", v1." T "\n str q0, [%2]" \
    :: "r"(d), "r"(n), "r"(got) : "v0", "v1", "memory"); compare(insn " " T, op, bytes, size, d, n, got); } while (0)
#define ALL(op, insn) do { ONE(op, insn, "8b", 1, 8); ONE(op, insn, "16b", 1, 16); ONE(op, insn, "4h", 2, 8); ONE(op, insn, "8h", 2, 16); \
    ONE(op, insn, "2s", 4, 8); ONE(op, insn, "4s", 4, 16); ONE(op, insn, "2d", 8, 16); } while (0)

// SQRSHL and UQRSHL: the lowest byte of each element of `n` says how far, to the right if it is negative.
static void compare_shift(const char *name, int is_signed, int bytes, int size, const uint8_t *d, const uint8_t *n, const uint8_t *got) {
    uint8_t want[16] = {0};
    int bits = 8 * bytes;
    for (int at = 0; at < size; at += bytes) {
        int by = (int8_t) n[at];
        __int128 v = lane(d + at, bytes, is_signed), r;
        if (by >= 0)
            r = v == 0 ? 0 : by >= bits ? fit(v < 0 ? -((__int128) 1 << 100) : (__int128) 1 << 100, bits, is_signed) : fit(v * ((__int128) 1 << by), bits, is_signed);
        else
            r = -by > bits + 1 ? 0 : (v + ((__int128) 1 << (-by - 1))) >> -by;
        uint64_t low = (uint64_t) r;
        memcpy(want + at, &low, (size_t) bytes);
    }
    if (memcmp(want, got, 16) != 0 && bad++ < 10)
        printf("%s is wrong\n", name);
}
#define SHIFT(sign, insn, T, bytes, size) do { uint8_t got[16]; asm volatile("ldr q0, [%0]\n ldr q1, [%1]\n " insn " v2." T ", v0." T ", v1." T "\n str q2, [%2]" \
    :: "r"(d), "r"(m), "r"(got) : "v0", "v1", "v2", "memory"); compare_shift(insn " " T, sign, bytes, size, (void *) d, (void *) m, got); } while (0)
#define SHIFTS(sign, insn) do { SHIFT(sign, insn, "8b", 1, 8); SHIFT(sign, insn, "16b", 1, 16); SHIFT(sign, insn, "4h", 2, 8); SHIFT(sign, insn, "8h", 2, 16); \
    SHIFT(sign, insn, "2s", 4, 8); SHIFT(sign, insn, "4s", 4, 16); SHIFT(sign, insn, "2d", 8, 16); } while (0)

// SQDMLAL and SQDMLSL: twice the product of the lower (upper) halves, or with one element.
static void compare_long(const char *name, int takes, int bytes, int from, int element, const uint8_t *d, const uint8_t *n, const uint8_t *m, const uint8_t *got) {
    uint8_t want[16];
    for (int i = 0; i < 8 / bytes; i++) {
        __int128 a = lane(n + from + i * bytes, bytes, 1), b = lane(m + (element >= 0 ? element * bytes : from + i * bytes), bytes, 1);
        __int128 product = fit(2 * a * b, 16 * bytes, 1), r = fit(lane(d + 2 * i * bytes, 2 * bytes, 1) + (takes ? -product : product), 16 * bytes, 1);
        uint64_t low = (uint64_t) r;
        memcpy(want + 2 * i * bytes, &low, (size_t) (2 * bytes));
    }
    if (memcmp(want, got, 16) != 0 && bad++ < 10)
        printf("%s is wrong\n", name);
}
#define LONG(takes, insn, D, N, M, bytes, from, element) do { uint8_t got[16]; asm volatile("ldr q0, [%0]\n ldr q1, [%1]\n ldr q2, [%2]\n " insn " v0." D ", v1." N ", v2." M "\n str q0, [%3]" \
    :: "r"(d), "r"(n), "r"(m), "r"(got) : "v0", "v1", "v2", "memory"); compare_long(insn " " D " " M, takes, bytes, from, element, (void *) d, (void *) n, (void *) m, got); } while (0)
#define LONGS(takes, insn) do { LONG(takes, insn, "4s", "4h", "4h", 2, 0, -1); LONG(takes, insn "2", "4s", "8h", "8h", 2, 8, -1); LONG(takes, insn, "2d", "2s", "2s", 4, 0, -1); \
    LONG(takes, insn "2", "2d", "4s", "4s", 4, 8, -1); LONG(takes, insn, "4s", "4h", "h[5]", 2, 0, 5); LONG(takes, insn "2", "4s", "8h", "h[2]", 2, 8, 2); \
    LONG(takes, insn, "2d", "2s", "s[3]", 4, 0, 3); LONG(takes, insn "2", "2d", "4s", "s[1]", 4, 8, 1); } while (0)

int main(void) {
    for (int i = 0; i < 5000; i++) {
        uint64_t d[2] = {next(), next()}, n[2] = {next(), next()};
        if (i % 3 == 0)
            n[0] = 0x8000000080008080ull, d[1] = 0x7fffffff7fff7f7full;
        ALL(0, "suqadd");
        ALL(1, "usqadd");
        ALL(2, "sqabs");
        ALL(3, "sqneg");
        uint64_t m[2] = {next(), next()};
        if (i % 2)
            for (int k = 0; k < 16; k++)     // near distances, both ways
                ((int8_t *) m)[k] = (int8_t) (((int8_t *) m)[k] % 12);
        SHIFTS(1, "sqrshl");
        SHIFTS(0, "uqrshl");
        if (i % 5 == 0)
            m[0] = m[1] = n[0] = n[1] = 0x8000000080008000ull;
        LONGS(0, "sqdmlal");
        LONGS(1, "sqdmlsl");
    }
    printf("%s\n", bad ? "FAIL" : "1 passed, 0 failed");
    return bad != 0;
}
