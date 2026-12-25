// The ARM64 -> host translator (deps/dynarmic) behind a C interface. dyn.cpp knows dynarmic and
// nothing of ish; engine.c knows ish and nothing of dynarmic.
#ifndef DYNARMIC_DYN_H
#define DYNARMIC_DYN_H
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// The table of host addresses covers this many bits of guest address; accesses past it are slow.
#define DYN_TABLE_BITS 39
#define DYN_TABLE_PAGES (1ull << (DYN_TABLE_BITS - 12))
// One entry per guest page: host address minus guest address for reads [0] and writes [1], 0 to ask.
typedef uint64_t dyn_entry[2];

enum dyn_reason {
    DYN_QUANTUM,        // the ticks are used up, or translations were dropped: run again
    DYN_SVC,            // pc is after the svc
    DYN_FAULT,          // addr, write; pc is the instruction's
    DYN_FETCH_FAULT,    // addr == pc
    DYN_UNDEFINED,      // pc is the instruction's
    DYN_BREAKPOINT,     // likewise
};
struct dyn_stop {
    enum dyn_reason reason;
    uint64_t addr;
    bool write;
};

// What the translator asks of its owner. Called on the thread that is in dyn_run.
struct dyn_host {
    // The host address of the guest page at `page` (page aligned), or NULL.
    void *(*translate)(void *owner, uint64_t page, bool write);
    // Code of this page is about to be read for translation.
    void (*code_page)(void *owner, uint64_t page);
    // IC IVAU: the guest changed the code around addr.
    void (*code_changed)(void *owner, uint64_t addr);
};

struct dyn_regs {
    uint64_t *x;        // x0..x30
    uint64_t *sp, *pc;
    void *v;            // 32 x 128 bits
    uint64_t *tls;
    uint32_t *nzcv, *fpcr, *fpsr;
};

struct dyn_cpu;
struct dyn_cpu *dyn_new(const struct dyn_host *host);
void dyn_free(struct dyn_cpu *cpu);
// Moves to another address space. The translations stay: the caller invalidates what is different there.
void dyn_bind(struct dyn_cpu *cpu, void *owner, dyn_entry *table);
void dyn_load(struct dyn_cpu *cpu, const struct dyn_regs *regs);
void dyn_store(struct dyn_cpu *cpu, const struct dyn_regs *regs);
void dyn_clear_exclusive(struct dyn_cpu *cpu);
// Guest instructions read for translation so far (statistics)
uint64_t dyn_fetches(const struct dyn_cpu *cpu);
void dyn_run(struct dyn_cpu *cpu, uint64_t ticks, struct dyn_stop *stop);
// Forgets the translations of a range of guest addresses. Any thread.
void dyn_invalidate(struct dyn_cpu *cpu, uint64_t addr, uint64_t size);

#ifdef __cplusplus
}
#endif
#endif
