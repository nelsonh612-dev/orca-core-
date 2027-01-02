// PowerPC -> AArch64 JIT: translation on any host, and on AArch64 hosts the
// equivalence of translated execution with the interpreter (registers, CR, XER,
// LR, CTR, memory, stops and retired instruction counts).
#include "orca/jit/code_buffer.hpp"
#include "orca/ppc/jit.hpp"
#include "machine.hpp"
#include "test_framework.hpp"

#include "orca/ppc/fpu.hpp"
#include "orca/system/system.hpp"
#include "test_port.hpp"
#include "game_bench.hpp"
#include <iterator>
#include <span>

#include <array>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

using namespace orca;
using namespace orca::ppc;
using orca::test::Machine;

namespace {

// --- encoders (PowerPC UISA) -------------------------------------------------
constexpr u32 D(u32 op, u32 rt, u32 ra, u32 imm) { return op << 26 | rt << 21 | ra << 16 | (imm & 0xFFFFU); }
constexpr u32 X31(u32 xo, u32 rt, u32 ra, u32 rb, bool rc = false) { return 31U << 26 | rt << 21 | ra << 16 | rb << 11 | xo << 1 | (rc ? 1U : 0U); }
constexpr u32 XO(u32 xo9, u32 rt, u32 ra, u32 rb, bool oe, bool rc) { return 31U << 26 | rt << 21 | ra << 16 | rb << 11 | (oe ? 1U : 0U) << 10 | xo9 << 1 | (rc ? 1U : 0U); }
constexpr u32 M(u32 op, u32 rs, u32 ra, u32 sh, u32 mb, u32 me, bool rc) { return op << 26 | rs << 21 | ra << 16 | sh << 11 | mb << 6 | me << 1 | (rc ? 1U : 0U); }
constexpr u32 BC(u32 bo, u32 bi, s32 disp, bool lk = false) { return 16U << 26 | bo << 21 | bi << 16 | (static_cast<u32>(disp) & 0xFFFCU) | (lk ? 1U : 0U); }
constexpr u32 B(s32 disp, bool lk = false) { return 18U << 26 | (static_cast<u32>(disp) & 0x03FFFFFCU) | (lk ? 1U : 0U); }
constexpr u32 XL(u32 xo, u32 bt, u32 ba, u32 bb, bool lk = false) { return 19U << 26 | bt << 21 | ba << 16 | bb << 11 | xo << 1 | (lk ? 1U : 0U); }
constexpr u32 SPR(u32 n) { return ((n & 31U) << 5) | (n >> 5); }

struct Rng {
    u64 s;
    u32 next() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return static_cast<u32>(s >> 11); }
    u32 u(u32 n) { return next() % n; }
};

// Under ASan/UBSan (Debug) the randomised tests run a quarter of their cases: the
// sanitizers look for memory and UB errors, the full counts run in the other builds.
#ifdef ORCA_SANITIZED
constexpr int kScale = 4;
#else
constexpr int kScale = 1;
#endif

constexpr u32 kCode = 0x00004000U, kData = 0x00010000U, kDataSize = 0x2000U;

// A random instruction from the translated set (plus a few the JIT leaves to the
// interpreter). r1-r27: values; r28/r29: data pointers; r30/r31: index values.
u32 random_insn(Rng& r, u32 at, u32 code_end) {
    auto reg = [&] { return 1U + r.u(26); }; // r27 holds a DBAT0L value
    auto anyreg = [&] { return r.u(32); };
    const bool rc = r.u(2) != 0U;
    auto freg = [&] { return r.u(32); };
    if (r.u(3) == 0U) { // floating point and paired singles
        const u32 fa = freg(), fb = freg(), fc = freg(), fd = freg();
        switch (r.u(14)) {
        case 0: { const u32 xs[] = {21, 20, 25, 18, 29, 28, 31, 30, 23, 26};                 // A-form double
                  return 63U << 26 | fd << 21 | fa << 16 | fb << 11 | fc << 6 | xs[r.u(10)] << 1 | (rc ? 1U : 0U); }
        case 1: { const u32 xs[] = {21, 20, 25, 18, 29, 28, 31, 30, 24};                     // A-form single
                  return 59U << 26 | fd << 21 | fa << 16 | fb << 11 | fc << 6 | xs[r.u(9)] << 1 | (rc ? 1U : 0U); }
        case 2: { const u32 xs[] = {0, 32, 12, 14, 15, 40, 72, 264, 136};                    // X-form 63
                  const u32 x = xs[r.u(9)];
                  return 63U << 26 | (x == 0U || x == 32U ? (r.u(8) << 2) : fd) << 21 | fa << 16 | fb << 11 | x << 1 | (rc && x != 0U && x != 32U ? 1U : 0U); }
        case 3: return 63U << 26 | fd << 21 | 583U << 1;                                     // mffs
        case 4: return 63U << 26 | r.u(256) << 17 | fb << 11 | 711U << 1;                    // mtfsf
        case 5: return 63U << 26 | (r.u(8) << 2) << 21 | (r.u(8) << 2) << 16 | 64U << 1;     // mcrfs
        case 6: { const u32 xs[] = {21, 20, 25, 18, 29, 28, 31, 30, 10, 11, 12, 13, 14, 15, 23, 24, 26}; // paired A-form
                  return 4U << 26 | fd << 21 | fa << 16 | fb << 11 | fc << 6 | xs[r.u(17)] << 1 | (rc ? 1U : 0U); }
        case 7: { const u32 xs[] = {0, 32, 64, 96, 40, 72, 136, 264, 528, 560, 592, 624};   // paired X-form
                  const u32 x = xs[r.u(12)];
                  return 4U << 26 | (x < 128U ? (r.u(8) << 2) : fd) << 21 | fa << 16 | fb << 11 | x << 1; }
        case 8: case 9: { // lfs/lfsu/lfd/lfdu/stfs/stfsu/stfd/stfdu off the data pointers
            const u32 op = 48U + r.u(8);
            return D(op, fd, 28U + r.u(2), r.u(256) - 64U + (r.u(10) == 0U ? 0x0FFDU - 0x80U : 0U)); }
        case 10: { const u32 xs[] = {535, 567, 599, 631, 663, 695, 727, 759, 983};           // indexed FP
                   return X31(xs[r.u(9)], fd, 28U + r.u(2), 30U + r.u(2)); }
        case 11: case 12: { // psq_l/psq_lu/psq_st/psq_stu
            const u32 ops[] = {56, 57, 60, 61};
            return ops[r.u(4)] << 26 | fd << 21 | (28U + r.u(2)) << 16 | r.u(2) << 15 | r.u(8) << 12 | (r.u(0x100U) - 0x40U) & 0xFFFU; }
        default: { const u32 xs[] = {6, 7, 38, 39};                                          // psq_lx/stx/lux/stux
                   return 4U << 26 | fd << 21 | (28U + r.u(2)) << 16 | (30U + r.u(2)) << 11 | r.u(2) << 10 | r.u(8) << 7 | xs[r.u(4)] << 1; }
        }
    }
    switch (r.u(30)) {
    case 0: return D(14, reg(), r.u(4) == 0U ? 0U : anyreg(), r.next());          // addi
    case 1: return D(15, reg(), anyreg(), r.next());                                 // addis
    case 2: return D(12 + r.u(2), reg(), anyreg(), r.next());                        // addic(.)
    case 3: return D(8, reg(), anyreg(), r.next());                                  // subfic
    case 4: return D(7, reg(), anyreg(), r.next());                                  // mulli
    case 5: return D(10 + r.u(2), r.u(8) << 2, anyreg(), r.next());                  // cmpli/cmpi
    case 6: return D(24 + r.u(6), anyreg(), reg(), r.next());                        // ori..andis.
    case 7: return M(21, anyreg(), reg(), r.u(32), r.u(32), r.u(32), rc);            // rlwinm
    case 8: return M(23, anyreg(), reg(), anyreg(), r.u(32), r.u(32), rc);           // rlwnm
    case 9: return M(20, anyreg(), reg(), r.u(32), r.u(32), r.u(32), rc);            // rlwimi
    case 10: { const u32 xs[] = {266, 10, 138, 202, 234, 40, 8, 136, 200, 232, 104, 235, 491, 459};
               return XO(xs[r.u(14)], reg(), anyreg(), anyreg(), r.u(2) != 0U, rc); }
    case 11: return XO(r.u(2) ? 75U : 11U, reg(), anyreg(), anyreg(), false, rc);    // mulhw(u)
    case 12: { const u32 xs[] = {28, 60, 124, 284, 316, 412, 444, 476, 922, 954, 26, 24, 536, 792};
               return X31(xs[r.u(14)], anyreg(), reg(), anyreg(), rc); }
    case 13: return X31(824, anyreg(), reg(), r.u(32), rc);                          // srawi
    case 14: return X31(r.u(2) ? 0U : 32U, r.u(8) << 2, anyreg(), anyreg());         // cmp/cmpl
    case 15: return X31(19, reg(), 0, 0);                                            // mfcr
    case 16: return 31U << 26 | anyreg() << 21 | r.u(256) << 12 | 144U << 1;        // mtcrf
    case 17: { const u32 sprs[] = {1, 8, 9, 1, 8, 9, 912, 915, 919, 272, 275, 26, 27, 18, 19, 1008, 1009}; // mfspr/mtspr
               const u32 n = sprs[r.u(17)];
               return 31U << 26 | (r.u(2) ? reg() : anyreg()) << 21 | SPR(n) << 11 | (r.u(2) ? 339U : 467U) << 1; }
    case 18: { const u32 xos[] = {257, 129, 289, 225, 33, 449, 417, 193};          // CR logical
               return XL(xos[r.u(8)], r.u(32), r.u(32), r.u(32)); }
    case 19: return XL(0, r.u(8) << 2, r.u(8) << 2, 0);                              // mcrf
    case 20: case 21: case 22: { // D-form loads/stores off r28/r29 (data area), some misaligned
        const u32 ops[] = {32, 33, 34, 35, 40, 41, 42, 43, 36, 37, 38, 39, 44, 45};
        const u32 op = ops[r.u(14)];
        u32 base = 28U + r.u(2);
        u32 off = r.u(256) - 64U + (r.u(8) == 0U ? 0x0FFDU - 0x80U : 0U); // occasionally near the page end
        if (r.u(10) == 0U) { base = 0; off = kData + r.u(0x400U); }      // (0): absolute address
        if (r.u(6) == 0U) off = r.u(2) ? 0x1000U + r.u(0x800U) : 0xF000U + r.u(0x800U); // displacement > 12 bits
        u32 rt = reg();
        if ((op & 1U) != 0U && rt == base) rt = 1;
        return D(op, rt, base, off);
    }
    case 23: { // X-form indexed (r28/r29 + r30/r31, both kept small), byte-reversed too
        const u32 xs[] = {23, 55, 87, 119, 279, 311, 343, 375, 151, 183, 215, 247, 407, 439, 534, 790, 662, 918};
        const u32 xo = xs[r.u(18)];
        const u32 base = 28U + r.u(2);
        u32 rt = reg();
        return X31(xo, rt, base, 30U + r.u(2));
    }
    case 24: { // forward conditional branch inside the program (any BO, CR bit)
        const u32 bos[] = {4, 12, 20, 0, 2, 8, 10, 16, 18};
        const u32 maxd = (code_end - at) / 4U;
        const s32 d = static_cast<s32>(4U * (1U + r.u(maxd > 6U ? 6U : (maxd > 1U ? maxd - 1U : 1U))));
        return BC(bos[r.u(9)], r.u(32), d, r.u(6) == 0U);
    }
    case 25: { const u32 maxd = (code_end - at) / 4U;                               // b forward
               return B(static_cast<s32>(4U * (1U + r.u(maxd > 4U ? 4U : (maxd > 1U ? maxd - 1U : 1U))))); }
    case 26: switch (r.u(9)) {                                                        // run in the block by the interpreter
        case 0: return D(46, 30U + r.u(2), 28U + r.u(2), r.u(0x80U) & ~3U);         // lmw r30/r31 (RA < RT)
        case 1: return D(47, 20U + r.u(12), 28U + r.u(2), r.u(0x200U) - 0x80U);     // stmw (sometimes misaligned)
        case 2: return X31(20, reg(), 28U + r.u(2), 30U + r.u(2));                  // lwarx
        case 3: return X31(150, reg(), 28U + r.u(2), 30U + r.u(2), true);           // stwcx.
        case 4: return X31(1014, 0, 28U + r.u(2), 30U + r.u(2));                    // dcbz
        case 5: { const u32 xs[] = {86, 54, 278, 246, 598, 854, 982}; return X31(xs[r.u(7)], 0, 28U + r.u(2), 30U + r.u(2)); }
        case 6: return D(3, r.u(32), reg(), r.next());                               // twi (may trap)
        case 7: return X31(83, reg(), 0, 0);                                         // mfmsr
        default: return X31(r.u(2) ? 597U : 725U, 1U + r.u(20), 28U + r.u(2), r.u(17)); // lswi / stswi
        }
    case 27: return r.u(4) == 0U ? 31U << 26 | reg() << 21 | SPR(268) << 11 | 371U << 1 // mftb: interpreter
                                 : D(36, reg(), 0, kCode + 4U * r.u(64));            // store into the code: invalidation
    case 28: switch (r.u(4)) {
        case 0: return 31U << 26 | 27U << 21 | SPR(537) << 11 | 467U << 1;        // mtspr DBAT0L, r27: new data mapping
        case 1: return 4U << 26 | (28U + r.u(2)) << 16 | (30U + r.u(2)) << 11 | 1014U << 1; // dcbz_l: locked-cache line
        default: return D(14, 30U + r.u(2), 0, r.u(64));                         // keep the indexes small
        }
    default: { // move a data pointer inside the data area (addis + addi pair is not needed: r28/r29 += small)
        const u32 base = 28U + r.u(2);
        return D(14, base, base, static_cast<u32>(static_cast<s32>(r.u(0x200U)) - 0x100));
    }
    }
}

void setup(Machine& m, Rng& r, const std::vector<u32>& prog) {
    for (u32 i = 0; i < prog.size(); ++i) m.bus.write32(kCode + 4U * i, prog[i]);
    for (u32 a = 0; a < kDataSize; a += 4) m.bus.write32(kData + a, r.next());
    const u32 specials[] = {0, 1, 0xFFFFFFFFU, 0x80000000U, 0x7FFFFFFFU, 31, 32, 63, 0xFFFF8000U};
    for (unsigned g = 1; g < 28; ++g) m.s().gpr[g] = r.u(3) == 0U ? specials[r.u(9)] : r.next();
    m.s().gpr[0] = r.next();
    m.s().gpr[28] = kData + 0x200U;
    m.s().gpr[29] = kData + 0xF00U;
    m.s().gpr[30] = r.u(64);
    m.s().gpr[31] = r.u(64);
    m.s().cr = r.next();
    m.s().xer = r.next() & 0xE000007FU;
    m.s().lr = kCode + 4U * r.u(static_cast<u32>(prog.size()));
    m.s().ctr = r.u(5);
    m.s().pc = kCode;
    // real mode; FP enabled in most programs (otherwise FP instructions take the
    // FP-unavailable exception in both), paired singles and quantized loads enabled
    m.s().msr = r.u(5) == 0U ? 0U : MSR_FP;
    m.s().hid2 = HID2_PSE | HID2_LSQE;
    // half of the programs translate data through DBAT0 (EA 0-256 KiB -> 256 KiB or
    // 512 KiB, sometimes read-only), and r27 holds another DBAT0L for mtspr
    const u32 lowers[] = {0x00040002U, 0x00080002U, 0x00040001U};
    m.s().gpr[27] = lowers[r.u(3)];
    if (r.u(2) != 0U) {
        m.s().msr |= MSR_DR;
        m.s().dbat[0] = BatPair{0x00000007U, lowers[r.u(3)]};
    }
    if (r.u(3) == 0U) m.s().hid2 |= HID2_LCE;
    const u64 fspecial[] = {0x7FF8000000000000ULL, 0x7FF0000000000001ULL, 0x7FF0000000000000ULL, 0xFFF0000000000000ULL,
                            0x0000000000000001ULL, 0x8000000000000000ULL, 0, 0x3FF0000000000000ULL, 0x47EFFFFFE0000000ULL,
                            0x380FFFFFFFFFFFFFULL, 0xC1E0000000000000ULL};
    for (auto& f : m.s().fpr) {
        auto pick = [&] { return r.u(3) == 0U ? fspecial[r.u(11)] : (static_cast<u64>(r.next()) << 32 | r.next()) & 0xC7FFFFFFFFFFFFFFULL; };
        f.ps0 = pick();
        f.ps1 = pick();
    }
    m.s().fpscr = r.next() & 0x07FFF8FFU & ~0x000000F8U; // exceptions disabled (no FE in MSR anyway), any RN/flags
    const u32 types[] = {0, 4, 5, 6, 7};
    for (auto& g : m.s().gqr) g = types[r.u(5)] | (r.u(64) << 8) | (types[r.u(5)] << 16) | (r.u(64) << 24);
}

struct RunEnd { StepResult r; u64 steps; };

RunEnd run_interp(Machine& m, u64 n) {
    u64 k = 0;
    while (k < n) {
        const StepResult r = m.cpu->step();
        ++k;
        if (r != StepResult::Executed && r != StepResult::ExceptionTaken) return {r, k};
    }
    return {StepResult::Executed, k};
}

RunEnd run_jit(Jit& j, u64 n) {
    u64 k = 0;
    while (k < n) {
        const Jit::Result r = j.run(n - k);
        k += r.steps;
        if (r.result != StepResult::Executed && r.result != StepResult::ExceptionTaken) return {r.result, k};
    }
    return {StepResult::Executed, k};
}

} // namespace

// What run() interprets in place after a block stops before it (any host): the
// SDK's interrupt on/off functions (mfmsr / mtmsr) and other CPU-only reads;
// never memory accesses or mtspr, whose effects the caller must time first.
TEST_CASE(code_buffer_writes_reach_the_executable_view) {
    jit::CodeBuffer cb(1U << 20);
    CHECK(cb.ok());
#if defined(__linux__)
    CHECK(cb.dual_mapped()); // memfd: no mprotect per block or link
#endif
    const u32 words[] = {0xD503201FU, 0xD503201FU, 0xD65F03C0U}; // nop; nop; ret
    const u32* at = cb.append(words);
    CHECK(at != nullptr);
    CHECK(cb.make_executable());
    CHECK_EQ(at[2], 0xD65F03C0U);
    CHECK(cb.patch(at + 1, 0xD503203FU)); // yield
    CHECK_EQ(at[1], 0xD503203FU);
    if (cb.dual_mapped()) CHECK_EQ(cb.protection_changes(), 0U);
    std::printf("[jit] code buffer: %s, %llu protection changes\n", cb.dual_mapped() ? "dual-mapped" : "single mapping",
                static_cast<unsigned long long>(cb.protection_changes()));
}

TEST_CASE(jit_resumes_only_after_cpu_only_instructions) {
    CHECK(ppc::Jit::resumes_after_interpreting(0x7C6000A6U));  // mfmsr r3
    CHECK(ppc::Jit::resumes_after_interpreting(0x7C800124U));  // mtmsr r4
    CHECK(ppc::Jit::resumes_after_interpreting(0x7C7A02A6U));  // mfspr r3, SRR0
    CHECK(!ppc::Jit::resumes_after_interpreting(0x7C6C42E6U)); // mftb r3: the caller advances the time base
    CHECK(!ppc::Jit::resumes_after_interpreting(0x7C7602A6U)); // mfspr r3, DEC
    CHECK(ppc::Jit::resumes_after_interpreting(0x4C000064U));  // rfi
    CHECK(!ppc::Jit::resumes_after_interpreting(0x7C7603A6U)); // mtspr DEC, r3
    CHECK(!ppc::Jit::resumes_after_interpreting(0x7C6001A4U)); // mtsr 0, r3
    CHECK(!ppc::Jit::resumes_after_interpreting(0x80630000U)); // lwz r3,0(r3) (MMIO possible)
    CHECK(!ppc::Jit::resumes_after_interpreting(0x90830000U)); // stw
    CHECK(!ppc::Jit::resumes_after_interpreting(0x7C63202EU)); // lwzx
    CHECK(!ppc::Jit::resumes_after_interpreting(0x44000002U)); // sc
    CHECK(!ppc::Jit::resumes_after_interpreting(0x4C00012CU)); // isync
}

