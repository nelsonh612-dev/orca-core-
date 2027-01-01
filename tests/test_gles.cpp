// OpenGL ES backend against the software reference: every scene is fed as real command bytes
// to two GPUs (software rasterizer / GLES backend) and the whole EFB (colour and depth) is
// compared. Exits with 77 (skipped) when no GLES 3.2 context with framebuffer fetch exists.
#include "orca/gpu/efb_access.hpp"
#include "orca/gpu/gles/backend.hpp"
#include "orca/gpu/gpu.hpp"
#include "orca/hw/pixel_engine.hpp"
#include "orca/system/system.hpp"
#include "orca/video/xfb.hpp"
#include "test_framework.hpp"
#include "test_port.hpp"
#include "game_bench.hpp"

#include <random>
#include <chrono>
#include <thread>
#include <GLES3/gl32.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <unistd.h>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <condition_variable>
#include <mutex>

using namespace orca;
using namespace orca::gpu;

namespace {

gles::HeadlessContext* g_ctx = nullptr;

struct Side {
    mem::Bus bus;
    core::Scheduler sched;
    hw::ProcessorInterface pi{bus, nullptr};
    hw::PixelEngine pe{sched, pi};
    Gpu gpu{bus, pe};
    std::unique_ptr<gles::Backend> be;
    explicit Side(bool gl, bool gpu_copies = false) {
        CHECK(bus.map_ram("MEM1", 0, 0x200000U));
        if (gl) {
            be = std::make_unique<gles::Backend>();
            std::string e;
            if (!be->init(e)) std::printf("    backend init: %s\n", e.c_str());
            gles::Backend* b = be.get();
            gpu.set_backend(b, [b](sw::Efb& f, const sw::EfbRect& r, bool c, bool d) { b->download(f, r, c, d); }, [b](const sw::Efb& f, const sw::EfbRect& r) { b->upload(f, r); });
            if (gpu_copies) gpu.set_gpu_copies(gles::gpu_copies(*b));
        }
    }
    ~Side() {
        if (be) gpu.set_backend(nullptr, nullptr, nullptr); // reads pending GPU copies back first
    }
    Side(const Side&) = delete;
    Side& operator=(const Side&) = delete;
};

// Diff summary between the two EFBs.
struct Diff {
    unsigned color{0}, depth{0}, max_channel{0};
    u32 max_depth{0};
    int fx{-1}, fy{-1};
    u32 sw_c{0}, gl_c{0};
    int zx{-1}, zy{-1};
    u32 sw_z{0}, gl_z{0};
};

struct Twin {
    Side sw{false}, gl;
    explicit Twin(bool gpu_copies = false) : gl(true, gpu_copies) {}
    std::vector<u8> cmd;
    void be32(u32 v) { for (int i = 3; i >= 0; --i) cmd.push_back(static_cast<u8>(v >> (8 * i))); }
    void xfw(u32 a, u32 v) { cmd.push_back(0x10); be32(a); be32(v); }
    void xff(u32 a, std::initializer_list<float> v) {
        cmd.push_back(0x10); be32(((static_cast<u32>(v.size()) - 1U) << 16) | a);
        for (float f : v) be32(std::bit_cast<u32>(f));
    }
    void bpw(u32 r, u32 v) { cmd.push_back(0x61); be32((r << 24) | (v & 0xFFFFFFU)); }
    void cpl(u8 r, u32 v) { cmd.push_back(0x08); cmd.push_back(r); be32(v); }
    void ram(u32 addr, const std::vector<u8>& d) {
        CHECK(sw.bus.dma_write(addr, d) == mem::BusStatus::Ok);
        CHECK(gl.bus.dma_write(addr, d) == mem::BusStatus::Ok);
    }
    struct V { float x, y, z; u32 rgba; };
    void prim(u8 op, std::initializer_list<V> vs) {
        cmd.push_back(op); cmd.push_back(0); cmd.push_back(static_cast<u8>(vs.size()));
        for (const V& v : vs) { be32(std::bit_cast<u32>(v.x)); be32(std::bit_cast<u32>(v.y)); be32(std::bit_cast<u32>(v.z)); be32(v.rgba); }
    }
    struct TV { float x, y, z; u32 rgba; float s, t; };
    void tprim(u8 op, std::initializer_list<TV> vs) {
        cmd.push_back(op); cmd.push_back(0); cmd.push_back(static_cast<u8>(vs.size()));
        for (const TV& v : vs) {
            for (float f : {v.x, v.y, v.z}) be32(std::bit_cast<u32>(f));
            be32(v.rgba); be32(std::bit_cast<u32>(v.s)); be32(std::bit_cast<u32>(v.t));
        }
    }
    void quad(float x, float y, float w, float h, float z, u32 c) { prim(0x80, {{x, y, z, c}, {x + w, y, z, c}, {x + w, y + h, z, c}, {x, y + h, z, c}}); }
    // GX-like 640x528 orthographic scene: EFB (x, y) = model (x, y)
    void scene() {
        xff(0, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});
        xff(xf::PROJECTION, {1.0f / 320.0f, -1.0f, 1.0f / 264.0f, -1.0f, 1.0f, 0.0f});
        xfw(xf::PROJECTION + 6, 1);
        xff(xf::VIEWPORT, {320.0f, 264.0f, 16777215.0f, 662.0f, 606.0f, 16777215.0f});
        xfw(xf::CHAN0_COLOR, 1); xfw(xf::CHAN0_ALPHA, 1);
        bpw(bp::GENMODE, 1U << 4);
        bpw(bp::SCISSOR_TL, (342U << 12) | 342U);
        bpw(bp::SCISSOR_BR, ((342U + 639U) << 12) | (342U + 527U));
        bpw(bp::SCISSOR_OFFSET, 171U | (171U << 10));
        bpw(bp::BLENDMODE, 0x18);
        bpw(bp::TEV_COLOR_ENV, 10U | (15U << 4) | (15U << 8) | (15U << 12) | (1U << 19));
        bpw(bp::TEV_ALPHA_ENV, (5U << 4) | (7U << 7) | (7U << 10) | (7U << 13) | (1U << 19));
        bpw(bp::ALPHA_COMPARE, (7U << 16) | (7U << 19));
        bpw(bp::TEV_KSEL, 1U << 2);
        bpw(bp::TEV_KSEL + 1, 2U | (3U << 2));
        cpl(0x50, (vcf::DIRECT << 9) | (vcf::DIRECT << 13));
        cpl(0x70, 1U | (4U << 1) | (5U << 14));
    }
    // texture coordinate 0 from the vertex (ST float), stage 0 = texture colour of map 0
    void tex_scene(u32 fmt, u32 w, u32 h, u32 addr) {
        cpl(0x50, (vcf::DIRECT << 9) | (vcf::DIRECT << 13));
        cpl(0x60, vcf::DIRECT);
        cpl(0x70, 1U | (4U << 1) | (5U << 14) | (1U << 21) | (4U << 22));
        xfw(xf::NUM_TEXGENS, 1);
        xfw(xf::TEX_MTX_INFO, 5U << 7);
        bpw(bp::GENMODE, (1U << 4) | 1U);
        bpw(bp::SU_SSIZE, w - 1U); bpw(bp::SU_TSIZE, h - 1U);
        bpw(0x28, 1U << 6);
        bpw(bp::TEV_COLOR_ENV, 8U | (15U << 4) | (15U << 8) | (15U << 12) | (1U << 19));
        bpw(bp::TEV_ALPHA_ENV, (4U << 4) | (7U << 7) | (7U << 10) | (7U << 13) | (1U << 19));
        bpw(0x80, 0);
        bpw(0x88, (w - 1U) | ((h - 1U) << 10) | (fmt << 20));
        bpw(0x94, addr >> 5);
    }
    bool run() {
        bool a = sw.gpu.feed(cmd), b = gl.gpu.feed(cmd);
        // the test reads the backend directly: draw the pending batch first
        std::string fe;
        if (b && !gl.gpu.flush_draws(fe)) { std::printf("    gles flush: %s\n", fe.c_str()); b = false; }
        if (!a) std::printf("    software: %s\n", sw.gpu.error().c_str());
        if (!b) std::printf("    gles: %s\n", gl.gpu.error().c_str());
        cmd.clear();
        return a && b;
    }
    Diff diff() {
        sw::Efb e;
        gl.be->download(e);
        const sw::Efb& r = sw.gpu.renderer().efb();
        Diff d;
        for (u32 y = 0; y < sw::kEfbHeight; ++y)
            for (u32 x = 0; x < sw::kEfbWidth; ++x) {
                const u32 a = r.color24(x, y), b = e.color24(x, y);
                if (a != b) {
                    if (d.color == 0U) { d.fx = static_cast<int>(x); d.fy = static_cast<int>(y); d.sw_c = a; d.gl_c = b; }
                    ++d.color;
                    for (unsigned sh = 0; sh < 24; sh += 8) {
                        const int ca = static_cast<int>((a >> sh) & 0xFFU), cb = static_cast<int>((b >> sh) & 0xFFU);
                        d.max_channel = std::max(d.max_channel, static_cast<unsigned>(std::abs(ca - cb)));
                    }
                }
                const u32 za = r.depth24(x, y), zb = e.depth24(x, y);
                if (za != zb) {
                    if (d.depth == 0U) { d.zx = static_cast<int>(x); d.zy = static_cast<int>(y); d.sw_z = za; d.gl_z = zb; }
                    ++d.depth;
                    d.max_depth = std::max(d.max_depth, za > zb ? za - zb : zb - za);
                }
            }
        return d;
    }
};

void report(const char* name, const Diff& d) {
    std::printf("    %-28s colour diffs %6u (max channel %3u)  depth diffs %6u (max %u)", name, d.color, d.max_channel, d.depth, d.max_depth);
    if (d.color != 0U) std::printf("  first (%d,%d) sw %06X gl %06X", d.fx, d.fy, d.sw_c, d.gl_c);
    if (d.depth != 0U) std::printf("  first depth (%d,%d) sw %06X gl %06X", d.zx, d.zy, d.sw_z, d.gl_z);
    std::printf("\n");
}

std::vector<u8> tile565() {
    std::vector<u8> t;
    for (u32 i = 0; i < 16; ++i) { const u32 v = (i << 11) | ((2U * i) << 5) | (31U - i); t.push_back(static_cast<u8>(v >> 8)); t.push_back(static_cast<u8>(v)); }
    return t;
}

} // namespace

static bool g_specialized = false;

TEST_CASE(gles_flat_coverage_and_depth) {
    Twin t;
    t.scene();
    t.prim(0x90, {{0, 0, -0.5f, 0x204080FFU}, {8, 0, -0.5f, 0x204080FFU}, {0, 8, -0.5f, 0x204080FFU}});
    t.quad(20, 0, 4, 4, -0.5f, 0x00FF00FFU);
    t.prim(0x98, {{40, 0, -0.5f, 0xFF0000FFU}, {44, 0, -0.5f, 0xFF0000FFU}, {40, 4, -0.5f, 0xFF0000FFU}, {44, 4, -0.5f, 0xFF0000FFU}});
    t.prim(0xA0, {{50, 0, -0.5f, 0x0000FFFFU}, {54, 0, -0.5f, 0x0000FFFFU}, {54, 4, -0.5f, 0x0000FFFFU}, {50, 4, -0.5f, 0x0000FFFFU}});
    // fill rule: a rectangle with edges on sample positions, every corner order
    const float o = 9.0f / 16.0f;
    t.quad(60 + o, 2 + o, 8, 4, -0.5f, 0x112233FFU);
    t.prim(0x80, {{80 + o, 6 + o, -0.5f, 0x445566FFU}, {80 + o, 2 + o, -0.5f, 0x445566FFU}, {88 + o, 2 + o, -0.5f, 0x445566FFU}, {88 + o, 6 + o, -0.5f, 0x445566FFU}});
    // big triangles with odd slopes
    t.prim(0x90, {{100.3f, 20.7f, -0.5f, 0xABCDEFFFU}, {400.9f, 33.1f, -0.5f, 0xABCDEFFFU}, {170.2f, 300.6f, -0.5f, 0xABCDEFFFU}});
    t.prim(0x90, {{639.0f, 527.0f, -0.5f, 0x123456FFU}, {300.5f, 527.9f, -0.5f, 0x123456FFU}, {500.25f, 200.75f, -0.5f, 0x123456FFU}});
    // depth: sloped z, LEQUAL with update, then an intersecting plane
    t.bpw(bp::ZMODE, 1U | (7U << 1) | (1U << 4));
    t.prim(0x90, {{10, 100, -0.9f, 0xFF00FFFFU}, {200, 110, -0.1f, 0xFF00FFFFU}, {30, 250, -0.5f, 0xFF00FFFFU}});
    t.bpw(bp::ZMODE, 1U | (3U << 1) | (1U << 4));
    t.prim(0x90, {{0, 120, -0.5f, 0x00FFFFFFU}, {220, 130, -0.5f, 0x00FFFFFFU}, {20, 260, -0.5f, 0x00FFFFFFU}});
    CHECK(t.run());
    const Diff d = t.diff();
    report("flat + fill rule + depth", d);
    CHECK_EQ(d.color, 0U);
    CHECK_EQ(d.depth, 0U);
}

// Hardware geometry (Backend::set_default_hw_geometry, the low-end path): the GPU
// transforms, clips and interpolates. Not bit-exact: the colours of gradients and TEV
// results stay within 1-2 of the software renderer, edges on sample positions may
// differ (fill rule), depth within a small fraction of its range.
TEST_CASE(gles_hw_geometry_is_close_to_the_software_renderer) {
    gles::Backend::set_default_hw_geometry(true);
    Twin t;
    gles::Backend::set_default_hw_geometry(false);
    CHECK(t.gl.be->hw_geometry());
    t.scene();
    t.prim(0x90, {{0, 0, -0.5f, 0xFF0000FFU}, {200, 0, -0.5f, 0x00FF00FFU}, {0, 150, -0.5f, 0x0000FF80U}});
    t.bpw(0xE2, 200U | (60U << 12));
    t.bpw(0xE3, 50U | (10U << 12));
    t.bpw(0xE0, 0U | (1U << 23));
    t.bpw(0xE1, 255U | (255U << 12) | (1U << 23));
    t.bpw(bp::TEV_KSEL, (1U << 2) | (12U << 4));
    t.bpw(bp::TEV_COLOR_ENV, 15U | (13U << 4) | (14U << 8) | (2U << 12) | (1U << 19));
    t.quad(300, 0, 20, 20, -0.5f, 0xFFFFFFFFU);
    t.bpw(bp::TEV_COLOR_ENV, 10U | (15U << 4) | (15U << 8) | (15U << 12) | (1U << 19));
    t.prim(0x90, {{400, 0, -0.5f, 0xC86432FFU}, {600, 50, -0.5f, 0x3264C8FFU}, {420, 200, -0.5f, 0x808080FFU}});
    t.bpw(bp::ZMODE, 1U | (7U << 1) | (1U << 4));
    t.prim(0x90, {{10, 300, -0.9f, 0xFF00FFFFU}, {200, 310, -0.1f, 0xFF00FFFFU}, {30, 450, -0.5f, 0xFF00FFFFU}});
    t.bpw(bp::ZMODE, 1U | (3U << 1) | (1U << 4));
    t.prim(0x90, {{0, 320, -0.5f, 0x00FFFFFFU}, {220, 330, -0.5f, 0x00FFFFFFU}, {20, 460, -0.5f, 0x00FFFFFFU}});
    CHECK(t.run());
    const Diff d = t.diff();
    report("hardware geometry", d);
    sw::Efb g;
    t.gl.be->download(g);
    const sw::Efb& r = t.sw.gpu.renderer().efb();
    unsigned drawn = 0, big = 0;
    for (u32 y = 0; y < sw::kEfbHeight; ++y)
        for (u32 x = 0; x < sw::kEfbWidth; ++x) {
            const u32 a = r.color24(x, y), b = g.color24(x, y);
            drawn += a != 0U ? 1U : 0U;
            unsigned m = 0;
            for (int k = 0; k < 24; k += 8) {
                const int da = static_cast<int>((a >> k) & 0xFFU) - static_cast<int>((b >> k) & 0xFFU);
                m = std::max(m, static_cast<unsigned>(da < 0 ? -da : da));
            }
            big += m > 3U ? 1U : 0U;
        }
    std::printf("    drawn %u, pixels off by more than 3: %u\n", drawn, big);
    CHECK(drawn > 40000U);
    CHECK(big * 100U < drawn);              // edges only: under 1 % of the drawn pixels
    CHECK(d.max_depth < 0x10000U);          // under 0.4 % of the depth range
    CHECK(t.gl.be->draws() > 0U);
}

