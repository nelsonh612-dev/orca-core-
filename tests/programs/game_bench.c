/* A game-like workload for measuring the emulator without a commercial game.
 * Every frame, like a game's main loop:
 *   - updates 512 objects (float physics, integer state, branches, small calls),
 *   - runs a bytecode "script" interpreter (integer work, a jump table),
 *   - draws 96 coloured quads through the real FIFO,
 *   - copies a 64x64 corner of the EFB to a texture in RAM (RGBA8) and draws a
 *     quad textured with that copy right away (as games do for effects),
 *   - copies the frame to one of two XFBs with a clear, waits for draw done,
 *     points the VI at it and polls the VI beam for the next field.
 * After FRAMES frames it emits a checksum of the object state and the frame count
 * (orca_bench compares them between the interpreter and the JIT) and exits. */
#include "common.h"

#define REG16(a) (*(volatile uint16_t *)(a))
#define REG32(a) (*(volatile uint32_t *)(a))
#define GP8 (*(volatile uint8_t *)0xCC008000u)
#define GP16 (*(volatile uint16_t *)0xCC008000u)
#define GP32 (*(volatile uint32_t *)0xCC008000u)
#define PI_INTSR REG32(0xCC003000u)
#define CP_CTRL REG16(0xCC000002u)
#define PE_CTRL REG16(0xCC00100Au)
#define VI_VCOUNT REG16(0xCC00202Cu)
#define CAUSE_PE_FINISH 0x400u
#define XFB0 0x00400000u
#define XFB1 0x00500000u
#ifdef ORCA_WII
/* Wii (game_bench_wii.c): textures, copies and game data in MEM2, as Wii games keep
 * them; no ARAM, so textures come in by CPU copies flushed from the cache */
#define TEX_ADDR 0x10600000u
#define TEX2_ADDR 0x10610000u
#else
#define TEX_ADDR 0x00600000u
#define TEX2_ADDR 0x00610000u
#endif
#define DSP_CSR REG16(0xCC00500Au)
/* frames to run: the word at 0x80002F00 when the harness put one there, else 32 */
#define FRAMES_WORD (*(volatile uint32_t *)0x80002F00u)

static uint8_t fifo[16384] __attribute__((aligned(32)));
#ifdef ORCA_WII
#define pattern ((uint32_t *)0x90200000u) /* MEM2, cached */
#define PATTERN_BYTES (64u * 64u * 4u)
#else
static uint32_t pattern[64 * 64] __attribute__((aligned(32))); /* a 64x64 RGBA8 texture in tile order */
#define PATTERN_BYTES ((uint32_t)sizeof pattern)
#endif
static uint32_t gp_count;

static void cp_reg32(uint32_t off, uint32_t v) {
    REG16(0xCC000000u + off) = (uint16_t)v;
    REG16(0xCC000002u + off) = (uint16_t)(v >> 16);
}
static void w8(uint32_t v) { GP8 = (uint8_t)v; gp_count += 1; }
static void w16(uint32_t v) { GP16 = (uint16_t)v; gp_count += 2; }
static void w32(uint32_t v) { GP32 = v; gp_count += 4; }
static void wf(float f) { uint32_t b; memcpy(&b, &f, 4); w32(b); }
static void bp(uint32_t reg, uint32_t v) { w8(0x61); w32((reg << 24) | (v & 0xFFFFFFu)); }
static void cp(uint32_t reg, uint32_t v) { w8(0x08); w8(reg); w32(v); }
static void xf(uint32_t addr, uint32_t v) { w8(0x10); w32(addr); w32(v); }
static void xff(uint32_t addr, const float *v, uint32_t n) {
    w8(0x10); w32(((n - 1u) << 16) | addr);
    for (uint32_t i = 0; i < n; ++i) wf(v[i]);
}
#ifndef ORCA_WII
static void aram_dma(uint32_t to_main, uint32_t mm, uint32_t ar, uint32_t len) {
    REG16(0xCC005020u) = (uint16_t)(mm >> 16);
    REG16(0xCC005022u) = (uint16_t)mm;
    REG16(0xCC005024u) = (uint16_t)(ar >> 16);
    REG16(0xCC005026u) = (uint16_t)ar;
    REG16(0xCC005028u) = (uint16_t)((to_main << 15) | (len >> 16));
    REG16(0xCC00502Au) = (uint16_t)len;
    while (DSP_CSR & 0x0200u) { }
    DSP_CSR = (uint16_t)(DSP_CSR & (uint16_t)~(0x0002u | 0x0008u | 0x0080u));
}
#endif
static void flush_range(uint32_t a, uint32_t len) {
    for (uint32_t p = a; p < a + len; p += 32u) __asm__ volatile("dcbf 0,%0" ::"r"(p) : "memory");
    __asm__ volatile("sync" ::: "memory");
}
static void flush_gp(void) { while (gp_count & 31u) w8(0); }