TEST_CASE(jit_translates_blocks_on_any_host) {
    Machine m(kCode);
    m.code(kCode, {D(14, 3, 0, 5), XO(266, 4, 3, 3, false, true), M(21, 4, 5, 3, 0, 28, false),
                   D(36, 5, 28, 8), D(32, 6, 28, 8), X31(316, 6, 7, 5, true), BC(12, 2, -16)});
    m.s().gpr[28] = kData;
    Jit j(*m.cpu, m.bus);
    std::vector<u32> words;
    u32 n = 0;
    std::string err;
    CHECK(j.translate_for_test(kCode, words, n, err));
    CHECK_EQ(n, 7U);
    CHECK(words.size() > 40U);
    // every word must be a valid AArch64 instruction (llvm-mc disassembly, when present)
#ifdef ORCA_LLVM_MC
    const std::string mc = ORCA_LLVM_MC;
    if (!mc.empty() && mc.find("NOTFOUND") == std::string::npos) {
        {
            std::ofstream f("/tmp/orca_jit_block.txt");
            for (u32 w : words) f << "0x" << std::hex << (w & 0xFF) << " 0x" << ((w >> 8) & 0xFF) << " 0x" << ((w >> 16) & 0xFF) << " 0x" << (w >> 24) << "\n";
        }
        const std::string cmd = mc + " --disassemble -triple=aarch64 /tmp/orca_jit_block.txt > /tmp/orca_jit_block.s 2>&1";
        CHECK(std::system(cmd.c_str()) == 0);
        std::ifstream in("/tmp/orca_jit_block.s");
        std::string line;
        unsigned lines = 0, bad = 0;
        while (std::getline(in, line)) {
            if (line.find("invalid") != std::string::npos || line.find("warning") != std::string::npos) ++bad;
            if (!line.empty() && line[0] == '\t' && line.find(".text") == std::string::npos) ++lines;
        }
        CHECK_EQ(bad, 0U);
        CHECK_EQ(lines, static_cast<unsigned>(words.size()));
        std::printf("[jit] block of %u guest instructions -> %zu AArch64 instructions, all valid for llvm-mc\n", n, words.size());
    }
#endif
    // a block with native floating point: every word valid too
    {
        const u32 fp_block[] = {
            63U << 26 | 1U << 21 | 2U << 16 | 3U << 11 | 21U << 1,              // fadd
            59U << 26 | 4U << 21 | 5U << 16 | 6U << 11 | 7U << 6 | 29U << 1 | 1U, // fmadds.
            4U << 26 | 8U << 21 | 9U << 16 | 10U << 11 | 11U << 6 | 30U << 1,   // ps_nmsub
            4U << 26 | 8U << 21 | 9U << 16 | 10U << 11 | 11U << 6 | 18U << 1,   // ps_div
            4U << 26 | 8U << 21 | 9U << 16 | 10U << 11 | 11U << 6 | 10U << 1,   // ps_sum0
            63U << 26 | 1U << 21 | 2U << 16 | 3U << 11 | 4U << 6 | 23U << 1,    // fsel
            63U << 26 | 1U << 21 | 3U << 11 | 12U << 1,                          // frsp
            63U << 26 | 4U << 21 | 2U << 16 | 3U << 11 | 32U << 1,              // fcmpo cr1
            4U << 26 | 1U << 21 | 2U << 16 | 3U << 11 | 592U << 1 | 1U,         // ps_merge10.
            BC(12, 2, -36)};
        for (u32 n = 0; n < 10U; ++n) m.bus.write32(kCode + 0x200U + 4U * n, fp_block[n]);
        std::vector<u32> fw;
        u32 fn = 0;
        CHECK(j.translate_for_test(kCode + 0x200U, fw, fn, err));
        CHECK_EQ(fn, 10U);
        // the fast floating point form of the same block (Jit::set_fast_fp) after it
        {
            Jit jf(*m.cpu, m.bus);
            jf.set_fast_fp(true);
            std::vector<u32> ff;
            u32 ffn = 0;
            CHECK(jf.translate_for_test(kCode + 0x200U, ff, ffn, err));
            std::printf("[jit] same FP block with fast floating point -> %zu AArch64 instructions\n", ff.size());
            fw.insert(fw.end(), ff.begin(), ff.end());
        }
#ifdef ORCA_LLVM_MC
        const std::string mc2 = ORCA_LLVM_MC;
        if (!mc2.empty() && mc2.find("NOTFOUND") == std::string::npos) {
            {
                std::ofstream f("/tmp/orca_jit_fp_block.txt");
                for (u32 w : fw) f << "0x" << std::hex << (w & 0xFF) << " 0x" << ((w >> 8) & 0xFF) << " 0x" << ((w >> 16) & 0xFF) << " 0x" << (w >> 24) << "\n";
            }
            const std::string cmd = mc2 + " --disassemble -triple=aarch64 /tmp/orca_jit_fp_block.txt > /tmp/orca_jit_fp_block.s 2>&1";
            CHECK(std::system(cmd.c_str()) == 0);
            std::ifstream in("/tmp/orca_jit_fp_block.s");
            std::string line;
            unsigned lines = 0, bad = 0;
            while (std::getline(in, line)) {
                if (line.find("invalid") != std::string::npos || line.find("warning") != std::string::npos) ++bad;
                if (!line.empty() && line[0] == '\t' && line.find(".text") == std::string::npos) ++lines;
            }
            CHECK_EQ(bad, 0U);
            CHECK_EQ(lines, static_cast<unsigned>(fw.size()));
            std::printf("[jit] FP block of %u guest instructions -> %zu AArch64 instructions, all valid for llvm-mc\n", fn, fw.size());
        }
#endif
    }
    // an untranslated first instruction gives no block
    m.code(kCode + 0x100U, {0x7C7603A6U}); // mtspr DEC, r3
    CHECK(!j.translate_for_test(kCode + 0x100U, words, n, err));
    // the SDK's interrupt on/off (mfmsr, mtmsr) stay inside a block (in-block
    // interpreter; mtmsr leaves when it turns interrupts on or changes more than
    // EE); mftb ends it (the System advances the time base between run() calls)
    {
        const u32 sys_block[] = {0x7C6000A6U, 0x7C800124U, 0x38630001U, 0x4E800020U};
        for (u32 k = 0; k < 4U; ++k) m.bus.write32(kCode + 0x300U + 4U * k, sys_block[k]);
        std::vector<u32> sw;
        u32 sn = 0;
        CHECK(j.translate_for_test(kCode + 0x300U, sw, sn, err));
        CHECK_EQ(sn, 4U);
        m.bus.write32(kCode + 0x380U, 0x38630001U);
        m.bus.write32(kCode + 0x384U, 0x7CAC42E6U); // mftb r5
        std::vector<u32> tw;
        u32 tn = 0;
        CHECK(j.translate_for_test(kCode + 0x380U, tw, tn, err));
        CHECK_EQ(tn, 1U);
        // with the caller's timing known, mftb (and mfspr TBU) are translated
        j.set_timing(2, 12);
        m.bus.write32(kCode + 0x388U, 0x7CCD42A6U); // mfspr r6, TBU
        m.bus.write32(kCode + 0x38CU, 0x4E800020U); // blr
        CHECK(j.translate_for_test(kCode + 0x380U, tw, tn, err));
        CHECK_EQ(tn, 4U);
#ifdef ORCA_LLVM_MC
        {
            const std::string mc3 = ORCA_LLVM_MC;
            if (!mc3.empty() && mc3.find("NOTFOUND") == std::string::npos) {
                {
                    std::ofstream f("/tmp/orca_jit_tb_block.txt");
                    for (u32 w : tw) f << "0x" << std::hex << (w & 0xFF) << " 0x" << ((w >> 8) & 0xFF) << " 0x" << ((w >> 16) & 0xFF) << " 0x" << (w >> 24) << "\n";
                }
                const std::string cmd = mc3 + " --disassemble -triple=aarch64 /tmp/orca_jit_tb_block.txt > /tmp/orca_jit_tb_block.s 2>&1";
                CHECK(std::system(cmd.c_str()) == 0);
                std::ifstream in("/tmp/orca_jit_tb_block.s");
                std::string line;
                unsigned bad = 0;
                while (std::getline(in, line))
                    if (line.find("invalid") != std::string::npos || line.find("warning") != std::string::npos) ++bad;
                CHECK_EQ(bad, 0U);
            }
        }
#endif
#ifdef ORCA_LLVM_MC
        const std::string mc2 = ORCA_LLVM_MC;
        if (!mc2.empty() && mc2.find("NOTFOUND") == std::string::npos) {
            {
                std::ofstream f("/tmp/orca_jit_sys_block.txt");
                for (u32 w : sw) f << "0x" << std::hex << (w & 0xFF) << " 0x" << ((w >> 8) & 0xFF) << " 0x" << ((w >> 16) & 0xFF) << " 0x" << (w >> 24) << "\n";
            }
            const std::string cmd = mc2 + " --disassemble -triple=aarch64 /tmp/orca_jit_sys_block.txt > /tmp/orca_jit_sys_block.s 2>&1";
            CHECK(std::system(cmd.c_str()) == 0);
            std::ifstream in("/tmp/orca_jit_sys_block.s");
            std::string line;
            unsigned bad = 0;
            while (std::getline(in, line))
                if (line.find("invalid") != std::string::npos || line.find("warning") != std::string::npos) ++bad;
            CHECK_EQ(bad, 0U);
        }
#endif
    }
}

// `fastmem`: the JIT side uses fastmem (Jit::set_fastmem): real-mode programs read
// through the physical view, DBAT0 programs (non-standard mappings) fault and their
// loads move to the bus path.
void random_programs(bool fastmem) {
    if (!jit::host_can_execute()) {
        std::printf("[jit] host is not AArch64: execution equivalence runs on the ARM64 CI\n");
        return;
    }
    Rng rng{0x0DDB1A5E5EEDULL};
    u64 total_steps = 0, block_steps = 0, programs = 0, interp_steps = 0, invalidations = 0, fm_patches = 0;
    unsigned failures = 0;
    for (int p = 0; p < 3000 / kScale; ++p) {
        const u32 len = 8U + rng.u(56);
        std::vector<u32> prog;
        for (u32 i = 0; i < len; ++i) prog.push_back(random_insn(rng, kCode + 4U * i, kCode + 4U * len));
        prog.push_back(B(-static_cast<s32>(4U * len))); // loop back to the start
        const u64 seed = rng.s;
        Machine a(kCode), b(kCode);
        Rng ra{seed}, rb{seed};
        setup(a, ra, prog);
        setup(b, rb, prog);
        Jit j(*b.cpu, b.bus);
        CHECK(j.can_execute());
        if (fastmem) CHECK(j.set_fastmem(true));
        const u64 n = 200U + rng.u(800);
        const RunEnd ea = run_interp(a, n);
        const RunEnd eb = run_jit(j, n);
        bool same = ea.r == eb.r && ea.steps == eb.steps && a.s() == b.s() &&
                    a.cpu->instructions_retired() == b.cpu->instructions_retired();
        // all memory a program can reach with its 16-bit displacements and pointers,
        // untranslated and through the DBAT0 mappings
        for (const u32 at : {0x0U, 0x40000U, 0x80000U}) {
            const u32 n_bytes = kData + kDataSize + 0x10000U;
            const u8* pa = a.bus.ram_pointer(at, n_bytes);
            const u8* pb = b.bus.ram_pointer(at, n_bytes);
            same = same && pa != nullptr && pb != nullptr && std::memcmp(pa, pb, n_bytes) == 0;
            // the bus's write stamps (texture cache) advance exactly as with the interpreter
            for (u32 page = at; same && page < at + n_bytes; page += 0x1000U)
                same = *a.bus.page_epoch_pointer(page) == *b.bus.page_epoch_pointer(page);
        }
        same = same && a.bus.write_epoch() == b.bus.write_epoch();
        if (!same && failures < 3) {
            // lockstep replay: find the first translated block whose result differs
            Machine c(kCode), d(kCode);
            Rng rc{seed}, rd{seed};
            setup(c, rc, prog);
            setup(d, rd, prog);
            Jit jd(*d.cpu, d.bus);
            if (fastmem) (void)jd.set_fastmem(true);
            u64 k = 0;
            while (k < n) {
                const CpuState before = d.s();
                const Jit::Result r = jd.run(n - k);
                for (u64 t = 0; t < r.steps; ++t) (void)c.cpu->step();
                k += r.steps;
                if (!(c.s() == d.s())) {
                    std::printf("    first divergence: block at %08X, %llu steps\n", before.pc, static_cast<unsigned long long>(r.steps));
                    for (u64 t = 0; t < r.steps + 1U && t < 70U; ++t) {
                        u32 w = 0;
                        (void)d.bus.read32(before.pc + 4U * static_cast<u32>(t), w);
                        std::printf("      %08X: %08X\n", before.pc + 4U * static_cast<u32>(t), w);
                    }
                    for (unsigned g = 0; g < 32; ++g)
                        if (c.s().gpr[g] != d.s().gpr[g] || before.gpr[g] != c.s().gpr[g])
                            std::printf("      r%-2u before %08X  interp %08X  jit %08X\n", g, before.gpr[g], c.s().gpr[g], d.s().gpr[g]);
                    std::printf("      cr %08X/%08X/%08X xer %08X/%08X/%08X lr %08X/%08X ctr %08X/%08X\n", before.cr, c.s().cr, d.s().cr,
                                before.xer, c.s().xer, d.s().xer, c.s().lr, d.s().lr, c.s().ctr, d.s().ctr);
                    break;
                }
                if (r.result != StepResult::Executed && r.result != StepResult::ExceptionTaken) break;
            }
        }
        if (!same) {
            if (failures++ < 5) {
                std::printf("    program %d (seed %llx): interp %s/%llu jit %s/%llu pc %08X/%08X\n", p, static_cast<unsigned long long>(seed),
                            to_string(ea.r), static_cast<unsigned long long>(ea.steps), to_string(eb.r), static_cast<unsigned long long>(eb.steps),
                            a.s().pc, b.s().pc);
                for (unsigned g = 0; g < 32; ++g)
                    if (a.s().gpr[g] != b.s().gpr[g]) std::printf("      r%u %08X vs %08X\n", g, a.s().gpr[g], b.s().gpr[g]);
                if (a.s().cr != b.s().cr) std::printf("      cr %08X vs %08X\n", a.s().cr, b.s().cr);
                if (a.s().xer != b.s().xer) std::printf("      xer %08X vs %08X\n", a.s().xer, b.s().xer);
                if (a.s().lr != b.s().lr) std::printf("      lr %08X vs %08X\n", a.s().lr, b.s().lr);
                if (a.s().ctr != b.s().ctr) std::printf("      ctr %08X vs %08X\n", a.s().ctr, b.s().ctr);
            }
        }
        total_steps += eb.steps;
        block_steps += j.stats().block_steps;
        interp_steps += j.stats().interpreter_steps;
        invalidations += j.stats().invalidations;
        fm_patches += j.stats().fastmem_patches;
        ++programs;
    }
    CHECK_EQ(failures, 0U);
    std::printf("[jit] %llu random programs, %llu steps: %llu in translated blocks, %llu by the interpreter, %llu invalidations\n",
                static_cast<unsigned long long>(programs), static_cast<unsigned long long>(total_steps),
                static_cast<unsigned long long>(block_steps), static_cast<unsigned long long>(interp_steps),
                static_cast<unsigned long long>(invalidations));
    CHECK(block_steps > total_steps / 2U); // most of the work really ran as native code
    CHECK(invalidations > 0U);
    if (fastmem) {
        std::printf("[jit] fastmem: %llu loads moved to the bus path by a fault\n", static_cast<unsigned long long>(fm_patches));
        CHECK(fm_patches > 0U); // the DBAT0 programs' loads fault (non-standard mapping)
    }
}

TEST_CASE(jit_matches_interpreter_on_random_programs) { random_programs(false); }
TEST_CASE(jit_fastmem_matches_interpreter_on_random_programs) { random_programs(true); }

TEST_MAIN("jit")

// ---------------------------------------------------------------------------
// Native floating point (src/ppc/jit.cpp, "Native floating point")
// ---------------------------------------------------------------------------
namespace {
namespace F = fpu;

double dbl(u64 b) { double x; std::memcpy(&x, &b, 8); return x; }
u64 bits_of(double x) { u64 b; std::memcpy(&b, &x, 8); return b; }
constexpr u64 kS = 0x8000000000000000ULL;
unsigned bexp(u64 b) { return static_cast<unsigned>((b >> 52) & 0x7FFU); }
bool is_zero(u64 b) { return (b & ~kS) == 0U; }

// The algorithm of Compiler::fp_slot in C++, step by step (same conditions for the
// slow path). Checked against fpu::arith on any host; the AArch64 code is checked
// against the interpreter by the lockstep test below.
struct FastSlot { bool native; u64 bits; bool fi, fr; };
void two_sum(double x, double y, double& s, double& err) { s = x + y; const double bb = s - x; err = (x - (s - bb)) + (y - bb); }
FastSlot fast_slot(F::Op op, u64 A, u64 B, u64 C, bool single) {
    FastSlot r{false, 0, false, false};
    const double a = dbl(A), c = dbl(C);
    double b = dbl(B);
    if (op == F::Op::Sub || op == F::Op::MSub || op == F::Op::NMSub) b = -b;
    double s = 0;
    u64 eb = 0;
    bool allow_zero = true;
    switch (op) {
    case F::Op::Add: case F::Op::Sub: { double err = 0; two_sum(a, b, s, err); eb = bits_of(err); break; }
    case F::Op::Mul: s = a * c; eb = bits_of(std::fma(a, c, -s)); allow_zero = false; break;
    case F::Op::Div:
        if (is_zero(A) || bexp(A) < 256U) return r;
        s = a / b;
        eb = bits_of(std::fma(-s, b, a)) ^ (B & kS);
        allow_zero = false;
        break;
    case F::Op::MAdd: case F::Op::MSub: case F::Op::NMAdd: case F::Op::NMSub: {
        const double u1 = a * c;
        const u64 ub = bits_of(u1);
        if (is_zero(ub) ? !(is_zero(A) || is_zero(C)) : (bexp(ub) < 256U || bexp(ub) > 2045U)) return r;
        if (!is_zero(bits_of(b)) && bexp(bits_of(b)) < 256U) return r;
        s = std::fma(a, c, b);
        const double u2 = std::fma(a, c, -u1);
        double al = 0, z = 0, b1 = 0, b2 = 0;
        two_sum(b, u2, al, z);
        two_sum(u1, al, b1, b2);
        const double g = (b1 - s) + b2, r2 = g + z, r3 = z - (r2 - g);
        eb = is_zero(bits_of(r2)) ? bits_of(r3) : bits_of(r2);
        break;
    }
    case F::Op::Round: s = b; break;
    default: return r;
    }
    const u64 sb = bits_of(s);
    const bool fie = !is_zero(eb), fre = fie && ((eb ^ sb) >> 63) != 0U;
    if (!single) {
        if (is_zero(sb) ? !allow_zero : (bexp(sb) < 256U || bexp(sb) > 2045U)) return r;
        r.bits = sb; r.fi = fie; r.fr = fre;
    } else {
        if (is_zero(sb) && !allow_zero) return r;
        if (fie && (sb & 0x1FFFFFFFULL) == 0x10000000ULL) return r;
        const u64 tb = bits_of(static_cast<double>(static_cast<float>(s)));
        if (!is_zero(sb) && (bexp(tb) < 898U || bexp(tb) > 1150U)) return r;
        const bool diff = tb != sb;
        r.bits = tb; r.fi = diff || fie; r.fr = diff ? (tb & ~kS) > (sb & ~kS) : fre;
    }
    if (op == F::Op::NMAdd || op == F::Op::NMSub) r.bits ^= kS;
    r.native = true;
    return r;
}

// Operands that reach the hard cases: cancellation, operands 1-2 ulp apart, exact
// results, single-precision midpoints, extremes, specials.
u64 fp_operand(Rng& g, u64 ref) {
    const u64 m = static_cast<u64>(g.next()) << 32 | g.next();
    switch (g.u(10)) {
    case 9: return (m & 0x800FFFFFFFFFFFFFULL) | (static_cast<u64>(g.u(300)) << 52); // tiny and subnormal
    case 0: return (m & 0x800FFFFFFFFFFFFFULL) | (static_cast<u64>(1023U - 40U + g.u(80)) << 52);
    case 1: return (m & 0x800FFFFFE0000000ULL) | (static_cast<u64>(1023U - 20U + g.u(40)) << 52); // single values
    case 2: return (m & 0x800FF00000000000ULL) | (static_cast<u64>(1023U - 8U + g.u(16)) << 52);  // few bits
    case 3: return ref + g.u(5) - 2U;
    case 4: return (ref ^ kS) + g.u(5) - 2U;
    case 5: return (m & 0x800FFFFFFFFFFFFFULL) | (static_cast<u64>(g.u(2048)) << 52);
    case 6: {
        const u64 sp[] = {0, 1, 0x3FF0000000000000ULL, 0x7FF0000000000000ULL, 0x7FF8000000000000ULL, 0x7FF0000000000001ULL,
                          0x0010000000000000ULL, 0x7FEFFFFFFFFFFFFFULL, 0x47EFFFFFE0000000ULL, 0x3810000000000000ULL, 0x36A0000000000000ULL};
        return sp[g.u(11)] ^ (g.u(2) ? kS : 0U);
    }
    case 7: return (m & 0x800FFFFFFFFFFFFFULL) | (static_cast<u64>(1023U - 150U + g.u(300)) << 52);
    default: return (m & 0x800FFFFFF0000000ULL) | (static_cast<u64>(1023U - 3U + g.u(6)) << 52) | 0x10000000ULL; // single midpoints
    }
}
} // namespace