TEST_CASE(gles_hw_geometry_perspective_textures_and_culling) {
    gles::Backend::set_default_hw_geometry(true);
    Twin t;
    gles::Backend::set_default_hw_geometry(false);
    t.scene();
    t.xff(xf::PROJECTION, {1.2f, 0.0f, 1.6f, 0.0f, -1.0f / 9.0f, -10.0f / 9.0f});
    t.xfw(xf::PROJECTION + 6, 0);
    t.xff(0, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});
    t.ram(0x2000, tile565());
    t.tex_scene(4, 4, 4, 0x2000);
    t.bpw(0x80, 1U | (1U << 2) | (1U << 4));
    t.bpw(bp::TEV_COLOR_ENV, 15U | (8U << 4) | (10U << 8) | (15U << 12) | (1U << 19));
    t.tprim(0x80, {{-1.0f, -0.6f, -1.5f, 0xFF8000FFU, 0, 0}, {1.0f, -0.6f, -1.5f, 0x00FF80FFU, 4, 0},
                   {1.0f, 0.6f, -6.0f, 0x8000FFFFU, 4, 4}, {-1.0f, 0.6f, -6.0f, 0xFFFFFFFFU, 0, 4}});
    t.bpw(bp::ZMODE, 0x1F);
    t.tprim(0x90, {{-0.5f, -0.5f, -2.0f, 0xFFFFFFFFU, 0, 0}, {0.8f, -0.2f, -3.0f, 0xFFFFFFFFU, 2, 0}, {0.0f, 0.7f, -2.5f, 0xFFFFFFFFU, 0, 3}});
    // culling: both windings with cull back, then cull front
    for (u32 c = 1; c <= 2; ++c) {
        t.bpw(bp::GENMODE, (1U << 4) | 1U | (c << 14));
        const float y = c == 1U ? -0.9f : 0.75f;
        t.tprim(0x90, {{-0.9f, y, -2.0f, 0xFFFFFFFFU, 0, 0}, {-0.6f, y, -2.0f, 0xFFFFFFFFU, 2, 0}, {-0.75f, y + 0.12f, -2.0f, 0xFFFFFFFFU, 0, 2}});
        t.tprim(0x90, {{0.6f, y, -2.0f, 0xFFFFFFFFU, 0, 0}, {0.75f, y + 0.12f, -2.0f, 0xFFFFFFFFU, 0, 2}, {0.9f, y, -2.0f, 0xFFFFFFFFU, 2, 0}});
    }
    CHECK(t.run());
    const Diff d = t.diff();
    report("hardware geometry, perspective", d);
    sw::Efb g;
    t.gl.be->download(g);
    const sw::Efb& r = t.sw.gpu.renderer().efb();
    unsigned drawn = 0, big = 0, coverage = 0, zfar = 0;
    for (u32 y = 0; y < sw::kEfbHeight; ++y)
        for (u32 x = 0; x < sw::kEfbWidth; ++x) {
            const u32 a = r.color24(x, y), b = g.color24(x, y);
            drawn += a != 0U ? 1U : 0U;
            coverage += (a != 0U) != (b != 0U) ? 1U : 0U;
            const u32 za = r.depth24(x, y), zb = g.depth24(x, y);
            zfar += (za > zb ? za - zb : zb - za) > 0x10000U ? 1U : 0U;
            unsigned m = 0;
            for (int k = 0; k < 24; k += 8) {
                const int da = static_cast<int>((a >> k) & 0xFFU) - static_cast<int>((b >> k) & 0xFFU);
                m = std::max(m, static_cast<unsigned>(da < 0 ? -da : da));
            }
            big += m > 8U ? 1U : 0U;
        }
    std::printf("    drawn %u, coverage differs %u, colour off by more than 8: %u, depth off by more than 1/256: %u\n", drawn, coverage, big, zfar);
    CHECK(drawn > 20000U);
    CHECK(coverage * 100U < drawn);
    CHECK(big * 50U < drawn);
    CHECK(zfar * 100U < drawn);  // edges only
}

// Hardware geometry: lighting in the vertex shader (lights, attenuation, specular,
// ambient/material sources, alpha channel), a normal matrix that scales, a skewed
// position matrix, and per-vertex normals
TEST_CASE(gles_hw_geometry_lighting) {
    gles::Backend::set_default_hw_geometry(true);
    Twin t;
    gles::Backend::set_default_hw_geometry(false);
    t.scene();
    // position (float xyz), normal (float xyz), colour 0 (RGBA8)
    t.cpl(0x50, (vcf::DIRECT << 9) | (vcf::DIRECT << 11) | (vcf::DIRECT << 13));
    t.cpl(0x70, 1U | (4U << 1) | (4U << 10) | (5U << 14));
    t.xfw(xf::VTX_SPECS, 1U | (1U << 2));
    t.xff(0, {1.0f, 0.1f, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});
    t.xff(xf::NORMAL_MATRICES, {2, 0, 0, 0, 2, 0, 0, 0, 2});
    t.xfw(xf::MAT_COLOR0, 0xFFE0C0FFU);
    t.xfw(xf::AMB_COLOR0, 0x2010080AU);
    t.xfw(xf::LIGHTS + 3, 0x804020C8U);
    t.xff(xf::LIGHTS + 10, {300, 200, 400});
    t.xfw(xf::LIGHTS + 16 + 3, 0x30A0F080U);
    t.xff(xf::LIGHTS + 16 + 4, {1, 0, 0, 1, 0, 0.000002f, 0, 0, 0, 0.3f, 0.2f, -0.9f});
    t.xff(xf::LIGHTS + 16 + 10, {200, 150, 600});
    t.xfw(xf::LIGHTS + 4 * 16 + 3, 0x40404040U);
    t.xff(xf::LIGHTS + 4 * 16 + 4, {0, 0, 1, 2, 0, 0});
    t.xff(xf::LIGHTS + 4 * 16 + 10, {0.2f, 0.3f, 0.93f, 0, 0, 1});
    struct NV { float x, y, z, nx, ny, nz; u32 rgba; };
    auto tri = [&](std::initializer_list<NV> vs) {
        t.cmd.push_back(0x90); t.cmd.push_back(0); t.cmd.push_back(static_cast<u8>(vs.size()));
        for (const NV& v : vs) {
            for (float f : {v.x, v.y, v.z, v.nx, v.ny, v.nz}) t.be32(std::bit_cast<u32>(f));
            t.be32(v.rgba);
        }
    };
    const u32 configs[] = {
        2U | (1U << 2) | (2U << 7) | (2U << 9),                          // light 0, clamp, dir attenuation
        3U | (3U << 2) | (2U << 7) | (3U << 9),                          // vertex material, lights 0+1, spot
        2U | (1U << 2) | (1U << 7) | (2U << 9) | (1U << 6),              // signed diffuse, vertex ambient
        2U | (1U << 11) | (2U << 7) | (1U << 9),                         // light 4: specular
        2U | (1U << 11) | (0U << 7) | (1U << 9),                         // specular, diffuse none
        1U,                                                              // lighting off, vertex colour
    };
    float y = 10.0f;
    for (u32 c : configs) {
        t.xfw(xf::CHAN0_COLOR, c);
        t.xfw(xf::CHAN0_ALPHA, c);
        tri({{20, y, -0.5f, 0, 0, 1, 0xFF8040C0U}, {300, y + 10, -0.5f, 0.6f, 0, 0.8f, 0x40FF80FFU},
             {60, y + 70, -0.5f, -0.3f, 0.5f, 0.81f, 0x8040FF60U}});
        tri({{330, y, -0.2f, 0, -0.8f, 0.6f, 0xFFFFFFFFU}, {620, y + 5, -0.9f, 0.7f, 0.7f, 0.1f, 0x204080FFU},
             {400, y + 75, -0.4f, 0, 0, -1, 0x80808080U}});
        y += 85.0f;
    }
    // a matrix index per vertex (skinning): position matrix 6 moves right, normal matrix 6 turns
    t.xff(6 * 4, {1, 0, 0, 40, 0, 1, 0, 0, 0, 0, 1, 0});
    t.xff(xf::NORMAL_MATRICES + 6 * 3, {0, 0, 1, 0, 1, 0, -1, 0, 0});
    t.cpl(0x50, 1U | (vcf::DIRECT << 9) | (vcf::DIRECT << 11) | (vcf::DIRECT << 13));
    t.xfw(xf::CHAN0_COLOR, configs[0]);
    t.xfw(xf::CHAN0_ALPHA, configs[0]);
    t.cmd.push_back(0x90); t.cmd.push_back(0); t.cmd.push_back(3);
    for (int i = 0; i < 3; ++i) {
        t.cmd.push_back(i == 1 ? 0 : 6);
        const float v[6] = {i == 0 ? 20.0f : i == 1 ? 250.0f : 80.0f, i == 2 ? 520.0f : 470.0f, -0.5f, 0.6f, 0, 0.8f};
        for (float f : v) t.be32(std::bit_cast<u32>(f));
        t.be32(0xFFFFFFFFU);
    }
    CHECK(t.run());
    const Diff d = t.diff();
    report("hardware geometry, lighting", d);
    sw::Efb g;
    t.gl.be->download(g);
    const sw::Efb& r = t.sw.gpu.renderer().efb();
    unsigned drawn = 0, big = 0;
    for (u32 yy = 0; yy < sw::kEfbHeight; ++yy)
        for (u32 x = 0; x < sw::kEfbWidth; ++x) {
            const u32 a = r.color24(x, yy), b = g.color24(x, yy);
            drawn += a != 0U ? 1U : 0U;
            unsigned m = 0;
            for (int k = 0; k < 24; k += 8) {
                const int da = static_cast<int>((a >> k) & 0xFFU) - static_cast<int>((b >> k) & 0xFFU);
                m = std::max(m, static_cast<unsigned>(da < 0 ? -da : da));
            }
            big += m > 3U ? 1U : 0U;
        }
    std::printf("    drawn %u, colour off by more than 3: %u\n", drawn, big);
    CHECK(drawn > 60000U);
    CHECK(big * 100U < drawn);
}

TEST_CASE(gles_interpolation_and_tev) {
    Twin t;
    t.scene();
    t.prim(0x90, {{0, 0, -0.5f, 0xFF0000FFU}, {200, 0, -0.5f, 0x00FF00FFU}, {0, 150, -0.5f, 0x0000FF80U}});
    // TEV: lerp C0/K0, subtract with bias/scale, compare
    t.bpw(0xE2, 200U | (60U << 12));
    t.bpw(0xE3, 50U | (10U << 12));
    t.bpw(0xE0, 0U | (1U << 23));
    t.bpw(0xE1, 255U | (255U << 12) | (1U << 23));
    t.bpw(bp::TEV_KSEL, (1U << 2) | (12U << 4));
    t.bpw(bp::TEV_COLOR_ENV, 15U | (13U << 4) | (14U << 8) | (2U << 12) | (1U << 19));
    t.quad(300, 0, 20, 20, -0.5f, 0xFFFFFFFFU);
    t.bpw(bp::TEV_COLOR_ENV, 2U | (15U << 4) | (15U << 8) | (12U << 12) | (1U << 16) | (1U << 18) | (1U << 19) | (1U << 20));
    t.quad(330, 0, 20, 20, -0.5f, 0xFFFFFFFFU);
    t.bpw(bp::TEV_COLOR_ENV, 15U | (12U << 4) | (14U << 8) | (2U << 12) | (3U << 16) | (1U << 19));
    t.quad(360, 0, 20, 20, -0.5f, 0xFFFFFFFFU);
    // two stages with rasterized colour * vertex-colour gradient
    t.bpw(bp::GENMODE, (1U << 4) | (1U << 10));
    t.bpw(bp::TEV_COLOR_ENV, 10U | (15U << 4) | (15U << 8) | (15U << 12) | (1U << 19) | (2U << 22));
    t.bpw(bp::TEV_COLOR_ENV + 2, 15U | (14U << 4) | (4U << 8) | (15U << 12) | (1U << 19));
    t.bpw(bp::TEV_ALPHA_ENV + 2, (5U << 4) | (7U << 7) | (7U << 10) | (7U << 13) | (1U << 19));
    t.bpw(bp::TEV_KSEL, (1U << 2) | (4U << 14));
    t.prim(0x90, {{400, 0, -0.5f, 0xC86432FFU}, {600, 50, -0.5f, 0x3264C8FFU}, {420, 200, -0.5f, 0x808080FFU}});
    CHECK(t.run());
    const Diff d = t.diff();
    report("gradients + TEV", d);
    CHECK_EQ(d.color, 0U);
    CHECK_EQ(d.depth, 0U);
}

TEST_CASE(gles_blend_alpha_formats) {
    Twin t;
    t.scene();
    t.bpw(bp::ALPHA_COMPARE, 100U | (4U << 16) | (0U << 19) | (1U << 22));
    t.quad(0, 0, 10, 10, -0.5f, 0xFF000064U);
    t.quad(12, 0, 10, 10, -0.5f, 0xFF000065U);
    t.bpw(bp::ALPHA_COMPARE, (7U << 16) | (7U << 19));
    t.quad(30, 0, 10, 10, -0.5f, 0xFF0000FFU);
    t.bpw(bp::BLENDMODE, 0x18U | 1U | (4U << 8) | (5U << 5));
    t.quad(30, 0, 10, 10, -0.5f, 0x0000FFC0U);
    t.bpw(bp::BLENDMODE, 0x18U | 1U | 0x800U);
    t.quad(30, 0, 10, 5, -0.5f, 0x100000FFU);
    t.bpw(bp::BLENDMODE, 0x18U | 2U | (6U << 12));
    t.quad(30, 5, 10, 5, -0.5f, 0xFF00FFFFU);
    // RGBA6 with constant alpha and dither on a gradient
    t.bpw(bp::ZCOMPARE, 1);
    t.bpw(bp::BLENDMODE, 0x18U | 4U);
    t.prim(0x90, {{100, 0, -0.5f, 0xFF8040C0U}, {300, 0, -0.5f, 0x10305080U}, {100, 100, -0.5f, 0x808080FFU}});
    t.bpw(bp::CONSTANT_ALPHA, 0x100U | 0x04U);
    t.bpw(bp::BLENDMODE, 0x18U | 1U | (6U << 8) | (7U << 5));
    t.quad(150, 20, 40, 40, -0.5f, 0x20E020FFU);
    CHECK(t.run());
    const Diff d = t.diff();
    report("alpha test + blend + RGBA6", d);
    CHECK_EQ(d.color, 0U);
    CHECK_EQ(d.depth, 0U);
}

TEST_CASE(gles_textures) {
    Twin t;
    t.scene();
    t.ram(0x2000, tile565());
    t.tex_scene(4, 4, 4, 0x2000);
    // nearest, repeat, mirror, bilinear, big magnified quad
    t.tprim(0x80, {{0, 0, -0.5f, 0xFFFFFFFFU, 0, 0}, {4, 0, -0.5f, 0xFFFFFFFFU, 1, 0}, {4, 4, -0.5f, 0xFFFFFFFFU, 1, 1}, {0, 4, -0.5f, 0xFFFFFFFFU, 0, 1}});
    t.bpw(0x80, 1U | (1U << 2));
    t.tprim(0x80, {{10, 0, -0.5f, 0xFFFFFFFFU, 0, 0}, {18, 0, -0.5f, 0xFFFFFFFFU, 2, 0}, {18, 8, -0.5f, 0xFFFFFFFFU, 2, 2}, {10, 8, -0.5f, 0xFFFFFFFFU, 0, 2}});
    t.bpw(0x80, 2U | (2U << 2));
    t.tprim(0x80, {{20, 0, -0.5f, 0xFFFFFFFFU, 0, 0}, {28, 0, -0.5f, 0xFFFFFFFFU, 2, 0}, {28, 8, -0.5f, 0xFFFFFFFFU, 2, 2}, {20, 8, -0.5f, 0xFFFFFFFFU, 0, 2}});
    t.bpw(0x80, 1U << 4);
    t.tprim(0x80, {{40, 0, -0.5f, 0xFFFFFFFFU, 0, 0}, {104, 0, -0.5f, 0xFFFFFFFFU, 1, 0}, {104, 64, -0.5f, 0xFFFFFFFFU, 1, 1}, {40, 64, -0.5f, 0xFFFFFFFFU, 0, 1}});
    // mipmaps: 8x8 red level 0 + 4x4 blue level 1, point and linear
    std::vector<u8> img(160);
    for (std::size_t i = 0; i < 128; i += 2) { img[i] = 0xF8; img[i + 1] = 0x00; }
    for (std::size_t i = 128; i < 160; i += 2) { img[i] = 0x00; img[i + 1] = 0x1F; }
    t.ram(0x3000, img);
    t.bpw(0x88, 7U | (7U << 10) | (4U << 20));
    t.bpw(0x94, 0x3000U >> 5);
    t.bpw(bp::SU_SSIZE, 7); t.bpw(bp::SU_TSIZE, 7);
    t.bpw(0x84, 16U << 8);
    t.bpw(0x80, 1U << 5);
    t.tprim(0x80, {{120, 0, -0.5f, 0xFFFFFFFFU, 0, 0}, {124, 0, -0.5f, 0xFFFFFFFFU, 1, 0}, {124, 4, -0.5f, 0xFFFFFFFFU, 1, 1}, {120, 4, -0.5f, 0xFFFFFFFFU, 0, 1}});
    t.bpw(0x84, 7U << 8);
    t.bpw(0x80, 2U << 5);
    t.tprim(0x80, {{130, 0, -0.5f, 0xFFFFFFFFU, 0, 0}, {134, 0, -0.5f, 0xFFFFFFFFU, 1, 0}, {134, 4, -0.5f, 0xFFFFFFFFU, 1, 1}, {130, 4, -0.5f, 0xFFFFFFFFU, 0, 1}});
    // a minified, rotated quad: LOD changes across it
    t.bpw(0x84, 32U << 8);
    t.bpw(0x80, (1U << 4) | (1U << 7) | (2U << 5) | 1U | (1U << 2));
    t.tprim(0x80, {{200, 100, -0.5f, 0xFFFFFFFFU, 0, 0}, {300, 120, -0.5f, 0xFFFFFFFFU, 8, 0}, {280, 220, -0.5f, 0xFFFFFFFFU, 8, 8}, {190, 200, -0.5f, 0xFFFFFFFFU, 0, 8}});
    CHECK(t.run());
    const Diff d = t.diff();
    report("textures", d);
    CHECK_EQ(d.color, 0U);
    CHECK_EQ(d.depth, 0U);
}

