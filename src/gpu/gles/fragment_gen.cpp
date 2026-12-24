// Orca Core — generator of specialized fragment shaders for the OpenGL ES backend.
//
// The ubershader (shaders.cpp, kFragmentShader) reads every BP register from a uniform
// array and decides the pixel pipeline at run time. A specialized program used to be that
// same source with the structural registers turned into constant arrays, left for the
// driver to fold: the Mali-G52 driver took about a second to compile each one, so the
// queue of new configurations never caught up and most draws stayed on the ubershader.
//
// This generator writes main() for one configuration directly, the way Dolphin's pixel
// shader generator does: the TEV stages, inputs, swap tables, konst selects, indirect
// stages, alpha test functions, z modes, fog type, z texture and blending are resolved
// here, in C++, so the GLSL holds only the operations this configuration performs. The
// arithmetic is the ubershader's, operation for operation (same integer formulas, same
// order), so the pixels are the same; the registers that are not structural (texture
// setup, indirect matrices and scales, alpha references, fog parameters, konst colours,
// TEV registers) are still read from the uniforms.
#include "gles_shaders.hpp"

#include <algorithm>
#include <string>

namespace orca::gpu::gles {
namespace {

using u32 = unsigned int;

u32 bits(u32 v, unsigned sh, unsigned n) { return (v >> sh) & ((1U << n) - 1U); }
std::string S(long long v) { return std::to_string(v); }
std::string U(u32 v) { return std::to_string(v) + "u"; }

const char* kSw = "rgba";

std::string exit_with(const std::string& depth) {
    return "{ o_color = old_color; o_depth = uvec4(" + depth + ", 0u, 0u, 0u); return; }";
}

// compare function f (0 never .. 7 always) of a and b
std::string cmp(u32 f, const std::string& a, const std::string& b) {
    switch (f) {
    case 0: return "false";
    case 1: return "(" + a + " < " + b + ")";
    case 2: return "(" + a + " == " + b + ")";
    case 3: return "(" + a + " <= " + b + ")";
    case 4: return "(" + a + " > " + b + ")";
    case 5: return "(" + a + " != " + b + ")";
    case 6: return "(" + a + " >= " + b + ")";
    default: return "true";
    }
}

struct Gen {
    const u32* v;   // masked values of the structural registers, by register number
    std::string o;
    u32 V(u32 r) const { return v[r & 0xFFU]; }
    void line(const std::string& s) { o += "    " + s + "\n"; }

    // swap table id: the source channel of channel ch
    u32 swap_sel(u32 id, u32 ch) const {
        const u32 rg = V(0xF6U + 2U * id), ba = V(0xF7U + 2U * id);
        if (ch == 0U) return bits(rg, 0, 2);
        if (ch == 1U) return bits(rg, 2, 2);
        if (ch == 2U) return bits(ba, 0, 2);
        return bits(ba, 2, 2);
    }
    std::string swizzle(u32 id) const {
        std::string s = ".";
        for (u32 c = 0; c < 4U; ++c) s += kSw[swap_sel(id, c)];
        return s;
    }
    // konst_val(sel, ch) of the ubershader
    static std::string konst(u32 sel, int ch) {
        static const int kv[8] = {255, 223, 191, 159, 128, 96, 64, 32};
        if (sel < 8U) return S(kv[sel]);
        if (sel < 12U) return "0";
        if (sel < 16U) return ch == 3 ? "0" : "u_kon[" + S(sel - 12U) + "][" + S(ch) + "]";
        const u32 which = (sel - 16U) / 4U;
        return "u_kon[" + S((sel - 16U) & 3U) + "][" + S(which) + "]";
    }
    static std::string cin(u32 a) {
        switch (a) {
        case 0: return "reg0.rgb"; case 1: return "ivec3(reg0.a)"; case 2: return "reg1.rgb"; case 3: return "ivec3(reg1.a)";
        case 4: return "reg2.rgb"; case 5: return "ivec3(reg2.a)"; case 6: return "reg3.rgb"; case 7: return "ivec3(reg3.a)";
        case 8: return "tex.rgb"; case 9: return "ivec3(tex.a)"; case 10: return "ras.rgb"; case 11: return "ivec3(ras.a)";
        case 12: return "ivec3(255)"; case 13: return "ivec3(128)"; case 14: return "kon.rgb"; default: return "ivec3(0)";
        }
    }
    static std::string ain(u32 a) {
        switch (a) {
        case 0: return "reg0.a"; case 1: return "reg1.a"; case 2: return "reg2.a"; case 3: return "reg3.a";
        case 4: return "tex.a"; case 5: return "ras.a"; case 6: return "kon.a"; default: return "0";
        }
    }