TEST_CASE(native_fp_algorithm_matches_the_fpu_engine) {
    const F::Op ops[] = {F::Op::Add, F::Op::Sub, F::Op::Mul, F::Op::Div, F::Op::MAdd, F::Op::MSub, F::Op::NMAdd, F::Op::NMSub, F::Op::Round};
    Rng g{0xF00DFACE1234ULL};
    u64 cases = 0, native = 0, mismatches = 0;
    for (const F::Op op : ops) {
        for (int single = 0; single < 2; ++single) {
            if (op == F::Op::Round && single == 0) continue;
            for (int k = 0; k < 150000 / kScale; ++k) {
                const u64 A = fp_operand(g, 0), C = fp_operand(g, A);
                u64 B = fp_operand(g, g.u(2) ? A : C);
                if (op >= F::Op::MAdd && op <= F::Op::NMSub && g.u(3) == 0U) { // addend near -a*c: cancellation
                    const double p = dbl(A) * dbl(C);
                    B = bits_of(op == F::Op::MSub || op == F::Op::NMSub ? p : -p) + g.u(5) - 2U;
                }
                ++cases;
                const FastSlot m = fast_slot(op, A, B, C, single != 0);
                if (!m.native) continue;
                ++native;
                const F::Result r = F::arith(op, A, B, C, single != 0, 0);
                const u32 fprf = is_zero(m.bits) ? ((m.bits >> 63) != 0U ? 0x12U : 0x02U) : ((m.bits >> 63) != 0U ? 0x08U : 0x04U);
                if (r.bits != m.bits || r.fi != m.fi || r.fr != m.fr || r.exceptions != (m.fi ? F::XX : 0U) || r.fprf != fprf) {
                    if (mismatches++ < 5)
                        std::printf("    op %d single %d A %016llX B %016llX C %016llX: engine %016llX fi %d fr %d, native %016llX fi %d fr %d\n",
                                    static_cast<int>(op), single, static_cast<unsigned long long>(A), static_cast<unsigned long long>(B),
                                    static_cast<unsigned long long>(C), static_cast<unsigned long long>(r.bits), r.fi, r.fr,
                                    static_cast<unsigned long long>(m.bits), m.fi, m.fr);
                }
            }
        }
    }
    CHECK_EQ(mismatches, 0U);
    CHECK(native > cases / 2U);
    std::printf("[jit] native FP algorithm: %llu operations, %llu on the native path, all identical to fpu::arith\n",
                static_cast<unsigned long long>(cases), static_cast<unsigned long long>(native));
}

TEST_CASE(jit_native_fp_matches_interpreter) {
    if (!jit::host_can_execute()) {
        std::printf("[jit] host is not AArch64: native FP equivalence runs on the ARM64 CI\n");
        return;
    }
    Rng rng{0xFEEDF00D5EEDULL};
    unsigned failures = 0;
    u64 steps = 0, helper = 0, native_blocks = 0;
    for (int p = 0; p < 2000 / kScale; ++p) {
        // FP and paired-single arithmetic, moves, selects and compares only
        std::vector<u32> prog;
        const u32 len = 8U + rng.u(40);
        for (u32 n = 0; n < len; ++n) {
            const u32 fa = rng.u(32), fb = rng.u(32), fc = rng.u(32), fd = rng.u(32);
            const bool rc = rng.u(4) == 0U;
            const u32 a5[] = {21, 20, 25, 18, 29, 28, 31, 30};
            switch (rng.u(8)) {
            case 0: case 1: prog.push_back(63U << 26 | fd << 21 | fa << 16 | fb << 11 | fc << 6 | a5[rng.u(8)] << 1 | (rc ? 1U : 0U)); break;
            case 2: case 3: prog.push_back(59U << 26 | fd << 21 | fa << 16 | fb << 11 | fc << 6 | a5[rng.u(8)] << 1 | (rc ? 1U : 0U)); break;
            case 4: case 5: {
                const u32 xs[] = {21, 20, 25, 18, 29, 28, 31, 30, 10, 11, 12, 13, 14, 15, 23};
                prog.push_back(4U << 26 | fd << 21 | fa << 16 | fb << 11 | fc << 6 | xs[rng.u(15)] << 1 | (rc ? 1U : 0U));
                break;
            }
            case 6: {
                const u32 xs[] = {0, 32, 12, 40, 72, 136, 264};
                const u32 x = xs[rng.u(7)];
                prog.push_back(63U << 26 | (x == 0U || x == 32U ? rng.u(8) << 2 : fd) << 21 | fa << 16 | fb << 11 | x << 1 |
                               (rc && x != 0U && x != 32U ? 1U : 0U));
                if (rng.u(2)) prog.push_back(63U << 26 | fd << 21 | fa << 16 | fb << 11 | fc << 6 | 23U << 1); // fsel
                break;
            }
            default: {
                const u32 xs[] = {0, 32, 64, 96, 40, 72, 136, 264, 528, 560, 592, 624};
                const u32 x = xs[rng.u(12)];
                prog.push_back(4U << 26 | (x < 128U ? rng.u(8) << 2 : fd) << 21 | fa << 16 | fb << 11 | x << 1 | (rc && x >= 128U ? 1U : 0U));
                break;
            }
            }
        }
        prog.push_back(B(-static_cast<s32>(4U * prog.size())));
        const u64 seed = rng.s;
        Machine a(kCode), b(kCode);
        auto init = [&](Machine& m) {
            Rng r{seed};
            for (u32 n = 0; n < prog.size(); ++n) m.bus.write32(kCode + 4U * n, prog[n]);
            m.s().pc = kCode;
            m.s().msr = r.u(16) == 0U ? 0U : MSR_FP;
            m.s().hid2 = r.u(16) == 0U ? 0U : HID2_PSE;
            m.s().cr = r.next();
            u64 prev = 0x3FF0000000000000ULL;
            for (auto& f : m.s().fpr) { f.ps0 = fp_operand(r, prev); f.ps1 = fp_operand(r, f.ps0); prev = f.ps1; }
            // mostly round-to-nearest with exceptions disabled (the native path); sometimes not
            u32 fpscr = r.next() & 0xFFF7F8FFU;
            if (r.u(8) != 0U) fpscr &= ~0xFFU; else fpscr &= ~(r.u(2) ? 0xF8U : 0U);
            m.s().fpscr = fpscr;
        };
        init(a);
        init(b);
        Jit j(*b.cpu, b.bus);
        const u64 n = 100U + rng.u(400);
        const RunEnd ea = run_interp(a, n);
        const RunEnd eb = run_jit(j, n);
        const bool same = ea.r == eb.r && ea.steps == eb.steps && a.s() == b.s();
        if (!same && failures++ < 3) {
            std::printf("    FP program %d: interp %s/%llu jit %s/%llu fpscr %08X vs %08X cr %08X vs %08X\n", p, to_string(ea.r),
                        static_cast<unsigned long long>(ea.steps), to_string(eb.r), static_cast<unsigned long long>(eb.steps),
                        a.s().fpscr, b.s().fpscr, a.s().cr, b.s().cr);
            // lockstep: first instruction whose result differs
            Machine c(kCode), d(kCode);
            init(c);
            init(d);
            Jit jd(*d.cpu, d.bus);
            u64 k = 0;
            while (k < n) {
                const CpuState before = d.s();
                const Jit::Result r = jd.run(n - k);
                for (u64 t = 0; t < r.steps; ++t) (void)c.cpu->step();
                k += r.steps;
                if (!(c.s() == d.s())) {
                    std::printf("      block at %08X, %llu steps; fpscr before %08X interp %08X jit %08X  cr %08X/%08X\n", before.pc,
                                static_cast<unsigned long long>(r.steps), before.fpscr, c.s().fpscr, d.s().fpscr, c.s().cr, d.s().cr);
                    for (u64 t = 0; t < r.steps && t < 64U; ++t) {
                        u32 w = 0;
                        (void)d.bus.read32(before.pc + 4U * static_cast<u32>(t), w);
                        std::printf("        %08X: %08X\n", before.pc + 4U * static_cast<u32>(t), w);
                    }
                    for (unsigned f = 0; f < 32; ++f)
                        if (!(c.s().fpr[f] == d.s().fpr[f]) || !(before.fpr[f] == c.s().fpr[f]))
                            std::printf("      f%-2u before %016llX/%016llX interp %016llX/%016llX jit %016llX/%016llX\n", f,
                                        static_cast<unsigned long long>(before.fpr[f].ps0), static_cast<unsigned long long>(before.fpr[f].ps1),
                                        static_cast<unsigned long long>(c.s().fpr[f].ps0), static_cast<unsigned long long>(c.s().fpr[f].ps1),
                                        static_cast<unsigned long long>(d.s().fpr[f].ps0), static_cast<unsigned long long>(d.s().fpr[f].ps1));
                    break;
                }
                if (r.result != StepResult::Executed && r.result != StepResult::ExceptionTaken) break;
            }
        }
        steps += j.stats().block_steps;
        helper += j.stats().helper_steps;
        native_blocks += j.stats().blocks_compiled;
    }
    CHECK_EQ(failures, 0U);
    std::printf("[jit] native FP: %d programs, %llu instructions in blocks, %llu of them by the interpreter call (slow path), "
                "the rest native; identical to the interpreter\n",
                2000 / kScale, static_cast<unsigned long long>(steps), static_cast<unsigned long long>(helper));
    CHECK(helper < steps / 2U);
    (void)native_blocks;
}

// Linked blocks follow the instruction-translation context: the same effective
// addresses hold different code with instruction translation off (physical
// 0x4000) and on (IBAT0: effective 0-128 KiB -> physical 0x40000), and the test
// switches MSR[IR] between runs. A link made in one context must not be taken in
// the other.
TEST_CASE(jit_links_follow_the_translation_context) {
    if (!jit::host_can_execute()) {
        std::printf("[jit] host is not AArch64: block-linking contexts run on the ARM64 CI\n");
        return;
    }
    auto prog = [](u32 add_a, u32 add_b) {
        return std::vector<u32>{D(14, 3, 3, add_a), B(8), D(14, 9, 9, 1), D(14, 4, 4, add_b),
                                BC(16, 0, 8), D(14, 7, 7, 1), B(-24)}; // bdnz skips one instruction; loop
    };
    auto init = [&](Machine& m) {
        const auto p0 = prog(1, 3), p1 = prog(100, 300);
        for (u32 k = 0; k < p0.size(); ++k) m.bus.write32(kCode + 4U * k, p0[k]);
        for (u32 k = 0; k < p1.size(); ++k) m.bus.write32(0x40000U + kCode + 4U * k, p1[k]);
        m.s().pc = kCode;
        m.s().ibat[0] = BatPair{0x00000003U, 0x00040002U};
        m.s().ctr = 1000000;
    };
    Machine a(kCode), b(kCode);
    init(a);
    init(b);
    Jit j(*b.cpu, b.bus);
    Rng r{77};
    bool same = true;
    for (int round = 0; round < 60 && same; ++round) {
        const u64 n = 5U + r.u(200);
        (void)run_interp(a, n);
        (void)run_jit(j, n);
        same = a.s() == b.s() && a.cpu->instructions_retired() == b.cpu->instructions_retired();
        if (!same) std::printf("    round %d: r3 %u/%u r4 %u/%u pc %08X/%08X\n", round, a.s().gpr[3], b.s().gpr[3], a.s().gpr[4],
                               b.s().gpr[4], a.s().pc, b.s().pc);
        const u32 msr = a.s().msr ^ MSR_IR;
        a.s().msr = msr;
        b.s().msr = msr;
    }
    CHECK(same);
    CHECK(j.stats().links > 4U);
    CHECK(a.s().gpr[3] > 1000U); // both programs really ran
    std::printf("[jit] linking across 60 context switches: %llu links, identical to the interpreter\n",
                static_cast<unsigned long long>(j.stats().links));
}

// ---------------------------------------------------------------------------
// Directed cases (added after the ARM64 mutation run showed what the random
// programs did not reach).
// ---------------------------------------------------------------------------
namespace {
// Runs `n` steps from `pc` with the interpreter and with the JIT on two machines
// set up by `init`; true when state, retired count, RAM (first 1 MiB) and write
// stamps are identical. `between` runs on both machines after each run of `slice` steps.
bool g_fastmem = false; // lockstep_same: the JIT side uses fastmem
template <class Init, class Between>
bool lockstep_same(Init init, u64 n, u64 slice, Between between, Jit::Stats* stats = nullptr) {
    Machine a(kCode), b(kCode);
    init(a);
    init(b);
    Jit j(*b.cpu, b.bus);
    if (g_fastmem) (void)j.set_fastmem(true);
    for (u64 done = 0; done < n; done += slice) {
        (void)run_interp(a, slice);
        (void)run_jit(j, slice);
        between(a);
        between(b);
    }
    if (stats != nullptr) *stats = j.stats();
    bool same = a.s() == b.s() && a.cpu->instructions_retired() == b.cpu->instructions_retired() &&
                a.bus.write_epoch() == b.bus.write_epoch();
    const u8* pa = a.bus.ram_pointer(0, 0x100000U);
    const u8* pb = b.bus.ram_pointer(0, 0x100000U);
    same = same && std::memcmp(pa, pb, 0x100000U) == 0;
    if (!same) std::printf("    state differs: pc %08X/%08X fpscr %08X/%08X r3 %08X/%08X\n", a.s().pc, b.s().pc, a.s().fpscr,
                           b.s().fpscr, a.s().gpr[3], b.s().gpr[3]);
    return same;
}
void nothing(Machine&) {}
} // namespace

TEST_CASE(jit_directed_fp_flags_of_the_second_slot) {
    if (!jit::host_can_execute()) return;
    // ps_add with an exact slot 0 and an inexact slot 1, FPSCR clear: XX and FX come from slot 1
    const double pairs[][4] = {{1.0, 1.0, 1.0, 0.1}, {2.0, 0.5, 3.0, 1e-30}, {-1.0, 1.0, 1.0 / 3.0, 1.0 / 7.0}};
    for (const auto& p : pairs) {
        auto init = [&](Machine& m) {
            m.code(kCode, {4U << 26 | 3U << 21 | 1U << 16 | 2U << 11 | 21U << 1,   // ps_add f3, f1, f2
                           4U << 26 | 4U << 21 | 1U << 16 | 2U << 11 | 25U << 1,   // ps_mul f4, f1, f2
                           B(-8)});
            m.s().pc = kCode;
            m.s().msr = MSR_FP;
            m.s().hid2 = HID2_PSE;
            m.s().fpscr = 0;
            std::memcpy(&m.s().fpr[1].ps0, &p[0], 8); std::memcpy(&m.s().fpr[2].ps0, &p[1], 8);
            std::memcpy(&m.s().fpr[1].ps1, &p[2], 8); std::memcpy(&m.s().fpr[2].ps1, &p[3], 8);
        };
        CHECK(lockstep_same(init, 3, 3, nothing));
    }
}

TEST_CASE(jit_directed_zero_products_stay_native) {
    if (!jit::host_can_execute()) return;
    // fmul / fmuls / ps_mul / ps_muls0 with zero factors of both signs (exact: the
    // translated path), times normal, subnormal, infinite and NaN values (infinite and
    // NaN products: the interpreter), and tiny * tiny that underflows to zero (the
    // interpreter). Same state as the interpreter at every step.
    const u64 vals[] = {0, 0x8000000000000000ULL, 0x3FF8000000000000ULL, 0xC012000000000000ULL, 0x0000000000000003ULL,
                        0x7FF0000000000000ULL, 0x7FF8000000000001ULL, 0x2000000000000000ULL, 0x1000000000000000ULL};
    u64 helper = 0, blocks = 0;
    for (u64 a : vals)
        for (u64 c : vals) {
            auto init = [&](Machine& m) {
                m.code(kCode, {63U << 26 | 3U << 21 | 1U << 16 | 2U << 6 | 25U << 1,       // fmul f3, f1, f2
                               59U << 26 | 4U << 21 | 1U << 16 | 2U << 6 | 25U << 1 | 1U,  // fmuls. f4, f1, f2
                               4U << 26 | 5U << 21 | 1U << 16 | 2U << 6 | 25U << 1,        // ps_mul f5, f1, f2
                               4U << 26 | 6U << 21 | 1U << 16 | 2U << 6 | 12U << 1,        // ps_muls0 f6, f1, f2
                               B(-16)});
                m.s().pc = kCode;
                m.s().msr = MSR_FP;
                m.s().hid2 = HID2_PSE;
                m.s().fpscr = 0;
                m.s().fpr[1].ps0 = a;
                m.s().fpr[1].ps1 = c;
                m.s().fpr[2].ps0 = c;
                m.s().fpr[2].ps1 = a;
            };
            Jit::Stats st{};
            CHECK(lockstep_same(init, 10, 10, nothing, &st));
            helper += st.helper_steps;
            blocks += st.block_steps;
        }
    std::printf("[jit] zero products: %llu instructions in blocks, %llu by the interpreter call\n",
                static_cast<unsigned long long>(blocks), static_cast<unsigned long long>(helper));
}

TEST_CASE(jit_directed_division_of_tiny_numbers) {
    if (!jit::host_can_execute()) return;
    // fdiv / fdivs where a and b are tiny (some subnormal) but the quotient is normal
    Rng r{4242};
    u64 slow = 0, in_blocks = 0;
    for (int k = 0; k < 1500 / kScale; ++k) {
        // mostly subnormal or barely normal operands: there the remainder a - q*b underflows
        const unsigned range = k % 3 == 0 ? 200U : 3U;
        const u64 a = (static_cast<u64>(r.next()) << 32 | r.next()) & 0x800FFFFFFFFFFFFFULL | static_cast<u64>(r.u(range)) << 52;
        const u64 b = (static_cast<u64>(r.next()) << 32 | r.next()) & 0x800FFFFFFFFFFFFFULL | static_cast<u64>(r.u(range)) << 52;
        auto init = [&](Machine& m) {
            // fdiv last: its FI/FR are what the comparison sees (fdivs would hide
            // them, its second rounding almost always sets FI on its own)
            m.code(kCode, {59U << 26 | 4U << 21 | 1U << 16 | 2U << 11 | 18U << 1,   // fdivs f4, f1, f2
                           63U << 26 | 3U << 21 | 1U << 16 | 2U << 11 | 18U << 1,   // fdiv f3, f1, f2
                           B(-8)});
            m.s().pc = kCode;
            m.s().msr = MSR_FP;
            m.s().fpscr = 0;
            m.s().fpr[1].ps0 = a;
            m.s().fpr[2].ps0 = b;
        };
        Jit::Stats st{};
        CHECK(lockstep_same(init, 3, 3, nothing, &st));
        slow += st.helper_steps;
        in_blocks += st.block_steps;
    }
    // Below 2^-767 the remainder a - q*b may underflow, so these divisions are
    // expected on the slow path; the counts are printed for the test log.
    std::printf("[jit] tiny divisions: %llu instructions in blocks, %llu by the slow path\n",
                static_cast<unsigned long long>(in_blocks), static_cast<unsigned long long>(slow));
}

TEST_CASE(jit_directed_store_into_a_linked_block) {
    if (!jit::host_can_execute()) return;
    // A -> B -> D -> A. B computes the store address of D: a data word, except on
    // the 5th pass, when it is D's own third instruction. By then D is entered
    // through a link, and its store must stop it before the rewritten instruction.
    constexpr u32 A = kCode, Bb = kCode + 0x100, Dd = kCode + 0x200, data = kData;
    auto init = [](Machine& m) {
        m.code(A, {D(14, 4, 4, 1), B(static_cast<s32>(Bb - A - 4))});
        m.code(Bb, {D(14, 5, 5, 1),                                  // r5++
                    D(26, 5, 9, 5),                                  // xori r9, r5, 5
                    X31(26, 9, 9, 0),                                // cntlzw r9, r9 (32 only when r5 == 5)
                    M(21, 9, 9, 27, 31, 31, false),                  // srwi r9, r9, 5
                    XO(235, 9, 9, 10, false, false),                 // mullw r9, r9, r10
                    XO(266, 8, 11, 9, false, false),                 // add r8, r11, r9
                    B(static_cast<s32>(Dd - (Bb + 0x18)))});
        m.code(Dd, {D(36, 6, 8, 0),                                  // stw r6, 0(r8)
                    D(14, 0, 0, 0),
                    D(14, 3, 3, 1),                                  // rewritten on the 5th pass
                    B(static_cast<s32>(A - (Dd + 0xC)))});
        m.s().pc = A;
        m.s().gpr[6] = 0x38630064U;                                  // addi r3, r3, 100
        m.s().gpr[10] = (Dd + 8U) - data;
        m.s().gpr[11] = data;
    };
    Jit::Stats st{};
    CHECK(lockstep_same(init, 13 * 20, 13 * 20, nothing, &st));
    CHECK(st.links > 0U);
}

TEST_CASE(jit_directed_followed_branches_stay_in_one_block) {
    if (!jit::host_can_execute()) return;
    // a forward bl in the page: the block goes on at its target (LR set), so the loop
    // is one block; its store rewrites an instruction past 4 * count bytes from the
    // block start (the skipped words make the block longer than its instructions),
    // which must still stop the block before it, as on the interpreter
    constexpr u32 A = kCode;
    auto init = [](Machine& m) {
        m.code(A, {D(14, 4, 4, 1),             // r4++
                   B(0x10, true),             // bl -> A + 0x14
                   D(14, 3, 3, 100), D(14, 3, 3, 100), D(14, 3, 3, 100),
                   D(36, 6, 8, 0),            // stw r6, 0(r8): rewrites A + 0x1C
                   D(14, 0, 0, 0),
                   D(14, 3, 3, 1),            // becomes addi r3, r3, 7
                   B(-0x20)});
        m.s().pc = A;
        m.s().gpr[6] = 0x38630007U;
        m.s().gpr[8] = A + 0x1CU;
    };
    Jit::Stats st{};
    CHECK(lockstep_same(init, 6 * 40, 6 * 40, nothing, &st));
    CHECK(st.invalidations >= 1U);
    Machine m(kCode);
    init(m);
    m.s().gpr[8] = kData; // no rewriting: one block for the whole loop
    Jit j(*m.cpu, m.bus);
    (void)run_jit(j, 6 * 50);
    CHECK_EQ(j.stats().blocks_compiled, 1U);
    CHECK_EQ(m.s().gpr[4], 50U);
    CHECK_EQ(m.s().gpr[3], 50U);
    CHECK_EQ(m.s().lr, A + 8U);
}