TEST_CASE(gles_fog_lines_points_zfreeze) {
    Twin t;
    t.scene();
    t.bpw(bp::FOG_COLOR, 0x0000FF);
    t.bpw(bp::FOG_PARAM0, (127U << 11) | 0x400U);
    t.bpw(bp::FOG_PARAM3, ((125U << 11) | 409U | (1U << 20)) | (4U << 21));
    t.prim(0x90, {{0, 0, -0.9f, 0xFF0000FFU}, {100, 0, -0.1f, 0xFF0000FFU}, {0, 100, -0.5f, 0xFF0000FFU}});
    t.bpw(bp::FOG_PARAM3, 0);
    t.bpw(bp::LINE_PT_WIDTH, 6U | (12U << 8));
    t.prim(0xA8, {{150, 10, -0.5f, 0x00FF00FFU}, {300, 60, -0.5f, 0x00FF00FFU}, {160, 20, -0.5f, 0xFF00FFFFU}, {165, 200, -0.5f, 0xFF00FFFFU}});
    t.prim(0xB8, {{320, 30, -0.5f, 0xFFFF00FFU}, {330.4f, 40.6f, -0.5f, 0xFFFF00FFU}});
    t.bpw(bp::ZMODE, 0x1F);
    t.prim(0x90, {{400, 0, -0.5f, 0xFFFFFFFFU}, {464, 0, -0.25f, 0xFFFFFFFFU}, {400, 8, -0.5f, 0xFFFFFFFFU}});
    t.bpw(bp::GENMODE, (1U << 4) | (1U << 19));
    t.quad(400, 20, 16, 8, -0.25f, 0x808080FFU);
    CHECK(t.run());
    const Diff d = t.diff();
    report("fog + lines + points + zfreeze", d);
    CHECK_EQ(d.color, 0U);
    CHECK_EQ(d.depth, 0U);
}

TEST_CASE(gles_perspective_indirect_misc) {
    Twin t;
    t.scene();
    // perspective projection: colours (screen-linear) and texture coordinates (perspective)
    t.xff(xf::PROJECTION, {1.2f, 0.0f, 1.6f, 0.0f, -1.0f / 9.0f, -10.0f / 9.0f});   // GX perspective, near 1, far 10
    t.xfw(xf::PROJECTION + 6, 0);
    t.xff(0, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});
    t.ram(0x2000, tile565());
    t.tex_scene(4, 4, 4, 0x2000);
    t.bpw(0x80, 1U | (1U << 2) | (1U << 4));
    t.bpw(bp::TEV_COLOR_ENV, 15U | (8U << 4) | (10U << 8) | (15U << 12) | (1U << 19)); // ras * tex
    t.tprim(0x80, {{-1.0f, -0.6f, -1.5f, 0xFF8000FFU, 0, 0}, {1.0f, -0.6f, -1.5f, 0x00FF80FFU, 4, 0},
                   {1.0f, 0.6f, -6.0f, 0x8000FFFFU, 4, 4}, {-1.0f, 0.6f, -6.0f, 0xFFFFFFFFU, 0, 4}});
    t.bpw(bp::ZMODE, 0x1F);
    t.tprim(0x90, {{-0.5f, -0.5f, -2.0f, 0xFFFFFFFFU, 0, 0}, {0.8f, -0.2f, -3.0f, 0xFFFFFFFFU, 2, 0}, {0.0f, 0.7f, -2.5f, 0xFFFFFFFFU, 0, 3}});
    // fog with range adjustment on the perspective scene
    t.bpw(bp::FOG_COLOR, 0x40C020);
    t.bpw(bp::FOG_PARAM0, 122U << 11);
    t.bpw(bp::FOG_B_MAGNITUDE, 0x100000); t.bpw(bp::FOG_B_EXPONENT, 4);
    t.bpw(bp::FOG_PARAM3, (124U << 11) | (5U << 21));
    t.bpw(bp::FOG_RANGE, 342U + 320U | (1U << 10));
    for (u32 k = 1; k <= 5; ++k) t.bpw(bp::FOG_RANGE + k, ((300U - 10U * k) << 12) | (280U + 7U * k));
    t.tprim(0x90, {{-0.9f, 0.2f, -1.8f, 0xFFFFFFFFU, 0, 0}, {0.9f, 0.3f, -2.2f, 0xFFFFFFFFU, 3, 0}, {0.1f, 0.9f, -4.0f, 0xFFFFFFFFU, 0, 3}});
    t.bpw(bp::FOG_PARAM3, 0);
    t.bpw(bp::FOG_RANGE, 0);
    // back to ortho: indirect texture offset (map 1 = I8 0xAB), alpha bump, z texture
    t.xff(xf::PROJECTION, {1.0f / 320.0f, -1.0f, 1.0f / 264.0f, -1.0f, 1.0f, 0.0f});
    t.xfw(xf::PROJECTION + 6, 1);
    t.ram(0x3000, std::vector<u8>(32, 0xAB));
    t.bpw(bp::TEV_COLOR_ENV, 8U | (15U << 4) | (15U << 8) | (15U << 12) | (1U << 19));
    t.bpw(0x89, 7U | (3U << 10) | (1U << 20));
    t.bpw(0x95, 0x3000U >> 5);
    t.bpw(bp::GENMODE, (1U << 4) | 1U | (1U << 16));
    t.bpw(bp::IREF, 1U);
    t.bpw(bp::IND_MTXA, 512U | (1U << 22)); t.bpw(bp::IND_MTXA + 1, 0); t.bpw(bp::IND_MTXA + 2, 1U << 22);
    for (u32 f = 0; f < 4; ++f) {
        t.bpw(bp::IND_CMD, (1U << 9) | (f << 2) | (1U << 7));
        const float x0 = 300.0f + 20.0f * static_cast<float>(f);
        t.tprim(0x80, {{x0, 300, -0.5f, 0xFFFFFFFFU, 0, 0}, {x0 + 16, 300, -0.5f, 0xFFFFFFFFU, 1, 0}, {x0 + 16, 316, -0.5f, 0xFFFFFFFFU, 1, 1}, {x0, 316, -0.5f, 0xFFFFFFFFU, 0, 1}});
    }
    t.bpw(bp::IND_CMD, 0);
    t.bpw(bp::GENMODE, (1U << 4) | 1U);
    t.bpw(bp::ZTEX2, 1U | (2U << 2));
    t.bpw(bp::BIAS, 0x100000);
    t.tprim(0x80, {{400, 400, -0.5f, 0xFFFFFFFFU, 0, 0}, {420, 400, -0.5f, 0xFFFFFFFFU, 1, 0}, {420, 420, -0.5f, 0xFFFFFFFFU, 1, 1}, {400, 420, -0.5f, 0xFFFFFFFFU, 0, 1}});
    t.bpw(bp::ZTEX2, 0);
    // a different scissor offset and rectangle
    t.bpw(bp::SCISSOR_OFFSET, 150U | (160U << 10));
    t.bpw(bp::SCISSOR_TL, (310U << 12) | 330U);
    t.bpw(bp::SCISSOR_BR, (500U << 12) | 450U);
    t.bpw(bp::TEV_COLOR_ENV, 10U | (15U << 4) | (15U << 8) | (15U << 12) | (1U << 19));
    t.bpw(bp::GENMODE, 1U << 4);
    t.cpl(0x50, (vcf::DIRECT << 9) | (vcf::DIRECT << 13));
    t.cpl(0x70, 1U | (4U << 1) | (5U << 14));
    t.prim(0x90, {{0, 0, -0.5f, 0xF0F0F0FFU}, {639, 0, -0.5f, 0x0F0F0FFFU}, {0, 527, -0.5f, 0x8040C0FFU}});
    CHECK(t.run());
    const Diff d = t.diff();
    report("perspective + indirect + ztex", d);
    // every part drew something (EFB coordinates of each part)
    const sw::Efb& r = t.sw.gpu.renderer().efb();
    auto drawn = [&](u32 x0, u32 y0, u32 x1, u32 y1) {
        unsigned n = 0;
        for (u32 y = y0; y < y1; ++y) for (u32 x = x0; x < x1; ++x) n += r.color24(x, y) != 0U ? 1U : 0U;
        return n;
    };
    const unsigned persp = drawn(0, 0, 640, 290), ind = drawn(300, 300, 380, 316), zt = drawn(400, 400, 420, 420);
    std::printf("    drawn pixels: perspective part %u, indirect %u, ztex %u, depth at (410,410) %06X\n", persp, ind, zt, r.depth24(410, 410));
    CHECK(persp > 20000U); CHECK(ind > 900U); CHECK(zt > 300U);
    CHECK_EQ(d.color, 0U);
    CHECK_EQ(d.depth, 0U);
    sw::Efb g;
    t.gl.be->download(g);
    {   // an EFB copy reads back only the plane it uses (colour or depth)
        sw::Efb c, z;
        c.set_depth24(410, 410, 0x123456U);
        z.set_color24(410, 410, 0x654321U);
        t.gl.be->download(c, {0, 0, sw::kEfbWidth, sw::kEfbHeight}, true, false);
        t.gl.be->download(z, {0, 0, sw::kEfbWidth, sw::kEfbHeight}, false, true);
        CHECK_EQ(c.color24(410, 410), g.color24(410, 410));
        CHECK_EQ(c.depth24(410, 410), 0x123456U);
        CHECK_EQ(z.depth24(410, 410), g.depth24(410, 410));
        CHECK_EQ(z.color24(410, 410), 0x654321U);
    }
    CHECK(t.gl.be->packed_readback()); // the reads above went through the RGBA8 target
    unsigned ortho = 0;
    auto cmp = [&](u32 x0, u32 y0, u32 x1, u32 y1) {
        unsigned n = 0;
        for (u32 y = y0; y < y1; ++y)
            for (u32 x = x0; x < x1; ++x)
                if (g.color24(x, y) != r.color24(x, y)) {
                    if (n == 0U) std::printf("    region (%u,%u): first diff (%u,%u) sw %06X gl %06X\n", x0, y0, x, y, r.color24(x, y), g.color24(x, y));
                    ++n;
                }
        ortho += n;
    };
    cmp(300, 300, 380, 316);   // indirect quads
    cmp(400, 400, 420, 420);   // z texture quad
    cmp(0, 400, 300, 528);     // untouched by the perspective part
    std::printf("    orthographic parts: %u colour diffs\n", ortho);
    CHECK_EQ(ortho, 0U);
}

TEST_CASE(gles_more_state) {
    Twin t;
    t.scene();
    // TEV: scale 1/2 without rounding, bias -128, invalid konst selection
    t.bpw(0xE2, 3U | (60U << 12));
    t.bpw(bp::TEV_COLOR_ENV, 15U | (13U << 4) | (2U << 8) | (15U << 12) | (1U << 19) | (3U << 20));
    t.quad(0, 0, 8, 8, -0.5f, 0xFFFFFFFFU);
    t.bpw(0xE2, 200U | (60U << 12));
    t.bpw(bp::TEV_COLOR_ENV, 2U | (15U << 4) | (15U << 8) | (15U << 12) | (2U << 16) | (1U << 19));
    t.quad(10, 0, 8, 8, -0.5f, 0xFFFFFFFFU);
    t.bpw(bp::TEV_COLOR_ENV, 14U | (15U << 4) | (15U << 8) | (15U << 12) | (1U << 19));
    t.bpw(bp::TEV_KSEL, (1U << 2) | (9U << 4));
    t.quad(20, 0, 8, 8, -0.5f, 0xFFFFFFFFU);
    t.bpw(bp::TEV_KSEL, 1U << 2);
    t.bpw(bp::TEV_COLOR_ENV, 10U | (15U << 4) | (15U << 8) | (15U << 12) | (1U << 19));
    // early z with update, then a failing alpha test: depth written, colour kept
    t.bpw(bp::ZCOMPARE, 0x40);
    t.bpw(bp::ZMODE, 1U | (7U << 1) | (1U << 4));
    t.bpw(bp::ALPHA_COMPARE, 200U | (4U << 16) | (0U << 19) | (1U << 22));
    t.quad(40, 0, 8, 8, -0.75f, 0x00FF0010U);
    t.bpw(bp::ALPHA_COMPARE, (7U << 16) | (7U << 19));
    // early z test without update over the previous quad
    t.bpw(bp::ZMODE, 1U | (7U << 1));
    t.quad(40, 4, 8, 8, -0.1f, 0x808000FFU);
    // z test without update
    t.bpw(bp::ZCOMPARE, 0);
    t.bpw(bp::ZMODE, 1U | (7U << 1));
    t.quad(50, 0, 8, 8, -0.25f, 0x0000FFFFU);
    t.bpw(bp::ZMODE, 0);
    // z texture 8 and 24 bits
    std::vector<u8> img(64);
    for (u32 i = 0; i < 16; ++i) { img[2 * i] = 0x12; img[2 * i + 1] = 0x34; img[32 + 2 * i] = 0x56; img[33 + 2 * i] = 0x78; }
    t.ram(0x2000, img);
    t.tex_scene(6, 4, 4, 0x2000);
    t.bpw(bp::ZMODE, 0x1F);
    t.bpw(bp::BIAS, 0x100000);
    for (u32 f = 0; f < 3; ++f) {
        t.bpw(bp::ZTEX2, f | (2U << 2));
        const float x0 = 60.0f + 10.0f * static_cast<float>(f);
        t.tprim(0x80, {{x0, 0, -0.5f, 0xFFFFFFFFU, 0, 0}, {x0 + 4, 0, -0.5f, 0xFFFFFFFFU, 1, 0}, {x0 + 4, 4, -0.5f, 0xFFFFFFFFU, 1, 1}, {x0, 4, -0.5f, 0xFFFFFFFFU, 0, 1}});
    }
    t.bpw(bp::ZTEX2, 0);
    t.bpw(bp::ZMODE, 0);
    // LOD bias and per-block LOD on a perspective mipmapped texture (8x8 red / 4x4 blue / 2x2 green)
    std::vector<u8> mip(128 + 32 + 32);
    for (std::size_t i = 0; i < 128; i += 2) { mip[i] = 0xF8; mip[i + 1] = 0x00; }
    for (std::size_t i = 128; i < 160; i += 2) { mip[i] = 0x00; mip[i + 1] = 0x1F; }
    for (std::size_t i = 160; i < 192; i += 2) { mip[i] = 0x07; mip[i + 1] = 0xE0; }
    t.ram(0x3000, mip);
    t.bpw(0x88, 7U | (7U << 10) | (4U << 20));
    t.bpw(0x94, 0x3000U >> 5);
    t.bpw(bp::SU_SSIZE, 7); t.bpw(bp::SU_TSIZE, 7);
    t.bpw(0x84, 32U << 8);
    t.bpw(0x80, 1U | (1U << 2) | (1U << 5) | (14U << 9));
    t.tprim(0x80, {{100, 0, -0.5f, 0xFFFFFFFFU, 0, 0}, {104, 0, -0.5f, 0xFFFFFFFFU, 1, 0}, {104, 4, -0.5f, 0xFFFFFFFFU, 1, 1}, {100, 4, -0.5f, 0xFFFFFFFFU, 0, 1}});
    t.bpw(0x80, 1U | (1U << 2) | (1U << 5) | (16U << 9));
    t.tprim(0x80, {{110, 0, -0.5f, 0xFFFFFFFFU, 0, 0}, {114, 0, -0.5f, 0xFFFFFFFFU, 1, 0}, {114, 4, -0.5f, 0xFFFFFFFFU, 1, 1}, {110, 4, -0.5f, 0xFFFFFFFFU, 0, 1}});
    t.xff(xf::PROJECTION, {1.2f, 0.0f, 1.6f, 0.0f, -1.0f / 9.0f, -10.0f / 9.0f});
    t.xfw(xf::PROJECTION + 6, 0);
    t.bpw(0x80, 1U | (1U << 2) | (2U << 5) | (1U << 4) | (1U << 7));
    t.tprim(0x80, {{-1.0f, 0.0f, -1.5f, 0xFFFFFFFFU, 0, 0}, {1.0f, 0.0f, -1.5f, 0xFFFFFFFFU, 6, 0},
                   {1.0f, 0.6f, -8.0f, 0xFFFFFFFFU, 6, 12}, {-1.0f, 0.6f, -8.0f, 0xFFFFFFFFU, 0, 12}});
    CHECK(t.run());
    const Diff d = t.diff();
    report("TEV scale/bias, z, ztex, LOD", d);
    CHECK_EQ(d.color, 0U);
    CHECK_EQ(d.depth, 0U);
}