    // a configuration the ubershader rejects (keeps the EFB pixel): indirect stage with
    // a matrix id > 2 or wrap > 6, an indirect id with no matrix, a raster channel 2-4
    bool stage_invalid(u32 st) const {
        const u32 ind = V(0x10U + st);
        const u32 mi = bits(ind, 9, 2), mid = bits(ind, 11, 2), sw = bits(ind, 13, 3), tw = bits(ind, 16, 3);
        if (mid > 2U || sw > 6U || tw > 6U) return true;
        if (mi == 0U && mid != 0U) return true;
        const u32 order = V(0x28U + st / 2U);
        const u32 chan = bits(order, (st & 1U) != 0U ? 19 : 7, 3);
        return chan >= 2U && chan <= 4U;
    }

    void generate() {
        const u32 gen = V(0x00), zmode = V(0x40), zc = V(0x43), zt2 = V(0xF5);
        const u32 fmt = bits(zc, 0, 3);
        const u32 ncol = bits(gen, 4, 3), ngen = bits(gen, 0, 4), nstages = bits(gen, 10, 4) + 1U, nind = bits(gen, 16, 3);
        const bool ztest = (zmode & 1U) != 0U, early = ztest && (zc & 0x40U) != 0U, late = ztest && !early;
        const bool zupd = (zmode & 0x10U) != 0U;
        const u32 zf = bits(zmode, 1, 3);
        const u32 iref = V(0x27);
        const u32 nind4 = std::min(nind, 4U);

        // texture coordinates whose 2x2 differences a LOD needs
        bool lod_tc[8] = {};
        for (u32 i = 0; i < nind4; ++i) lod_tc[bits(iref, 6U * i + 3U, 3)] = true;
        for (u32 st = 0; st < nstages; ++st) {
            const u32 order = V(0x28U + st / 2U);
            const bool odd = (st & 1U) != 0U;
            if (bits(order, odd ? 18 : 6, 1) != 0U && ngen > 0U) lod_tc[bits(order, odd ? 15 : 3, 3)] = true;
        }

        o += "void main() {\n";
        line("int x = int(floor(gl_FragCoord.x)), y = int(floor(gl_FragCoord.y));");
        line("uvec4 old_color = o_color, old_depth = o_depth;");
        o += "#if ORCA_FAST\n";
        line("vec2 uv[8], uvb[8], uvx[8], uvy[8];");
        for (u32 i = 0; i < 8U; ++i) {
            if (i < ngen) {
                const std::string k = "[" + S(i) + "]";
                line("{ vec2 u = uv_here(" + S(i) + "); uv" + k + " = u; uvb" + k + " = u; uvx" + k + " = u + dFdx(u); uvy" + k + " = u + dFdy(u); }");
            } else {
                const std::string k = "[" + S(i) + "]";
                line("uv" + k + " = vec2(0.0); uvb" + k + " = vec2(0.0); uvx" + k + " = vec2(0.0); uvy" + k + " = vec2(0.0);");
            }
        }
        o += "#else\n";
        line("g_base = gl_PrimitiveID * 35;");
        line("g_ctx = texelFetch(u_tri, g_base);");
        o += "#endif\n";
        line("float zf;");
        line("if (u_zs1.w != 0.0) {");
        line("    precise float zx = u_zs0.w + float(x - int(u_zs1.y));");
        line("    precise float zy = u_zs1.x + float(y - int(u_zs1.z));");
        line("    precise float zv = u_zs0.z + u_zs0.x * zx;");
        line("    zf = zv + u_zs0.y * zy;");
        line("} else {");
        o += "#if ORCA_HW\n";
        line("    zf = gl_FragCoord.z * 16777215.0;");
        o += "#elif ORCA_FAST\n";
        line("    zf = v_zw.x;");
        o += "#else\n";
        line("    zf = attr(A_Z, x, y);");
        o += "#endif\n";
        line("}");
        line("int z = int(clamp(zf, 0.0, 16777215.0));");
        line("uint dz = o_depth.x;");
        line("uint depth_val = dz;");
        if (early) {
            line("reach(0u, x, y);");
            line("{");
            line("    uint zv = uint(z), d = dz;");
            line("    bool zpass = " + cmp(zf, "zv", "d") + ";");
            if (zupd) line("    if (zpass) depth_val = zv & 0xFFFFFFu;");
            line("    if (!zpass) " + exit_with("depth_val"));
            line("}");
            line("reach(1u, x, y);");
        }
        if (late && bits(zt2, 2, 2) == 0U) {
            o += "#if ORCA_STATS\n";
            line("bool counting = u_stats_on != uvec2(0u);");
            o += "#else\n";
            line("bool counting = false;");
            o += "#endif\n";
            line("if (!counting) {");
            line("    uint zv = uint(z), d = dz;");
            line("    if (!" + cmp(zf, "zv", "d") + ") " + exit_with("depth_val"));
            line("}");
        }
        for (u32 st = 0; st < nstages; ++st) {
            if (stage_invalid(st)) {
                line(exit_with("old_depth.x"));
                o += "}\n";
                return;
            }
        }

        // ---- TEV ----
        line("ivec4 reg0 = u_reg[0], reg1 = u_reg[1], reg2 = u_reg[2], reg3 = u_reg[3];");
        line("ivec4 color0 = ivec4(0), color1 = ivec4(0);");
        o += "#if ORCA_FAST\n";
        o += "#if ORCA_HW\n";
        if (ncol > 0U) line("color0 = ivec4(clamp(v_col0 / v_zw.y, 0.0, 255.0));");
        if (ncol > 1U) line("color1 = ivec4(clamp(v_col1 / v_zw.y, 0.0, 255.0));");
        o += "#else\n";
        if (ncol > 0U) line("color0 = ivec4(clamp(v_col0, 0.0, 255.0));");
        if (ncol > 1U) line("color1 = ivec4(clamp(v_col1, 0.0, 255.0));");
        o += "#endif\n";
        o += "#else\n";
        for (u32 i = 0; i < std::min(ncol, 2U); ++i) {
            std::string e = "color" + S(i) + " = ivec4(";
            for (int c = 0; c < 4; ++c)
                e += "int(clamp(attr(A_COL + " + S(4 * static_cast<int>(i) + c) + ", x, y), 0.0, 255.0))" + std::string(c < 3 ? ", " : ");");
            line(e);
        }
        line("vec2 uv[8], uvb[8], uvx[8], uvy[8];");
        line("int bx = x & ~1, by = y & ~1;");
        for (u32 i = 0; i < 8U; ++i) {
            const std::string k = "[" + S(i) + "]";
            if (i < ngen) {
                line("uv" + k + " = tex_uv(" + S(i) + ", x, y);");
                if (lod_tc[i])
                    line("uvb" + k + " = tex_uv(" + S(i) + ", bx, by); uvx" + k + " = tex_uv(" + S(i) + ", bx + 1, by); uvy" + k +
                         " = tex_uv(" + S(i) + ", bx, by + 1);");
            } else if (lod_tc[i]) {
                line("uvb" + k + " = vec2(0.0); uvx" + k + " = vec2(0.0); uvy" + k + " = vec2(0.0);");
            }
        }
        o += "#endif\n";
        line("int us[8], vt[8];");
        for (u32 i = 0; i < 8U; ++i) {
            const std::string k = "[" + S(i) + "]";
            if (i < ngen) line("us" + k + " = int(uv" + k + ".x * 128.0); vt" + k + " = int(uv" + k + ".y * 128.0);");
            else line("us" + k + " = 0; vt" + k + " = 0;");
        }
        line("ivec4 indtex[4] = ivec4[4](ivec4(0), ivec4(0), ivec4(0), ivec4(0));");
        for (u32 i = 0; i < nind4; ++i) {
            u32 tc = bits(iref, 6U * i + 3U, 3);
            const u32 map = bits(iref, 6U * i, 3);
            const u32 lodtc = tc;
            if (tc >= ngen) tc = 0U;
            const bool hi = (i & 1U) != 0U;
            line("{");
            line("    uint sc = R(" + U(0x25U + i / 2U) + ");");
            line("    int ss = int(B(sc, " + S(hi ? 8 : 0) + ", 4)), tsc = int(B(sc, " + S(hi ? 12 : 4) + ", 4));");
            const std::string L = "[" + S(lodtc & 7U) + "]";
            line("    indtex[" + S(i) + "] = ivec4(sample_tex(us[" + S(tc) + "] >> ss, vt[" + S(tc) + "] >> tsc, calc_lod(" + U(map) + ", uvb" + L +
                 ", uvx" + L + ", uvy" + L + "), " + U(map) + "));");
            line("}");
        }
        line("int tc_s = 0, tc_t = 0;");
        line("int alpha_bump = 0;");
        line("ivec4 tex = ivec4(0), rawtex = ivec4(0), ras, kon, ia, ib, icc, id;");
        static const int kBias[4] = {0, 128, -128, 0};
        static const int kL[4] = {0, 1, 2, 0}, kR[4] = {0, 0, 0, 1};
        static const int m[7] = {0, 256, 128, 64, 32, 16, 0};
        u32 last_cdest = 0, last_adest = 0;
        for (u32 st = 0; st < nstages; ++st) {
            const u32 order = V(0x28U + st / 2U);
            const bool odd = (st & 1U) != 0U;
            const u32 texmap = bits(order, odd ? 12 : 0, 3);
            u32 tcsel = bits(order, odd ? 15 : 3, 3);
            const u32 lodtc = tcsel;
            const bool tex_on = bits(order, odd ? 18 : 6, 1) != 0U;
            const u32 chan = bits(order, odd ? 19 : 7, 3);
            const u32 cc = V(0xC0U + 2U * st), ac = V(0xC1U + 2U * st);
            if (tcsel >= ngen) tcsel = 0U;
            o += "    // stage " + S(st) + "\n";
            // indirect
            {
                const u32 ind = V(0x10U + st);
                const u32 bt = bits(ind, 0, 2), ifmt = bits(ind, 2, 2), bs = bits(ind, 7, 2), mi = bits(ind, 9, 2), mid = bits(ind, 11, 2);
                const u32 sw = bits(ind, 13, 3), tw = bits(ind, 16, 3);
                line("{");
                if (bs != 0U || mi != 0U) line("    ivec4 im = indtex[" + S(bt) + "];");
                if (bs == 0U) {
                    line("    alpha_bump = 0;");
                } else {
                    const char ch = kSw[bs == 1U ? 3 : (bs == 2U ? 2 : 1)];
                    if (ifmt == 0U) line(std::string("    alpha_bump = im.") + ch + " & 0xF8;");
                    else line(std::string("    alpha_bump = u8(im.") + ch + " << " + S(ifmt == 1U ? 5 : (ifmt == 2U ? 4 : 3)) + ");");
                }
                const std::string s_in = "us[" + S(tcsel) + "]", t_in = "vt[" + S(tcsel) + "]";
                if (mi != 0U) {
                    const int bv = ifmt == 0U ? -128 : 1;
                    const int bias_s = bits(ind, 4, 1) != 0U ? bv : 0, bias_t = bits(ind, 5, 1) != 0U ? bv : 0, bias_u = bits(ind, 6, 1) != 0U ? bv : 0;
                    const int sh = ifmt == 0U ? 0 : (ifmt == 1U ? 3 : (ifmt == 2U ? 4 : 5));
                    line("    ivec3 ic = ivec3((im.a >> " + S(sh) + ") + " + S(bias_s) + ", (im.b >> " + S(sh) + ") + " + S(bias_t) + ", (im.g >> " +
                         S(sh) + ") + " + S(bias_u) + ");");
                    const u32 r0 = 0x06U + 3U * (mi - 1U);
                    line("    uint a0 = R(" + U(r0) + "), a1 = R(" + U(r0 + 1U) + "), a2 = R(" + U(r0 + 2U) + ");");
                    line("    int shift = 17 - int(B(a0, 22, 2) | (B(a1, 22, 2) << 2) | (B(a2, 22, 1) << 4));");
                    line("    ivec2 tr;");
                    if (mid == 0U) {
                        line("    tr.x = (sext(B(a0, 0, 11), 11) * ic.x + sext(B(a1, 0, 11), 11) * ic.y + sext(B(a2, 0, 11), 11) * ic.z) >> 3;");
                        line("    tr.y = (sext(B(a0, 11, 11), 11) * ic.x + sext(B(a1, 11, 11), 11) * ic.y + sext(B(a2, 11, 11), 11) * ic.z) >> 3;");
                    } else {
                        const std::string c = mid == 1U ? "ic.x" : "ic.y";
                        line("    tr.x = " + s_in + " * " + c + " / 256; tr.y = " + t_in + " * " + c + " / 256;");
                    }
                    line("    tr = shift >= 0 ? tr >> shift : tr * (1 << -shift);");
                }
                const std::string ws = sw == 0U ? s_in : (sw == 6U ? "0" : "(" + s_in + " & " + S((m[sw] << 7) - 1) + ")");
                const std::string wt = tw == 0U ? t_in : (tw == 6U ? "0" : "(" + t_in + " & " + S((m[tw] << 7) - 1) + ")");
                const std::string ns = mi != 0U ? ws + " + tr.x" : ws, nt = mi != 0U ? wt + " + tr.y" : wt;
                if (bits(ind, 20, 1) != 0U) line("    tc_s += " + ns + "; tc_t += " + nt + ";");
                else line("    tc_s = " + ns + "; tc_t = " + nt + ";");
                line("}");
            }
            if (tex_on) {
                if (ngen > 0U) {
                    const std::string L = "[" + S(lodtc & 7U) + "]";
                    line("rawtex = ivec4(sample_tex(tc_s, tc_t, calc_lod(" + U(texmap) + ", uvb" + L + ", uvx" + L + ", uvy" + L + "), " + U(texmap) + "));");
                } else {
                    line("rawtex = ivec4(0);");
                }
                line("tex = rawtex" + swizzle(bits(ac, 2, 2)) + ";");
            }
            const u32 ks = V(0xF6U + st / 2U);
            const u32 kc = bits(ks, odd ? 14 : 4, 5), ka = bits(ks, odd ? 19 : 9, 5);
            line("kon = ivec4(" + konst(kc, 0) + ", " + konst(kc, 1) + ", " + konst(kc, 2) + ", " +
                 ((ka >= 8U && ka < 16U) ? std::string("0") : konst(ka, 3)) + ");");
            if (chan == 0U || chan == 1U) line("ras = color" + S(chan) + swizzle(bits(ac, 0, 2)) + ";");
            else if (chan == 5U) line("ras = ivec4(alpha_bump);");
            else if (chan == 6U) line("ras = ivec4(alpha_bump | (alpha_bump >> 5));");
            else line("ras = ivec4(0);");
            const u32 ca = bits(cc, 12, 4), cb = bits(cc, 8, 4), cx = bits(cc, 4, 4), cd = bits(cc, 0, 4);
            const u32 aa = bits(ac, 13, 3), ab = bits(ac, 10, 3), ax = bits(ac, 7, 3), ad = bits(ac, 4, 3);
            line("ia = ivec4(" + cin(ca) + ", " + ain(aa) + ") & 255;");
            line("ib = ivec4(" + cin(cb) + ", " + ain(ab) + ") & 255;");
            line("icc = ivec4(" + cin(cx) + ", " + ain(ax) + ") & 255;");
            line("id = bitfieldExtract(ivec4(" + cin(cd) + ", " + ain(ad) + "), 0, 11);");
            // colour
            {
                const u32 cdest = bits(cc, 22, 2), cbias = bits(cc, 16, 2), cscale = bits(cc, 20, 2);
                const bool csub = bits(cc, 18, 1) != 0U;
                const std::string dst = "reg" + S(cdest) + ".rgb";
                line("{");
                line("    ivec3 res;");
                if (cbias != 3U) {
                    line("    ivec3 c = icc.rgb + (icc.rgb >> 7);");
                    line("    ivec3 t = ia.rgb * (256 - c) + ib.rgb * c;");
                    if (kL[cscale] != 0) line("    t <<= " + S(kL[cscale]) + ";");
                    if (cscale != 3U) line("    t += " + S(csub ? 127 : 128) + ";");
                    line("    t >>= 8;");
                    if (csub) line("    t = -t;");
                    line("    res = ((id.rgb + " + S(kBias[cbias]) + ") << " + S(kL[cscale]) + ") + t;");
                    if (kR[cscale] != 0) line("    res >>= " + S(kR[cscale]) + ";");
                } else {
                    const char* op = bits(cc, 18, 1) == 0U ? " > " : " == ";
                    if (cscale == 3U) {
                        for (int ch = 0; ch < 3; ++ch) {
                            const std::string c(1, kSw[ch]);
                            line("    res." + c + " = id." + c + " + ((uint(ia." + c + ")" + op + "uint(ib." + c + ")) ? icc." + c + " : 0);");
                        }
                    } else {
                        std::string a, b;
                        if (cscale == 0U) { a = "uint(ia.r)"; b = "uint(ib.r)"; }
                        else if (cscale == 1U) { a = "((uint(ia.g) << 8) | uint(ia.r))"; b = "((uint(ib.g) << 8) | uint(ib.r))"; }
                        else { a = "((uint(ia.b) << 16) | (uint(ia.g) << 8) | uint(ia.r))"; b = "((uint(ib.b) << 16) | (uint(ib.g) << 8) | uint(ib.r))"; }
                        line("    res = id.rgb + ((" + a + op + b + ") ? icc.rgb : ivec3(0));");
                    }
                }
                line("    " + dst + " = " + (bits(cc, 19, 1) != 0U ? "clamp(res, 0, 255);" : "clamp(res, -1024, 1023);"));
                line("}");
                last_cdest = cdest;
            }
            // alpha
            {
                const u32 adest = bits(ac, 22, 2), abias = bits(ac, 16, 2), ascale = bits(ac, 20, 2);
                const bool asub = bits(ac, 18, 1) != 0U;
                line("{");
                line("    int res;");
                if (abias != 3U) {
                    line("    int c = icc.a + (icc.a >> 7);");
                    line("    int t = ia.a * (256 - c) + ib.a * c;");
                    if (kL[ascale] != 0) line("    t <<= " + S(kL[ascale]) + ";");
                    if (ascale != 3U) line("    t += " + S(asub ? 127 : 128) + ";");
                    line(asub ? "    t = -t >> 8;" : "    t = t >> 8;");
                    line("    res = ((id.a + " + S(kBias[abias]) + ") << " + S(kL[ascale]) + ") + t;");
                    if (kR[ascale] != 0) line("    res >>= " + S(kR[ascale]) + ";");
                } else {
                    std::string a, b;
                    if (ascale == 0U) { a = "uint(ia.r)"; b = "uint(ib.r)"; }
                    else if (ascale == 1U) { a = "((uint(ia.g) << 8) | uint(ia.r))"; b = "((uint(ib.g) << 8) | uint(ib.r))"; }
                    else if (ascale == 2U) { a = "((uint(ia.b) << 16) | (uint(ia.g) << 8) | uint(ia.r))"; b = "((uint(ib.b) << 16) | (uint(ib.g) << 8) | uint(ib.r))"; }
                    else { a = "uint(ia.a)"; b = "uint(ib.a)"; }
                    const char* op = bits(ac, 18, 1) == 0U ? " > " : " == ";
                    line("    res = id.a + ((" + a + op + b + ") ? icc.a : 0);");
                }
                line("    reg" + S(adest) + ".a = " + (bits(ac, 19, 1) != 0U ? "clamp(res, 0, 255);" : "clamp(res, -1024, 1023);"));
                line("}");
                last_adest = adest;
            }
        }
        line("ivec4 outc = ivec4(reg" + S(last_cdest) + ".rgb & 255, reg" + S(last_adest) + ".a & 255);");
        // alpha test
        {
            const u32 at = V(0xF3);
            const u32 m0 = bits(at, 16, 3), m1 = bits(at, 19, 3), op = bits(at, 22, 2);
            const std::string c0 = cmp(m0, "a", "int(B(at, 0, 8))"), c1 = cmp(m1, "a", "int(B(at, 8, 8))");
            std::string pass;
            if (op == 0U) pass = c0 + " && " + c1;
            else if (op == 1U) pass = c0 + " || " + c1;
            else if (op == 2U) pass = c0 + " != " + c1;
            else pass = c0 + " == " + c1;
            line("{");
            line("    uint at = R(0xF3u);");
            line("    int a = outc.a;");
            line("    if (!(" + pass + ")) " + exit_with("depth_val"));
            line("}");
        }
        // z texture
        {
            const u32 op = bits(zt2, 2, 2);
            if (op != 0U) {
                const u32 ty = bits(zt2, 0, 2);
                if (ty == 3U) {
                    line(exit_with("old_depth.x"));
                    o += "}\n";
                    return;
                }
                line("{");
                line("    uint zt = B(R(0xF4u), 0, 24);");
                if (ty == 0U) line("    zt += uint(u8(rawtex[3]));");
                else if (ty == 1U) line("    zt += (uint(u8(rawtex[3])) << 8) | uint(u8(rawtex[0]));");
                else line("    zt += (uint(u8(rawtex[0])) << 16) | (uint(u8(rawtex[1])) << 8) | uint(u8(rawtex[2]));");
                if (op == 1U) line("    zt += uint(z);");
                line("    z = int(zt & 0xFFFFFFu);");
                line("}");
            }
        }
        // fog
        {
            const u32 p3s = V(0xF1);
            const u32 fsel = bits(p3s, 21, 3);
            if (fsel != 0U) {
                line("{");
                line("    uint p3 = R(0xF1u), p0 = R(0xEEu);");
                line("    float fa = uintBitsToFloat((B(p0, 19, 1) << 31) | (B(p0, 11, 8) << 23) | (B(p0, 0, 11) << 12));");
                line("    float fc = uintBitsToFloat((B(p3, 19, 1) << 31) | (B(p3, 11, 8) << 23) | (B(p3, 0, 11) << 12));");
                line("    if (B(p0, 11, 8) == 255u && B(p3, 11, 8) == 255u) {");
                line("        fa = 0.0;");
                line("        fc = (B(p0, 19, 1) == 0u && B(p3, 19, 1) == 0u) ? uintBitsToFloat(0xFF800000u) : uintBitsToFloat(0x7F800000u);");
                line("    }");
                line("    float ze;");
                if (bits(p3s, 20, 1) == 0U) {
                    line("    uint shift = R(0xF0u);");
                    line("    int denom = int(R(0xEFu)) - (z >> int(min(shift, 31u)));");
                    line("    ze = (fa * 16777215.0) / float(denom);");
                } else {
                    line("    ze = fa * (float(z) / 16777215.0);");
                }
                if ((V(0xE8) & 0x400U) != 0U) {
                    line("    {");
                    line("        uint range = R(0xE8u);");
                    line("        float offset = float(x - (int(B(range, 0, 10)) - 342)) / u_vp_wd;");
                    line("        float fi = clamp(9.0 - abs(offset) * 9.0, 0.0, 9.0);");
                    line("        int lo = int(fi), hi = lo + 1;");
                    line("        uint rl = R(0xE9u + uint(lo / 2)), rh = R(0xE9u + uint(hi / 2));");
                    line("        float kl = float((lo % 2) != 0 ? B(rl, 0, 12) : B(rl, 12, 12)) / 256.0 * 4.0;");
                    line("        float kh = float((hi % 2) != 0 ? B(rh, 0, 12) : B(rh, 12, 12)) / 256.0 * 4.0;");
                    line("        float factor = float(hi) - fi;");
                    line("        float k = kl * factor + kh * (1.0 - factor);");
                    line("        ze *= sqrt(offset * offset + k * k) / k;");
                    line("    }");
                }
                line("    ze -= fc;");
                line("    float fog = clamp(ze, 0.0, 1.0);");
                if (fsel == 4U) line("    fog = 1.0 - exp2(-8.0 * fog);");
                else if (fsel == 5U) line("    fog = 1.0 - exp2(-8.0 * fog * fog);");
                else if (fsel == 6U) line("    fog = 1.0 - fog; fog = exp2(-8.0 * fog);");
                else if (fsel == 7U) line("    fog = 1.0 - fog; fog = exp2(-8.0 * fog * fog);");
                line("    uint fi8 = uint(fog * 256.0), inv = 256u - fi8;");
                line("    uint fcol = R(0xF2u);");
                line("    outc.r = int((uint(outc.r) * inv + fi8 * B(fcol, 16, 8)) >> 8);");
                line("    outc.g = int((uint(outc.g) * inv + fi8 * B(fcol, 8, 8)) >> 8);");
                line("    outc.b = int((uint(outc.b) * inv + fi8 * B(fcol, 0, 8)) >> 8);");
                line("}");
            }
        }
        if (late) {
            line("reach(2u, x, y);");
            line("{");
            line("    uint zv = uint(z), d = dz;");
            line("    bool pass = " + cmp(zf, "zv", "d") + ";");
            if (zupd) line("    if (pass) depth_val = zv & 0xFFFFFFu;");
            line("    if (!pass) " + exit_with("depth_val"));
            line("}");
            line("reach(3u, x, y);");
        }
        line("reach(4u, x, y);");
        line("widen_bbox(x, y);");
        // ---- blending into the EFB ----
        const u32 bm = V(0x41);
        line("uint cur = old_color.x;");
        line("ivec4 res = outc;");
        const bool blend = (bm & 1U) != 0U, logic = !blend && (bm & 2U) != 0U;
        if (blend || logic) {
            if (fmt == 1U) {
                line("uvec4 d6 = uvec4(B(cur, 18, 6), B(cur, 12, 6), B(cur, 6, 6), B(cur, 0, 6));");
                line("ivec4 dst = ivec4((d6 << 2) | (d6 >> 4));");
            } else {
                line("ivec4 dst = ivec4(int(B(cur, 16, 8)), int(B(cur, 8, 8)), int(B(cur, 0, 8)), 255);");
            }
        }
        if (blend) {
            if ((bm & 0x800U) != 0U) {
                line("res = max(dst - outc, ivec4(0));");
            } else {
                auto factor = [](u32 mode, bool is_src) -> std::string {
                    const std::string other = is_src ? "uvec4(dst)" : "uvec4(outc)";
                    switch (mode) {
                    case 0: return "uvec4(0u)";
                    case 1: return "uvec4(255u)";
                    case 2: return other;
                    case 3: return "(uvec4(255u) - " + other + ")";
                    case 4: return "uvec4(uint(outc.a))";
                    case 5: return "uvec4(255u - uint(outc.a))";
                    case 6: return "uvec4(uint(dst.a))";
                    default: return "uvec4(255u - uint(dst.a))";
                    }
                };
                line("uvec4 fsrc = " + factor(bits(bm, 8, 3), true) + ", fdst = " + factor(bits(bm, 5, 3), false) + ";");
                line("fsrc += fsrc >> 7u; fdst += fdst >> 7u;");
                line("res = ivec4(min((uvec4(outc) * fsrc + uvec4(dst) * fdst) >> 8u, uvec4(255u)));");
            }
        } else if (logic) {
            static const char* ops[16] = {"uvec4(0u)", "s & d", "s & ~d", "s", "~s & d", "d", "s ^ d", "s | d",
                                          "~(s | d)", "~(s ^ d)", "~d", "s | ~d", "~s", "~s | d", "~(s & d)", "uvec4(0xFFu)"};
            line("{ uvec4 s = uvec4(outc), d = uvec4(dst); res = ivec4((" + std::string(ops[bits(bm, 12, 4)]) + ") & 255u); }");
        }
        if ((V(0x42) & 0x100U) != 0U) line("res[3] = int(R(0x42u) & 255u);");
        const bool cupd = (bm & 8U) != 0U, aupd = (bm & 0x10U) != 0U;
        if (cupd) {
            if ((bm & 4U) != 0U && fmt == 1U) {
                line("{ const int dither[4] = int[4](0, 2, 3, 1); int dv = dither[(y & 1) * 2 + (x & 1)];");
                line("  res.rgb = ((res.rgb - (res.rgb >> 6)) + dv) & 0xFC; }");
            }
            if (fmt == 1U) {
                line("uint rgb = (uint(res[0] >> 2) << 18) | (uint(res[1] >> 2) << 12) | (uint(res[2] >> 2) << 6);");
                line(aupd ? "cur = rgb | uint(res[3] >> 2);" : "cur = rgb | (cur & 0x3Fu);");
            } else {
                line("cur = (uint(res[0]) << 16) | (uint(res[1]) << 8) | uint(res[2]);");
            }
        } else if (aupd && fmt == 1U) {
            line("cur = (cur & 0xFFFFC0u) | uint(res[3] >> 2);");
        }
        line("o_color = uvec4(cur, 0u, 0u, 0u);");
        line("o_depth = uvec4(depth_val, 0u, 0u, 0u);");
        o += "}\n";
    }
};

} // namespace

std::string specialized_fragment_shader(const unsigned int* regs) {
    const std::string uber(kFragmentShader);
    const std::size_t at = uber.find("void main() {");
    if (at == std::string::npos) return {};
    Gen g{regs, {}};
    g.generate();
    return uber.substr(0, at) + g.o;
}

} // namespace orca::gpu::gles