TEST_CASE(jit_directed_data_page_that_becomes_code) {
    if (!jit::host_can_execute()) return;
    // Phase 1 stores to page P (the translation cache gets a write entry for it);
    // phase 2 runs code in P that rewrites P+0x10 with a different instruction on
    // every pass, so the block there must be retranslated each time.
    constexpr u32 P = 0x00006000U;
    auto init = [](Machine& m) {
        m.code(kCode, {D(36, 3, 0, P + 0x10),                     // stw r3, P+0x10
                       D(14, 7, 7, 1),                            // r7++
                       D(11, 0, 7, 50),                           // cmpwi r7, 50
                       BC(12, 0, 8),                              // blt -> loop
                       B(static_cast<s32>(P - (kCode + 0x10))),   // after 50 passes: go to P
                       B(-0x14)});
        m.code(P, {D(14, 5, 5, 1),                                // r5++
                   D(14, 3, 3, 1),                                // r3++: the next instruction to write
                   D(36, 3, 0, P + 0x10),                         // stw r3, P+0x10
                   B(4),                                          // b P+0x10
                   D(14, 0, 0, 0),                                // P+0x10: rewritten
                   B(-0x14)});                                    // back to P
        m.s().pc = kCode;
        m.s().gpr[3] = 0x38A50002U;                               // "addi r5, r5, 2", then 3, 4, ...
    };
    CHECK(lockstep_same(init, 2000, 2000, nothing));
}

TEST_CASE(jit_directed_interrupts_off_and_on_stay_in_the_block) {
    if (!jit::host_can_execute()) return;
    // The SDK's OSDisableInterrupts / OSRestoreInterrupts: mfmsr, clear EE, mtmsr,
    // ..., mtmsr back. Only EE changes and nothing is pending, so the block goes
    // on (Dolphin's JIT checks for pending exceptions after mtmsr the same way).
    auto init = [](Machine& m) {
        m.code(kCode, {X31(83, 3, 0, 0),                              // mfmsr r3
                       21U << 26 | 3U << 21 | 4U << 16 | 17U << 6 | 15U << 1, // rlwinm r4, r3, 0, 17, 15 (EE off)
                       X31(146, 4, 0, 0),                             // mtmsr r4
                       D(14, 5, 5, 1),                                // r5++
                       X31(146, 3, 0, 0),                             // mtmsr r3
                       D(14, 6, 6, 1),                                // r6++
                       B(-0x18)});
        m.s().pc = kCode;
        m.s().msr |= MSR_EE;
    };
    Jit::Stats st{};
    CHECK(lockstep_same(init, 7000, 1000, nothing, &st));
    CHECK_EQ(st.helper_steps, 0U);  // mfmsr / mtmsr are translated (Dolphin JitArm64::mfmsr / mtmsr)
    CHECK_EQ(st.recheck_exits, 0U); // nothing pending: interrupts on and off stay in the block
    // EE turned on while an interrupt is pending: the block leaves at once and the
    // interrupt is taken where the interpreter takes it
    auto pending = [](Machine& m) {
        m.code(0x500, {B(0)});                                        // external interrupt handler: b .
        m.code(kCode, {D(14, 7, 7, 1),                                // r7++
                       X31(83, 3, 0, 0),                              // mfmsr r3
                       D(24, 3, 3, 0x8000),                           // ori r3, r3, EE
                       X31(146, 3, 0, 0),                             // mtmsr r3
                       D(14, 8, 8, 1),                                // r8++ (not reached before the interrupt)
                       B(-0x14)});
        m.s().pc = kCode;
        m.s().msr &= ~MSR_EE;
        m.cpu->set_external_interrupt(true);
    };
    CHECK(lockstep_same(pending, 300, 100, nothing, &st));
    CHECK(st.recheck_exits >= 1U);
}

TEST_CASE(jit_directed_msr_changes_beyond_ee_and_problem_state) {
    if (!jit::host_can_execute()) return;
    // mtmsr changing more than EE (here FP) and mfmsr in problem state leave the
    // block for the interpreter, which gives the reference result (a program
    // exception for the privileged mfmsr)
    auto fp_bit = [](Machine& m) {
        m.code(kCode, {X31(83, 3, 0, 0),                              // mfmsr r3
                       D(24, 3, 3, 0x2000),                           // ori r3, r3, FP
                       X31(146, 3, 0, 0),                             // mtmsr r3
                       D(14, 5, 5, 1),                                // r5++
                       21U << 26 | 3U << 21 | 3U << 16 | 19U << 6 | 17U << 1, // rlwinm r3, r3, 0, 19, 17 (FP off)
                       X31(146, 3, 0, 0),                             // mtmsr r3
                       B(-0x18)});
        m.s().pc = kCode;
    };
    CHECK(lockstep_same(fp_bit, 3000, 500, nothing));
    auto user = [](Machine& m) {
        m.code(0x700, {B(0)});                                        // program exception handler: b .
        m.code(kCode, {D(14, 7, 7, 1), X31(83, 3, 0, 0), B(-0x8)});   // r7++; mfmsr r3 (privileged)
        m.s().pc = kCode;
        m.s().msr |= 0x4000U;                                         // MSR[PR]
    };
    CHECK(lockstep_same(user, 200, 50, nothing));
}

TEST_CASE(jit_fastmem_loads_through_the_standard_bat_view) {
    if (!jit::host_can_execute()) return;
    // the SDK's BATs: 0x80000000 and 0xC0000000 (uncached) -> MEM1. lwz/lhz/lha/lbz/lwzx
    // and lwbrx through both aliases, and in real mode: same results as the interpreter,
    // no translation-cache probe, no fault
    auto prog = [&](Machine& m, bool translated) {
        const u32 hi = translated ? 0x8001U : 0x0001U, hi2 = translated ? 0xC001U : 0x0001U;
        m.code(kCode, {D(15, 4, 0, hi), D(15, 5, 0, hi2), D(14, 6, 0, 0x40),
                       D(32, 3, 4, 0x10), D(40, 7, 4, 0x22), D(42, 8, 5, 0x36), D(34, 9, 5, 0x41),
                       X31(23, 10, 4, 6, false), X31(534, 11, 5, 6, false),
                       XO(266, 12, 3, 7, false, false), XO(266, 12, 12, 8, false, false), XO(266, 12, 12, 9, false, false),
                       B(-0x30)});
        for (u32 a = 0; a < 0x100U; a += 4) m.bus.write32(kData + a, (0x01020304U * (a + 1U)) ^ 0xA5C3F00FU);
        m.s().pc = kCode;
        if (translated) {
            m.s().msr = MSR_DR;
            m.s().dbat[0] = BatPair{0x800003FFU, 0x00000002U}; // 32 MiB, Vs Vp; read/write
            m.s().dbat[1] = BatPair{0xC00003FFU, 0x0000002AU}; // uncached, guarded
        }
    };
    g_fastmem = true;
    for (bool translated : {false, true}) {
        Jit::Stats st{};
        CHECK(lockstep_same([&](Machine& m) { prog(m, translated); }, 1300, 130, nothing, &st));
        CHECK_EQ(st.tlb_fill_calls, 0U);
        CHECK_EQ(st.fastmem_patches, 0U);
        CHECK_EQ(st.helper_steps, 0U);
        CHECK(st.block_steps >= 1100U);
    }
    g_fastmem = false;
}

TEST_CASE(jit_fastmem_detours_while_the_bats_do_not_map_all_of_ram) {
    if (!jit::host_can_execute()) return;
    // DBAT0 maps only 128 KiB of RAM at 0x80000000 (as while an OS sets its BATs up):
    // the view shows those 128 KiB of the alias (its standard prefix) and the load
    // there reads it without a fault. With the whole of RAM mapped (32 MiB BAT) the
    // alias is shown whole. (Faults in an unmapped tail: the next test.)
    Machine m(kCode);
    m.code(kCode, {D(15, 4, 0, 0x8001), D(32, 3, 4, 0x80), B(-4)});
    m.bus.write32(kData + 0x80, 0x5A5A1234U);
    m.s().pc = kCode;
    m.s().msr = MSR_DR;
    m.s().dbat[0] = BatPair{0x80000003U, 0x00000002U}; // 128 KiB
    Jit j(*m.cpu, m.bus);
    CHECK(j.set_fastmem(true));
    (void)run_jit(j, 30);
    CHECK_EQ(m.s().gpr[3], 0x5A5A1234U);
    CHECK_EQ(j.stats().fastmem_transient, 0U);
    CHECK_EQ(j.stats().fastmem_patches, 0U);
    CHECK_EQ(j.stats().fastmem_aliases_mapped, 0U);
    CHECK(j.stats().fastmem_aliases_partial >= 1U);
    m.s().dbat[0] = BatPair{0x800003FFU, 0x00000002U}; // 32 MiB
    const u64 transient = j.stats().fastmem_transient, fills = j.stats().tlb_fill_calls;
    m.bus.write32(kData + 0x80, 0x0BADF00DU);
    (void)run_jit(j, 30);
    CHECK_EQ(m.s().gpr[3], 0x0BADF00DU);
    CHECK_EQ(j.stats().fastmem_transient, transient);
    CHECK_EQ(j.stats().tlb_fill_calls, fills);
    CHECK(j.stats().fastmem_aliases_mapped >= 1U);
}

TEST_CASE(jit_fastmem_waits_for_deferred_ram) {
    if (!jit::host_can_execute()) return;
    // a load from RAM whose contents are deferred (an EFB copy still on the GPU): the
    // fault sends that execution through the bus, which fills the range; the load is
    // not moved to the bus path for good and reads the view again afterwards
    Machine m(kCode);
    m.code(kCode, {D(15, 4, 0, 0x0001), D(32, 3, 4, 0x80), B(-4)});
    m.bus.write32(kData + 0x80, 0x11111111U);
    m.s().pc = kCode;
    Jit j(*m.cpu, m.bus);
    CHECK(j.set_fastmem(true));
    (void)run_jit(j, 40);
    CHECK_EQ(m.s().gpr[3], 0x11111111U);
    CHECK(m.bus.set_lazy(kData, 0x1000U, [](u8* dst) { for (u32 i = 0; i < 0x1000U; ++i) dst[i] = static_cast<u8>(0x40 + (i & 3U)); }));
    (void)run_jit(j, 40);
    CHECK_EQ(m.s().gpr[3], 0x40414243U);
    CHECK_EQ(m.bus.lazy_ranges(), 0U);
    CHECK(j.stats().fastmem_deferred >= 1U);
    CHECK_EQ(j.stats().fastmem_patches, 0U);
    m.bus.write32(kData + 0x80, 0x22222222U);
    const u64 deferred = j.stats().fastmem_deferred;
    (void)run_jit(j, 40);
    CHECK_EQ(m.s().gpr[3], 0x22222222U);
    CHECK_EQ(j.stats().fastmem_deferred, deferred);
}

TEST_CASE(jit_directed_plain_sprs_stay_in_the_block) {
    if (!jit::host_can_execute()) return;
    // mtspr / mfspr of GQRs, SPRGs, SRR0/1, DSISR, DAR, HID0/1 and mfspr HID2 (games set
    // GQRs around paired-single code): in the block, no interpreter call; in problem state
    // the privileged access raises the program exception as in the interpreter
    auto MT = [](u32 n, u32 r) { return 31U << 26 | r << 21 | SPR(n) << 11 | 467U << 1; };
    auto MF = [](u32 n, u32 r) { return 31U << 26 | r << 21 | SPR(n) << 11 | 339U << 1; };
    auto init = [&](Machine& m) {
        m.code(kCode, {MT(912, 3), MT(917, 4), MT(272, 3), MT(275, 4), MT(26, 3), MT(27, 4), MT(18, 3), MT(19, 4),
                       MF(912, 5), MF(917, 6), MF(272, 7), MF(275, 8), MF(26, 9), MF(27, 10), MF(18, 11), MF(19, 12),
                       MF(1008, 13), MF(1009, 14), MF(920, 15), MT(1009, 14),
                       D(14, 3, 3, 0x111), D(15, 4, 4, 0x2468), B(-0x58)});
        m.s().pc = kCode;
        m.s().gpr[3] = 0x00070007U;
        m.s().gpr[4] = 0x3F05AB00U;
    };
    Jit::Stats st{};
    CHECK(lockstep_same(init, 2300, 230, nothing, &st));
    CHECK_EQ(st.helper_steps, 0U);
    CHECK_EQ(st.fallback_exits, 0U);
    auto user = [&](Machine& m) {
        m.code(0x700, {B(0)});
        m.code(kCode, {D(14, 7, 7, 1), MT(913, 7), MF(272, 8), B(-0xC)});
        m.s().pc = kCode;
        m.s().msr |= 0x4000U;                                         // MSR[PR]
    };
    CHECK(lockstep_same(user, 200, 50, nothing));
}

TEST_CASE(jit_directed_cache_block_ops_stay_in_the_block) {
    if (!jit::host_can_execute()) return;
    // dcbf / dcbst over RAM: a translation-cache hit, no interpreter call (dcbi, which
    // needs a write entry, is compared with the interpreter below)
    auto init = [](Machine& m) {
        m.code(kCode, {X31(86, 0, 0, 3), X31(54, 0, 0, 3), D(14, 3, 3, 32), B(-0xC)});
        m.s().pc = kCode;
        m.s().gpr[3] = 0x1000U;
    };
    Jit::Stats st{};
    CHECK(lockstep_same(init, 3000, 500, nothing, &st));
    CHECK(st.helper_steps <= 16U); // only the first one on each page, which fills the translation cache
    auto with_dcbi = [](Machine& m) {
        m.code(kCode, {X31(86, 0, 0, 3), X31(470, 0, 0, 3), X31(54, 0, 0, 3), D(14, 3, 3, 32), B(-0x10)});
        m.s().pc = kCode;
        m.s().gpr[3] = 0x1000U;
    };
    CHECK(lockstep_same(with_dcbi, 3000, 500, nothing));
    // dcbi in problem state: the interpreter raises the program exception
    auto user = [](Machine& m) {
        m.code(0x700, {B(0)});
        m.code(kCode, {D(14, 7, 7, 1), X31(470, 0, 0, 3), B(-0x8)});
        m.s().pc = kCode;
        m.s().gpr[3] = 0x1000U;
        m.s().msr |= 0x4000U;
    };
    CHECK(lockstep_same(user, 200, 50, nothing));
}

TEST_CASE(jit_directed_fp_loads_and_stores_stay_in_the_block) {
    if (!jit::host_can_execute()) return;
    // lfs/lfd/stfs/stfd in every form over RAM, with singles and doubles at the edges
    // of the plain bit-move conversions (zeros, the normal range, denormals, Inf, NaNs,
    // doubles below the single range): the same state and memory as the interpreter
    const u32 singles[] = {0x00000000U, 0x80000000U, 0x3F800000U, 0x00000001U, 0x807FFFFFU, 0x7F800000U, 0x7F800001U, 0x7FC00000U,
                           0x7F7FFFFFU, 0x00800000U, 0xFF7FFFFFU, 0x80800000U, 0xFFC00001U, 0x3EAAAAABU, 0xC2F6E979U, 0x00400000U};
    const u64 doubles[] = {0ULL, 0x8000000000000000ULL, 0x3FF0000000000000ULL, 0x3690000000000000ULL, 0x3700000000000000ULL,
                           0x3810000000000000ULL, 0x3800000000000001ULL, 0x7FF0000000000000ULL, 0x7FF0000000000001ULL,
                           0x7FF8000000000000ULL, 0x7E37E43C8800759CULL, 0xB810000000000000ULL, 0x0000000000000001ULL,
                           0x47EFFFFFE0000000ULL, 0x47EFFFFFF0000000ULL, 0xC00921FB54442D18ULL};
    auto program = [&](Machine& m) {
        for (u32 k = 0; k < 16U; ++k) {
            m.bus.write32(kData + 4U * k, singles[k]);
            m.bus.write32(kData + 0x100U + 8U * k, static_cast<u32>(doubles[k] >> 32));
            m.bus.write32(kData + 0x104U + 8U * k, static_cast<u32>(doubles[k]));
        }
        m.code(0x600, {B(0)}); // alignment
        m.code(0x800, {B(0)}); // FP unavailable
        m.code(kCode, {D(48, 1, 3, 0),          // lfs f1, 0(r3)
                       D(52, 1, 3, 0x400),      // stfs f1, 0x400(r3)
                       X31(535, 3, 3, 5),       // lfsx f3, r3, r5
                       D(54, 3, 3, 0x800),      // stfd f3, 0x800(r3)
                       D(50, 2, 4, 0),          // lfd f2, 0(r4)
                       D(52, 2, 3, 0x600),      // stfs f2, 0x600(r3)
                       X31(663, 2, 3, 6),       // stfsx f2, r3, r6
                       X31(983, 2, 3, 7),       // stfiwx f2, r3, r7
                       D(55, 2, 8, 8),          // stfdu f2, 8(r8)
                       D(49, 4, 9, 4),          // lfsu f4, 4(r9)
                       X31(631, 5, 10, 11),     // lfdux f5, r10, r11
                       X31(695, 5, 12, 13),     // stfsux f5, r12, r13
                       D(51, 6, 10, static_cast<u32>(-8)), // lfdu f6, -8(r10)
                       X31(599, 7, 0, 4),       // lfdx f7, 0, r4
                       D(14, 3, 3, 4),          // addi r3, r3, 4
                       D(14, 4, 4, 8),          // addi r4, r4, 8
                       D(14, 10, 10, 16),       // addi r10, r10, 16
                       B(-0x44)});
        m.s().pc = kCode;
        m.s().msr = MSR_FP;
        m.s().gpr[3] = kData;
        m.s().gpr[4] = kData + 0x100U;
        m.s().gpr[5] = 0;
        m.s().gpr[6] = 0x700U;
        m.s().gpr[7] = 0x780U;
        m.s().gpr[8] = kData + 0x1000U;
        m.s().gpr[9] = kData - 4U;
        m.s().gpr[10] = kData + 0x100U - 8U;
        m.s().gpr[11] = 8;
        m.s().gpr[12] = kData + 0x1800U;
        m.s().gpr[13] = 4;
    };
    Jit::Stats st{};
    CHECK(lockstep_same(program, 4000, 700, nothing, &st));
    g_fastmem = true; // fastmem FP stores and loads
    CHECK(lockstep_same(program, 4000, 700, nothing));
    g_fastmem = false;
    std::printf("[jit] FP loads/stores: %llu instructions in blocks, %llu by the interpreter call (slow path: NaN, denormals, first touch)\n",
                static_cast<unsigned long long>(st.block_steps), static_cast<unsigned long long>(st.helper_steps));
    CHECK(st.helper_steps * 8U < st.block_steps);
    // unaligned EA: the interpreter's alignment exception
    auto unaligned = [&](Machine& m) { program(m); m.s().gpr[3] = kData + 2U; };
    CHECK(lockstep_same(unaligned, 300, 50, nothing));
    // FP unavailable: the interpreter's exception
    auto fp_off = [&](Machine& m) { program(m); m.s().msr = 0; };
    CHECK(lockstep_same(fp_off, 300, 50, nothing));
    // a store into the block's own code page: the interpreter's path, the block is invalidated
    auto into_code = [&](Machine& m) { program(m); m.s().gpr[12] = kCode + 0x100U; m.s().gpr[13] = 0; };
    CHECK(lockstep_same(into_code, 300, 50, nothing));
}

TEST_CASE(jit_directed_locked_cache_dma_keeps_the_translation_cache) {
    if (!jit::host_can_execute()) return;
    // A locked-cache DMA that rewrites lines already allocated does not change which
    // pages hold locked lines: the translation cache keeps its entries (one fill per
    // page, not one per DMA), and the results match the interpreter
    auto init = [](Machine& m) {
        m.code(kCode, {31U << 26 | 5U << 21 | SPR(922) << 11 | 467U << 1,   // mtspr DMAU, r5
                       31U << 26 | 6U << 21 | SPR(923) << 11 | 467U << 1,   // mtspr DMAL, r6 (to the cache)
                       D(36, 7, 3, 0),                                      // stw r7, 0(r3)
                       D(32, 8, 3, 0x1000),                                 // lwz r8, 0x1000(r3)
                       D(36, 8, 3, 0x2004),                                 // stw r8, 0x2004(r3)
                       D(14, 7, 7, 1),                                      // addi r7, r7, 1
                       B(-0x18)});
        m.s().pc = kCode;
        m.s().hid2 = HID2_LCE;
        m.s().gpr[3] = kData;
        m.s().gpr[5] = 0x00020000U | 1U;                 // memory 0x20000, 4 lines
        m.s().gpr[6] = 0xE0000000U | 0x10U | 0x2U;       // locked cache 0xE0000000, load, trigger
    };
    Jit::Stats st{};
    CHECK(lockstep_same(init, 7000, 700, nothing, &st));
    std::printf("[jit] locked-cache DMA loop: %llu translation-cache fills for %llu block instructions\n",
                static_cast<unsigned long long>(st.tlb_fills), static_cast<unsigned long long>(st.block_steps));
    CHECK(st.tlb_fills <= 16U);
}