TEST_CASE(gles_efb_copy_and_clear) {
    Twin t;
    t.scene();
    t.quad(0, 0, 32, 16, -0.5f, 0x3366CCFFU);
    t.bpw(bp::COPY_FILTER0, (21U << 12) | (22U << 18));
    t.bpw(bp::COPY_FILTER1, 21U);
    t.bpw(bp::EFB_TL, 0); t.bpw(bp::EFB_WH, 31U | (15U << 10));
    t.bpw(bp::EFB_ADDR, 0x100000U >> 5); t.bpw(bp::EFB_STRIDE, 4);
    t.bpw(bp::CLEAR_AR, 0x0011); t.bpw(bp::CLEAR_GB, 0x2233); t.bpw(bp::CLEAR_Z, 0x00ABCD);
    t.bpw(bp::ZMODE, 0x10);
    t.bpw(bp::TRIGGER_EFB_COPY, (12U << 3) | 0x800U);   // RGBA8 copy + clear
    t.quad(4, 4, 8, 8, -0.5f, 0xFF0000FFU);            // drawn over the clear on the GPU
    CHECK(t.run());
    std::vector<u8> a(1024), b(1024);
    CHECK(t.sw.bus.dma_read(0x100000, a) == mem::BusStatus::Ok);
    CHECK(t.gl.bus.dma_read(0x100000, b) == mem::BusStatus::Ok);
    CHECK(a == b);
    const Diff d = t.diff();
    report("copy + clear + redraw", d);
    CHECK_EQ(d.color, 0U);
    CHECK_EQ(d.depth, 0U);
}

// Display copies encoded on the GPU (GpuCopies): the RAM bytes, read back only
// when touched, must be exactly the software XFB encoder's, for every filter,
// gamma, scale, clamp and pixel format path; the GPU clear must match too.
TEST_CASE(gles_xfb_copies_on_the_gpu) {
    struct Case { const char* name; u32 fmt, trigger_bits, yscale, f0, f1, top, w, h, stride; };
    const Case cases[] = {
        {"plain 640x480", 0, 0, 256, (21U << 12) | (22U << 18), 21U, 0, 640, 480, 1280},
        {"filter + clamps", 0, 3U, 256, 8U | (8U << 6) | (10U << 12) | (12U << 18), 10U | (8U << 6) | (8U << 12), 10, 320, 200, 640},
        {"wrapping filter", 0, 0, 256, 63U | (63U << 6) | (63U << 12), 0U, 0, 64, 64, 128},
        {"gamma 1.7", 0, 1U << 7, 256, (21U << 12) | (22U << 18), 21U, 0, 200, 100, 416},
        {"gamma 2.2", 0, 2U << 7, 256, (21U << 12) | (22U << 18), 21U, 0, 200, 100, 416},
        {"y scale up", 0, 0, 128, (21U << 12) | (22U << 18), 21U, 0, 320, 200, 640},
        {"y scale invert", 0, 1U << 10, 512, (21U << 12) | (22U << 18), 21U, 0, 320, 200, 640},
        {"rows with gaps", 0, 0, 256, (21U << 12) | (22U << 18), 21U, 4, 100, 50, 1024},
        {"RGBA6", 1, 0, 256, (21U << 12) | (22U << 18), 21U, 0, 320, 240, 640},
        {"RGB565", 2, 0, 256, (21U << 12) | (22U << 18), 21U, 0, 320, 240, 640},
    };
    for (const Case& c : cases) {
        Twin t(true);
        t.scene();
        t.bpw(bp::ZCOMPARE, c.fmt);
        t.prim(0x80, {{0, 0, -0.5f, 0xFF2010FFU}, {640, 0, -0.5f, 0x10F040FFU}, {640, 528, -0.5f, 0x2040FFFFU}, {0, 528, -0.5f, 0xF0F0F0FFU}});
        t.quad(100, 60, 50, 30, -0.4f, 0x00FF80FFU);
        t.bpw(bp::COPY_FILTER0, c.f0);
        t.bpw(bp::COPY_FILTER1, c.f1);
        t.bpw(bp::COPY_YSCALE, c.yscale);
        t.bpw(bp::EFB_TL, c.top << 10); t.bpw(bp::EFB_WH, (c.w - 1U) | ((c.h - 1U) << 10));
        t.bpw(bp::EFB_ADDR, 0x100000U >> 5); t.bpw(bp::EFB_STRIDE, c.stride >> 5);
        t.bpw(bp::CLEAR_AR, 0x0011); t.bpw(bp::CLEAR_GB, 0x2233); t.bpw(bp::CLEAR_Z, 0x00ABCD);
        t.bpw(bp::ZMODE, 0x10);
        t.bpw(bp::TRIGGER_EFB_COPY, 0x4000U | 0x800U | c.trigger_bits);
        t.quad(4, 4, 8, 8, -0.5f, 0xFF0000FFU);
        CHECK(t.run());
        if (t.gl.gpu.gpu_xfb_copies() != 1U) std::printf("    %s: CPU path: %s\n", c.name, t.gl.gpu.last_fallback().c_str());
        CHECK_EQ(t.gl.gpu.gpu_xfb_copies(), 1U);
        CHECK(t.gl.bus.lazy_ranges() == 1U);
        std::vector<u8> a(0x100000), b(0x100000);
        CHECK(t.sw.bus.dma_read(0x100000, a) == mem::BusStatus::Ok);
        CHECK(t.gl.bus.dma_read(0x100000, b) == mem::BusStatus::Ok);
        CHECK(t.gl.bus.lazy_ranges() == 0U);
        unsigned diffs = 0;
        for (std::size_t i = 0; i < a.size(); ++i) diffs += a[i] != b[i] ? 1U : 0U;
        std::printf("    %s: XFB bytes that differ %u\n", c.name, diffs);
        CHECK_EQ(diffs, 0U);
        const Diff d = t.diff();
        report(c.name, d);
        CHECK_EQ(d.color, 0U);
        CHECK_EQ(d.depth, 0U);
    }
    for (const u32 blend : {0x08U, 0x10U}) { // RGBA6 clears of only the colour, only the alpha
        Twin t(true);
        t.scene();
        t.bpw(bp::ZCOMPARE, 1);
        t.prim(0x80, {{0, 0, -0.5f, 0xFF2010C0U}, {640, 0, -0.5f, 0x10F04020U}, {640, 528, -0.5f, 0x2040FF80U}, {0, 528, -0.5f, 0xF0F0F0FFU}});
        t.bpw(bp::EFB_TL, 8U | (4U << 10)); t.bpw(bp::EFB_WH, 199U | (99U << 10));
        t.bpw(bp::EFB_ADDR, 0x100000U >> 5); t.bpw(bp::EFB_STRIDE, 416U >> 5);
        t.bpw(bp::COPY_YSCALE, 256);
        t.bpw(bp::CLEAR_AR, 0x5577); t.bpw(bp::CLEAR_GB, 0x99BB); t.bpw(bp::CLEAR_Z, 0x123456);
        t.bpw(bp::BLENDMODE, blend);
        t.bpw(bp::TRIGGER_EFB_COPY, 0x4000U | 0x800U);
        CHECK(t.run());
        CHECK_EQ(t.gl.gpu.gpu_xfb_copies(), 1U);
        CHECK_EQ(t.gl.gpu.cpu_fallback_copies(), 0U);
        std::vector<u8> a(416U * 100U), b(416U * 100U);
        CHECK(t.sw.bus.dma_read(0x100000, a) == mem::BusStatus::Ok);
        CHECK(t.gl.bus.dma_read(0x100000, b) == mem::BusStatus::Ok);
        CHECK(a == b);
        const Diff d = t.diff();
        report(blend == 0x08U ? "RGBA6 colour-only clear" : "RGBA6 alpha-only clear", d);
        CHECK_EQ(d.color, 0U);
        CHECK_EQ(d.depth, 0U);
    }
    {   // a newer copy over the same rows drops the older one without reading it back
        Twin t(true);
        t.scene();
        t.quad(0, 0, 64, 32, -0.5f, 0x3366CCFFU);
        for (int k = 0; k < 2; ++k) {
            t.bpw(bp::COPY_YSCALE, 256);
            t.bpw(bp::EFB_TL, 0); t.bpw(bp::EFB_WH, 63U | (31U << 10));
            t.bpw(bp::EFB_ADDR, 0x100000U >> 5); t.bpw(bp::EFB_STRIDE, 128U >> 5);
            t.bpw(bp::TRIGGER_EFB_COPY, 0x4000U);
            t.quad(0, 0, 64, 32, -0.5f, 0x80FF20FFU);
        }
        CHECK(t.run());
        CHECK(t.gl.bus.lazy_ranges() == 1U);
        const u64 fills = t.gl.bus.lazy_fills();
        std::vector<u8> a(128U * 32U), b(128U * 32U);
        CHECK(t.sw.bus.dma_read(0x100000, a) == mem::BusStatus::Ok);
        CHECK(t.gl.bus.dma_read(0x100000, b) == mem::BusStatus::Ok);
        CHECK(t.gl.bus.lazy_fills() == fills + 1U);
        CHECK(a == b);
    }
    {   // a CPU write inside a pending copy: the copy appears first, then the write
        Twin t(true);
        t.scene();
        t.quad(0, 0, 64, 32, -0.5f, 0x3366CCFFU);
        t.bpw(bp::COPY_YSCALE, 256);
        t.bpw(bp::EFB_TL, 0); t.bpw(bp::EFB_WH, 63U | (31U << 10));
        t.bpw(bp::EFB_ADDR, 0x100000U >> 5); t.bpw(bp::EFB_STRIDE, 128U >> 5);
        t.bpw(bp::TRIGGER_EFB_COPY, 0x4000U);
        CHECK(t.run());
        const std::vector<u8> w{1, 2, 3, 4};
        t.ram(0x100040, w);
        std::vector<u8> a(128U * 32U), b(128U * 32U);
        CHECK(t.sw.bus.dma_read(0x100000, a) == mem::BusStatus::Ok);
        CHECK(t.gl.bus.dma_read(0x100000, b) == mem::BusStatus::Ok);
        CHECK(a == b);
    }
}

// Texture copies encoded on the GPU: the RAM bytes must be exactly the software
// encoder's for every copy format, from every EFB pixel format (depth too),
// with half scale, intensity (YUV), gamma, the copy filter and clamps.
TEST_CASE(gles_texture_copies_on_the_gpu) {
    struct Flags { const char* name; u32 bits, f0, f1; };
    const Flags flags[] = {
        {"plain", 0, (21U << 12) | (22U << 18), 21U},
        {"half", 0x200U, (21U << 12) | (22U << 18), 21U},
        {"intensity", 0x18000U, (21U << 12) | (22U << 18), 21U},
        {"gamma 2.2 + filter + clamps", (2U << 7) | 3U, 8U | (8U << 6) | (10U << 12) | (12U << 18), 10U | (8U << 6) | (8U << 12)},
        {"half + intensity + wrap", 0x18200U, 63U | (63U << 6) | (63U << 12), 0U},
    };
    unsigned total = 0, bad = 0;
    for (u32 pf = 0; pf < 4; ++pf) {
        Twin t(true);
        t.scene();
        t.bpw(bp::ZCOMPARE, pf);
        t.bpw(bp::ZMODE, 0x1F); // depth test always passes, depth written
        t.prim(0x80, {{0, 0, -0.2f, 0xFF2010C0U}, {640, 0, -0.5f, 0x10F04020U}, {640, 528, -0.9f, 0x2040FF80U}, {0, 528, -0.6f, 0xF0F0F0FFU}});
        t.quad(30, 20, 20, 12, -0.4f, 0x00FF8040U);
        u32 k = 0;
        for (u32 cf = 0; cf < 13; ++cf)
            for (const Flags& f : flags) {
                const u32 tf = cf < 8U ? cf * 2U : (cf - 8U) * 2U + 1U;
                t.bpw(bp::COPY_FILTER0, f.f0);
                t.bpw(bp::COPY_FILTER1, f.f1);
                t.bpw(bp::EFB_TL, 10U | (6U << 10)); t.bpw(bp::EFB_WH, 63U | (39U << 10));
                t.bpw(bp::EFB_ADDR, (0x10000U + k * 0x4000U) >> 5); t.bpw(bp::EFB_STRIDE, 1024U >> 5);
                t.bpw(bp::TRIGGER_EFB_COPY, (tf << 3) | f.bits);
                ++k;
            }
        CHECK(t.run());
        CHECK_EQ(t.gl.gpu.gpu_texture_copies(), static_cast<u64>(k));
        if (t.gl.gpu.cpu_fallback_copies() != 0U) std::printf("    CPU path: %s\n", t.gl.gpu.last_fallback().c_str());
        k = 0;
        for (u32 cf = 0; cf < 13; ++cf)
            for (const Flags& f : flags) {
                std::vector<u8> a(0x4000), b(0x4000);
                CHECK(t.sw.bus.dma_read(0x10000U + k * 0x4000U, a) == mem::BusStatus::Ok);
                CHECK(t.gl.bus.dma_read(0x10000U + k * 0x4000U, b) == mem::BusStatus::Ok);
                unsigned d = 0, used = 0;
                for (std::size_t i = 0; i < a.size(); ++i) { d += a[i] != b[i] ? 1U : 0U; used += a[i] != 0U ? 1U : 0U; }
                if (used <= 64U) std::printf("    empty: pixel format %u, copy format %u, %s\n", pf, cf, f.name);
                CHECK(used > 64U); // the copy wrote real content
                if (d != 0U) {
                    ++bad;
                    std::printf("    pixel format %u, copy format %u, %s: %u bytes differ\n", pf, cf, f.name, d);
                }
                ++total;
                ++k;
            }
        CHECK(t.gl.bus.lazy_ranges() == 0U);
    }
    std::printf("    %u texture copies compared, %u differ\n", total, bad);
    CHECK_EQ(bad, 0U);
}

