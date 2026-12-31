/* CPU bench: the kinds of work a game's CPU does each frame, without the hardware.
 *
 * - paired-single matrix x vector transforms, as libogc's guVecMultiply / the SDK's
 *   PSMTXMultVec (psq_l, ps_mul, ps_madd, ps_sum0, psq_st);
 * - scalar float physics over an array of particles (fmadds, fsubs, fcmpu, branches);
 * - integer work: a linked list walk, a switch on object types, calls through function
 *   pointers, small copies.
 *
 * Writes progress marks, then the checksum, then 0x600D. Run by test_jit.cpp
 * (jit_cpu_bench_program) with the interpreter and the JIT; the JIT must give the same
 * log. Its time per guest instruction is the number to bring down.
 */
#include "common.h"

#define VERTS 1024
#define PARTS 512
#define NODES 256
#ifndef ROUNDS
#define ROUNDS 240 /* cpu_bench_short (the sanitizer builds) is built with -DROUNDS=8 */
#endif

static float matrix[12] __attribute__((aligned(32)));
static float in_v[VERTS * 3] __attribute__((aligned(32)));
static float out_v[VERTS * 3] __attribute__((aligned(32)));

struct particle { float x, y, vx, vy; };
static struct particle parts[PARTS];

struct node { struct node *next; uint32_t type; uint32_t value; uint32_t pad; };
static struct node nodes[NODES];

static uint32_t rng = 12345u;
static uint32_t next_rand(void) { rng = rng * 1103515245u + 12345u; return rng >> 8; }

static void setup_paired(void) {
    uint32_t hid2;
    __asm__ volatile("mfspr %0,920" : "=r"(hid2));
    hid2 |= 0xA0000000u; /* LSQE, PSE */
    __asm__ volatile("mtspr 920,%0\n isync" ::"r"(hid2));
    uint32_t zero = 0;
    __asm__ volatile("mtspr 912,%0\n isync" ::"r"(zero)); /* GQR0: floats */
}

/* out = matrix x (v.x, v.y, v.z, 1), as PSMTXMultVec */
static void mult_vec(const float *m, const float *v, float *o) {
    register const float *r3 __asm__("r3") = m;
    register const float *r4 __asm__("r4") = v;
    register float *r5 __asm__("r5") = o;
    __asm__ volatile(
        ".long 0xE0040000\n" /* psq_l   f0,0(r4),0,0 */
        ".long 0xE0430000\n" /* psq_l   f2,0(r3),0,0 */
        ".long 0xE0248008\n" /* psq_l   f1,8(r4),1,0 */
        ".long 0x10820032\n" /* ps_mul  f4,f2,f0 */
        ".long 0xE0630008\n" /* psq_l   f3,8(r3),0,0 */
        ".long 0x10A3207A\n" /* ps_madd f5,f3,f1,f4 */
        ".long 0xE1030010\n" /* psq_l   f8,16(r3),0,0 */
        ".long 0x10C52994\n" /* ps_sum0 f6,f5,f6,f5 */
        ".long 0xE1230018\n" /* psq_l   f9,24(r3),0,0 */
        ".long 0x11480032\n" /* ps_mul  f10,f8,f0 */
        ".long 0xF0C58000\n" /* psq_st  f6,0(r5),1,0 */
        ".long 0x1169507A\n" /* ps_madd f11,f9,f1,f10 */
        ".long 0xE0430020\n" /* psq_l   f2,32(r3),0,0 */
        ".long 0x118B5B14\n" /* ps_sum0 f12,f11,f12,f11 */
        ".long 0xE0630028\n" /* psq_l   f3,40(r3),0,0 */
        ".long 0x10820032\n" /* ps_mul  f4,f2,f0 */
        ".long 0xF1858004\n" /* psq_st  f12,4(r5),1,0 */
        ".long 0x10A3207A\n" /* ps_madd f5,f3,f1,f4 */
        ".long 0x10C52994\n" /* ps_sum0 f6,f5,f6,f5 */
        ".long 0xF0C58008\n" /* psq_st  f6,8(r5),1,0 */
        :
        : "r"(r3), "r"(r4), "r"(r5)
        : "memory", "fr0", "fr1", "fr2", "fr3", "fr4", "fr5", "fr6", "fr8", "fr9", "fr10", "fr11", "fr12");
}