TEST_CASE(jit_directed_full_locked_cache_page_stays_in_the_block) {
    if (!jit::host_can_execute()) return;
    // A DMA of 128 lines fills the locked-cache page at 0xE0000000 (the SDK's scratch
    // pad). Integer, float and paired accesses to it then take the translated path
    // (the page is mapped to the Cpu's store), integer-GQR ones run through the
    // in-block interpreter call: no exits from the block, results as the interpreter
    auto PSQ = [](u32 op, u32 fd, u32 ra, u32 w, u32 q, s32 d) {
        return op << 26 | fd << 21 | ra << 16 | w << 15 | q << 12 | (static_cast<u32>(d) & 0xFFFU);
    };
    auto init = [&](Machine& m) {
        for (u32 k = 0; k < 1024U; ++k) m.bus.write32(0x20000U + 4U * k, 0x3F800000U + k * 0x1000U);
        m.code(kCode, {31U << 26 | 5U << 21 | SPR(922) << 11 | 467U << 1,   // mtspr DMAU, r5
                       31U << 26 | 6U << 21 | SPR(923) << 11 | 467U << 1,   // mtspr DMAL, r6 (128 lines)
                       D(32, 8, 9, 0x10),                                   // lwz r8, 0x10(r9)
                       D(36, 8, 9, 0x404),                                  // stw r8, 0x404(r9)
                       D(48, 1, 9, 0x20),                                   // lfs f1, 0x20(r9)
                       D(52, 1, 9, 0x7F0),                                  // stfs f1, 0x7F0(r9)
                       PSQ(56, 2, 9, 0, 0, 0x40),                           // psq_l f2, 0x40(r9) (float)
                       PSQ(60, 2, 9, 0, 0, 0x600),                          // psq_st f2, 0x600(r9)
                       PSQ(56, 3, 9, 0, 1, 0x80),                           // psq_l f3, 0x80(r9) (GQR1 s16)
                       PSQ(60, 3, 9, 0, 1, 0xC0),                           // psq_st f3, 0xC0(r9)
                       D(14, 9, 9, 4),                                      // addi r9, r9, 4
                       21U << 26 | 9U << 21 | 9U << 16 | 21U << 6 | 31U << 1, // rlwinm r9, r9, 0, 21, 31 (2 KiB walk)
                       25U << 26 | 9U << 21 | 9U << 16 | 0xE000U,           // oris r9, r9, 0xE000
                       B(-0x2C)});
        m.s().pc = kCode;
        m.s().msr = MSR_FP;
        m.s().hid2 = HID2_LCE | HID2_PSE | HID2_LSQE;
        m.s().gqr[0] = 0;
        m.s().gqr[1] = (7U << 16) | (2U << 24) | 7U | (2U << 8); // s16 both ways, scale 2
        m.s().gpr[5] = 0x00020000U;                      // memory 0x20000, length field 0 = 128 lines
        m.s().gpr[6] = 0xE0000000U | 0x10U | 0x2U;       // locked cache 0xE0000000, load, trigger
        m.s().gpr[9] = 0xE0000000U;
    };
    Jit::Stats st{};
    CHECK(lockstep_same(init, 6000, 600, nothing, &st));
    std::printf("[jit] full locked-cache page: %llu block instructions, %llu by the in-block interpreter call, %llu outside blocks, %llu fills\n",
                static_cast<unsigned long long>(st.block_steps), static_cast<unsigned long long>(st.helper_steps),
                static_cast<unsigned long long>(st.interpreter_steps), static_cast<unsigned long long>(st.tlb_fills));
    CHECK(st.interpreter_steps * 50U < st.block_steps);
    CHECK(st.helper_steps * 3U < st.block_steps); // only the two GQR1 accesses per iteration
}

TEST_CASE(jit_directed_integer_quantized_psq) {
    if (!jit::host_can_execute()) return;
    // psq_l/psq_st with u8/u16/s8/s16 GQRs and scales -32..31 on the translated path:
    // loads of every byte pattern, stores of NaN, infinities, zeros of both signs,
    // fractions, values past the type range; then a GQR change at run time (another
    // type and scale: the block reads the GQR when it runs and stays on the translated
    // path). Same state and memory as the interpreter
    auto PSQ = [](u32 op, u32 fd, u32 ra, u32 w, u32 q, s32 d) {
        return op << 26 | fd << 21 | ra << 16 | w << 15 | q << 12 | (static_cast<u32>(d) & 0xFFFU);
    };
    const u64 doubles[] = {0x7FF8000000000000ULL, 0x7FF0000000000000ULL, 0xFFF0000000000000ULL, 0x8000000000000000ULL, 0,
                           0x3FE0000000000000ULL, 0xBFE8000000000000ULL, 0x406FE00000000000ULL, 0x4070000000000000ULL,
                           0xC060000000000000ULL, 0x40DFFFC000000000ULL, 0xC0E0000000000000ULL, 0x4330000000000001ULL,
                           0x0000000000000001ULL, 0x3FF8000000000000ULL, 0xC05FC00000000000ULL, 0x7FEFFFFFFFFFFFFFULL};
    for (u32 variant = 0; variant < 12U; ++variant) {
        const u32 types[4] = {4, 5, 6, 7};
        const int scales[12] = {0, 1, -1, 7, -8, 31, -32, 3, 16, -16, 5, -3};
        const u32 t = types[variant % 4U];
        const u32 sc = static_cast<u32>(scales[variant]) & 0x3FU;
        auto program = [&](Machine& m) {
            for (u32 k = 0; k < 64U; ++k) m.bus.write32(kData + 4U * k, 0x80FF7F01U * (k + 1U) ^ (k << 9));
            m.code(0x600, {B(0)});
            m.code(0x700, {B(0)});
            m.code(0x800, {B(0)});
            m.code(kCode, {PSQ(56, 1, 3, 0, 1, 0),          // psq_l f1, 0(r3) (pair)
                           PSQ(56, 2, 3, 1, 1, 3),          // psq_l f2, 3(r3), W=1 (unaligned)
                           PSQ(60, 1, 3, 0, 1, 0x400),      // psq_st f1 (pair back)
                           PSQ(60, 4, 3, 0, 1, 0x500),      // psq_st f4 (special values)
                           PSQ(60, 5, 3, 1, 1, 0x601),      // psq_st f5, W=1
                           PSQ(57, 6, 4, 0, 1, 2),          // psq_lu f6, 2(r4)
                           PSQ(61, 6, 5, 0, 1, -4),         // psq_stu f6, -4(r5)
                           D(14, 3, 3, 2),                  // addi r3, r3, 2
                           D(14, 7, 7, 1),                  // addi r7, r7, 1
                           D(11, 0, 7, 40),                 // cmpwi r7, 40
                           BC(4, 2, 8),                     // bne +8
                           31U << 26 | 8U << 21 | SPR(913) << 11 | 467U << 1, // mtspr GQR1, r8 (another scale)
                           B(-0x30)});
            m.s().pc = kCode;
            m.s().msr = MSR_FP;
            m.s().hid2 = HID2_PSE | HID2_LSQE;
            m.s().gqr[1] = t << 16 | sc << 24 | t | sc << 8;
            m.s().gpr[8] = m.s().gqr[1] ^ (5U << 24) ^ (5U << 8) ^ (1U << 16) ^ 1U;
            m.s().gpr[3] = kData;
            m.s().gpr[4] = kData + 0x100U;
            m.s().gpr[5] = kData + 0x700U;
            m.s().fpr[4].ps0 = doubles[variant];
            m.s().fpr[4].ps1 = doubles[16U - variant];
            m.s().fpr[5].ps0 = doubles[variant + 4U];
        };
        Jit::Stats st{};
        CHECK(lockstep_same(program, 1200, 150, nothing, &st));
        CHECK(st.helper_steps * 10U < st.block_steps);
        g_fastmem = true; // the same through the fastmem loads and stores
        CHECK(lockstep_same(program, 1200, 150, nothing));
        g_fastmem = false;
        if (variant == 0U)
            std::printf("[jit] integer psq: %llu instructions in blocks, %llu by the interpreter call\n",
                        static_cast<unsigned long long>(st.block_steps), static_cast<unsigned long long>(st.helper_steps));
    }
}

TEST_CASE(jit_overshoot_runs_a_block_past_the_budget) {
    if (!jit::host_can_execute()) return;
    // a 6-instruction block (5 addi, then a branch away) with 2 steps left: exact mode
    // has the interpreter take one step; with overshoot the block runs whole (and
    // only it: the linked target is not entered)
    auto program = [](Machine& m) {
        m.code(kCode, {D(14, 3, 3, 1), D(14, 3, 3, 1), D(14, 3, 3, 1), D(14, 3, 3, 1), D(14, 3, 3, 1), B(0x40)});
        m.code(kCode + 0x54U, {D(14, 4, 4, 1), B(-0x58)});
    };
    Machine a(kCode);
    program(a);
    Jit ja(*a.cpu, a.bus);
    ja.set_follow_branches(false);
    CHECK_EQ(ja.run(2).steps, 1U);
    CHECK_EQ(a.s().gpr[3], 1U);
    CHECK_EQ(ja.stats().overshoots, 0U);
    Machine b(kCode);
    program(b);
    Jit jb(*b.cpu, b.bus);
    jb.set_follow_branches(false); // the block ends at its b (followed, it would take in the target)
    jb.set_overshoot(true);
    CHECK_EQ(jb.run(2).steps, 6U);
    CHECK_EQ(b.s().gpr[3], 5U);
    CHECK_EQ(b.s().pc, kCode + 0x54U);
    CHECK_EQ(jb.stats().overshoots, 1U);
    // with enough budget the next call goes on through linked blocks as usual
    const u64 more = jb.run(1000).steps;
    CHECK(more <= 1000U && more >= 994U);
    // and the same state as the interpreter after the same number of steps
    Machine c(kCode);
    program(c);
    for (u64 k = 0; k < 6U + more; ++k) CHECK(c.cpu->step() == StepResult::Executed);
    CHECK_EQ(c.s().gpr[3], b.s().gpr[3]);
    CHECK_EQ(c.s().gpr[4], b.s().gpr[4]);
    CHECK_EQ(c.s().pc, b.s().pc);
}

// A device at the write-gather pipe address that records the CPU's stores
struct PipeRecorder : mem::MmioDevice {
    std::vector<std::pair<unsigned, u64>> writes;
    bool mmio_read(u32, unsigned, u64& v) override { v = 0; return true; }
    bool mmio_write(u32, unsigned size, u64 value) override { writes.emplace_back(size, value); return true; }
    const char* mmio_name() const noexcept override { return "pipe recorder"; }
};

// A hardware register that never changes (a VI beam counter with the VI not set up)
struct ConstRegister : mem::MmioDevice {
    u64 reads{0};
    bool mmio_read(u32, unsigned, u64& v) override { v = 1; ++reads; return true; }
    bool mmio_write(u32, unsigned, u64) override { return true; }
    const char* mmio_name() const noexcept override { return "constant register"; }
};

TEST_CASE(jit_poll_loop_with_a_spin_limit_counts_every_iteration) {
    if (!jit::host_can_execute()) return;
    // tests/programs/game_bench.c waits for the VI like this (clang's code):
    //   li r4,0; lhz r3,REG; loop: lhz r5,REG; cmplw r5,r3; blt out; cmplw r4,r20;
    //   addi r4,r4,1; blt loop; out: b out
    // REG never changes, so only the spin limit (r20) ends it. Same r4 and pc as the
    // interpreter after each slice, with and without fastmem, the System's slices
    // (one step, a few, many)
    for (const bool fastmem : {false, true})
        for (const u64 slice : {1ULL, 7ULL, 1000ULL, 100000ULL}) {
            Machine a(kCode), b(kCode);
            ConstRegister ra, rb;
            for (Machine* m : {&a, &b}) {
                m->bus.map_mmio("const", 0x0C002000U, 0x1000, m == &a ? ra : rb);
                m->code(kCode, {D(14, 4, 0, 0),                       // li r4, 0
                                D(40, 3, 28, 0x2C),                   // lhz r3, 0x2C(r28)
                                D(40, 5, 28, 0x2C),                   // lhz r5, 0x2C(r28)
                                X31(32, 0, 5, 3),                     // cmplw r5, r3
                                BC(12, 0, 0x10),                      // blt out
                                X31(32, 0, 4, 20),                    // cmplw r4, r20
                                D(14, 4, 4, 1),                       // addi r4, r4, 1
                                BC(12, 0, -0x14),                     // blt loop
                                B(0)});                               // out: b out
                m->s().pc = kCode;
                m->s().gpr[28] = 0x0C002000U;
                m->s().gpr[20] = 5000;
            }
            Jit j(*b.cpu, b.bus);
            if (fastmem) (void)j.set_fastmem(true);
            bool same = true;
            for (u64 done = 0; done < 40000ULL && same; done += slice) {
                (void)run_interp(a, slice);
                (void)run_jit(j, slice);
                same = a.s().gpr[4] == b.s().gpr[4] && a.s().pc == b.s().pc && a.s().cr == b.s().cr;
                if (!same)
                    std::printf("    fastmem %d slice %llu after %llu steps: r4 %u/%u pc %08X/%08X cr %08X/%08X\n", fastmem ? 1 : 0,
                                static_cast<unsigned long long>(slice), static_cast<unsigned long long>(done + slice), a.s().gpr[4],
                                b.s().gpr[4], a.s().pc, b.s().pc, a.s().cr, b.s().cr);
            }
            CHECK(same);
            CHECK_EQ(a.s().pc, kCode + 0x20U); // left through the spin limit
            CHECK_EQ(b.s().gpr[4], 5001U);
        }
}

TEST_CASE(jit_gather_pipe_stores_stay_in_the_block) {
    if (!jit::host_can_execute()) return;
    // stb / sth / stw / stfs / stfd / psq_st to 0x0C008000 in a loop: the block writes
    // them through the bus without leaving; the device sees the same stores, in the
    // same order, as with the interpreter
    auto program = [](Machine& m, PipeRecorder& rec) {
        m.bus.map_mmio("GatherPipe", 0x0C008000U, 0x1000, rec);
        m.code(kCode, {D(38, 4, 3, 0),                                  // stb r4, 0(r3)
                       D(44, 5, 3, 0),                                  // sth r5, 0(r3)
                       D(36, 6, 3, 0),                                  // stw r6, 0(r3)
                       D(52, 1, 3, 0),                                  // stfs f1, 0(r3)
                       D(54, 1, 3, 0),                                  // stfd f1, 0(r3)
                       60U << 26 | 2U << 21 | 3U << 16,                 // psq_st f2, 0(r3) (GQR0: floats)
                       D(14, 6, 6, 1),                                  // addi r6, r6, 1
                       B(-0x1C)});
        m.s().pc = kCode;
        m.s().msr = MSR_FP;
        m.s().hid2 = HID2_PSE | HID2_LSQE;
        m.s().gpr[3] = 0x0C008000U;
        m.s().gpr[4] = 0x61; m.s().gpr[5] = 0xBEEF; m.s().gpr[6] = 0x12345678U;
        m.s().fpr[1].ps0 = 0x3FF8000000000000ULL;
        m.s().fpr[2].ps0 = 0x4000000000000000ULL; m.s().fpr[2].ps1 = 0xC008000000000000ULL;
    };
    PipeRecorder ra, rb;
    Machine a(kCode), b(kCode);
    program(a, ra);
    program(b, rb);
    Jit j(*b.cpu, b.bus);
    (void)run_interp(a, 800);
    (void)run_jit(j, 800);
    CHECK(a.s() == b.s());
    CHECK(ra.writes == rb.writes);
    CHECK_EQ(ra.writes.size(), 600U);
    std::printf("[jit] gather pipe: %llu stores from blocks, %llu instructions outside blocks\n",
                static_cast<unsigned long long>(j.stats().pipe_stores), static_cast<unsigned long long>(j.stats().interpreter_steps));
    CHECK(j.stats().interpreter_steps < 20U);
}

TEST_CASE(jit_pages_4_mib_apart_share_the_translation_cache) {
    if (!jit::host_can_execute()) return;
    // a loop that reads one page and writes another 4 MiB away (a buffer and its copy):
    // with the entry chosen by the low page bits only they took the same entry and
    // refilled it on every access; both now stay in the cache
    auto init = [](Machine& m) {
        m.code(kCode, {D(32, 5, 3, 0), D(36, 5, 4, 0), D(14, 3, 3, 4), D(14, 4, 4, 4),
                       21U << 26 | 3U << 21 | 3U << 16 | 22U << 6 | 31U << 1 | 0U, // rlwinm r3,r3,0,22,31 (1 KiB walk)
                       25U << 26 | 3U << 21 | 3U << 16 | 0x0010U,             // oris r3,r3,0x0010
                       21U << 26 | 4U << 21 | 4U << 16 | 22U << 6 | 31U << 1, // rlwinm r4,r4,0,22,31
                       25U << 26 | 4U << 21 | 4U << 16 | 0x0050U,             // oris r4,r4,0x0050
                       B(-0x20)});
        m.s().pc = kCode;
        m.s().gpr[3] = 0x00100000U;
        m.s().gpr[4] = 0x00500000U;
    };
    Jit::Stats st{};
    CHECK(lockstep_same(init, 4000, 400, nothing, &st));
    std::printf("[jit] pages 4 MiB apart: %llu fills for %llu block instructions\n",
                static_cast<unsigned long long>(st.tlb_fills), static_cast<unsigned long long>(st.block_steps));
    CHECK(st.tlb_fills <= 4U);
    CHECK(Jit::tlb_index(0x80400000U) != Jit::tlb_index(0xE0000000U));
    CHECK(Jit::tlb_index(0x00100000U) != Jit::tlb_index(0x00500000U));
}

TEST_CASE(jit_fast_fp_matches_the_interpreter_on_exact_operations) {
    if (!jit::host_can_execute()) return;
    // Jit::set_fast_fp: double operations whose results are exact in double (and
    // single ones whose results are exact in single) give the interpreter's values;
    // FPSCR is not updated (compared without it). A block of fadd/fsub/fmul/fdiv/
    // fmadd/fnmsub (double), fadds/fmuls/fmadds and ps_add/ps_mul/ps_madd/ps_sum0
    // on small integers and halves; fctiw/fctiwz with ties, NaN and saturation.
    auto init = [](Machine& m) {
        m.code(kCode, {63U << 26 | 3U << 21 | 1U << 16 | 2U << 11 | 21U << 1,                // fadd f3,f1,f2
                       63U << 26 | 4U << 21 | 1U << 16 | 2U << 11 | 20U << 1,                // fsub f4,f1,f2
                       63U << 26 | 5U << 21 | 1U << 16 | 2U << 6 | 25U << 1,                 // fmul f5,f1,f2
                       63U << 26 | 6U << 21 | 1U << 16 | 7U << 11 | 18U << 1,                // fdiv f6,f1,f7
                       63U << 26 | 8U << 21 | 1U << 16 | 2U << 11 | 2U << 6 | 29U << 1,      // fmadd f8,f1,f2,f2
                       63U << 26 | 9U << 21 | 1U << 16 | 2U << 11 | 7U << 6 | 30U << 1,      // fnmsub f9,f1,f7,f2
                       59U << 26 | 10U << 21 | 1U << 16 | 2U << 11 | 21U << 1,               // fadds f10,f1,f2
                       59U << 26 | 11U << 21 | 1U << 16 | 2U << 6 | 25U << 1,                // fmuls f11,f1,f2
                       59U << 26 | 12U << 21 | 1U << 16 | 2U << 11 | 7U << 6 | 29U << 1,     // fmadds f12,f1,f7,f2
                       4U << 26 | 13U << 21 | 1U << 16 | 2U << 11 | 21U << 1,                // ps_add f13,f1,f2
                       4U << 26 | 14U << 21 | 1U << 16 | 2U << 6 | 25U << 1,                 // ps_mul f14,f1,f2
                       4U << 26 | 15U << 21 | 1U << 16 | 2U << 11 | 7U << 6 | 29U << 1,      // ps_madd f15,f1,f7,f2
                       4U << 26 | 16U << 21 | 1U << 16 | 2U << 11 | 7U << 6 | 10U << 1,      // ps_sum0 f16,f1,f2,f7
                       63U << 26 | 17U << 21 | 24U << 11 | 15U << 1,                          // fctiwz f17,f24 (-2.75)
                       63U << 26 | 18U << 21 | 1U << 11 | 14U << 1,                           // fctiw f18,f1 (3)
                       63U << 26 | 19U << 21 | 25U << 11 | 14U << 1,                          // fctiw f19,f25 (2.5: ties to even)
                       63U << 26 | 20U << 21 | 26U << 11 | 15U << 1,                          // fctiwz f20,f26 (NaN)
                       63U << 26 | 21U << 21 | 27U << 11 | 15U << 1,                          // fctiwz f21,f27 (1e10: saturates)
                       63U << 26 | 22U << 21 | 28U << 11 | 14U << 1,                          // fctiw f22,f28 (-1e10)
                       B(0)});
        m.s().pc = kCode;
        m.s().msr = MSR_FP;
        m.s().hid2 = HID2_PSE;
        m.s().fpr[1] = {0x4008000000000000ULL, 0x3FE0000000000000ULL};  // 3, 0.5
        m.s().fpr[2] = {0xC014000000000000ULL, 0x4020000000000000ULL};  // -5, 8
        m.s().fpr[7] = {0x4000000000000000ULL, 0x4010000000000000ULL};  // 2, 4
        m.s().fpr[24] = {0xC006000000000000ULL, 0};                     // -2.75
        m.s().fpr[25] = {0x4004000000000000ULL, 0};                     // 2.5
        m.s().fpr[26] = {0x7FF8000000000001ULL, 0};                     // NaN
        m.s().fpr[27] = {0x4202A05F20000000ULL, 0};                     // 1e10
        m.s().fpr[28] = {0xC202A05F20000000ULL, 0};                     // -1e10
    };
    Machine a(kCode), b(kCode);
    init(a);
    init(b);
    Jit j(*b.cpu, b.bus);
    j.set_fast_fp(true);
    // 20 steps: the whole block (19 operations and the branch) fits the budget
    (void)run_interp(a, 20);
    (void)run_jit(j, 20);
    for (unsigned r = 0; r < 32; ++r) {
        CHECK_EQ(a.s().fpr[r].ps0, b.s().fpr[r].ps0);
        CHECK_EQ(a.s().fpr[r].ps1, b.s().fpr[r].ps1);
    }
    CHECK_EQ(a.s().pc, b.s().pc);
    CHECK(j.stats().block_steps >= 19U);
    CHECK_EQ(j.stats().helper_steps, 0U);
}