// Render to texture without reading back (Dolphin's texture cache keeps EFB
// copies on the GPU): a texture copy, then a textured draw that samples its
// address, decodes the texture on the GPU from the copy; the EFB must be the
// software result, and the copies must stay unread in RAM.
TEST_CASE(gles_textures_sampled_from_gpu_copies) {
    Twin t(true);
    t.scene();
    t.prim(0x80, {{0, 0, -0.5f, 0xFF2010C0U}, {64, 0, -0.5f, 0x10F04020U}, {64, 32, -0.5f, 0x2040FF80U}, {0, 32, -0.5f, 0xF0F0F0FFU}});
    t.quad(10, 8, 20, 12, -0.4f, 0x00FF8040U);
    // GX texture format, the copy format that writes it, bytes per row of blocks for 64 texels
    struct F { u32 tex, copy, row; };
    const F fs[] = {{0, 0, 256}, {1, 8, 256}, {2, 2, 256}, {3, 3, 512}, {4, 4, 512}, {5, 5, 512}, {6, 6, 1024}};
    u32 k = 0;
    for (const F& f : fs) {
        const u32 addr = 0x40000U + k * 0x8000U;
        const u32 tf = f.copy < 8U ? f.copy * 2U : (f.copy - 8U) * 2U + 1U;
        t.bpw(bp::COPY_FILTER0, (21U << 12) | (22U << 18));
        t.bpw(bp::COPY_FILTER1, 21U);
        t.bpw(bp::EFB_TL, 0); t.bpw(bp::EFB_WH, 63U | (31U << 10));
        t.bpw(bp::EFB_ADDR, addr >> 5); t.bpw(bp::EFB_STRIDE, f.row >> 5);
        t.bpw(bp::TRIGGER_EFB_COPY, tf << 3);
        t.tex_scene(f.tex, 64, 32, addr);
        const float y = 40.0f + static_cast<float>(k) * 40.0f;
        t.tprim(0x80, {{300, y, -0.5f, 0xFFFFFFFFU, 0, 0}, {364, y, -0.5f, 0xFFFFFFFFU, 1, 0},
                       {364, y + 32, -0.5f, 0xFFFFFFFFU, 1, 1}, {300, y + 32, -0.5f, 0xFFFFFFFFU, 0, 1}});
        t.scene(); // back to vertex colours for the next copy source (unchanged in the EFB)
        ++k;
    }
    CHECK(t.run());
    CHECK_EQ(t.gl.gpu.gpu_texture_copies(), static_cast<u64>(k));
    CHECK_EQ(t.gl.be->textures_from_copies(), static_cast<u64>(k));
    CHECK(t.gl.bus.lazy_ranges() == k); // nothing was read back
    const Diff d = t.diff();
    report("textures from GPU copies", d);
    CHECK_EQ(d.color, 0U);
    CHECK_EQ(d.depth, 0U);
    // a CPU write into a copy: the next draw reads the texture from RAM again
    const std::vector<u8> w{0xFF, 0x00, 0xFF, 0x00};
    t.ram(0x40000U + 6U * 0x8000U, w);
    t.tex_scene(6, 64, 32, 0x40000U + 6U * 0x8000U);
    t.tprim(0x80, {{400, 40, -0.5f, 0xFFFFFFFFU, 0, 0}, {464, 40, -0.5f, 0xFFFFFFFFU, 1, 0},
                   {464, 72, -0.5f, 0xFFFFFFFFU, 1, 1}, {400, 72, -0.5f, 0xFFFFFFFFU, 0, 1}});
    CHECK(t.run());
    CHECK_EQ(t.gl.be->textures_from_copies(), static_cast<u64>(k));
    const Diff d2 = t.diff();
    report("after a CPU write", d2);
    CHECK_EQ(d2.color, 0U);
}

// Specialized programs are really used when enabled (the second pass of this
// suite runs every scene that way).
// Fast attributes (GPU-interpolated varyings, Backend::set_default_fast_attributes):
// not bit-exact by design (the GPU's interpolation rounds differently); the vertex values
// lie on the software renderer's attribute planes, so the same scenes must stay within a
// step or two of it.
TEST_CASE(gles_fast_attributes_stay_close) {
    gles::Backend::set_default_fast_attributes(true);
    struct Reset { ~Reset() { gles::Backend::set_default_fast_attributes(false); } } reset;
    {
        Twin t;
        CHECK(t.gl.be->fast_attributes());
        t.scene();
        t.prim(0x90, {{0, 0, -0.5f, 0xFF0000FFU}, {200, 0, -0.5f, 0x00FF00FFU}, {0, 150, -0.5f, 0x0000FF80U}});
        t.prim(0x90, {{100.3f, 20.7f, -0.5f, 0xABCDEFFFU}, {400.9f, 33.1f, -0.5f, 0x123456FFU}, {170.2f, 300.6f, -0.5f, 0x80FF00FFU}});
        t.bpw(bp::ZMODE, 1U | (7U << 1) | (1U << 4));
        t.prim(0x90, {{10, 100, -0.9f, 0xFF00FFFFU}, {200, 110, -0.1f, 0xFF00FFFFU}, {30, 250, -0.5f, 0xFF00FFFFU}});
        t.bpw(bp::ZMODE, 1U | (3U << 1) | (1U << 4));
        t.prim(0x90, {{0, 120, -0.5f, 0x00FFFFFFU}, {220, 130, -0.5f, 0x00FFFFFFU}, {20, 260, -0.5f, 0x00FFFFFFU}});
        CHECK(t.run());
        const Diff d = t.diff();
        report("fast: gradients + depth", d);
        CHECK(d.color < 50U);          // measured with Mesa: 1 pixel, 1 step
        CHECK(d.max_channel <= 2U);
        CHECK(d.max_depth <= 4U);      // measured: 2 (of 2^24)
    }
    {
        Twin t;
        t.scene();
        t.ram(0x2000, tile565());
        t.tex_scene(4, 4, 4, 0x2000);
        t.bpw(0x80, 1U | (1U << 2) | (1U << 4));
        t.tprim(0x80, {{40, 0, -0.5f, 0xFFFFFFFFU, 0, 0}, {104, 0, -0.5f, 0xFFFFFFFFU, 1, 0}, {104, 64, -0.5f, 0xFFFFFFFFU, 1, 1}, {40, 64, -0.5f, 0xFFFFFFFFU, 0, 1}});
        t.bpw(0x84, 32U << 8);
        t.bpw(0x80, (1U << 4) | (1U << 7) | (2U << 5) | 1U | (1U << 2));
        t.tprim(0x80, {{200, 100, -0.5f, 0xFFFFFFFFU, 0, 0}, {300, 120, -0.5f, 0xFFFFFFFFU, 8, 0}, {280, 220, -0.5f, 0xFFFFFFFFU, 8, 8}, {190, 200, -0.5f, 0xFFFFFFFFU, 0, 8}});
        // perspective
        t.xff(xf::PROJECTION, {1.2f, 0.0f, 1.6f, 0.0f, -1.0f / 9.0f, -10.0f / 9.0f});
        t.xfw(xf::PROJECTION + 6, 0);
        t.bpw(bp::TEV_COLOR_ENV, 15U | (8U << 4) | (10U << 8) | (15U << 12) | (1U << 19));
        t.tprim(0x80, {{-1.0f, -0.6f, -1.5f, 0xFF8000FFU, 0, 0}, {1.0f, -0.6f, -1.5f, 0x00FF80FFU, 4, 0},
                       {1.0f, 0.6f, -6.0f, 0x8000FFFFU, 4, 4}, {-1.0f, 0.6f, -6.0f, 0xFFFFFFFFU, 0, 4}});
        CHECK(t.run());
        const Diff d = t.diff();
        report("fast: textures + perspective", d);
        CHECK(d.color < 50U);          // measured with Mesa: 2 pixels, 1 step
        CHECK(d.max_channel <= 2U);
        CHECK(d.max_depth <= 4U);
    }
}

// Primitives go to the backend in batches: identical BP rewrites and XF matrix writes
// keep the batch, a changed BP register, a viewport change or a token end it; the
// pixels stay the software renderer's
TEST_CASE(gles_primitives_are_drawn_in_batches) {
    Twin t;
    t.scene();
    CHECK(t.run());
    const u64 b0 = t.gl.gpu.draw_batches();
    const u64 p0 = t.gl.gpu.batched_primitives();
    t.quad(0, 0, 40, 30, -0.5f, 0x3366CCFFU);
    t.bpw(bp::GENMODE, 1U << 4);                        // same value as before: no batch end
    t.quad(50, 0, 40, 30, -0.4f, 0xFF2010FFU);
    t.xff(0, {1, 0, 0, 30, 0, 1, 0, 40, 0, 0, 1, 0});  // a matrix: transformed per vertex, no batch end
    t.quad(100, 0, 40, 30, -0.3f, 0x10FF80FFU);
    t.bpw(bp::ZMODE, 0x07U);                            // z compare always, update: ends the batch
    t.quad(0, 100, 60, 60, -0.9f, 0xFFFFFFFFU);
    t.xff(xf::VIEWPORT, {300.0f, 250.0f, 16777215.0f, 662.0f, 606.0f, 16777215.0f}); // ends it
    t.quad(200, 100, 60, 60, -0.2f, 0x808080FFU);
    t.bpw(bp::PE_TOKEN, 0x1234U);                       // a token ends it
    t.quad(300, 100, 60, 60, -0.2f, 0x804020FFU);
    CHECK(t.run());                                     // (the harness draws the last batch)
    const u64 batches = t.gl.gpu.draw_batches() - b0, prims = t.gl.gpu.batched_primitives() - p0;
    std::printf("    %llu primitives in %llu batches\n", static_cast<unsigned long long>(prims), static_cast<unsigned long long>(batches));
    CHECK_EQ(prims, 6U);
    CHECK_EQ(batches, 4U);
    const Diff d = t.diff();
    report("batches", d);
    CHECK_EQ(d.color, 0U);
    CHECK_EQ(d.depth, 0U);
}

TEST_CASE(gles_specialized_programs_draw) {
    Twin t;
    t.gl.be->set_specialization(0);
    t.scene();
    t.quad(0, 0, 32, 16, -0.5f, 0x3366CCFFU);
    CHECK(t.run());
    // built at the first draw (finished at once, or in the background with
    // KHR_parallel_shader_compile: then drawn with it as soon as it is ready)
    for (int k = 0; k < 50 && t.gl.be->specialized_draws() == 0U; ++k) {
        t.quad(40, 0, 32, 16, -0.5f, 0x80FF20FFU);
        CHECK(t.run());
    }
    CHECK(t.gl.be->specialized_builds() >= 1U);
    CHECK(t.gl.be->specialized_draws() >= 1U);
    // every draw is either specialized or counted with its ubershader reason
    const auto uw = t.gl.be->ubershader_draws();
    CHECK_EQ(uw[2], 0U);
    CHECK(t.gl.be->specialization_failures().empty());
    CHECK_EQ(t.gl.be->specialized_draws() + uw[0] + uw[1] + uw[2], t.gl.be->draws());
    const Diff d = t.diff();
    report("specialized", d);
    CHECK_EQ(d.color, 0U);
    CHECK_EQ(d.depth, 0U);
}