/* ---- game state ---- */
struct object { float x, y, vx, vy; int32_t hp; uint32_t state; uint32_t colour; };
#ifdef ORCA_WII
#define objs ((struct object *)0x90100000u) /* MEM2, cached */
#else
static struct object objs[512];
#endif
static uint8_t script[256];
static int32_t vm_regs[8];

static __attribute__((noinline)) float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }
static __attribute__((noinline)) uint32_t next_state(uint32_t s, int32_t hp) {
    switch (s & 3u) {
    case 0: return hp > 50 ? 1u : 2u;
    case 1: return (s + 1u) & 7u;
    case 2: return hp < 10 ? 3u : 0u;
    default: return s ^ 5u;
    }
}

static void update_objects(uint32_t frame) {
    for (uint32_t i = 0; i < 512u; ++i) {
        struct object *o = &objs[i];
        o->vy += 0.25f;
        o->x += o->vx;
        o->y += o->vy;
        if (o->x < 0.0f || o->x > 600.0f) o->vx = -o->vx;
        if (o->y > 440.0f) { o->y = 440.0f; o->vy = -o->vy * 0.8f; o->hp -= 1; }
        o->x = clampf(o->x, 0.0f, 600.0f);
        o->state = next_state(o->state + frame, o->hp);
        if (o->hp <= 0) o->hp = 100 + (int32_t)(i & 31u);
        o->colour = (o->colour * 1103515245u + 12345u) | 0xFFu;
    }
}

static void run_script(void) {
    uint32_t pc = 0;
    for (uint32_t n = 0; n < 3000u; ++n) {
        const uint8_t op = script[pc & 255u];
        const uint32_t a = op & 7u, b = (op >> 3) & 7u;
        switch (op >> 6) {
        case 0: vm_regs[a] += vm_regs[b] + 1; break;
        case 1: vm_regs[a] ^= (vm_regs[b] << 3) | 1; break;
        case 2: vm_regs[a] = vm_regs[a] > vm_regs[b] ? vm_regs[a] - vm_regs[b] : vm_regs[b] - vm_regs[a]; break;
        default: if (vm_regs[a] & 1) pc += b; break;
        }
        ++pc;
    }
}

static void vtx(float x, float y, uint32_t rgba) { wf(x); wf(y); wf(-0.5f); w32(rgba); }
static void tvtx(float x, float y, float s, float t) { wf(x); wf(y); wf(-0.4f); w32(0xFFFFFFFFu); wf(s); wf(t); }

static void colour_state(void) {
    cp(0x50, (1u << 9) | (1u << 13));                 /* VCD: position, colour 0 direct */
    cp(0x60, 0);
    cp(0x70, 1u | (4u << 1) | (5u << 14));
    xf(0x103F, 0);                                      /* no texgens */
    bp(0x00, 1u << 4);                                  /* 1 colour, 1 stage, no textures */
    bp(0xC0, 10u | (15u << 4) | (15u << 8) | (15u << 12) | (1u << 19));
    bp(0xC1, (5u << 4) | (7u << 7) | (7u << 10) | (7u << 13) | (1u << 19));
}
static void texture_state(uint32_t addr, uint32_t fmt) {
    cp(0x50, (1u << 9) | (1u << 13));
    cp(0x60, 1u);                                       /* tex coord 0 direct */
    cp(0x70, 1u | (4u << 1) | (5u << 14) | (1u << 21) | (4u << 22));
    xf(0x103F, 1);
    xf(0x1040, 5u << 7);
    bp(0x00, (1u << 4) | 1u);                           /* 1 colour, 1 stage, 1 texture */
    bp(0x30, 63u); bp(0x31, 63u);
    bp(0x28, 1u << 6);
    bp(0xC0, 8u | (15u << 4) | (15u << 8) | (15u << 12) | (1u << 19));
    bp(0xC1, (4u << 4) | (7u << 7) | (7u << 10) | (7u << 13) | (1u << 19));
    bp(0x80, 0);
    bp(0x88, 63u | (63u << 10) | (fmt << 20));         /* 64x64 */
    bp(0x94, addr >> 5);
}