TEST_CASE(jit_directed_dcbz_stays_in_the_block) {
    if (!jit::host_can_execute()) return;
    // dcbz over a buffer (with indexed, unaligned addresses) in lockstep with the
    // interpreter: zeroed lines, stamps and state the same, no interpreter calls
    // after the first touch of each page
    auto init = [](Machine& m) {
        for (u32 k = 0; k < 0x800U; k += 4) m.bus.write32(kData + k, 0xA5A5A5A5U ^ k);
        m.code(kCode, {31U << 26 | 0U << 21 | 3U << 16 | 4U << 11 | 1014U << 1,  // dcbz r3, r4
                       D(14, 4, 4, 0x27),                                      // addi r4, r4, 0x27
                       21U << 26 | 4U << 21 | 4U << 16 | 21U << 6 | 31U << 1,  // rlwinm r4,r4,0,21,31 (2 KiB)
                       B(-0xC)});
        m.s().pc = kCode;
        m.s().gpr[3] = kData;
        m.s().gpr[4] = 5;
    };
    Jit::Stats st{};
    CHECK(lockstep_same(init, 1200, 120, nothing, &st));
    std::printf("[jit] dcbz: %llu instructions in blocks, %llu by the interpreter call\n",
                static_cast<unsigned long long>(st.block_steps), static_cast<unsigned long long>(st.helper_steps));
    CHECK(st.helper_steps <= 2U);
}

TEST_CASE(jit_returns_before_a_busy_wait_loop) {
    if (!jit::host_can_execute()) return;
    // lwz r0, 0(r3); cmplwi r0, 0; beq -8: run() stops after one iteration instead of
    // spinning in the block until the step budget ends (the System skips the wait)
    Machine m(kCode);
    m.code(kCode, {D(32, 0, 3, 0), D(10, 0, 0, 0), BC(12, 2, -8)});
    m.s().gpr[3] = kData;
    Jit j(*m.cpu, m.bus);
    const Jit::Result r = j.run(1000);
    CHECK_EQ(r.steps, 3U);
    CHECK_EQ(m.s().pc, kCode);
    CHECK_EQ(j.stats().busy_wait_returns, 1U);
    // entered from other code: stops at the loop's first instruction
    Machine e(kCode);
    e.code(kCode, {D(14, 4, 4, 1), B(4), D(32, 0, 3, 0), D(10, 0, 0, 0), BC(12, 2, -8)});
    e.s().gpr[3] = kData;
    Jit je(*e.cpu, e.bus);
    je.set_follow_branches(false); // (followed, the b's block runs the first iteration itself)
    CHECK_EQ(je.run(1000).steps, 2U);
    CHECK_EQ(e.s().pc, kCode + 8U);
    // a loop that carries a register between iterations (a counter) is not a wait
    Machine c(kCode);
    c.code(kCode, {D(14, 3, 3, 1), D(11, 0, 3, 5000), BC(12, 0, -8)}); // addi r3,r3,1; cmpwi r3,5000; blt -8
    Jit jc(*c.cpu, c.bus);
    CHECK_EQ(jc.run(999).steps, 999U);
    CHECK_EQ(jc.stats().busy_wait_returns, 0U);
    // bdnz loops are not waits either
    Machine d(kCode);
    d.code(kCode, {D(32, 0, 3, 0), BC(16, 0, -4)});
    d.s().ctr = 100000U;
    d.s().gpr[3] = kData;
    Jit jd(*d.cpu, d.bus);
    CHECK_EQ(jd.run(1000).steps, 1000U);
    // and the results stay those of the interpreter
    auto wait = [](Machine& x) {
        x.code(kCode, {D(14, 4, 4, 1), D(32, 0, 3, 0), D(10, 0, 0, 0), BC(12, 2, -8), D(14, 5, 5, 1), B(-0x14)});
        x.s().pc = kCode;
        x.s().gpr[3] = kData;
    };
    auto poke = [](Machine& x) { x.bus.write32(kData, x.r32(kData) ^ 1U); };
    CHECK(lockstep_same(wait, 3000, 37, poke));
}

// Speed on this host (ARM64 CI): a game-like mix -- a loop that loads, calls a
// function (bl/blr) doing paired-single loads, math and stores, integer
// read-modify-write and compares -- through fastmem, nanoseconds per guest
// instruction and host instructions in the translated blocks. Prints only (the
// number to compare between versions); checks it still matches the interpreter.
// bl / blr through the return stack: a recursive function 100 calls deep (past
// the 64 entries, so the deepest returns take the dispatch table), a blr to an LR
// the code changed (mtlr) and a call loop; the same as the interpreter.
TEST_CASE(jit_directed_calls_and_returns_through_the_return_stack) {
    if (!jit::host_can_execute()) return;
    constexpr u32 F = kCode + 0x100;
    auto program = [&](Machine& m) {
        m.code(kCode, {D(14, 3, 0, 100),                 // li r3, 100
                       B(static_cast<s32>(F - (kCode + 4)), true), // bl F
                       D(14, 4, 4, 1),                   // addi r4, r4, 1
                       D(14, 5, 0, static_cast<u32>(kCode + 0x40)), // li r5, kCode + 0x40
                       31U << 26 | 5U << 21 | SPR(8) << 11 | 467U << 1, // mtlr r5
                       XL(16, 20, 0, 0),                 // blr (to kCode + 0x40, nothing pushed)
                       B(0)});
        m.code(kCode + 0x40, {D(14, 6, 6, 1),           // addi r6, r6, 1
                              B(-0x44)});                // b kCode (loop)
        // F: if (r3 == 0) return; r3--; push LR; bl F; pop LR; r7++; return
        m.code(F, {D(11, 0, 3, 0),                       // cmpwi r3, 0
                   BC(4, 2, 8),                          // bne +8
                   XL(16, 20, 0, 0),                     // blr
                   D(14, 3, 3, static_cast<u32>(-1)),    // addi r3, r3, -1
                   31U << 26 | 0U << 21 | SPR(8) << 11 | 339U << 1, // mflr r0
                   D(37, 0, 1, static_cast<u32>(-16)),   // stwu r0, -16(r1)
                   B(-24, true),                         // bl F
                   D(32, 0, 1, 0),                       // lwz r0, 0(r1)
                   D(14, 1, 1, 16),                      // addi r1, r1, 16
                   31U << 26 | 0U << 21 | SPR(8) << 11 | 467U << 1, // mtlr r0
                   D(14, 7, 7, 1),                       // addi r7, r7, 1
                   XL(16, 20, 0, 0)});                   // blr
        m.s().pc = kCode;
        m.s().gpr[1] = kData + kDataSize - 16U;
    };
    Jit::Stats st{};
    CHECK(lockstep_same(program, 20000, 1500, nothing, &st));
    Machine m(kCode);
    program(m);
    Jit j(*m.cpu, m.bus);
    (void)run_jit(j, 50000);
    CHECK(m.s().gpr[6] > 0U);    // went round the loop
    CHECK_EQ(m.s().gpr[7] % 100U, 0U);
}

TEST_CASE(jit_speed_on_a_game_like_mix) {
    if (!jit::host_can_execute()) return;
    auto PSQ = [](u32 op, u32 fd, u32 ra, u32 w, u32 q, s32 d) {
        return op << 26 | fd << 21 | ra << 16 | w << 15 | q << 12 | (static_cast<u32>(d) & 0xFFFU);
    };
    auto program = [&](Machine& m) {
        for (u32 k = 0; k < 64U; ++k) m.bus.write32(kData + 4U * k, 0x3F800000U + k);
        m.code(kCode, {D(32, 5, 28, 0),                  // lwz r5, 0(r28)
                       D(14, 3, 3, 1),                   // addi r3, r3, 1
                       B(0x100 - 8, true),               // bl kCode + 0x100
                       X31(0, 0, 3, 4),                  // cmpw r3, r4
                       BC(4, 2, -16),                    // bne kCode
                       D(14, 3, 0, 0),                   // li r3, 0
                       B(-24)});                         // b kCode
        m.code(kCode + 0x100, {PSQ(56, 1, 28, 0, 0, 0),  // psq_l f1, 0(r28)
                               4U << 26 | 2U << 21 | 1U << 16 | 2U << 11 | 1U << 6 | 29U << 1, // ps_madd f2, f1, f1, f2
                               PSQ(60, 2, 28, 0, 0, 8),  // psq_st f2, 8(r28)
                               D(32, 6, 28, 16),         // lwz r6, 16(r28)
                               XO(266, 6, 6, 3, false, false), // add r6, r6, r3
                               D(36, 6, 28, 16),         // stw r6, 16(r28)
                               M(21, 6, 7, 3, 0, 28, false),   // rlwinm r7, r6, 3, 0, 28
                               D(11, 1U << 2, 7, 0),     // cmpwi cr1, r7, 0
                               59U << 26 | 3U << 21 | 1U << 16 | 1U << 6 | 25U << 1, // fmuls f3, f1, f1
                               XL(16, 20, 0, 0)});       // blr
        m.s().pc = kCode;
        m.s().msr = MSR_FP;
        m.s().hid2 = HID2_PSE | HID2_LSQE;
        m.s().gpr[28] = kData;
        m.s().gpr[4] = 1000;
    };
    CHECK(lockstep_same(program, 20000, 2000, nothing));
    for (bool fm : {false, true}) {
        Machine m(kCode);
        program(m);
        Jit j(*m.cpu, m.bus);
        if (fm) CHECK(j.set_fastmem(true));
        (void)run_jit(j, 100000); // compile and warm up
        constexpr u64 kSteps = 20000000;
        const auto t0 = std::chrono::steady_clock::now();
        const RunEnd e = run_jit(j, kSteps);
        const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count();
        CHECK_EQ(e.steps, kSteps);
        std::printf("[jit] speed, game-like mix%s: %.2f ns per guest instruction (%llu instructions)\n",
                    fm ? " (fastmem)" : "", ns / static_cast<double>(kSteps), static_cast<unsigned long long>(kSteps));
    }
}

TEST_CASE(jit_directed_quantized_float_loads_and_stores) {
    if (!jit::host_can_execute()) return;
    // psq_l/psq_st in every form with GQRs of the float type (translated) and of
    // integer types (interpreter), singles and doubles at the edges of the bit-move
    // conversions: the same state and memory as the interpreter
    auto PSQ = [](u32 op, u32 fd, u32 ra, u32 w, u32 q, s32 d) {
        return op << 26 | fd << 21 | ra << 16 | w << 15 | q << 12 | (static_cast<u32>(d) & 0xFFFU);
    };
    auto PSQX = [](u32 xo, u32 fd, u32 ra, u32 rb, u32 w, u32 q) {
        return 4U << 26 | fd << 21 | ra << 16 | rb << 11 | w << 10 | q << 7 | xo << 1;
    };
    const u32 singles[] = {0x3F800000U, 0x00000000U, 0x80000000U, 0x00000001U, 0x7F800001U, 0x7FC00000U, 0xC2F6E979U, 0x7F7FFFFFU,
                           0x00800000U, 0x807FFFFFU, 0x3EAAAAABU, 0xFF800000U, 0x40490FDBU, 0x00400000U, 0x41200000U, 0xBF000000U};
    auto program = [&](Machine& m) {
        for (u32 k = 0; k < 16U; ++k) m.bus.write32(kData + 4U * k, singles[k]);
        m.code(0x600, {B(0)});
        m.code(0x700, {B(0)});
        m.code(0x800, {B(0)});
        m.code(kCode, {PSQ(56, 1, 3, 0, 0, 0),          // psq_l f1, 0(r3), W=0, GQR0 (float)
                       PSQ(60, 1, 3, 0, 0, 0x400),      // psq_st f1, 0x400(r3)
                       PSQ(56, 2, 3, 1, 0, 4),          // psq_l f2, 4(r3), W=1
                       PSQ(60, 2, 3, 1, 0, 0x7FC),      // psq_st f2, 0x7FC(r3), W=1
                       PSQ(57, 3, 4, 0, 0, 8),          // psq_lu f3, 8(r4)
                       PSQ(61, 3, 5, 0, 0, -8),         // psq_stu f3, -8(r5)
                       PSQX(6, 4, 3, 6, 0, 0),          // psq_lx f4, r3, r6
                       PSQX(7, 4, 3, 7, 0, 0),          // psq_stx f4, r3, r7
                       PSQX(38, 5, 8, 9, 0, 1),         // psq_lux f5, r8, r9 (GQR1: s16)
                       PSQX(39, 5, 10, 9, 0, 2),        // psq_stux f5, r10, r9 (GQR2: u8 store)
                       PSQ(56, 6, 3, 0, 3, 0x10),       // psq_l f6, 0x10(r3), GQR3 (float load, s8 store)
                       PSQ(60, 6, 3, 0, 3, 0x600),      // psq_st f6, 0x600(r3) (integer store: interpreter)
                       D(14, 3, 3, 4),                  // addi r3, r3, 4
                       B(-0x34)});
        m.s().pc = kCode;
        m.s().msr = MSR_FP;
        m.s().hid2 = HID2_PSE | HID2_LSQE;
        m.s().gqr[0] = 0;
        m.s().gqr[1] = (7U << 16) | (3U << 24);          // load s16, scale 3
        m.s().gqr[2] = 4U | (2U << 8);                   // store u8, scale 2
        m.s().gqr[3] = 6U;                               // load float, store s8
        m.s().gpr[3] = kData;
        m.s().gpr[4] = kData + 0x100U;
        m.s().gpr[5] = kData + 0x1000U;
        m.s().gpr[6] = 8;
        m.s().gpr[7] = 0x500U;
        m.s().gpr[8] = kData + 0x200U;
        m.s().gpr[9] = 4;
        m.s().gpr[10] = kData + 0x1800U;
    };
    Jit::Stats st{};
    CHECK(lockstep_same(program, 4000, 700, nothing, &st));
    std::printf("[jit] quantized loads/stores: %llu instructions in blocks, %llu by the interpreter call\n",
                static_cast<unsigned long long>(st.block_steps), static_cast<unsigned long long>(st.helper_steps));
    CHECK(st.helper_steps * 3U < st.block_steps);
    auto unaligned = [&](Machine& m) { program(m); m.s().gpr[3] = kData + 2U; };
    CHECK(lockstep_same(unaligned, 300, 50, nothing));
    auto no_lsqe = [&](Machine& m) { program(m); m.s().hid2 = HID2_PSE; };
    CHECK(lockstep_same(no_lsqe, 300, 50, nothing));
    auto fp_off = [&](Machine& m) { program(m); m.s().msr = 0; };
    CHECK(lockstep_same(fp_off, 300, 50, nothing));
    auto gqr_changes = [&](Machine& m) { program(m); };
    auto flip = [](Machine& m) { m.s().gqr[0] ^= 0x00070007U; }; // float <-> s16 while running
    CHECK(lockstep_same(gqr_changes, 2000, 97, flip));
}

TEST_CASE(jit_directed_load_store_multiple) {
    if (!jit::host_can_execute()) return;
    // lmw/stmw translated: cached registers written back and dropped, the same state and
    // memory as the interpreter; then unaligned (alignment exception), page crossing and
    // a store into the code page (interpreter)
    auto program = [](Machine& m) {
        for (u32 k = 0; k < 64U; ++k) m.bus.write32(kData + 4U * k, 0x01010101U * k + 0x10203040U);
        m.code(0x600, {B(0)});
        m.code(kCode, {D(14, 20, 20, 3),         // addi r20, r20, 3   (cached, dirty)
                       D(47, 18, 3, 0x100),      // stmw r18, 0x100(r3)
                       D(46, 24, 3, 0),          // lmw r24, 0(r3)
                       D(14, 25, 25, 1),         // addi r25, r25, 1  (uses a loaded register)
                       D(47, 24, 4, -0x40),      // stmw r24, -0x40(r4)
                       D(46, 29, 0, static_cast<u32>(kData + 0x20U)), // lmw r29, kData+0x20(0)
                       D(14, 3, 3, 4),           // addi r3, r3, 4
                       D(14, 4, 4, 8),           // addi r4, r4, 8
                       B(-0x20)});
        m.s().pc = kCode;
        m.s().gpr[3] = kData;
        m.s().gpr[4] = kData + 0x800U;
        for (unsigned r = 5; r < 32; ++r) if (r != 3U && r != 4U) m.s().gpr[r] = 0x11111111U * (r & 15U);
    };
    Jit::Stats st{};
    CHECK(lockstep_same(program, 3000, 400, nothing, &st));
    std::printf("[jit] lmw/stmw: %llu instructions in blocks, %llu by the interpreter call\n",
                static_cast<unsigned long long>(st.block_steps), static_cast<unsigned long long>(st.helper_steps));
    CHECK(st.helper_steps * 8U < st.block_steps);
    auto unaligned = [&](Machine& m) { program(m); m.s().gpr[3] = kData + 2U; };
    CHECK(lockstep_same(unaligned, 200, 30, nothing));
    auto crossing = [&](Machine& m) { program(m); m.s().gpr[3] = kData + 0xFF0U - 0x100U; };
    CHECK(lockstep_same(crossing, 600, 70, nothing));
    auto into_code = [&](Machine& m) { program(m); m.s().gpr[4] = kCode + 0x140U; };
    CHECK(lockstep_same(into_code, 300, 40, nothing));
}

TEST_CASE(jit_directed_returns_go_through_the_dispatch_table) {
    if (!jit::host_can_execute()) return;
    // A loop that calls a function (bl / blr) and one that calls through CTR
    // (bctrl): the returns and indirect calls jump block to block through the
    // dispatch table instead of returning to run() each time.
    constexpr u32 F = kCode + 0x400U;
    auto init = [](Machine& m) {
        m.code(kCode, {D(14, 5, 5, 1),                                   // r5++
                       B(static_cast<s32>(F - (kCode + 4U))) | 1U,       // bl F
                       0x4E800421U,                                      // bctrl (CTR = F)
                       B(-0xC)});
        m.code(F, {D(14, 6, 6, 1), 0x4E800020U});                       // r6++ ; blr
        m.s().pc = kCode;
        m.s().ctr = F;
    };
    Jit::Stats st{};
    CHECK(lockstep_same(init, 20000, 20000, nothing, &st));
    CHECK(st.dispatch_fills >= 1U);
    CHECK(st.block_runs < 100U); // without the table: one run per block, about 5000

    // the table follows the translation context: kCode holds different code with
    // and without instruction translation (IBAT0 maps it to 0x44000); a blr from a
    // block mapped the same in both must not reach the other context's block
    auto ctx = [](Machine& m) {
        m.code(0x80000, {D(14, 4, 4, 1), 0x4E800020U});                 // r4++ ; blr (LR = kCode)
        m.code(kCode, {D(14, 3, 3, 1), B(0x80000 - static_cast<s32>(kCode))});
        m.code(0x40000 + kCode, {D(14, 3, 3, 1000), B(0x80000 - static_cast<s32>(kCode))});
        m.s().pc = 0x80000;
        m.s().lr = kCode;
        m.s().ibat[0] = BatPair{0x00000003U, 0x00040002U};
        m.s().ibat[1] = BatPair{0x00080003U, 0x00080002U};
    };
    auto flip = [](Machine& m) { m.s().msr ^= MSR_IR; };
    CHECK(lockstep_same(ctx, 30 * 37, 37, flip, &st));

    // a dispatch target rewritten by the program: its entry must not be used again
    constexpr u32 G = kCode + 0x800U;
    auto rewrite = [](Machine& m) {
        m.code(kCode, {D(36, 3, 0, G),                                   // stw r3, G (new first instruction)
                       D(14, 3, 3, 1),                                   // next one adds one more
                       0x4E800421U,                                      // bctrl (CTR = G)
                       B(-0xC)});
        m.code(G, {D(14, 5, 5, 0), 0x4E800020U});                       // rewritten ; blr
        m.s().pc = kCode;
        m.s().ctr = G;
        m.s().gpr[3] = 0x38A50001U;                                      // "addi r5, r5, 1", then 2, 3, ...
    };
    CHECK(lockstep_same(rewrite, 3000, 3000, nothing, &st));
    CHECK(st.invalidations > 0U);
}