// Program binaries kept between sessions: a first backend builds the specialized
// program and writes its binary; a second one (a new session) loads it instead of
// compiling, and draws the same pixels. Drivers without binary formats skip the cache.
TEST_CASE(gles_specialized_programs_come_back_from_the_shader_cache) {
    char dir_template[] = "/tmp/orca-shader-cache-XXXXXX";
    const char* dir = ::mkdtemp(dir_template);
    CHECK(dir != nullptr);
    if (dir == nullptr) return;
    gles::Backend::set_default_shader_cache(dir);
    gles::Backend::set_default_specialization(0, false);
    u64 writes = 0;
    for (int session = 0; session < 2; ++session) {
        Twin t;
        t.scene();
        t.quad(0, 0, 32, 16, -0.5f, 0x3366CCFFU);
        t.quad(40, 0, 32, 16, -0.5f, 0x80FF20FFU);
        CHECK(t.run());
        CHECK(t.gl.be->specialized_draws() >= 1U);
        const Diff d = t.diff();
        CHECK_EQ(d.color, 0U);
        CHECK_EQ(d.depth, 0U);
        if (session == 0) {
            writes = t.gl.be->shader_cache_writes();
            std::printf("    shader cache: %llu programs written\n", static_cast<unsigned long long>(writes));
        } else if (writes > 0U) {
            CHECK(t.gl.be->shader_cache_hits() >= 1U);
            std::printf("    shader cache: %llu programs loaded\n", static_cast<unsigned long long>(t.gl.be->shader_cache_hits()));
        } else {
            std::printf("    shader cache: no program binary formats here\n");
        }
    }
    gles::Backend::set_default_shader_cache("");
    gles::Backend::set_default_specialization(g_specialized ? 0 : -1, false);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// Specialized programs built on compiler threads (three here, pinned to CPU 0; EGL contexts sharing the
// objects): the draws use the ubershader until the program is linked, then the
// specialized one; the pixels are the software renderer's throughout
TEST_CASE(gles_specialized_programs_on_the_compiler_thread) {
    gles::Backend::set_default_specialization(0, true);
    gles::Backend::set_default_specialization_thread(true);
    gles::Backend::set_default_compile_threads(3, {0});
    {
        Twin t;
        t.scene();
        t.quad(0, 0, 32, 16, -0.5f, 0x3366CCFFU);
        CHECK(t.run());
        for (int k = 0; k < 400 && t.gl.be->specialized_draws() == 0U; ++k) {
            t.quad(40, 0, 32, 16, -0.5f, 0x80FF20FFU);
            CHECK(t.run());
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK(t.gl.be->specialization_thread());
        CHECK(t.gl.be->specialized_builds() >= 1U);
        CHECK(t.gl.be->specialized_draws() >= 1U);
        CHECK(t.gl.be->specialization_compiled() >= 1U);
        std::printf("    compiler thread: %llu programs, %.1f ms compiling\n",
                    static_cast<unsigned long long>(t.gl.be->specialized_builds()),
                    static_cast<double>(t.gl.be->specialization_compile_ns()) / 1e6);
        const Diff d = t.diff();
        report("specialized on the compiler thread", d);
        CHECK_EQ(d.color, 0U);
        CHECK_EQ(d.depth, 0U);
    }
    gles::Backend::set_default_compile_threads(1);
    gles::Backend::set_default_specialization(g_specialized ? 0 : -1, false);
}

// Specialized programs with their loops written out (texture coordinates, indirect
// stages, TEV stages): several stages, indirect texturing and textures, drawn until the
// specialized programs are in use, must give the software renderer's pixels.
TEST_CASE(gles_specialized_unrolled_programs_match) {
    Twin t;
    t.gl.be->set_specialization(0);
    t.scene();
    t.ram(0x2000, tile565());
    t.ram(0x3000, std::vector<u8>(32, 0xAB));
    auto draw = [&](float y0) {
        t.tex_scene(4, 4, 4, 0x2000);
        t.bpw(0x80, 1U | (1U << 2) | (1U << 4));
        // three stages: texture * rasterized colour, + konstant, compare
        t.bpw(bp::GENMODE, (1U << 4) | 1U | (2U << 10));
        t.bpw(bp::TEV_COLOR_ENV, 15U | (8U << 4) | (10U << 8) | (15U << 12) | (1U << 19));
        t.bpw(bp::TEV_COLOR_ENV + 2, 0U | (15U << 4) | (15U << 8) | (14U << 12) | (1U << 19));
        t.bpw(bp::TEV_COLOR_ENV + 4, 15U | (0U << 4) | (12U << 8) | (2U << 12) | (3U << 16) | (1U << 19));
        t.bpw(bp::TEV_ALPHA_ENV + 2, (5U << 4) | (7U << 7) | (7U << 10) | (7U << 13) | (1U << 19));
        t.bpw(bp::TEV_ALPHA_ENV + 4, (5U << 4) | (7U << 7) | (7U << 10) | (7U << 13) | (1U << 19));
        t.tprim(0x80, {{10, y0, -0.5f, 0xFF8040FFU, 0, 0}, {90, y0, -0.5f, 0x40FF80FFU, 3, 0},
                       {90, y0 + 60, -0.5f, 0x8040FFFFU, 3, 3}, {10, y0 + 60, -0.5f, 0xFFFFFFFFU, 0, 3}});
        // indirect texture offset on one stage
        t.bpw(bp::TEV_COLOR_ENV, 8U | (15U << 4) | (15U << 8) | (15U << 12) | (1U << 19));
        t.bpw(0x89, 7U | (3U << 10) | (1U << 20));
        t.bpw(0x95, 0x3000U >> 5);
        t.bpw(bp::GENMODE, (1U << 4) | 1U | (1U << 16));
        t.bpw(bp::IREF, 1U);
        t.bpw(bp::IND_MTXA, 512U | (1U << 22)); t.bpw(bp::IND_MTXA + 1, 0); t.bpw(bp::IND_MTXA + 2, 1U << 22);
        t.bpw(bp::IND_CMD, (1U << 9) | (1U << 7));
        t.tprim(0x80, {{120, y0, -0.5f, 0xFFFFFFFFU, 0, 0}, {160, y0, -0.5f, 0xFFFFFFFFU, 1, 0},
                       {160, y0 + 40, -0.5f, 0xFFFFFFFFU, 1, 1}, {120, y0 + 40, -0.5f, 0xFFFFFFFFU, 0, 1}});
        t.bpw(bp::IND_CMD, 0);
        CHECK(t.run());
    };
    for (int k = 0; k < 40 && t.gl.be->specialized_draws() < 4U; ++k) draw(static_cast<float>(2 * k));
    std::printf("    %llu specialized programs built, %llu of %llu draws with them\n",
                static_cast<unsigned long long>(t.gl.be->specialized_builds()),
                static_cast<unsigned long long>(t.gl.be->specialized_draws()),
                static_cast<unsigned long long>(t.gl.be->draws()));
    CHECK(t.gl.be->specialized_draws() >= 4U);
    const Diff d = t.diff();
    report("specialized, unrolled", d);
    CHECK_EQ(d.color, 0U);
    CHECK_EQ(d.depth, 0U);
}

// Generated programs (fragment_gen.cpp) against the ubershader on random pipeline
// configurations: TEV stages with random combiners, orders, swap tables and konst
// selects, indirect stages, alpha tests, z modes, z textures, fog and blending (invalid
// ones included). The same commands go to two backends, one drawing every configuration
// with its generated program from the first draw, one with the ubershader only: the
// EFBs (colour and depth) must be the same.
TEST_CASE(gles_generated_programs_match_the_ubershader) {
    Twin gen, uber;
    gen.gl.be->set_specialization(0);
    uber.gl.be->set_specialization(-1);
    u32 seed = 0x2545F491U;
    auto rnd = [&]() { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; };
    auto both = [&](auto&& f) { f(gen); f(uber); };
    both([](Twin& t) {
        t.scene();
        t.ram(0x2000, tile565());
        t.ram(0x3000, std::vector<u8>(32, 0x5C));
        t.tex_scene(4, 4, 4, 0x2000);
        t.bpw(0x80, 1U | (1U << 2) | (1U << 4));
    });
    unsigned configs = 0, mismatched = 0;
    for (int k = 0; k < 48; ++k) {
        std::vector<std::pair<u32, u32>> w;
        const u32 nstages = rnd() % 6U, nind = rnd() % 3U, ncol = 1U + rnd() % 2U;
        w.push_back({bp::GENMODE, 1U | (ncol << 4) | (nstages << 10) | (nind << 16)});
        for (u32 st = 0; st <= nstages; ++st) {
            w.push_back({0xC0U + 2U * st, rnd() & 0xFFFFFFU});
            w.push_back({0xC1U + 2U * st, rnd() & 0xFFFFFFU});
            // a valid indirect stage (the GPU rejects the others): matrix id 0-2 with a
            // matrix, wraps 0-6
            u32 ind = 0;
            if ((rnd() & 1U) != 0U) {
                const u32 mi = rnd() % 4U, mid = mi == 0U ? 0U : rnd() % 3U;
                ind = (rnd() & 0x10007FU) | ((rnd() % 4U) << 7) | (mi << 9) | (mid << 11) | ((rnd() % 7U) << 13) | ((rnd() % 7U) << 16);
            }
            w.push_back({0x10U + st, ind});
        }
        for (u32 r = 0x28; r <= 0x2A; ++r) {
            // texture map 0, raster channel 0, 1, 5, 6 or 7 for both stages
            static const u32 chans[5] = {0, 1, 5, 6, 7};
            const u32 v = (rnd() & 0x078078U) | (chans[rnd() % 5U] << 7) | (chans[rnd() % 5U] << 19);
            w.push_back({r, v});
        }
        w.push_back({bp::IREF, rnd() & 0xFFFFFFU & ~0x1C7U});
        for (u32 r = 0x06; r <= 0x0E; ++r) w.push_back({r, rnd() & 0xFFFFFFU});
        w.push_back({0x25, rnd() & 0xFFFFU});
        for (u32 r = 0xF6; r <= 0xFD; ++r) w.push_back({r, rnd() & 0xFFFFFFU});
        w.push_back({bp::ALPHA_COMPARE, rnd() & 0xFFFFFFU});
        w.push_back({bp::BLENDMODE, (rnd() & 0xFFE7U) | 0x18U});
        w.push_back({bp::ZMODE, rnd() & 0x1FU});
        w.push_back({0x43, (rnd() & 1U) << 6});
        w.push_back({0xF4, rnd() & 0xFFFFFFU});
        w.push_back({0xF5, (rnd() & 3U) == 0U ? ((rnd() % 3U) | ((rnd() % 3U) << 2)) : 0U});
        w.push_back({0x42, rnd() & 0x1FFU});
        // fog: A = 0.5, C = 0.25 (exponent/mantissa fields), random type, projection, range
        w.push_back({0xEE, (126U << 11)});
        w.push_back({0xEF, 0x400000U});
        w.push_back({0xF0, 1U});
        w.push_back({0xF2, rnd() & 0xFFFFFFU});
        w.push_back({0xE8, 0x156U | ((rnd() & 1U) << 10)});
        for (u32 r = 0xE9; r <= 0xED; ++r) w.push_back({r, 0x100100U});
        w.push_back({0xF1, (125U << 11) | ((rnd() & 0xFU) << 20)});
        const float x0 = static_cast<float>(rnd() % 560U), y0 = static_cast<float>(rnd() % 460U);
        const float z = -0.1f - 0.8f * static_cast<float>(rnd() % 100U) / 100.0f;
        const u32 c0 = rnd(), c1 = rnd();
        both([&](Twin& t) {
            for (const auto& [r, v] : w) t.bpw(r, v);
            t.tprim(0x80, {{x0, y0, z, c0, 0, 0}, {x0 + 70, y0, z, c1, 3, 0}, {x0 + 70, y0 + 60, z * 0.5f, c0 ^ c1, 3, 3}, {x0, y0 + 60, z, c1, 0, 3}});
            CHECK(t.run());
        });
        ++configs;
        sw::Efb a, b;
        gen.gl.be->download(a);
        uber.gl.be->download(b);
        unsigned diff = 0;
        for (u32 y = 0; y < sw::kEfbHeight; ++y)
            for (u32 x = 0; x < sw::kEfbWidth; ++x)
                if (a.color24(x, y) != b.color24(x, y) || a.depth24(x, y) != b.depth24(x, y)) ++diff;
        if (diff != 0U) {
            if (mismatched == 0U) std::printf("    configuration %d: %u pixels differ\n", k, diff);
            ++mismatched;
        }
    }
    std::printf("    %u random configurations, %llu generated programs, %llu of %llu draws with them, %u differ from the ubershader\n",
                configs, static_cast<unsigned long long>(gen.gl.be->specialized_builds()),
                static_cast<unsigned long long>(gen.gl.be->specialized_draws()), static_cast<unsigned long long>(gen.gl.be->draws()),
                mismatched);
    CHECK(gen.gl.be->specialized_draws() >= 40U);
    CHECK_EQ(uber.gl.be->specialized_draws(), 0U);
    CHECK_EQ(mismatched, 0U);
}

// Texture copies kept on the GPU only (Dolphin's "store EFB copies to texture
// only"): nothing is read back or deferred (RAM keeps zeros) and the textures
// drawn over the copies still give the software EFB; display copies reach RAM.
TEST_CASE(gles_texture_copies_kept_on_the_gpu_only) {
    gles::Backend::set_default_copies_to_ram(false);
    Twin t(true);
    gles::Backend::set_default_copies_to_ram(true);
    CHECK(!t.gl.be->copies_to_ram());
    t.scene();
    t.prim(0x80, {{0, 0, -0.5f, 0xFF2010C0U}, {64, 0, -0.5f, 0x10F04020U}, {64, 32, -0.5f, 0x2040FF80U}, {0, 32, -0.5f, 0xF0F0F0FFU}});
    t.quad(10, 8, 20, 12, -0.4f, 0x00FF8040U);
    const u32 addr = 0x40000U;
    t.bpw(bp::COPY_FILTER0, (21U << 12) | (22U << 18));
    t.bpw(bp::COPY_FILTER1, 21U);
    t.bpw(bp::EFB_TL, 0); t.bpw(bp::EFB_WH, 63U | (31U << 10));
    t.bpw(bp::EFB_ADDR, addr >> 5); t.bpw(bp::EFB_STRIDE, 1024U >> 5);
    t.bpw(bp::TRIGGER_EFB_COPY, (6U * 2U) << 3); // RGBA8
    t.tex_scene(6, 64, 32, addr);
    t.tprim(0x80, {{300, 40, -0.5f, 0xFFFFFFFFU, 0, 0}, {364, 40, -0.5f, 0xFFFFFFFFU, 1, 0},
                   {364, 72, -0.5f, 0xFFFFFFFFU, 1, 1}, {300, 72, -0.5f, 0xFFFFFFFFU, 0, 1}});
    CHECK(t.run());
    CHECK_EQ(t.gl.be->textures_from_copies(), 1U);
    CHECK_EQ(t.gl.bus.lazy_ranges(), 0U);
    std::vector<u8> gl_ram(32U * 1024U / 4U);
    CHECK(t.gl.bus.dma_read(addr, gl_ram) == mem::BusStatus::Ok);
    CHECK(std::all_of(gl_ram.begin(), gl_ram.end(), [](u8 v) { return v == 0U; })); // not written
    const Diff d = t.diff();
    report("texture from a copy kept on the GPU", d);
    CHECK_EQ(d.color, 0U);
    // a write to the copy's pages that leaves its bytes as they were (other data in the
    // same pages; here the same zeros): the copy is still used, not RAM's old bytes
    const std::array<u8, 4> zeros{};
    CHECK(t.gl.bus.dma_write(addr + 0x100U, zeros) == mem::BusStatus::Ok);
    t.tprim(0x80, {{300, 140, -0.5f, 0xFFFFFFFFU, 0, 0}, {364, 140, -0.5f, 0xFFFFFFFFU, 1, 0},
                   {364, 172, -0.5f, 0xFFFFFFFFU, 1, 1}, {300, 172, -0.5f, 0xFFFFFFFFU, 0, 1}});
    CHECK(t.run());
    std::printf("    %s\n", t.gl.be->copy_texture_misses().c_str());
    CHECK_EQ(t.gl.be->textures_from_copies(), 2U);
    CHECK(t.gl.be->copy_texture_misses().find("1 kept") != std::string::npos);
    const Diff d2 = t.diff();
    report("the same copy after a write to its pages", d2);
    CHECK_EQ(d2.color, 0U);
    // a display copy still reaches RAM (deferred, read when RAM is read)
    t.bpw(bp::EFB_TL, 0); t.bpw(bp::EFB_WH, 639U | (479U << 10));
    t.bpw(bp::COPY_YSCALE, 256);
    t.bpw(bp::EFB_ADDR, 0x100000U >> 5); t.bpw(bp::EFB_STRIDE, 1280U >> 5);
    t.bpw(bp::TRIGGER_EFB_COPY, 0x4000U);
    CHECK(t.run());
    CHECK_EQ(t.gl.bus.lazy_ranges(), 1U);
}

// Presentation from the GPU: a display copy kept on the GPU, shown for a VI
// field (whole frame or one interlaced field), gives exactly the pixels of
// video::decode_xfb over the software XFB; a write to the copy's RAM makes the
// field come from RAM again.
TEST_CASE(gles_present_xfb_from_the_gpu) {
    Twin t(true);
    t.scene();
    t.prim(0x80, {{0, 0, -0.5f, 0xFF2010FFU}, {640, 0, -0.5f, 0x10F040FFU}, {640, 528, -0.5f, 0x2040FFFFU}, {0, 528, -0.5f, 0xF0F0F0FFU}});
    t.quad(100, 60, 50, 30, -0.4f, 0x00FF80FFU);
    t.bpw(bp::COPY_FILTER0, (21U << 12) | (22U << 18));
    t.bpw(bp::COPY_FILTER1, 21U);
    t.bpw(bp::COPY_YSCALE, 256);
    t.bpw(bp::EFB_TL, 0); t.bpw(bp::EFB_WH, 639U | (479U << 10));
    t.bpw(bp::EFB_ADDR, 0x100000U >> 5); t.bpw(bp::EFB_STRIDE, 1280U >> 5);
    t.bpw(bp::TRIGGER_EFB_COPY, 0x4000U);
    CHECK(t.run());
    std::vector<u8> ram(1280U * 480U);
    CHECK(t.sw.bus.dma_read(0x100000, ram) == mem::BusStatus::Ok);
    GLuint tex = 0, fbo = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 640, 480);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    auto shown = [&](u32 h) {
        std::vector<u8> px(640U * h * 4U);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        glReadPixels(0, 0, 640, static_cast<GLsizei>(h), GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        return px;
    };
    auto count = [](const std::vector<u8>& a, const std::vector<u8>& b) {
        unsigned d = 0;
        for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) d += a[i] != b[i] ? 1U : 0U;
        return a.size() == b.size() ? d : 0xFFFFFFFFU;
    };
    std::string e;
    {   // the whole frame (progressive): every row of the copy
        const Gpu::GpuField f = t.gl.gpu.gpu_field(0x100000, 640, 480, 1280);
        CHECK(f.valid);
        CHECK_EQ(f.first_line, 0U);
        CHECK_EQ(f.line_step, 1U);
        CHECK(t.gl.be->xfb_on_gpu(f.handle));
        CHECK(t.gl.be->present_xfb(f.handle, f.first_line, f.line_step, 640, 480, fbo, false, e));
        std::vector<u8> want;
        CHECK(video::decode_xfb(ram, 640, 480, 1280, want));
        const unsigned d = count(shown(480), want);
        std::printf("    frame from the GPU: pixels bytes that differ %u\n", d);
        CHECK_EQ(d, 0U);
        CHECK(t.gl.bus.lazy_ranges() == 1U); // shown without reading RAM back
    }
    {   // the bottom field of an interlaced frame: odd rows
        const Gpu::GpuField f = t.gl.gpu.gpu_field(0x100000 + 1280, 640, 240, 2560);
        CHECK(f.valid);
        CHECK_EQ(f.first_line, 1U);
        CHECK_EQ(f.line_step, 2U);
        CHECK(t.gl.be->present_xfb(f.handle, f.first_line, f.line_step, 640, 240, fbo, false, e));
        std::vector<u8> want;
        CHECK(video::decode_xfb(std::span<const u8>(ram).subspan(1280), 640, 240, 2560, want));
        CHECK_EQ(count(shown(240), want), 0U);
    }
    {   // a frame decoded on the CPU, shown the same way
        std::vector<u8> want;
        CHECK(video::decode_xfb(ram, 640, 480, 1280, want));
        CHECK(t.gl.be->present_rgba(want, 640, 480, fbo, false, e));
        CHECK_EQ(count(shown(480), want), 0U);
    }
    CHECK(!t.gl.gpu.gpu_field(0x100000 + 2, 640, 480, 1280).valid); // not on a row start
    CHECK(!t.gl.gpu.gpu_field(0x100000, 640, 481, 1280).valid);     // past the copy
    // a write into the copy's RAM: the field is no longer the GPU copy
    const std::vector<u8> w{1, 2, 3, 4};
    t.ram(0x100000 + 1280U * 100U, w);
    CHECK(!t.gl.gpu.gpu_field(0x100000, 640, 480, 1280).valid);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &tex);
}