int program_main(void) {
#ifdef ORCA_WII
    /* MEM2 as the Wii boot leaves it: cached at 0x90000000, uncached at 0xD0000000 */
    __asm__ volatile("mtspr 541,%0\n mtspr 540,%1\n mtspr 543,%2\n mtspr 542,%3\n isync"
                     ::"r"(0x10000002u), "r"(0x90001FFFu), "r"(0x1000002Au), "r"(0xD0001FFFu) : "memory");
#endif
    const uint32_t base = (uint32_t)fifo & 0x03FFFFFFu;
    const uint32_t end = base + sizeof fifo - 32u;
    for (uint32_t a = (uint32_t)fifo; a < (uint32_t)fifo + sizeof fifo; a += 32u) __asm__ volatile("dcbi 0,%0" ::"r"(a));
    CP_CTRL = 0;
    REG32(0xCC00300Cu) = base;
    REG32(0xCC003010u) = end;
    REG32(0xCC003014u) = base;
    cp_reg32(0x20, base);
    cp_reg32(0x24, end);
    cp_reg32(0x28, (uint32_t)sizeof fifo - 32u);
    cp_reg32(0x2C, 0);
    cp_reg32(0x30, 0);
    cp_reg32(0x34, base);
    cp_reg32(0x38, base);
    CP_CTRL = 0x0011;
    PE_CTRL = 0x0002;

    for (uint32_t i = 0; i < 512u; ++i) {
        objs[i].x = (float)(i % 600u);
        objs[i].y = (float)((i * 7u) % 400u);
        objs[i].vx = (float)((int32_t)(i % 9u) - 4) * 0.5f;
        objs[i].vy = 0.0f;
        objs[i].hp = 100;
        objs[i].state = i;
        objs[i].colour = i * 2654435761u;
    }
    for (uint32_t i = 0; i < 256u; ++i) script[i] = (uint8_t)(i * 37u + 11u);
    /* a texture as a game would load it: staged in ARAM, brought back by DMA later */
    for (uint32_t i = 0; i < 64u * 64u; ++i) pattern[i] = 0xFF00FF00u ^ (i * 0x01030507u);
    flush_range((uint32_t)pattern, PATTERN_BYTES);
#ifndef ORCA_WII
    DSP_CSR = 0x0004u;
    orca_emit(0xE0000000u); /* progress: before the first DMA */
    aram_dma(0, (uint32_t)pattern & 0x03FFFFFFu, 0x00100000u, PATTERN_BYTES);
#endif

    static const float ident[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    static const float proj[6] = {1.0f / 320.0f, -1.0f, 1.0f / 264.0f, -1.0f, 1.0f, 0.0f};
    static const float vp[6] = {320.0f, 264.0f, 16777215.0f, 662.0f, 606.0f, 16777215.0f};
    xff(0x0000, ident, 12);
    xff(0x1020, proj, 6);
    xf(0x1026, 1);
    xff(0x101A, vp, 6);
    xf(0x100E, 1); xf(0x1010, 1);
    bp(0x20, (342u << 12) | 342u);
    bp(0x21, ((342u + 639u) << 12) | (342u + 527u));
    bp(0x59, 171u | (171u << 10));
    bp(0x41, 0x18);
    bp(0x43, 0);
    bp(0xF3, (7u << 16) | (7u << 19));
    bp(0xF6, 1u << 2);
    bp(0xF7, 2u | (3u << 2));
    bp(0x53, (21u << 12) | (22u << 18));
    bp(0x54, 21u);
    REG16(0xCC002048u) = (uint16_t)((40u << 8) | 40u);
    REG16(0xCC002000u) = (uint16_t)((480u << 4) | 6u);

    uint32_t frames = 0;
    const uint32_t frame_count = FRAMES_WORD != 0u ? FRAMES_WORD : 32u;
    for (uint32_t frame = 0; frame < frame_count; ++frame) {
        update_objects(frame);
        run_script();

        colour_state();
        for (uint32_t q = 0; q < 96u; ++q) {
            const struct object *o = &objs[q * 5u];
            const float x = o->x, y = o->y;
            w8(0x80); w16(4);
            vtx(x, y, o->colour); vtx(x + 24.0f, y, o->colour);
            vtx(x + 24.0f, y + 24.0f, o->colour); vtx(x, y + 24.0f, o->colour);
        }
        /* an "effect" drawn into the top-left corner, different each frame */
        {
            const float ex = (float)(frame & 31u), ey = (float)((frame * 3u) & 31u);
            const uint32_t c = 0xFF000000u | ((frame * 0x1F3D5Bu) & 0x00FFFF00u) | 0xFFu;
            w8(0x80); w16(4);
            vtx(ex, ey, c); vtx(ex + 30.0f, ey, c); vtx(ex + 30.0f, ey + 30.0f, c); vtx(ex, ey + 30.0f, c);
        }
        /* copy the top-left 64x64 to a texture (RGBA8), no clear */
        bp(0x49, 0);
        bp(0x4A, 63u | (63u << 10));
        bp(0x4B, TEX_ADDR >> 5);
        bp(0x4D, 1024u >> 5);
        bp(0x52, (6u * 2u) << 3);
        /* a half-size RGB565 copy of a 128x128 area (box filter) */
        bp(0x49, 100u | (100u << 10));
        bp(0x4A, 127u | (127u << 10));
        bp(0x4B, TEX2_ADDR >> 5);
        bp(0x4D, 512u >> 5);
        bp(0x52, (4u << 4) | 0x200u);
        /* the RAM of the first copy reused as a game does: every fourth frame the
         * CPU writes a texture there, every fourth (another) a DMA brings one in */
        if ((frame & 3u) == 2u || (frame & 3u) == 3u) {
            flush_gp();                                  /* the copy happens before */
            uint32_t spins = 0;
            bp(0x45, 2); flush_gp();
            while ((PI_INTSR & CAUSE_PE_FINISH) == 0 && spins < 10000000u) ++spins;
            PE_CTRL = 0x0002 | 0x0008;
            if ((frame & 3u) == 2u) {
                volatile uint32_t *t = (volatile uint32_t *)(0xC0000000u | TEX_ADDR);
                for (uint32_t i = 0; i < 64u * 64u; ++i) t[i] = 0xFFFF0000u ^ (i * frame);
            } else {
#ifdef ORCA_WII
                uint32_t *t = (uint32_t *)(0x80000000u | TEX_ADDR); /* cached: written, then flushed */
                for (uint32_t i = 0; i < 64u * 64u; ++i) t[i] = pattern[i];
                flush_range((uint32_t)t, PATTERN_BYTES);
#else
                aram_dma(1, TEX_ADDR, 0x00100000u, PATTERN_BYTES);
#endif
            }
        }
        /* draw both right away, scaled up */
        texture_state(TEX_ADDR, 6u);
        w8(0x80); w16(4);
        tvtx(256, 200, 0, 0); tvtx(384, 200, 1, 0); tvtx(384, 328, 1, 1); tvtx(256, 328, 0, 1);
        texture_state(TEX2_ADDR, 4u);
        w8(0x80); w16(4);
        tvtx(420, 40, 0, 0); tvtx(548, 40, 1, 0); tvtx(548, 168, 1, 1); tvtx(420, 168, 0, 1);
        orca_emit(0xE1000000u | frame); /* progress: drawn, before the XFB copy */
        /* the frame to the XFB, clearing to dark blue */
        const uint32_t xfb = (frame & 1u) ? XFB1 : XFB0;
        bp(0x4F, 0x0000u);
        bp(0x50, 0x0040u);
        bp(0x51, 0xFFFFFFu);
        bp(0x49, 0);
        bp(0x4A, 639u | (479u << 10));
        bp(0x4B, xfb >> 5);
        bp(0x4D, 1280u >> 5);
        bp(0x4E, 0x100u);
        bp(0x52, 0x4000u | 0x800u);
        bp(0x45, 2);                                      /* draw done */
        flush_gp();
        uint32_t spins = 0;
        while ((PI_INTSR & CAUSE_PE_FINISH) == 0 && spins < 10000000u) ++spins;
        PE_CTRL = 0x0002 | 0x0008;
        REG32(0xCC00201Cu) = 0x10000000u | (xfb >> 5);
        /* wait for the next field: poll the beam until it wraps (the VI timing is not
         * set up here, so a short limit ends it: the frame's cost is the game work) */
        const uint16_t line = VI_VCOUNT;
        spins = 0;
        while (VI_VCOUNT >= line && spins < 20000u) ++spins;
        ++frames;
        orca_emit(0xF0000000u | frame); /* progress: where a run stopped */
    }
    uint32_t sum = 0;
    for (uint32_t i = 0; i < 512u; ++i) {
        uint32_t b;
        memcpy(&b, &objs[i].x, 4); sum = sum * 31u + b;
        memcpy(&b, &objs[i].y, 4); sum = sum * 31u + b;
        sum = sum * 31u + (uint32_t)objs[i].hp + objs[i].state;
    }
    for (uint32_t i = 0; i < 8u; ++i) sum = sum * 31u + (uint32_t)vm_regs[i];
    orca_emit(frames);
    orca_emit(sum);
    orca_emit(0x600Du);
    return 0;
}