TEST_CASE(jit_directed_links_across_contexts_with_a_shared_page) {
    if (!jit::host_can_execute()) return;
    // Block A at 0x80000 is mapped identically with and without instruction
    // translation (IBAT1 is an identity map there); it jumps to kCode, which holds
    // different code in each context (IBAT0 maps it to 0x44000). A link made from A
    // in one context must not be followed in the other.
    auto init = [](Machine& m) {
        m.code(0x80000, {D(14, 4, 4, 1), B(static_cast<s32>(kCode) - 0x80004)});
        m.code(kCode, {D(14, 3, 3, 1), B(0x80000 - static_cast<s32>(kCode) - 4)});
        m.code(0x40000 + kCode, {D(14, 3, 3, 1000), B(0x80000 - static_cast<s32>(kCode) - 4)});
        m.s().pc = 0x80000;
        m.s().ibat[0] = BatPair{0x00000003U, 0x00040002U};
        m.s().ibat[1] = BatPair{0x00080003U, 0x00080002U};
    };
    auto flip = [](Machine& m) { m.s().msr ^= MSR_IR; };
    Jit::Stats st{};
    CHECK(lockstep_same(init, 30 * 37, 37, flip, &st));
    CHECK(st.links > 0U);
}

// Cost table: AArch64 instructions emitted per guest instruction, with the app's
// settings (fast floating point, fastmem). Each row translates 16 and 8 copies of
// the instruction in one block (registers varied so nothing folds) and divides the
// difference by 8, which removes the block's entry and exit. It does not run
// anything: it is the size of the code on the common path plus its slow paths,
// a measure to reduce on any host.
namespace {
struct CostRow { const char* name; u32 (*make)(u32 k); };
double cost_of(Machine& m, bool fast, u32 (*make)(u32), u32 n) {
    std::vector<u32> prog;
    for (u32 k = 0; k < n; ++k) prog.push_back(make(k));
    prog.push_back(0x4E800020U); // blr
    for (std::size_t k = 0; k < prog.size(); ++k) m.bus.write32(kCode + 0x1000U + 4U * static_cast<u32>(k), prog[k]);
    Jit j(*m.cpu, m.bus);
    j.set_fast_fp(fast);
    if (fast) (void)j.set_fastmem(true);
    std::vector<u32> w;
    u32 count = 0;
    std::string err;
    if (!j.translate_for_test(kCode + 0x1000U, w, count, err) || count != n + 1U) return -1.0;
    if (const char* d = std::getenv("ORCA_JIT_DUMP"); d != nullptr && n == 2U) {
        std::ofstream f(std::string(d) + ".txt", std::ios::app);
        for (u32 x : w) f << "0x" << std::hex << (x & 0xFF) << " 0x" << ((x >> 8) & 0xFF) << " 0x" << ((x >> 16) & 0xFF) << " 0x" << (x >> 24) << "\n";
    }
    return static_cast<double>(w.size());
}
} // namespace

TEST_CASE(jit_cost_per_guest_instruction) {
    Machine m(kCode);
    m.s().gpr[28] = kData;
    m.s().msr |= MSR_FP;
    const CostRow rows[] = {
        {"addi", [](u32 k) { return D(14, 3 + k % 8, 3 + (k + 1) % 8, 4); }},
        {"add", [](u32 k) { return XO(266, 3 + k % 8, 3 + (k + 1) % 8, 3 + (k + 2) % 8, false, false); }},
        {"add.", [](u32 k) { return XO(266, 3 + k % 8, 3 + (k + 1) % 8, 3 + (k + 2) % 8, false, true); }},
        {"rlwinm", [](u32 k) { return M(21, 3 + k % 8, 3 + (k + 1) % 8, 3, 0, 28, false); }},
        {"cmpwi", [](u32 k) { return D(11, (k % 8) << 2, 3 + k % 8, 7); }},
        {"lwz", [](u32 k) { return D(32, 3 + k % 8, 28, 4 * k); }},
        {"stw", [](u32 k) { return D(36, 3 + k % 8, 28, 4 * k); }},
        {"lbz", [](u32 k) { return D(34, 3 + k % 8, 28, k); }},
        {"sth", [](u32 k) { return D(44, 3 + k % 8, 28, 2 * k); }},
        {"lfs", [](u32 k) { return D(48, 1 + k % 8, 28, 4 * k); }},
        {"stfs", [](u32 k) { return D(52, 1 + k % 8, 28, 4 * k); }},
        {"lfd", [](u32 k) { return D(50, 1 + k % 8, 28, 8 * k); }},
        {"fmuls", [](u32 k) { return 59U << 26 | (1 + k % 8) << 21 | (1 + (k + 1) % 8) << 16 | (1 + (k + 2) % 8) << 6 | 25U << 1; }},
        {"fmadds", [](u32 k) { return 59U << 26 | (1 + k % 8) << 21 | (1 + (k + 1) % 8) << 16 | (1 + (k + 3) % 8) << 11 | (1 + (k + 2) % 8) << 6 | 29U << 1; }},
        {"fadd", [](u32 k) { return 63U << 26 | (1 + k % 8) << 21 | (1 + (k + 1) % 8) << 16 | (1 + (k + 2) % 8) << 11 | 21U << 1; }},
        {"fmr", [](u32 k) { return 63U << 26 | (1 + k % 8) << 21 | (1 + (k + 1) % 8) << 11 | 72U << 1; }},
        {"ps_add", [](u32 k) { return 4U << 26 | (1 + k % 8) << 21 | (1 + (k + 1) % 8) << 16 | (1 + (k + 2) % 8) << 11 | 21U << 1; }},
        {"ps_madd", [](u32 k) { return 4U << 26 | (1 + k % 8) << 21 | (1 + (k + 1) % 8) << 16 | (1 + (k + 3) % 8) << 11 | (1 + (k + 2) % 8) << 6 | 29U << 1; }},
        {"ps_merge00", [](u32 k) { return 4U << 26 | (1 + k % 8) << 21 | (1 + (k + 1) % 8) << 16 | (1 + (k + 2) % 8) << 11 | 528U << 1; }},
        {"psq_l", [](u32 k) { return 56U << 26 | (1 + k % 8) << 21 | 28U << 16 | (8U * k & 0xFFFU); }},
        {"psq_st", [](u32 k) { return 60U << 26 | (1 + k % 8) << 21 | 28U << 16 | (8U * k & 0xFFFU); }},
    };
    std::printf("[jit] AArch64 instructions per guest instruction (fast FP + fastmem | exact)\n");
    for (const CostRow& r : rows) {
        if (const char* only = std::getenv("ORCA_JIT_DUMP_OP"); only != nullptr && std::string(only) == r.name)
            (void)cost_of(m, true, r.make, 2);
        const double f16 = cost_of(m, true, r.make, 16), f8 = cost_of(m, true, r.make, 8);
        const double x16 = cost_of(m, false, r.make, 16), x8 = cost_of(m, false, r.make, 8);
        CHECK(f16 > 0.0 && f8 > 0.0 && x16 > 0.0 && x8 > 0.0);
        std::printf("    %-11s %6.1f | %6.1f\n", r.name, (f16 - f8) / 8.0, (x16 - x8) / 8.0);
    }
}

TEST_CASE(jit_fast_fp_loads_give_the_interpreters_values) {
    if (!jit::host_can_execute()) return;
    // Fast floating point loads (lfs, lfsx, lfsu, lfd, psq_l with a float GQR, both
    // sizes) use the host's single -> double conversion and, with fastmem, one load
    // from the view: the same values as the interpreter for normals, zeros of both
    // signs, denormals, infinities and quiet NaNs (signalling NaNs are the one
    // difference fast mode allows, so none is loaded here)
    const u32 words[] = {0x3FC00000U, 0x00000000U, 0x80000000U, 0x00000001U, 0x807FFFFFU, 0x7F800000U,
                         0xFF800000U, 0x7FC00001U, 0x7F7FFFFFU, 0xC2F6E979U, 0x00800000U, 0x3EAAAAABU};
    for (const bool fastmem : {false, true}) {
        auto init = [&](Machine& m) {
            for (u32 k = 0; k < 12U; ++k) m.bus.write32(kData + 4U * k, words[k]);
            std::vector<u32> prog;
            for (u32 k = 0; k < 8U; ++k) prog.push_back(D(48, 1 + k, 28, 4 * k));                // lfs f1..f8
            prog.push_back(X31(535, 9, 28, 30));                                                  // lfsx f9 (r30 = 32)
            prog.push_back(D(49, 10, 29, 36));                                                    // lfsu f10, 36(r29)
            prog.push_back(D(50, 11, 28, 8));                                                     // lfd f11
            for (u32 k = 0; k < 6U; ++k) prog.push_back(56U << 26 | (12 + k) << 21 | 28U << 16 | (8U * k)); // psq_l f12..f17 (pairs)
            prog.push_back(56U << 26 | 18U << 21 | 28U << 16 | 1U << 15 | 12U);                  // psq_l f18, w = 1
            prog.push_back(B(0));
            for (std::size_t k = 0; k < prog.size(); ++k) m.bus.write32(kCode + 4U * static_cast<u32>(k), prog[k]);
            m.s().pc = kCode;
            m.s().msr = MSR_FP;
            m.s().hid2 = HID2_PSE | HID2_LSQE;
            m.s().gpr[28] = kData;
            m.s().gpr[29] = kData;
            m.s().gpr[30] = 32;
        };
        Machine a(kCode), b(kCode);
        init(a);
        init(b);
        Jit j(*b.cpu, b.bus);
        j.set_fast_fp(true);
        if (fastmem) CHECK(j.set_fastmem(true));
        (void)run_interp(a, 19);
        (void)run_jit(j, 19);
        for (unsigned r = 0; r < 32; ++r) {
            CHECK_EQ(a.s().fpr[r].ps0, b.s().fpr[r].ps0);
            CHECK_EQ(a.s().fpr[r].ps1, b.s().fpr[r].ps1);
        }
        CHECK_EQ(a.s().gpr[29], b.s().gpr[29]);
        CHECK_EQ(a.s().pc, b.s().pc);
        // without fastmem the first load misses the empty translation cache: the
        // interpreter call runs it and fills the entry
        CHECK(j.stats().helper_steps <= (fastmem ? 0U : 1U));
        CHECK(j.stats().block_steps >= 17U);
    }
}

TEST_CASE(jit_fp_checks_once_per_block_until_an_interpreter_call) {
    if (!jit::host_can_execute()) return;
    // fadds; mtfsfi 7,1 (round toward zero: an interpreter call); fadds again. The
    // checks made at the first fadds no longer hold after the call: the second fadds
    // must see FPSCR[RN] = 1 and leave for the interpreter, which rounds toward zero
    // (1 + 1.5 * 2^-24 is 1 + 2^-23 to nearest, 1 toward zero). Then the same with
    // MSR[FP] = 0: the first fadds leaves, the interpreter takes the FP unavailable
    // exception.
    for (const bool fp_on : {true, false}) {
        auto init = [&](Machine& m) {
            m.code(kCode, {59U << 26 | 3U << 21 | 1U << 16 | 2U << 11 | 21U << 1,         // fadds f3,f1,f2
                           63U << 26 | 7U << 23 | 1U << 12 | 134U << 1,                    // mtfsfi 7,1
                           59U << 26 | 4U << 21 | 1U << 16 | 2U << 11 | 21U << 1,         // fadds f4,f1,f2
                           B(0)});
            m.s().pc = kCode;
            m.s().msr = fp_on ? MSR_FP : 0U;
            m.s().fpr[1] = {0x3FF0000000000000ULL, 0x3FF0000000000000ULL}; // 1
            m.s().fpr[2] = {0x3E78000000000000ULL, 0x3E78000000000000ULL}; // 1.5 * 2^-24
        };
        Machine a(kCode), b(kCode);
        init(a);
        init(b);
        Jit j(*b.cpu, b.bus);
        j.set_fast_fp(true);
        (void)run_interp(a, 4);
        (void)run_jit(j, 4);
        for (unsigned r = 0; r < 8; ++r) CHECK_EQ(a.s().fpr[r].ps0, b.s().fpr[r].ps0);
        CHECK_EQ(a.s().pc, b.s().pc);
        CHECK_EQ(a.s().srr0, b.s().srr0);
        if (fp_on) {
            CHECK_EQ(b.s().fpr[3].ps0, 0x3FF0000020000000ULL); // to nearest
            CHECK_EQ(b.s().fpr[4].ps0, 0x3FF0000000000000ULL); // toward zero
        }
    }
}

TEST_CASE(jit_fastmem_stores_through_the_views) {
    if (!jit::host_can_execute()) return;
    // stw/sth/stb/stwx/stwu/sthbrx/stwbrx through the SDK's BAT aliases and in real
    // mode, mixed with loads of what they wrote: same memory, state and write epoch as
    // the interpreter, no translation-cache probe; the written page gets a newer write
    // stamp and a page nobody wrote keeps its own
    auto prog = [&](Machine& m, bool translated) {
        const u32 hi = translated ? 0x8001U : 0x0001U, hi2 = translated ? 0xC001U : 0x0001U;
        m.code(kCode, {D(15, 4, 0, hi), D(15, 5, 0, hi2), D(14, 6, 0, 0x40),
                       D(36, 3, 4, 0x10), D(44, 3, 5, 0x22), D(38, 3, 4, 0x31),        // stw sth stb
                       X31(151, 7, 4, 6, false), D(37, 8, 4, 0x48),                   // stwx, stwu (r4 += 0x48)
                       X31(918, 9, 5, 6, false), X31(662, 10, 5, 6, false),           // sthbrx stwbrx
                       D(32, 11, 4, -0x48 + 0x10), D(40, 12, 5, 0x40),                // lwz lhz of the stores
                       D(14, 3, 3, 0x111), D(14, 7, 7, 3), D(14, 9, 9, 5), D(14, 10, 10, 7),
                       D(15, 4, 0, hi), B(-0x44)});
        m.s().pc = kCode;
        m.s().gpr[3] = 0x11223344U;
        m.s().gpr[7] = 0x55667788U;
        m.s().gpr[8] = 0x99AABBCCU;
        m.s().gpr[9] = 0x0000C0DEU;
        m.s().gpr[10] = 0xFEEDFACEU;
        if (translated) {
            m.s().msr = MSR_DR;
            m.s().dbat[0] = BatPair{0x800003FFU, 0x00000002U};
            m.s().dbat[1] = BatPair{0xC00003FFU, 0x0000002AU};
        }
    };
    g_fastmem = true;
    for (bool translated : {false, true}) {
        Jit::Stats st{};
        CHECK(lockstep_same([&](Machine& m) { prog(m, translated); }, 1800, 180, nothing, &st));
        CHECK_EQ(st.tlb_fill_calls, 0U);
        CHECK_EQ(st.fastmem_patches, 0U);
        CHECK_EQ(st.helper_steps, 0U);
        // write stamps: the data page changed after a mid-run epoch, the code page not
        Machine m(kCode);
        prog(m, translated);
        Jit j(*m.cpu, m.bus);
        CHECK(j.set_fastmem(true));
        (void)run_jit(j, 18);
        const u64 mid = m.bus.take_write_epoch();
        CHECK(m.bus.unchanged_since(kData, 0x100U, mid));
        (void)run_jit(j, 18);
        CHECK(!m.bus.unchanged_since(kData, 0x100U, mid));
        CHECK(m.bus.unchanged_since(kData + 0x4000U, 0x100U, 0));
        CHECK_EQ(j.stats().tlb_fill_calls, 0U);
    }
    g_fastmem = false;
}

TEST_CASE(jit_fastmem_stores_to_code_and_with_observers_take_the_slow_path) {
    if (!jit::host_can_execute()) return;
    // a fastmem store into translated code (the next instruction of a loop, rewritten
    // each pass) must invalidate it as without fastmem; and while a bus observer wants
    // CPU writes, every store goes through the bus (the observer sees each one)
    auto init = [](Machine& m) {
        m.code(kCode, {D(36, 5, 4, 0x8),            // stw r5, 8(r4): rewrites the instruction at kCode + 8
                       D(14, 5, 5, 1),               // addi r5, r5, 1 (next value: "addi r6, r6, n + 1")
                       D(14, 6, 6, 0),               // rewritten each pass
                       B(-0xC)});
        m.s().pc = kCode;
        m.s().gpr[4] = kCode;
        m.s().gpr[5] = 0x38C60001U;                 // addi r6, r6, 1
    };
    g_fastmem = true;
    Jit::Stats st{};
    CHECK(lockstep_same(init, 400, 40, nothing, &st));
    CHECK(st.invalidations > 0U);
    g_fastmem = false;

    Machine m(kCode);
    m.code(kCode, {D(36, 3, 4, 0), D(14, 3, 3, 1), B(-8)});
    m.s().pc = kCode;
    m.s().gpr[4] = kData;
    u64 seen = 0;
    m.bus.add_write_observer([&](const mem::WriteEvent&) { ++seen; }, true);
    Jit j(*m.cpu, m.bus);
    CHECK(j.set_fastmem(true));
    (void)run_jit(j, 300);
    CHECK_EQ(seen, 100U);
    const u8* d = m.bus.ram_pointer(kData, 4);
    CHECK(d != nullptr && (u32{d[0]} << 24 | u32{d[1]} << 16 | u32{d[2]} << 8 | d[3]) == 99U); // r3 = 0..99
}

TEST_CASE(jit_fastmem_stores_with_a_watch_slow_only_on_the_watched_page) {
    if (!jit::host_can_execute()) return;
    // the bus watch (diagnostics: who writes the video mode word) needs every store to
    // its page: those take the bus path and the watch sees each one, while stores to
    // the other pages stay on the fast path (no translation-cache probe)
    for (bool on_watched : {false, true}) {
        Machine m(kCode);
        m.code(kCode, {D(36, 3, 4, 0x10), D(14, 3, 3, 1), B(-8)});
        m.s().pc = kCode;
        m.s().gpr[4] = on_watched ? kData : kData + 0x2000U;
        m.bus.set_watch(kData + 0x10U, 4, [] { return 0U; });
        Jit j(*m.cpu, m.bus);
        CHECK(j.set_fastmem(true));
        (void)run_jit(j, 300);
        CHECK_EQ(m.bus.watch_hit().count, on_watched ? 100U : 0U);
        if (!on_watched) CHECK_EQ(j.stats().tlb_fill_calls, 0U);
        const u8* d = m.bus.ram_pointer(m.s().gpr[4] + 0x10U, 4);
        CHECK(d != nullptr && (u32{d[0]} << 24 | u32{d[1]} << 16 | u32{d[2]} << 8 | d[3]) == 99U);
    }
}

TEST_CASE(jit_fastmem_store_across_a_page_boundary_stamps_both_pages) {
    if (!jit::host_can_execute()) return;
    // stw/sth at the last bytes of a page write into the next one too: both pages get
    // the interpreter's write stamps (the fast path leaves such stores to the
    // translation-cache path, which splits them)
    auto init = [](Machine& m) {
        m.code(kCode, {D(36, 3, 4, 0x0FFE), D(44, 3, 4, 0x1FFF), D(14, 3, 3, 1), B(-0xC)});
        m.s().pc = kCode;
        m.s().gpr[3] = 0xA1B2C3D4U;
        m.s().gpr[4] = kData;
    };
    Machine a(kCode), b(kCode);
    init(a);
    init(b);
    Jit j(*b.cpu, b.bus);
    CHECK(j.set_fastmem(true));
    (void)run_interp(a, 40);
    (void)run_jit(j, 40);
    for (u32 page = kData; page < kData + 0x3000U; page += 0x1000U)
        CHECK_EQ(*a.bus.page_epoch_pointer(page), *b.bus.page_epoch_pointer(page));
    CHECK_EQ(a.bus.write_epoch(), b.bus.write_epoch());
    const u8* pa = a.bus.ram_pointer(kData, 0x3000U);
    const u8* pb = b.bus.ram_pointer(kData, 0x3000U);
    CHECK(std::memcmp(pa, pb, 0x3000U) == 0);
}