// Bounding box and quad counters: the GLES backend (storage buffer + quad id image)
// must report exactly what the software renderer counts.
TEST_CASE(gles_bounding_box_and_counters) {
    Twin t;
    auto pe = [](Side& s, u32 off, bool& ok) { u64 v = 0; ok = s.pe.mmio_read(off, 2, v) && ok; return static_cast<u32>(v); };
    auto compare = [&](const char* what) {
        bool ok = true;
        unsigned diffs = 0;
        for (u32 off = 0x10; off <= 0x2A; off += 2) {
            const u32 a = pe(t.sw, off, ok), b = pe(t.gl, off, ok);
            if (a != b) { if (diffs++ < 4) std::printf("    %s: PE %02X sw %u gl %u\n", what, off, a, b); }
        }
        CHECK(ok);
        CHECK_EQ(diffs, 0U);
    };
    t.scene();
    CHECK(t.run());
    {   // the GLES backend has not tracked anything yet: a read before BP 0x55-0x57 stops
        u64 v = 0;
        CHECK(!t.gl.pe.mmio_read(0x10, 2, v));
        CHECK(t.gl.pe.mmio_error().find("BP 0x55") != std::string::npos);
        CHECK(!t.gl.pe.mmio_read(0x18, 2, v));
    }
    t.bpw(bp::CLEAR_BBOX1, 0x3FFU); t.bpw(bp::CLEAR_BBOX2, 0x3FFU); t.bpw(bp::CLEAR_PIXEL_PERF, 0);
    // z off: blend input only; a triangle and quads
    t.prim(0x90, {{0, 0, -0.5f, 0x204080FFU}, {8, 0, -0.5f, 0x204080FFU}, {0, 8, -0.5f, 0x204080FFU}});
    t.quad(101, 51, 7, 9, -0.5f, 0x00FF00FFU);
    CHECK(t.run());
    compare("z off");
    {
        bool ok = true;
        CHECK_EQ(pe(t.gl, 0x10, ok), 0U); CHECK_EQ(pe(t.gl, 0x12, ok), 107U);
        CHECK_EQ(pe(t.gl, 0x14, ok), 0U); CHECK_EQ(pe(t.gl, 0x16, ok), 59U);
        CHECK(ok);
    }
    // late z, LEQUAL with update; intersecting planes, odd slopes
    t.bpw(bp::ZMODE, 1U | (7U << 1) | (1U << 4));
    t.prim(0x90, {{10, 100, -0.9f, 0xFF00FFFFU}, {200, 110, -0.1f, 0xFF00FFFFU}, {30, 250, -0.5f, 0xFF00FFFFU}});
    t.bpw(bp::ZMODE, 1U | (3U << 1) | (1U << 4));
    t.prim(0x90, {{0, 120, -0.5f, 0x00FFFFFFU}, {220, 130, -0.5f, 0x00FFFFFFU}, {20, 260, -0.5f, 0x00FFFFFFU}});
    CHECK(t.run());
    compare("late z");
    // early z + alpha test that rejects half of a gradient; BP 0x55 rewritten in between
    t.bpw(bp::ZCOMPARE, 0x40);
    t.bpw(bp::CLEAR_BBOX1, 300U | (310U << 10));
    t.bpw(bp::ALPHA_COMPARE, 0x80U | (4U << 16) | (0U << 22) | (7U << 19)); // a > 128 OR never -> a > 128
    t.bpw(bp::ZMODE, 1U | (7U << 1) | (1U << 4));   // ALWAYS with update: early z passes
    t.prim(0x90, {{300.3f, 300.2f, -0.6f, 0xFFFFFF00U}, {500.7f, 310.9f, -0.6f, 0xFFFFFFFFU}, {320.1f, 480.4f, -0.6f, 0xFFFFFF80U}});
    t.bpw(bp::ZMODE, 1U | (1U << 1) | (1U << 4));   // LESS: equal depth fails
    t.prim(0x90, {{300.3f, 300.2f, -0.6f, 0xFFFFFFFFU}, {500.7f, 310.9f, -0.6f, 0xFFFFFFFFU}, {320.1f, 480.4f, -0.6f, 0xFFFFFFFFU}});
    CHECK(t.run());
    compare("early z + alpha test");
    {
        bool ok = true;
        std::printf("    counters after early z + alpha test: zloc in %u out %u, z in %u out %u, blend %u; box %u..%u x %u..%u\n",
                    pe(t.sw, 0x18, ok), pe(t.sw, 0x1C, ok), pe(t.sw, 0x20, ok), pe(t.sw, 0x24, ok), pe(t.sw, 0x28, ok),
                    pe(t.sw, 0x10, ok), pe(t.sw, 0x12, ok), pe(t.sw, 0x14, ok), pe(t.sw, 0x16, ok));
        CHECK(pe(t.sw, 0x18, ok) > 0U && pe(t.sw, 0x1C, ok) > 0U && pe(t.sw, 0x1C, ok) < pe(t.sw, 0x18, ok));
        CHECK(pe(t.sw, 0x20, ok) > 0U && pe(t.sw, 0x28, ok) > pe(t.sw, 0x24, ok));
        CHECK(pe(t.sw, 0x12, ok) > 310U); // the box grew past the value written by BP 0x55
        CHECK(ok);
    }
    // counters cleared again, then more draws across a scissor offset change (several passes)
    t.bpw(bp::CLEAR_PIXEL_PERF, 0);
    t.bpw(bp::ALPHA_COMPARE, (7U << 16) | (7U << 19));
    t.bpw(bp::ZMODE, 1U | (7U << 1));
    t.bpw(bp::SCISSOR_OFFSET, 100U | (90U << 10));
    t.prim(0x90, {{150.5f, 140.25f, -0.4f, 0x808080FFU}, {420.75f, 150.5f, -0.4f, 0x808080FFU}, {200.0f, 400.5f, -0.4f, 0x808080FFU}});
    CHECK(t.run());
    compare("after clear, scissor offset");
    // BP 0x56 right after a draw (no PE read in between): left/right must keep what the
    // GPU accumulated, so the backend has to be synchronised before the CPU write.
    t.bpw(bp::SCISSOR_OFFSET, 171U | (171U << 10)); // back to EFB = model coordinates
    t.bpw(bp::CLEAR_BBOX1, 0x3FFU);
    t.quad(601, 11, 5, 3, -0.4f, 0x123456FFU);
    t.bpw(bp::CLEAR_BBOX2, 7U | (8U << 10));
    CHECK(t.run());
    compare("BP 0x56 after a draw");
    {
        bool ok = true;
        CHECK_EQ(pe(t.gl, 0x10, ok), 600U); CHECK_EQ(pe(t.gl, 0x12, ok), 605U);
        CHECK_EQ(pe(t.gl, 0x14, ok), 7U); CHECK_EQ(pe(t.gl, 0x16, ok), 8U);
        CHECK(ok);
    }
    const Diff d = t.diff();
    report("bbox/counter scenes", d);
    CHECK_EQ(d.color, 0U);
    CHECK_EQ(d.depth, 0U);
}

// CPU EFB peeks/pokes through the GLES backend give the software results.
TEST_CASE(gles_efb_cpu_access) {
    Twin t;
    t.scene();
    t.bpw(bp::ZMODE, 1U | (7U << 1) | (1U << 4));
    t.prim(0x90, {{10, 100, -0.9f, 0xFF00FFFFU}, {200, 110, -0.1f, 0x00FF80FFU}, {30, 250, -0.5f, 0x8040C0FFU}});
    CHECK(t.run());
    EfbAccess a_sw(t.sw.gpu, t.sw.pe), a_gl(t.gl.gpu, t.gl.pe);
    auto addr = [](u32 x, u32 y, bool z) { return (y << 12) | (x << 2) | (z ? 0x400000U : 0U); };
    unsigned diffs = 0, nonzero = 0;
    for (u32 y = 90; y < 260; y += 7)
        for (u32 x = 0; x < 220; x += 9)
            for (bool z : {false, true}) {
                u64 a = 0, b = 0;
                CHECK(a_sw.mmio_read(addr(x, y, z), 4, a));
                CHECK(a_gl.mmio_read(addr(x, y, z), 4, b));
                diffs += a != b ? 1U : 0U;
                nonzero += (z && a != 0U) ? 1U : 0U;
            }
    CHECK_EQ(diffs, 0U);
    CHECK(nonzero > 50U); // the probes really hit the triangle
    // pokes on both sides, then the whole EFB is compared
    for (u32 i = 0; i < 40; ++i) {
        CHECK(a_sw.mmio_write(addr(300 + i, 400 - i, false), 4, 0xA1B2C3D4U + i * 0x010203U));
        CHECK(a_gl.mmio_write(addr(300 + i, 400 - i, false), 4, 0xA1B2C3D4U + i * 0x010203U));
        CHECK(a_sw.mmio_write(addr(300 + i, 400 - i, true), 4, 0x00123456U * i));
        CHECK(a_gl.mmio_write(addr(300 + i, 400 - i, true), 4, 0x00123456U * i));
    }
    const Diff d = t.diff();
    report("EFB peek/poke", d);
    CHECK_EQ(d.color, 0U);
    CHECK_EQ(d.depth, 0U);
}

TEST_CASE(gles_timing_report) {
    // not a check: time of 64 textured full-screen quads (2 triangles each) on both paths.
    // llvmpipe runs the "GPU" on this machine's CPU, so this says nothing about a phone.
    Twin t;
    t.scene();
    t.ram(0x2000, tile565());
    t.tex_scene(4, 4, 4, 0x2000);
    t.bpw(0x80, 1U | (1U << 2) | (1U << 4));
    for (int i = 0; i < 64; ++i)
        t.tprim(0x80, {{0, 0, -0.5f, 0xFFFFFFFFU, 0, 0}, {640, 0, -0.5f, 0xFFFFFFFFU, 40, 0},
                       {640, 528, -0.5f, 0xFFFFFFFFU, 40, 33}, {0, 528, -0.5f, 0xFFFFFFFFU, 0, 33}});
    const std::vector<u8> c = t.cmd;
    t.cmd.clear();
    auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(t.sw.gpu.feed(c));
    const auto t1 = std::chrono::steady_clock::now();
    CHECK(t.gl.gpu.feed(c));
    std::string fe;
    CHECK(t.gl.gpu.flush_draws(fe));
    sw::Efb e;
    t.gl.be->download(e);   // waits for the GPU
    const auto t2 = std::chrono::steady_clock::now();
    std::printf("    64 textured full-screen quads (21.6 M pixels): software %.1f ms, GLES (llvmpipe) %.1f ms\n", ms(t0, t1), ms(t1, t2));
    const Diff d = t.diff();
    CHECK_EQ(d.color, 0U);
}

// Texture cache invalidation: the GLES backend skips hashing while no write touched the
// texture's RAM pages (bus write epochs); every kind of write must still be seen.
TEST_CASE(gles_textures_kept_by_content) {
    // Two textures used in turn by the same sampler: each is decoded and uploaded once,
    // then found in the cache (Dolphin keeps every texture a game uses), and every
    // draw still matches the software renderer
    Twin t;
    t.scene();
    std::vector<u8> a(32U * 32U * 2U), b(32U * 32U * 2U);
    for (std::size_t i = 0; i < a.size(); ++i) { a[i] = static_cast<u8>(i * 7U + 1U); b[i] = static_cast<u8>(i * 11U + 3U); }
    t.ram(0x30000, a);
    t.ram(0x40000, b);
    t.bpw(0x80, 1U | (1U << 2) | (1U << 4));
    auto draw = [&](u32 addr, float x) {
        t.tex_scene(4, 32, 32, addr);
        t.tprim(0x80, {{x, 0, -0.5f, 0xFFFFFFFFU, 0, 0}, {x + 32, 0, -0.5f, 0xFFFFFFFFU, 1, 0},
                       {x + 32, 32, -0.5f, 0xFFFFFFFFU, 1, 1}, {x, 32, -0.5f, 0xFFFFFFFFU, 0, 1}});
        CHECK(t.run());
    };
    draw(0x30000, 0);
    draw(0x40000, 40);
    const u64 u0 = t.gl.be->texture_uploads(), h0 = t.gl.be->texture_cache_hits();
    for (int k = 0; k < 4; ++k) { draw(0x30000, 80.0f + 80.0f * k); draw(0x40000, 120.0f + 80.0f * k); }
    CHECK_EQ(t.gl.be->texture_uploads(), u0);
    CHECK(t.gl.be->texture_cache_hits() >= h0 + 8U);
}

TEST_CASE(gles_texture_cache_invalidation) {
    Twin t;
    t.scene();
    std::vector<u8> img(64U * 64U * 2U);
    for (std::size_t i = 0; i < img.size(); ++i) img[i] = static_cast<u8>(i * 13U + 7U);
    t.ram(0x30000, img);                       // 8 KiB: pages 0x30 and 0x31
    t.tex_scene(4, 64, 64, 0x30000);
    t.bpw(0x80, 1U | (1U << 2) | (1U << 4));
    auto draw = [&](float x) {
        t.tprim(0x80, {{x, 0, -0.5f, 0xFFFFFFFFU, 0, 0}, {x + 64, 0, -0.5f, 0xFFFFFFFFU, 1, 0},
                       {x + 64, 64, -0.5f, 0xFFFFFFFFU, 1, 1}, {x, 64, -0.5f, 0xFFFFFFFFU, 0, 1}});
        CHECK(t.run());
    };
    auto uploads = [&] { return t.gl.be->texture_uploads(); };
    draw(0);
    const u64 u0 = uploads();
    draw(70);                                  // unchanged: no upload
    CHECK_EQ(uploads(), u0);
    // 1. CPU-style store into the second page of the texture
    for (Side* s : {&t.sw, &t.gl}) CHECK(s->bus.write32(0x31F00, 0x12345678U) == mem::BusStatus::Ok);
    draw(140);
    CHECK_EQ(uploads(), u0 + 1U);
    // 2. same bytes written again: the pages are stamped, the hash finds the same texels;
    //    the next draw needs no hashing at all
    for (Side* s : {&t.sw, &t.gl}) CHECK(s->bus.write32(0x31F00, 0x12345678U) == mem::BusStatus::Ok);
    const u64 h0 = t.gl.be->texture_hashes();
    draw(210);
    CHECK_EQ(uploads(), u0 + 1U);
    CHECK_EQ(t.gl.be->texture_hashes(), h0 + 1U);
    draw(215);
    CHECK_EQ(t.gl.be->texture_hashes(), h0 + 1U);
    // 3. a write next to the texture (another page): no upload
    for (Side* s : {&t.sw, &t.gl}) CHECK(s->bus.write32(0x32000, 0xFFFFFFFFU) == mem::BusStatus::Ok);
    draw(280);
    CHECK_EQ(uploads(), u0 + 1U);
    // 4. external writer through ram_pointer + notify_external_write (as DMA engines do)
    for (Side* s : {&t.sw, &t.gl}) {
        u8* p = s->bus.ram_pointer(0x30010, 16);
        CHECK(p != nullptr);
        for (int i = 0; i < 16; ++i) p[i] = static_cast<u8>(0xF0 + i);
        s->bus.notify_external_write(0x30010, 16, mem::AccessSource::Dma);
    }
    draw(350);
    CHECK_EQ(uploads(), u0 + 2U);
    // 5. DMA block write
    const std::vector<u8> blk(256, 0x5A);
    for (Side* s : {&t.sw, &t.gl}) CHECK(s->bus.dma_write(0x30800, blk) == mem::BusStatus::Ok);
    draw(420);
    CHECK_EQ(uploads(), u0 + 3U);
    const Diff d = t.diff();
    report("texture cache invalidation", d);
    CHECK_EQ(d.color, 0U);
    CHECK_EQ(d.depth, 0U);
}

TEST_CASE(gles_texture_cost_report) {
    // not a check of speed: CPU time of the GLES backend for 400 small draws that all
    // sample the same 512x512 RGB565 texture (the cost is the per-draw texture work,
    // not pixels). Used to compare texture-cache changes on the same machine.
    Twin t;
    t.scene();
    std::vector<u8> big(512U * 512U * 2U);
    for (std::size_t i = 0; i < big.size(); ++i) big[i] = static_cast<u8>(i * 37U + (i >> 9));
    t.ram(0x10000, big);
    t.tex_scene(4, 512, 512, 0x10000);
    t.bpw(0x80, 1U | (1U << 2) | (1U << 4));
    for (int i = 0; i < 400; ++i) {
        const float x = static_cast<float>((i % 20) * 30), y = static_cast<float>((i / 20) * 25);
        t.tprim(0x90, {{x, y, -0.5f, 0xFFFFFFFFU, 0, 0}, {x + 20, y, -0.5f, 0xFFFFFFFFU, 1, 0}, {x, y + 20, -0.5f, 0xFFFFFFFFU, 0, 1}});
    }
    const std::vector<u8> c = t.cmd;
    t.cmd.clear();
    CHECK(t.sw.gpu.feed(c));
    const u64 uploads_before = t.gl.be->texture_uploads();
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(t.gl.gpu.feed(c));
    std::string fe;
    CHECK(t.gl.gpu.flush_draws(fe));
    sw::Efb e;
    t.gl.be->download(e);
    const auto t1 = std::chrono::steady_clock::now();
    std::printf("    400 draws with one 512x512 RGB565 texture: GLES backend %.1f ms, %llu texture upload(s)\n",
                std::chrono::duration<double, std::milli>(t1 - t0).count(),
                static_cast<unsigned long long>(t.gl.be->texture_uploads() - uploads_before));
    const Diff d = t.diff();
    CHECK_EQ(d.color, 0U);
    CHECK_EQ(d.depth, 0U);
}

