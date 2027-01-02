/* OS bench: the CPU work that RE0 (Wii) spends most of its time in, without hardware.
 *
 * - tiny non-inlined calls around short critical sections, as OSDisableInterrupts /
 *   OSRestoreInterrupts (mfmsr, rlwinm, mtmsr, blr) in the SDK's thread queues,
 *   alarms and mutexes: bl, blr, mfmsr/mtmsr and many stw/lwz of list links;
 * - quantized paired-single stores and loads (GQR1: s16, scale 6), as vertex and
 *   animation data compression: psq_st/psq_l with integer types, ps_add;
 * - structure updates: stores of several fields per object.
 *
 * Writes progress marks, then the checksum, then 0x600D. Run by test_jit.cpp
 * (jit_os_bench_program): the JIT must give the interpreter's log; the time per
 * guest instruction of each mode is printed.
 */
#include "common.h"

#ifndef ROUNDS
#define ROUNDS 1000
#endif
#define THREADS 64
#define QN 512

static uint32_t __attribute__((noinline)) os_disable(void) {
    uint32_t m, t;
    __asm__ volatile("mfmsr %0\n rlwinm %1,%0,0,17,15\n mtmsr %1\n rlwinm %0,%0,17,31,31" : "=&r"(m), "=&r"(t));
    return m;
}

static void __attribute__((noinline)) os_restore(uint32_t level) {
    uint32_t m;
    __asm__ volatile("mfmsr %0\n cmpwi %1,0\n beq 1f\n ori %0,%0,0x8000\n b 2f\n1: rlwinm %0,%0,0,17,15\n2: mtmsr %0"
                     : "=&r"(m) : "r"(level) : "cr0");
}

struct thr { struct thr *next, *prev; uint32_t prio, state, ticks, pad[3]; };
static struct thr thrs[THREADS] __attribute__((aligned(4096))); /* data away from the code page */
static struct thr *head;

static void __attribute__((noinline)) enqueue(struct thr *t) {
    const uint32_t l = os_disable();
    struct thr *p = head, *prev = 0;
    while (p != 0 && p->prio <= t->prio) { prev = p; p = p->next; }
    t->next = p;
    t->prev = prev;
    if (p != 0) p->prev = t;
    if (prev != 0) prev->next = t; else head = t;
    t->state = 1;
    os_restore(l);
}

static struct thr *__attribute__((noinline)) dequeue(void) {
    const uint32_t l = os_disable();
    struct thr *t = head;
    if (t != 0) {
        head = t->next;
        if (head != 0) head->prev = 0;
        t->next = t->prev = 0;
        t->state = 2;
        ++t->ticks;
    }
    os_restore(l);
    return t;
}

static float src[QN] __attribute__((aligned(32)));
static int16_t packed[QN] __attribute__((aligned(32)));
static float acc[2] __attribute__((aligned(32)));

static void setup_paired(void) {
    uint32_t hid2;
    __asm__ volatile("mfspr %0,920" : "=r"(hid2));
    hid2 |= 0xA0000000u; /* LSQE, PSE */
    __asm__ volatile("mtspr 920,%0\n isync" ::"r"(hid2));
    const uint32_t gqr0 = 0, gqr1 = 0x06070607u; /* GQR0 floats; GQR1 s16, scale 6 */
    __asm__ volatile("mtspr 912,%0\n mtspr 913,%1\n isync" ::"r"(gqr0), "r"(gqr1));
}

/* pack pairs of floats as s16 and add them back, as a game's animation decode */
static void quant_block(const float *s, int16_t *d, float *a, uint32_t pairs) {
    register const float *r3 __asm__("r3") = s;
    register int16_t *r4 __asm__("r4") = d;
    register float *r5 __asm__("r5") = a;
    register uint32_t r6 __asm__("r6") = pairs;
    __asm__ volatile(
        "mtctr 6\n"
        ".long 0xE0450000\n" /* psq_l  f2,0(r5),0,0 */
        "1:\n"
        ".long 0xE0030000\n" /* psq_l  f0,0(r3),0,0 */
        ".long 0xF0041000\n" /* psq_st f0,0(r4),0,1 */
        ".long 0xE0241000\n" /* psq_l  f1,0(r4),0,1 */
        ".long 0x1042082A\n" /* ps_add f2,f2,f1 */
        "addi 3,3,8\n"
        "addi 4,4,4\n"
        "bdnz 1b\n"
        ".long 0xF0450000\n" /* psq_st f2,0(r5),0,0 */
        : "+r"(r3), "+r"(r4), "+r"(r6)
        : "r"(r5)
        : "memory", "ctr", "fr0", "fr1", "fr2");
}

static uint32_t rng = 777u;
static uint32_t next_rand(void) { rng = rng * 1103515245u + 12345u; return rng >> 8; }
static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

int program_main(void) {
    setup_paired();
    for (uint32_t i = 0; i < QN; ++i) src[i] = (float)(next_rand() & 2047u) * 0.015625f - 16.0f;
    for (uint32_t i = 0; i < THREADS; ++i) { thrs[i].prio = next_rand() % 32u; enqueue(&thrs[i]); }
    uint32_t sum = 0;
    for (uint32_t r = 0; r < ROUNDS; ++r) {
        orca_emit(0xE2000000u | r);
        for (uint32_t k = 0; k < 4 * THREADS; ++k) {
            struct thr *t = dequeue();
            t->prio = (t->prio + t->ticks + k) % 32u;
            enqueue(t);
        }
        /* short critical sections, as the SDK's alarm, thread and queue calls */
        for (uint32_t k = 0; k < 256; ++k) {
            const uint32_t l = os_disable();
            thrs[k & (THREADS - 1)].ticks += k;
            os_restore(l);
        }
        acc[0] = acc[1] = 0.0f;
        quant_block(src, packed, acc, QN / 2);
        sum = sum * 33u + f2u(acc[0]) + f2u(acc[1]) + (uint32_t)packed[r % QN];
        for (struct thr *p = head; p != 0; p = p->next) sum = sum * 7u + p->prio;
    }
    orca_emit(ROUNDS);
    orca_emit(sum);
    orca_emit(0x600Du);
    return 0;
}