TEST_CASE(jit_fastmem_maps_the_standard_part_of_an_alias) {
    if (!jit::host_can_execute()) return;
    // DBAT0 maps EA 0x80000000 (16 MiB) to physical 0, as usual; DBAT1 maps
    // 0x81000000 (8 MiB) to physical 0 too instead of 0x01000000 (Wii games send the
    // top of the MEM2 alias to MEM1 the same way). The view maps the first 16 MiB of
    // the MEM1 alias: loads there never fault; loads in the tail go through the
    // translation cache, to the right physical address.
    auto init = [](Machine& m) {
        m.code(kCode, {D(15, 4, 0, 0x8001), D(15, 5, 0, 0x8100),
                       D(32, 6, 4, 0x10), D(32, 7, 5, 0x10), D(36, 6, 4, 0x20), D(36, 7, 5, 0x24),
                       D(14, 6, 6, 1), B(-0x1C + 4)});
        m.s().pc = kCode;
        m.s().msr = MSR_DR;
        m.s().dbat[0] = BatPair{0x800001FFU, 0x00000002U};
        m.s().dbat[1] = BatPair{0x810000FFU, 0x00000002U};
        m.bus.write32(0x00010010U, 0x12345678U);
        m.bus.write32(0x00000010U, 0x9ABCDEF0U);
    };
    g_fastmem = true;
    Jit::Stats st{};
    CHECK(lockstep_same(init, 600, 60, nothing, &st));
    CHECK(st.fastmem_aliases_partial >= 1U);
    CHECK(st.fastmem_transient + st.fastmem_patches > 0U); // the tail's accesses
    // only the prefix: no fault at all
    auto prefix_only = [&](Machine& m) {
        init(m);
        m.code(kCode, {D(15, 4, 0, 0x8001), D(32, 6, 4, 0x10), D(36, 6, 4, 0x20), D(14, 6, 6, 1), B(-0xC)});
    };
    Jit::Stats sp{};
    CHECK(lockstep_same(prefix_only, 600, 60, nothing, &sp));
    g_fastmem = false;
    CHECK(sp.fastmem_aliases_partial >= 1U);
    CHECK_EQ(sp.fastmem_transient, 0U);
    CHECK_EQ(sp.fastmem_patches, 0U);
    CHECK_EQ(sp.tlb_fill_calls, 0U);
}

TEST_CASE(jit_profile_samples_name_the_guest_instruction) {
    if (!jit::host_can_execute()) return;
    // every word of a translated block classifies as its entry, one of the block's
    // guest instructions (op_key), or its slow paths after the epilogue
    Machine m(kCode);
    m.code(kCode, {D(32, 3, 28, 0), D(14, 3, 3, 1), D(36, 3, 28, 0), B(-0xC)});
    m.s().pc = kCode;
    m.s().gpr[28] = kData;
    Jit j(*m.cpu, m.bus);
    CHECK(j.set_fastmem(true));
    (void)run_jit(j, 40);
    const auto starts = j.block_starts();
    CHECK(!starts.empty());
    if (starts.empty()) return;
    const u32* code = static_cast<const u32*>(starts.front().first);
    std::vector<const void*> pcs;
    for (u32 k = 0; k < 400U && j.in_code(code + k); ++k) pcs.push_back(code + k);
    std::vector<u32> keys;
    j.classify_samples(pcs, keys);
    CHECK_EQ(keys.size(), pcs.size());
    unsigned entry = 0, lwz = 0, addi = 0, stw = 0, b = 0, cold = 0, other = 0;
    bool past_block = false;
    for (u32 k : keys) {
        if (k == Jit::kSampleEntry) ++entry;
        else if (k == Jit::kSampleUnknown) past_block = true;
        else if (k == Jit::kSampleCold) ++cold;
        else if ((k & Jit::kSampleColdFlag) != 0U) {
            // a slow path names its instruction: here only the load's and the store's
            ++cold;
            const u32 op = k & ~Jit::kSampleColdFlag;
            if (op != (32U << 16) && op != (36U << 16)) ++other;
        }
        else if (k == (32U << 16)) ++lwz;
        else if (k == (14U << 16)) ++addi;
        else if (k == (36U << 16)) ++stw;
        else if (k == (18U << 16)) ++b;
        else if (k == Jit::kSampleUnknown) past_block = true;
        else ++other;
    }
    CHECK(entry > 0U && lwz > 0U && addi > 0U && stw > 0U && b > 0U);
    CHECK(cold > 0U);          // the fastmem probe paths moved after the epilogue
    CHECK_EQ(other, 0U);
    (void)past_block;
}

#ifdef ORCA_PROGRAMS_DIR
// The game-like program (tests/programs/game_bench.c: object physics, a script
// interpreter, FIFO drawing, EFB texture copies drawn right away, the copies' RAM
// reused, XFB copies) on the whole System, as a GameCube and as a Wii program (data,
// textures and copies in MEM2): interpreter, JIT, and JIT as the APK runs it
// (overshoot, fast FP, fastmem). Same results (progress marks, frame count, state
// checksum, both XFBs), and the host time per emulated second of each, printed for CI.
// tests/programs/cpu_bench.c: paired-single transforms, float physics, integer object
// work (no hardware). The JIT must give the interpreter's log; the time per guest
// instruction of each mode is printed (the number the JIT work brings down).
TEST_CASE(jit_cpu_bench_program) {
    const int modes = jit::host_can_execute() ? 3 : 1; // the interpreter everywhere
    const std::vector<u8> file = test::bench::read_program(ORCA_PROGRAMS_DIR, kScale > 1 ? "cpu_bench_short.dol" : "cpu_bench.dol");
    CHECK(!file.empty());
    std::vector<u32> logs[3];
    const char* names[3] = {"interpreter", "JIT", "JIT as the APK"};
    for (int mode = 0; mode < modes; ++mode) {
        system::SystemConfig cfg;
        cfg.console = system::Console::GameCube;
        cfg.use_jit = mode >= 1;
        cfg.jit_overshoot = cfg.jit_fast_fp = cfg.jit_fastmem = mode == 2;
        system::System sys(cfg);
        test::TestPort port;
        port.cpu = &sys.cpu();
        sys.bus().map_mmio("test-port", test::TestPort::kPhysical, 0x1000, port);
        std::string err;
        CHECK(sys.load_executable(file, err));
        const auto t0 = std::chrono::steady_clock::now();
        const auto r = sys.run(8000000000ULL);
        const auto t1 = std::chrono::steady_clock::now();
        CHECK(r.stop == ppc::StepResult::Halted);
        logs[mode] = port.log;
        const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        std::printf("    cpu_bench %-15s %llu guest instructions in %.0f ms: %.2f ns per instruction (%.1f M instr/s)\n", names[mode],
                    static_cast<unsigned long long>(r.instructions), ms,
                    r.instructions != 0U ? ms * 1e6 / static_cast<double>(r.instructions) : 0.0,
                    static_cast<double>(r.instructions) / (ms * 1000.0));
        if (const ppc::Jit* j = sys.jit()) {
            const auto& st = j->stats();
            const double steps = static_cast<double>(st.block_steps + st.interpreter_steps);
            std::printf("      blocks %llu, in blocks %.1f %%, helper %.1f %%, interpreted %.1f %%, fallback exits %llu\n",
                        static_cast<unsigned long long>(st.blocks_compiled), steps > 0 ? 100.0 * static_cast<double>(st.block_steps) / steps : 0.0,
                        steps > 0 ? 100.0 * static_cast<double>(st.helper_steps) / steps : 0.0,
                        steps > 0 ? 100.0 * static_cast<double>(st.interpreter_steps) / steps : 0.0,
                        static_cast<unsigned long long>(st.fallback_exits));
        }
    }
    CHECK(logs[0].size() >= 3U && logs[0].back() == 0x600DU);
    for (int mode = 1; mode < modes; ++mode) CHECK(logs[mode] == logs[0]);
}

// tests/programs/os_bench.c: OS-style calls around critical sections (mfmsr/mtmsr,
// bl/blr, list links) and quantized paired-single stores/loads, as RE0 spends its time.
TEST_CASE(jit_os_bench_program) {
    if (kScale > 1) return; // the interpreter under sanitizers: too slow for this one
    const int modes = jit::host_can_execute() ? 4 : 1; // the interpreter everywhere
    const std::vector<u8> file = test::bench::read_program(ORCA_PROGRAMS_DIR, "os_bench.dol");
    CHECK(!file.empty());
    std::vector<u32> logs[4];
    const char* names[4] = {"interpreter", "JIT", "JIT as the APK", "APK, no inlining"};
    for (int mode = 0; mode < modes; ++mode) {
        system::SystemConfig cfg;
        cfg.console = system::Console::GameCube;
        cfg.use_jit = mode >= 1;
        cfg.jit_overshoot = cfg.jit_fast_fp = cfg.jit_fastmem = mode >= 2;
        system::System sys(cfg);
        if (mode == 3 && sys.jit() != nullptr) sys.jit()->set_inline_calls(false);
        test::TestPort port;
        port.cpu = &sys.cpu();
        sys.bus().map_mmio("test-port", test::TestPort::kPhysical, 0x1000, port);
        std::string err;
        CHECK(sys.load_executable(file, err));
        const auto t0 = std::chrono::steady_clock::now();
        const auto r = sys.run(8000000000ULL);
        const auto t1 = std::chrono::steady_clock::now();
        CHECK(r.stop == ppc::StepResult::Halted);
        logs[mode] = port.log;
        const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        std::printf("    os_bench %-16s %llu guest instructions in %.0f ms: %.2f ns per instruction (%.1f M instr/s)\n", names[mode],
                    static_cast<unsigned long long>(r.instructions), ms,
                    r.instructions != 0U ? ms * 1e6 / static_cast<double>(r.instructions) : 0.0,
                    static_cast<double>(r.instructions) / (ms * 1000.0));
        if (const ppc::Jit* j = sys.jit()) {
            const auto& st = j->stats();
            const double steps = static_cast<double>(st.block_steps + st.interpreter_steps);
            std::printf("      blocks %llu, in blocks %.1f %%, helper %.1f %%, interpreted %.1f %%, fallback exits %llu, blocks with inlined calls %llu\n",
                        static_cast<unsigned long long>(st.blocks_compiled), steps > 0 ? 100.0 * static_cast<double>(st.block_steps) / steps : 0.0,
                        steps > 0 ? 100.0 * static_cast<double>(st.helper_steps) / steps : 0.0,
                        steps > 0 ? 100.0 * static_cast<double>(st.interpreter_steps) / steps : 0.0,
                        static_cast<unsigned long long>(st.fallback_exits), static_cast<unsigned long long>(st.inlined_blocks));
        }
    }
    CHECK(logs[0].size() >= 3U && logs[0].back() == 0x600DU);
    for (int mode = 1; mode < modes; ++mode) CHECK(logs[mode] == logs[0]);
}

TEST_CASE(jit_game_bench_program) {
    if (!jit::host_can_execute()) return;
    for (const auto& prog : test::bench::kPrograms) {
        const std::vector<u8> file = test::bench::read_program(ORCA_PROGRAMS_DIR, prog.file);
        CHECK(!file.empty());
        struct Out { std::vector<u32> log; std::vector<u8> xfb; };
        Out out[3];
        const char* names[3] = {"interpreter", "JIT", "JIT as the APK"};
        for (int mode = 0; mode < 3; ++mode) {
            system::SystemConfig cfg;
            cfg.console = prog.console;
            cfg.use_jit = mode >= 1;
            cfg.jit_overshoot = cfg.jit_fast_fp = cfg.jit_fastmem = mode == 2;
            system::System sys(cfg);
            test::TestPort port;
            port.cpu = &sys.cpu();
            sys.bus().map_mmio("test-port", test::TestPort::kPhysical, 0x1000, port);
            std::string err;
            CHECK(test::bench::load(sys, file, err));
            const auto t0 = std::chrono::steady_clock::now();
            const auto r = sys.run(4000000000ULL);
            const auto t1 = std::chrono::steady_clock::now();
            if (r.stop != ppc::StepResult::Halted) {
                const auto& st = sys.cpu().state();
                std::printf("    %s %s did not finish: %s pc=%08X lr=%08X, last progress mark %08X\n", prog.name, names[mode],
                            ppc::to_string(r.stop), st.pc, st.lr, port.log.empty() ? 0U : port.log.back());
                for (unsigned g = 0; g < 32; g += 8)
                    std::printf("      r%-2u %08X %08X %08X %08X %08X %08X %08X %08X\n", g, st.gpr[g], st.gpr[g + 1], st.gpr[g + 2],
                                st.gpr[g + 3], st.gpr[g + 4], st.gpr[g + 5], st.gpr[g + 6], st.gpr[g + 7]);
            }
            CHECK(r.stop == ppc::StepResult::Halted);
            Out& o = out[mode];
            o.log = port.log;
            const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            o.xfb.resize(2U * 1280U * 480U);
            CHECK(sys.bus().dma_read(0x00400000, std::span<u8>(o.xfb).first(1280U * 480U)) == mem::BusStatus::Ok);
            CHECK(sys.bus().dma_read(0x00500000, std::span<u8>(o.xfb).last(1280U * 480U)) == mem::BusStatus::Ok);
            const double emulated_s = static_cast<double>(r.cycles) / static_cast<double>(system::clocks_for(prog.console).cpu_hz);
            std::printf("    game_bench %-8s %-15s %u frames in %.3f emulated s, %.0f ms host = %.0f ms per emulated s (%.1f M instr/s)\n",
                        prog.name, names[mode], test::bench::frames_done(o.log), emulated_s, ms, emulated_s > 0 ? ms / emulated_s : 0.0,
                        static_cast<double>(r.instructions) / (ms * 1000.0));
            if (const ppc::Jit* j = sys.jit()) {
                const auto& st = j->stats();
                const double steps = static_cast<double>(st.block_steps + st.interpreter_steps);
                std::printf("      blocks %llu, in blocks %.1f %%, helper %.1f %%, interpreted %.1f %%, fallback exits %llu, invalidations %llu, mmio loads %llu, event exits %llu\n",
                            static_cast<unsigned long long>(st.blocks_compiled), steps > 0 ? 100.0 * static_cast<double>(st.block_steps) / steps : 0.0,
                            steps > 0 ? 100.0 * static_cast<double>(st.helper_steps) / steps : 0.0,
                            steps > 0 ? 100.0 * static_cast<double>(st.interpreter_steps) / steps : 0.0,
                            static_cast<unsigned long long>(st.fallback_exits), static_cast<unsigned long long>(st.invalidations),
                            static_cast<unsigned long long>(st.mmio_loads), static_cast<unsigned long long>(st.event_exits));
            }
        }
        CHECK_EQ(test::bench::frames_done(out[0].log), test::bench::kFrames);
        for (int mode = 1; mode < 3; ++mode) {
            CHECK(out[mode].log == out[0].log);
            unsigned diffs = 0;
            for (std::size_t i = 0; i < out[0].xfb.size(); ++i) diffs += out[0].xfb[i] != out[mode].xfb[i] ? 1U : 0U;
            if (diffs != 0U) std::printf("    %s %s: %u XFB bytes differ from the interpreter\n", prog.name, names[mode], diffs);
            CHECK_EQ(diffs, 0U);
        }
    }
}
#endif

TEST_CASE(jit_keeps_the_translation_cache_of_each_data_context) {
    if (!jit::host_can_execute()) return;
    // With MSR[DR] DBAT0 maps EA 0-128 KiB to physical 0x40000; in real mode the same
    // EA is physical. The code switches between the two with mtmsr (as interrupts and
    // rfi do): each load must read its own context's memory, and the translation cache
    // of the context being left is kept and swapped back (no refill on the next round).
    Machine m(kCode);
    m.code(kCode, {
        D(32, 3, 4, 0x80),    // lwz r3, 0x80(r4)      DR on:  0x40000 + kData + 0x80
        X31(146, 5, 0, 0),    // mtmsr r5 (DR off)
        D(32, 6, 4, 0x80),    // lwz r6, 0x80(r4)      real:   kData + 0x80
        D(36, 7, 4, 0x84),    // stw r7, 0x84(r4)      real:   kData + 0x84
        X31(146, 8, 0, 0),    // mtmsr r8 (DR on)
        D(32, 9, 4, 0x80),    // lwz r9, 0x80(r4)
        D(32, 10, 4, 0x84),   // lwz r10, 0x84(r4)     DR on:  0x40000 + kData + 0x84
        D(14, 11, 11, 1),     // addi r11, r11, 1
        B(-32),               // back to the start
    });
    m.bus.write32(0x40000U + kData + 0x80, 0xAAAA0001U);
    m.bus.write32(0x40000U + kData + 0x84, 0xCCCC0003U);
    m.bus.write32(kData + 0x80, 0xBBBB0002U);
    m.s().pc = kCode;
    m.s().msr = MSR_DR;
    m.s().dbat[0] = BatPair{0x00000003U, 0x00040002U}; // EA 0, 128 KiB -> 0x40000, read/write
    m.s().gpr[4] = kData;
    m.s().gpr[5] = 0;
    m.s().gpr[7] = 0x77777777U;
    m.s().gpr[8] = MSR_DR;
    Jit j(*m.cpu, m.bus);
    auto one_round = [&] {
        const u32 r = m.s().gpr[11];
        for (int k = 0; k < 64 && m.s().gpr[11] == r; ++k) (void)run_jit(j, 1);
    };
    one_round();
    one_round();
    const u64 fills = j.stats().tlb_fill_calls;
    for (int k = 0; k < 4; ++k) one_round();
    CHECK_EQ(m.s().gpr[3], 0xAAAA0001U);
    CHECK_EQ(m.s().gpr[6], 0xBBBB0002U);
    CHECK_EQ(m.s().gpr[9], 0xAAAA0001U);
    CHECK_EQ(m.s().gpr[10], 0xCCCC0003U);
    u32 v = 0;
    CHECK(m.bus.read32(kData + 0x84, v) == mem::BusStatus::Ok);
    CHECK_EQ(v, 0x77777777U);
    CHECK(j.tlb_context_swaps() >= 8U);
    CHECK_EQ(j.stats().tlb_fill_calls, fills); // the saved entries served the later rounds
}

TEST_CASE(jit_inlines_small_leaf_calls) {
    if (!jit::host_can_execute()) return;
    // A loop calling three leaf functions in another page: one like OSDisableInterrupts
    // (mfmsr, rlwinm, mtmsr, blr), one with a store and a load, one like
    // OSRestoreInterrupts (a forward bc, taken every other call, and a forward b). The calls are compiled
    // into the caller's block; state, memory and stamps as the interpreter's at every
    // slice. Halfway, a write changes an instruction of the second callee: the caller's
    // block (it holds that code) must be dropped and the new instruction run.
    const u32 leaf_a = kCode + 0x1000U, leaf_b = kCode + 0x1100U, leaf_c = kCode + 0x1200U;
    auto RLWINM = [](u32 rs, u32 ra, u32 sh, u32 mb, u32 me) { return 21U << 26 | rs << 21 | ra << 16 | sh << 11 | mb << 6 | me << 1; };
    auto BL = [](u32 from, u32 to) { return B(to - from) | 1U; };
    bool changed = false;
    auto init = [&](Machine& m) {
        m.code(leaf_a, {X31(83, 3, 0, 0), RLWINM(3, 4, 0, 17, 15), X31(146, 4, 0, 0), RLWINM(3, 3, 17, 31, 31), 0x4E800020U});
        m.code(leaf_b, {D(36, 5, 6, 0), D(14, 5, 5, 1), D(32, 7, 6, 4), 0x4E800020U});
        // like OSRestoreInterrupts (with MSR[FP] for EE): cmpwi r3,0; mfmsr r4; beq L1;
        // ori r5,r4,0x2000; b L2; L1: rlwinm r5,r4,0,19,17; L2: mtmsr r5; rlwinm r3,r4,19,31,31; blr
        m.code(leaf_c, {D(11, 0, 3, 0), X31(83, 4, 0, 0), 16U << 26 | 12U << 21 | 2U << 16 | 12U, D(24, 4, 5, 0x2000),
                        B(8), RLWINM(4, 5, 0, 19, 17), X31(146, 5, 0, 0), RLWINM(4, 3, 19, 31, 31), 0x4E800020U});
        m.code(kCode, {BL(kCode, leaf_a),           // bl leaf_a
                       BL(kCode + 4U, leaf_b),      // bl leaf_b
                       D(14, 8, 8, 1),              // addi r8, r8, 1
                       RLWINM(8, 3, 0, 31, 31),     // r3 = r8 & 1
                       BL(kCode + 16U, leaf_c),     // bl leaf_c (both ways, alternately)
                       B(-20)});
        m.s().pc = kCode;
        m.s().gpr[6] = kData;
        m.bus.write32(kData + 4U, 0x12345678U);
    };
    Machine a(kCode), b(kCode);
    init(a);
    init(b);
    Jit j(*b.cpu, b.bus);
    (void)j.set_fastmem(true);
    bool same = true;
    for (int round = 0; round < 40 && same; ++round) {
        (void)run_interp(a, 97);
        (void)run_jit(j, 97);
        if (round == 20) { // the second callee now adds 2
            a.bus.write32(leaf_b + 4U, D(14, 5, 5, 2));
            b.bus.write32(leaf_b + 4U, D(14, 5, 5, 2));
            changed = true;
        }
        same = a.s() == b.s() && a.cpu->instructions_retired() == b.cpu->instructions_retired() &&
               a.bus.write_epoch() == b.bus.write_epoch() &&
               std::memcmp(a.bus.ram_pointer(0, 0x100000U), b.bus.ram_pointer(0, 0x100000U), 0x100000U) == 0;
        if (!same) std::printf("    round %d: pc %08X/%08X r5 %u/%u lr %08X/%08X\n", round, a.s().pc, b.s().pc, a.s().gpr[5],
                               b.s().gpr[5], a.s().lr, b.s().lr);
    }
    CHECK(same);
    CHECK(changed);
    CHECK(j.stats().inlined_blocks >= 2U); // compiled with the calls inside, then again after the write
    CHECK(j.stats().invalidations >= 1U);
    CHECK(a.s().gpr[8] > 100U);
    std::printf("[jit] leaf calls inlined: %llu blocks, %llu invalidations, identical to the interpreter\n",
                static_cast<unsigned long long>(j.stats().inlined_blocks), static_cast<unsigned long long>(j.stats().invalidations));
}