#ifdef ORCA_PROGRAMS_DIR
TEST_CASE(gles_gpu_draw_program) {
    // the PowerPC drawing program on the whole System, software vs GLES: same XFB bytes
    std::ifstream in(ORCA_PROGRAMS_DIR "/gpu_draw.dol", std::ios::binary);
    const std::vector<u8> file((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(!file.empty());
    std::vector<u8> xfb[3];
    for (int side = 0; side < 3; ++side) {
        system::System sys({});
        test::TestPort port;
        port.cpu = &sys.cpu();
        sys.bus().map_mmio("test-port", test::TestPort::kPhysical, 0x1000, port);
        gles::Backend be;
        if (side >= 1) {
            std::string e;
            CHECK(be.init(e));
            sys.gpu().set_backend(&be, [&be](sw::Efb& f, const sw::EfbRect& r, bool c, bool d) { be.download(f, r, c, d); }, [&be](const sw::Efb& f, const sw::EfbRect& r) { be.upload(f, r); });
            if (side == 2) sys.gpu().set_gpu_copies(gles::gpu_copies(be));
        }
        std::string err;
        CHECK(sys.load_executable(file, err));
        const auto r = sys.run(200000000ULL);
        CHECK(r.stop == ppc::StepResult::Halted);
        if (side >= 1) CHECK(be.draws() >= 1U && sys.gpu().batched_primitives() >= 2U); // primitives drawn in batches
        if (side == 2) CHECK(sys.gpu().gpu_xfb_copies() >= 1U);
        xfb[side].resize(1280U * 480U);
        CHECK(sys.bus().dma_read(0x00400000, xfb[side]) == mem::BusStatus::Ok);
        if (side >= 1) sys.gpu().set_backend(nullptr, nullptr, nullptr);
    }
    for (int side = 1; side < 3; ++side) {
        unsigned diffs = 0;
        for (std::size_t i = 0; i < xfb[0].size(); ++i) diffs += xfb[0][i] != xfb[side][i] ? 1U : 0U;
        std::printf("    gpu_draw XFB bytes that differ (%s): %u of %zu\n", side == 1 ? "CPU copies" : "GPU copies", diffs,
                    xfb[0].size());
        CHECK_EQ(diffs, 0U);
    }
}

// the software XFBs and log of the GameCube program: the Wii program (same work,
// data and textures in MEM2) must give the same pictures and state
static std::vector<u8> g_bench_gc_xfb;
static std::vector<u32> g_bench_gc_log;

static void game_bench_on(const test::bench::Program& prog) {
    // the game-like program (tests/programs/game_bench.c) on the whole System: each
    // frame draws, copies an EFB corner to a texture and draws with it right away,
    // then copies the frame to one of two XFBs. Software reference vs GLES with CPU
    // copies, GPU copies, and GPU copies with texture copies kept on the GPU only
    // (as the APK runs): both XFBs must be the same bytes (a stale or missing
    // texture, or a display copy not in RAM, would show here)
    const std::vector<u8> file = test::bench::read_program(ORCA_PROGRAMS_DIR, prog.file);
    CHECK(!file.empty());
    const char* names[5] = {"software", "GLES, CPU copies", "GLES, GPU copies", "GLES, texture copies on the GPU only",
                            "GLES on a GPU thread as the APK runs it"};
    std::vector<u8> xfb[5];
    std::vector<u32> logs[5];
    std::vector<std::vector<u8>> frames[5];
    // side 4: what was shown (RGBA, as the APK presents it on the GPU thread), and how
    std::vector<std::vector<u8>> shown;
    unsigned from_gpu = 0, from_ram = 0;
    for (int side = 0; side < 5; ++side) {
        system::SystemConfig cfg;
        cfg.console = prog.console;
        system::System sys(cfg);
        test::TestPort port;
        port.cpu = &sys.cpu();
        sys.bus().map_mmio("test-port", test::TestPort::kPhysical, 0x1000, port);
        gles::Backend be;
        if (side >= 1) {
            std::string e;
            if (side >= 3) gles::Backend::set_default_copies_to_ram(false); // read by init
            CHECK(g_ctx->make_current()); // a GPU thread of an earlier run may have released it
            const bool inited = be.init(e);
            if (!inited) std::printf("    GLES init: %s (GL error %04X)\n", e.c_str(), static_cast<unsigned>(glGetError()));
            CHECK(inited);
            gles::Backend::set_default_copies_to_ram(true);
            CHECK_EQ(be.copies_to_ram(), side < 3);
            sys.gpu().set_backend(&be, [&be](sw::Efb& f, const sw::EfbRect& r, bool c, bool d) { be.download(f, r, c, d); }, [&be](const sw::Efb& f, const sw::EfbRect& r) { be.upload(f, r); });
            if (side >= 2) sys.gpu().set_gpu_copies(gles::gpu_copies(be));
        }
        std::string err;
        CHECK(test::bench::load(sys, file, err));
        // as the APK: the GPU and the context on a second thread; each field shown there
        // (from the GPU copy when it is valid, else decoded from RAM); the CPU at most one
        // frame ahead of what was shown
        std::mutex shown_mutex;
        std::condition_variable shown_cv;
        u64 posted = 0, done = 0;
        GLuint fbo = 0, fbo_tex = 0;
        if (side == 4) {
            g_ctx->release();
            sys.start_gpu_thread([] { CHECK(g_ctx->make_current()); }, [] { g_ctx->release(); });
        }
        auto present = [&](const hw::XfbField f) {
            Gpu& g = sys.gpu();
            std::string e;
            (void)g.flush_draws(e);
            if (fbo == 0U) {
                glGenTextures(1, &fbo_tex);
                glBindTexture(GL_TEXTURE_2D, fbo_tex);
                glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 640, 480);
                glGenFramebuffers(1, &fbo);
                glBindFramebuffer(GL_FRAMEBUFFER, fbo);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, fbo_tex, 0);
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
            }
            std::vector<u8> px;
            const Gpu::GpuField gf = g.gpu_field(f.address, f.width, f.height, f.stride);
            if (gf.valid && be.xfb_on_gpu(gf.handle) && be.present_xfb(gf.handle, gf.first_line, gf.line_step, f.width, f.height, fbo, false, e)) {
                px.resize(static_cast<std::size_t>(f.width) * f.height * 4U);
                glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
                glPixelStorei(GL_PACK_ALIGNMENT, 4);
                glReadPixels(0, 0, static_cast<GLsizei>(f.width), static_cast<GLsizei>(f.height), GL_RGBA, GL_UNSIGNED_BYTE, px.data());
                glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
                ++from_gpu;
            } else {
                std::vector<u8> raw(static_cast<std::size_t>(f.stride) * f.height);
                if (sys.bus().dma_read(f.address, raw) != mem::BusStatus::Ok || !video::decode_xfb(raw, f.width, f.height, f.stride, px)) px.clear();
                ++from_ram;
            }
            std::lock_guard<std::mutex> lock(shown_mutex);
            shown.push_back(std::move(px));
            ++done;
            shown_cv.notify_all();
        };
        // every frame shown: at the program's end-of-frame mark (0xF0000000 | frame, after
        // it pointed the VI at the new XFB), the XFB the VI shows
        port.on_emit = [&](u32 v) {
            if ((v & 0xFFFF0000U) != 0xF0000000U) return;
            if (side == 4) {
                const hw::XfbField f = sys.vi().xfb_field(false);
                const u64 n = ++posted;
                sys.gpu_thread()->post([&present, f] { present(f); });
                std::unique_lock<std::mutex> lock(shown_mutex);
                shown_cv.wait(lock, [&] { return done + 1U >= n; }); // at most one frame ahead, as the APK
            } else {
                std::vector<u8> f(1280U * 480U);
                CHECK(sys.bus().dma_read(sys.vi().xfb_field(false).address & 0x03FFFFFFU, f) == mem::BusStatus::Ok);
                frames[side].push_back(std::move(f));
            }
        };
        const auto t0 = std::chrono::steady_clock::now();
        const auto r = sys.run(4000000000ULL);
        const ppc::StepResult stop = r.stop;
        port.on_emit = nullptr;
        const auto t1 = std::chrono::steady_clock::now();
        CHECK(stop == ppc::StepResult::Halted);
        logs[side] = port.log;
        xfb[side].resize(2U * 1280U * 480U);
        CHECK(sys.bus().dma_read(0x00400000, std::span<u8>(xfb[side]).first(1280U * 480U)) == mem::BusStatus::Ok);
        CHECK(sys.bus().dma_read(0x00500000, std::span<u8>(xfb[side]).last(1280U * 480U)) == mem::BusStatus::Ok);
        std::printf("    game_bench %-8s %-38s %u frames, %.0f ms host for %.3f emulated s", prog.name, names[side], test::bench::frames_done(port.log),
                    std::chrono::duration<double, std::milli>(t1 - t0).count(), static_cast<double>(r.cycles) / static_cast<double>(system::clocks_for(prog.console).cpu_hz));
        if (side >= 1) std::printf(", %llu draws, %llu textures from copies", static_cast<unsigned long long>(be.draws()),
                                   static_cast<unsigned long long>(be.textures_from_copies()));
        std::printf("\n");
        if (side >= 2) {
            const Gpu::CopyPaths& cp = sys.gpu().copy_paths();
            std::printf("      copies on the GPU: %llu display, %llu texture; CPU path %llu (no encoder %llu); texture copy misses: %s; field misses: %s\n",
                        static_cast<unsigned long long>(cp.gpu_display), static_cast<unsigned long long>(cp.gpu_texture),
                        static_cast<unsigned long long>(cp.cpu_with_gpu), static_cast<unsigned long long>(cp.no_encoder),
                        be.copy_texture_misses().empty() ? "none" : be.copy_texture_misses().c_str(),
                        sys.gpu().field_misses().empty() ? "none" : sys.gpu().field_misses().c_str());
        }
        if (side >= 1) sys.gpu().set_backend(nullptr, nullptr, nullptr);
    }
    CHECK_EQ(test::bench::frames_done(logs[0]), test::bench::kFrames);
    if (prog.console == system::Console::GameCube) {
        g_bench_gc_xfb = xfb[0];
        g_bench_gc_log = logs[0];
        // the GameCube program marks its ARAM DMA (the Wii has no ARAM)
        std::erase(g_bench_gc_log, 0xE0000000U);
    } else if (!g_bench_gc_xfb.empty()) {
        std::printf("    game_bench Wii software vs GameCube software: log %s, XFB %s\n", logs[0] == g_bench_gc_log ? "same" : "DIFFERENT",
                    xfb[0] == g_bench_gc_xfb ? "same" : "DIFFERENT");
        CHECK(logs[0] == g_bench_gc_log);
        CHECK(xfb[0] == g_bench_gc_xfb);
    }
    for (int side = 1; side < 5; ++side) {
        CHECK(logs[side] == logs[0]);
        unsigned diffs = 0;
        std::size_t first = 0;
        for (std::size_t i = 0; i < xfb[0].size(); ++i)
            if (xfb[0][i] != xfb[side][i]) { if (diffs++ == 0U) first = i; }
        std::printf("    game_bench %s XFB bytes that differ (%s): %u of %zu", prog.name, names[side], diffs, xfb[0].size());
        if (diffs != 0U) {
            const std::size_t f = first % (1280U * 480U);
            std::printf(", first in XFB %zu at (%zu, %zu)", first / (1280U * 480U), (f % 1280U) / 2U, f / 1280U);
        }
        std::printf("\n");
        CHECK_EQ(diffs, 0U);
        unsigned bad = 0;
        if (side == 4) {
            // what the APK would have shown, against the software frames decoded the same way
            CHECK_EQ(shown.size(), frames[0].size());
            for (std::size_t k = 0; k < std::min(shown.size(), frames[0].size()); ++k) {
                std::vector<u8> want;
                CHECK(video::decode_xfb(frames[0][k], 640, 480, 1280, want));
                if (shown[k] != want) {
                    unsigned n = 0; std::size_t first = 0;
                    for (std::size_t i = 0; i < std::min(want.size(), shown[k].size()); ++i)
                        if (want[i] != shown[k][i]) { if (n++ == 0U) first = i; }
                    if (bad++ < 4U)
                        std::printf("    frame %zu shown wrong (%s): %u bytes of %zu, first at (%zu, %zu)\n", k, names[side], n, shown[k].size(),
                                    (first / 4U) % 640U, first / 2560U);
                }
            }
            std::printf("    game_bench %s frames shown that differ (%s): %u of %zu (%u from GPU copies, %u from RAM)\n", prog.name, names[side], bad,
                        shown.size(), from_gpu, from_ram);
            CHECK_EQ(bad, 0U);
            continue;
        }
        CHECK_EQ(frames[side].size(), frames[0].size());
        for (std::size_t k = 0; k < std::min(frames[0].size(), frames[side].size()); ++k)
            if (frames[0][k] != frames[side][k]) {
                if (bad++ < 4U) {
                    unsigned n = 0; std::size_t first = 0;
                    for (std::size_t i = 0; i < frames[0][k].size(); ++i)
                        if (frames[0][k][i] != frames[side][k][i]) { if (n++ == 0U) first = i; }
                    std::printf("    frame %zu differs (%s): %u bytes, first at (%zu, %zu)\n", k, names[side], n, (first % 1280U) / 2U, first / 1280U);
                }
            }
        std::printf("    game_bench %s frames shown that differ (%s): %u of %zu\n", prog.name, names[side], bad, frames[0].size());
        CHECK_EQ(bad, 0U);
    }
}

TEST_CASE(gles_game_bench_program) {
    for (const auto& prog : test::bench::kPrograms) game_bench_on(prog);
}
#endif

int main(int argc, char** argv) {
    const bool specialized = argc > 1 && std::string(argv[1]) == "specialized";
    gles::HeadlessContext ctx;
    std::string e;
    if (!ctx.create(e)) {
        std::printf("[gles] skipped: %s\n", e.c_str());
        return 77;
    }
    std::printf("[gles] %s\n", ctx.renderer_name().c_str());
    gles::Backend probe;
    if (!probe.init(e)) {
        std::printf("[gles] skipped: %s\n", e.c_str());
        return 77;
    }
    g_ctx = &ctx;
    // every test with the ubershader, or (argument "specialized") with each
    // pipeline configuration drawn by its specialized program from the first
    // draw: both must give the same results
    g_specialized = specialized;
    gles::Backend::set_default_specialization(specialized ? 0 : -1, false);
    return ::orca::test::run_all(specialized ? "gles-specialized" : "gles");
}

// Every configuration the hardware accepts must give a specialized program that compiles
// and links: a failed one leaves its draws on the ubershader for the rest of the session
// (slow on a Mali). Random values in all the registers the programs are specialized on.
TEST_CASE(gles_specialized_programs_build_for_any_configuration) {
    CHECK(g_ctx->make_current()); // a GPU thread of an earlier test may have released it
    Twin t;
    t.scene();
    t.quad(0, 0, 32, 16, -0.5f, 0x3366CCFFU);
    CHECK(t.run()); // the backend and its context are up
    std::mt19937 rng(12345);
    std::array<u32, 256> regs{};
    unsigned failed = 0;
    std::string first;
    const int n = 300;
    for (int k = 0; k < n; ++k) {
        for (auto& r : regs) r = rng();
        // a realistic share of small stage counts as well as all 16
        if ((k & 1) == 0) regs[0x00] = (regs[0x00] & ~0x3C00U) | ((rng() % 4U) << 10);
        const std::string e = t.gl.be->check_specialized_build(regs.data());
        if (!e.empty()) {
            if (failed++ < 3) std::printf("    configuration %d: %s\n", k, e.substr(0, 400).c_str());
            if (first.empty()) first = e;
        }
    }
    std::printf("    %u of %d random configurations failed\n", failed, n);
    CHECK_EQ(failed, 0U);
}

// Lazy statistics (the APK's setting): armed box/counters are not counted on the GPU
// until the CPU reads them; that first read gets the values as armed and is counted in
// reads_before_counting. Once read, they are counted exactly (same as the software
// renderer) from the next BP 0x55-0x57 on.
TEST_CASE(gles_statistics_counted_once_the_game_reads_them) {
    CHECK(g_ctx->make_current());
    gles::Backend::set_default_lazy_stats(true);
    {
        Twin t;
        auto pe = [](Side& s, u32 off, bool& ok) { u64 v = 0; ok = s.pe.mmio_read(off, 2, v) && ok; return static_cast<u32>(v); };
        t.scene();
        t.bpw(bp::CLEAR_BBOX1, 0x3FFU); t.bpw(bp::CLEAR_BBOX2, 0x3FFU); t.bpw(bp::CLEAR_PIXEL_PERF, 0);
        t.quad(101, 51, 7, 9, -0.5f, 0x00FF00FFU);
        CHECK(t.run());
        const PixelStats& st = t.gl.pe.stats();
        CHECK(st.lazy);
        CHECK(!st.counting_bbox());
        CHECK(!st.counting_quads());
        bool ok = true;
        CHECK_EQ(pe(t.gl, 0x28, ok), 0U);    // not counted: the counters as armed
        CHECK_EQ(pe(t.gl, 0x10, ok), 1023U); // the box as BP 0x55 set it
        CHECK(ok);
        CHECK_EQ(st.reads_before_counting, 2U);
        CHECK(st.counting_bbox());
        CHECK(st.counting_quads());
        // armed again: now counted, as the software renderer does
        t.bpw(bp::CLEAR_BBOX1, 0x3FFU); t.bpw(bp::CLEAR_BBOX2, 0x3FFU); t.bpw(bp::CLEAR_PIXEL_PERF, 0);
        t.prim(0x90, {{0, 0, -0.5f, 0x204080FFU}, {8, 0, -0.5f, 0x204080FFU}, {0, 8, -0.5f, 0x204080FFU}});
        t.quad(201, 61, 7, 9, -0.5f, 0x00FF00FFU);
        CHECK(t.run());
        unsigned diffs = 0;
        for (u32 off = 0x10; off <= 0x2A; off += 2) {
            const u32 a = pe(t.sw, off, ok), b = pe(t.gl, off, ok);
            if (a != b && diffs++ < 4) std::printf("    PE %02X sw %u gl %u\n", off, a, b);
        }
        CHECK(ok);
        CHECK_EQ(diffs, 0U);
        CHECK(pe(t.gl, 0x28, ok) > 0U);
        CHECK_EQ(st.reads_before_counting, 2U);
    }
    gles::Backend::set_default_lazy_stats(false);
}