static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

static uint32_t transform(uint32_t round) {
    float a = 0.01f * (float)(round + 1);
    matrix[0] = 1.0f - a; matrix[1] = a;        matrix[2] = 0.5f * a;  matrix[3] = 3.0f;
    matrix[4] = -a;       matrix[5] = 1.0f - a; matrix[6] = 0.25f;     matrix[7] = -2.0f;
    matrix[8] = 0.125f;   matrix[9] = -0.5f * a; matrix[10] = 1.0f;    matrix[11] = 1.5f;
    for (uint32_t i = 0; i < VERTS; ++i) mult_vec(matrix, &in_v[3 * i], &out_v[3 * i]);
    uint32_t h = 0;
    for (uint32_t i = 0; i < VERTS * 3; i += 7) h = h * 31u + f2u(out_v[i]);
    return h;
}

static uint32_t physics(void) {
    const float dt = 1.0f / 60.0f, g = -9.8f;
    uint32_t bounces = 0;
    for (uint32_t i = 0; i < PARTS; ++i) {
        struct particle *p = &parts[i];
        p->vy += g * dt;
        p->x += p->vx * dt;
        p->y += p->vy * dt;
        if (p->y < 0.0f) { p->y = -p->y; p->vy = -p->vy * 0.8f; ++bounces; }
        if (p->x < 0.0f || p->x > 100.0f) p->vx = -p->vx;
        float d = p->x * p->x + p->y * p->y;
        if (d > 10000.0f) { p->x *= 0.5f; p->y *= 0.5f; }
    }
    return bounces;
}

typedef uint32_t (*handler)(uint32_t);
static uint32_t h_add(uint32_t v) { return v + 7u; }
static uint32_t h_mul(uint32_t v) { return v * 3u + 1u; }
static uint32_t h_rot(uint32_t v) { return (v << 5) | (v >> 27); }
static uint32_t h_xor(uint32_t v) { return v ^ 0x5A5A5A5Au; }
static const handler handlers[4] = {h_add, h_mul, h_rot, h_xor};

static uint32_t objects(void) {
    uint32_t acc = 0;
    for (struct node *n = &nodes[0]; n != 0; n = n->next) {
        switch (n->type) {
        case 0: acc += n->value; break;
        case 1: acc ^= n->value << 3; break;
        case 2: acc = acc * 5u + n->value; break;
        case 3: acc -= n->value >> 2; break;
        default: acc = handlers[n->type & 3u](acc); break;
        }
        n->value = handlers[n->value & 3u](n->value);
    }
    struct node tmp;
    for (uint32_t i = 0; i + 1 < NODES; i += 2) { memcpy(&tmp, &nodes[i].value, 8); memcpy(&nodes[i + 1].value, &tmp, 8); }
    return acc;
}

int program_main(void) {
    setup_paired();
    for (uint32_t i = 0; i < VERTS * 3; ++i) in_v[i] = (float)(next_rand() & 1023u) * 0.0625f - 32.0f;
    for (uint32_t i = 0; i < PARTS; ++i) {
        parts[i].x = (float)(next_rand() % 100u);
        parts[i].y = (float)(next_rand() % 50u);
        parts[i].vx = (float)(next_rand() % 21u) - 10.0f;
        parts[i].vy = (float)(next_rand() % 21u) - 5.0f;
    }
    for (uint32_t i = 0; i < NODES; ++i) {
        nodes[i].next = i + 1 < NODES ? &nodes[i + 1] : 0;
        nodes[i].type = next_rand() % 6u;
        nodes[i].value = next_rand();
    }
    uint32_t sum = 0;
    for (uint32_t r = 0; r < ROUNDS; ++r) {
        orca_emit(0xE1000000u | r);
        sum = sum * 33u + transform(r);
        sum = sum * 33u + physics();
        sum = sum * 33u + objects();
    }
    orca_emit(ROUNDS);
    orca_emit(sum);
    orca_emit(0x600Du);
    return 0;
}
