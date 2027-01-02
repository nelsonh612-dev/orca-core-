// Orca Core — PowerPC to AArch64 JIT. See jit.hpp.
//
// Register use in translated code (AAPCS64):
//   x19 = CpuState*, x20 = JitExit*, x21 = Jit*   (callee-saved, set in the prologue)
//   x29 = Jit::fastmem_base_ (loaded in the prologue: the base changes only in Jit::run,
//         between calls of translated code)
//   x22-x28 = cache of guest GPRs (callee-saved, survive helper calls)
//   w8-w15 = temporaries, x0-x3 = helper arguments, x16 = helper address
// CR, XER, LR and CTR stay in CpuState and are read/written where used.
#include <functional>
#include "orca/ppc/jit.hpp"

#include "cpu_internal.hpp"

#include "orca/ppc/fpu.hpp"
#include "orca/ppc/mmu.hpp"
#include "orca/ppc/registers.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <cstring>

namespace orca::ppc {
// physical page of the write-gather pipe (hw::pi::kGatherPipeBase)
constexpr u32 kGatherPipePage = 0x0C008000U;


using jit::Cond;
using jit::Emitter;
using jit::Reg;
using jit::Shift;
using jit::ZR;

namespace {

// x20: the step budget left (JitExit::limit - steps), counted down by the blocks and
// checked by the linked entries in a register (no JitExit loads and stores per block);
// the epilogue writes JitExit::steps back. JitExit itself is reached from x21.
constexpr Reg kState = 19, kBudget = 20, kSelf = 21, kFastmemBase = 29;
constexpr Reg kCacheFirst = 22, kCacheCount = 7;
constexpr Reg T0 = 8, T1 = 9, T2 = 10, T3 = 11, T4 = 12;

struct Offsets {
    u32 gpr, pc, lr, ctr, cr, xer, fpr, fpscr, msr, hid2, tb, dec, dec_pending, gqr;
};
const Offsets& offsets() {
    static const Offsets o = [] {
        CpuState s;
        auto off = [&](const void* p) { return static_cast<u32>(reinterpret_cast<const char*>(p) - reinterpret_cast<const char*>(&s)); };
        return Offsets{off(s.gpr.data()), off(&s.pc), off(&s.lr), off(&s.ctr), off(&s.cr), off(&s.xer),
                       off(s.fpr.data()), off(&s.fpscr), off(&s.msr), off(&s.hid2), off(&s.tb), off(&s.dec),
                       off(&s.dec_pending), off(s.gqr.data())};
    }();
    return o;
}

// Offset in CpuState of an SPR that mfspr (read) / mtspr (write) access as plain
// state, as Cpu::read_spr / write_spr do; 0 for the others. All of these are privileged.
u32 plain_spr_offset(unsigned n, bool read) {
    static const CpuState s{};
    auto off = [&](const void* p) { return static_cast<u32>(reinterpret_cast<const char*>(p) - reinterpret_cast<const char*>(&s)); };
    if (n >= spr::GQR0 && n < spr::GQR0 + 8U) return off(&s.gqr[n - spr::GQR0]);
    if (n >= spr::SPRG0 && n <= spr::SPRG3) return off(&s.sprg[n - spr::SPRG0]);
    switch (n) {
    case spr::SRR0: return off(&s.srr0);
    case spr::SRR1: return off(&s.srr1);
    case spr::DSISR: return off(&s.dsisr);
    case spr::DAR: return off(&s.dar);
    case spr::EAR: return off(&s.ear);
    case spr::HID0: return off(&s.hid0);
    case spr::HID1: return off(&s.hid1);
    case spr::HID4: return off(&s.hid4);
    case spr::HID2: return read ? off(&s.hid2) : 0U;
    default: return 0U;
    }
}

constexpr u32 ppc_mask(unsigned mb, unsigned me) {
    const u32 a = 0xFFFFFFFFU >> mb, b = me == 31U ? 0xFFFFFFFFU : ~(0xFFFFFFFFU >> (me + 1U));
    return mb <= me ? (a & b) : (a | b);
}

} // namespace

// ---------------------------------------------------------------------------
// Translator
// ---------------------------------------------------------------------------
struct Jit::Compiler {
    Emitter e;
    const Offsets& o = offsets();
    std::vector<Emitter::Label> to_epilogue;

    // guest GPR cache: host register kCacheFirst + i holds guest reg slot[i]
    std::array<int, kCacheCount> slot{};
    std::array<bool, kCacheCount> dirty{};
    std::array<u32, kCacheCount> last_use{};
    u32 clock = 0;

    Compiler() { slot.fill(-1); }

    // --- state access -------------------------------------------------------
    void ld(Reg r, u32 off) { e.ldr(4, r, kState, off); }
    void st(Reg r, u32 off) { e.str(4, r, kState, off); }
    // Guest GPRs 0-31, and CR (32) and XER (33): the cache holds them like GPRs
    // (flushed at every exit and before every interpreter call, reloaded after the
    // in-place interpreter calls that keep the cache), so a compare and the branch on
    // its result no longer load and store CR and XER in memory each time.
    static constexpr unsigned kCR = 32, kXER = 33;
    u32 gpr_off(unsigned g) const { return g == kCR ? o.cr : g == kXER ? o.xer : o.gpr + 4U * g; }
    // value of CR/XER: the cache register, or `tmp` loaded from the state
    Reg sread(unsigned g, Reg tmp) {
        const int c = find(g);
        if (c >= 0) { last_use[static_cast<unsigned>(c)] = ++clock; return static_cast<Reg>(kCacheFirst + c); }
        ld(tmp, gpr_off(g));
        return tmp;
    }
    // CR/XER = v (whole value)
    void swrite(unsigned g, Reg v) {
        const int c = find(g);
        if (c >= 0) {
            e.mov(false, static_cast<Reg>(kCacheFirst + c), v);
            dirty[static_cast<unsigned>(c)] = true;
            last_use[static_cast<unsigned>(c)] = ++clock;
        } else {
            st(v, gpr_off(g));
        }
    }
    // bits lsb..lsb+width-1 of CR/XER = v. `alloc`: bring it into the cache if it is
    // not there (only where no other path merges with this one: the cache state must
    // be the same on both sides of a merge); otherwise read-modify-write in memory.
    void sinsert(unsigned g, Reg v, unsigned lsb, unsigned width, Reg tmp, bool alloc, unsigned keep = 99) {
        int c = find(g);
        if (c < 0 && alloc) { (void)get(g, keep); c = find(g); }
        if (c >= 0) {
            const Reg r = static_cast<Reg>(kCacheFirst + c);
            e.bfi(false, r, v, lsb, width);
            dirty[static_cast<unsigned>(c)] = true;
            last_use[static_cast<unsigned>(c)] = ++clock;
        } else {
            ld(tmp, gpr_off(g));
            e.bfi(false, tmp, v, lsb, width);
            st(tmp, gpr_off(g));
        }
    }
    // after an in-place interpreter call that keeps the cache: CR/XER may have changed
    void reload_flags() {
        for (unsigned g : {kCR, kXER}) {
            const int c = find(g);
            if (c >= 0) ld(static_cast<Reg>(kCacheFirst + c), gpr_off(g));
        }
    }

    int find(unsigned g) const {
        for (unsigned i = 0; i < kCacheCount; ++i) if (slot[i] == static_cast<int>(g)) return static_cast<int>(i);
        return -1;
    }
    unsigned victim(unsigned keep_a, unsigned keep_b) {
        for (unsigned i = 0; i < kCacheCount; ++i) if (slot[i] < 0) return i;
        unsigned best = kCacheCount;
        for (unsigned i = 0; i < kCacheCount; ++i) {
            if (slot[i] == static_cast<int>(keep_a) || slot[i] == static_cast<int>(keep_b)) continue;
            if (best == kCacheCount || last_use[i] < last_use[best]) best = i;
        }
        if (dirty[best]) st(static_cast<Reg>(kCacheFirst + best), gpr_off(static_cast<unsigned>(slot[best])));
        slot[best] = -1; dirty[best] = false;
        return best;
    }
    // host register with the value of guest GPR g (keep: guest regs that must stay cached)
    Reg get(unsigned g, unsigned keep_a = 99, unsigned keep_b = 99) {
        int i = find(g);
        if (i < 0) {
            i = static_cast<int>(victim(keep_a, keep_b));
            slot[static_cast<unsigned>(i)] = static_cast<int>(g);
            ld(static_cast<Reg>(kCacheFirst + i), gpr_off(g));
        }
        last_use[static_cast<unsigned>(i)] = ++clock;
        return static_cast<Reg>(kCacheFirst + i);
    }
    Reg get0(unsigned g, unsigned keep_a = 99, unsigned keep_b = 99) { return g == 0U ? ZR : get(g, keep_a, keep_b); }
    // host register to write guest GPR g (contents undefined until written)
    Reg def(unsigned g, unsigned keep_a = 99, unsigned keep_b = 99) {
        int i = find(g);
        if (i < 0) {
            i = static_cast<int>(victim(keep_a, keep_b));
            slot[static_cast<unsigned>(i)] = static_cast<int>(g);
        }
        dirty[static_cast<unsigned>(i)] = true;
        last_use[static_cast<unsigned>(i)] = ++clock;
        return static_cast<Reg>(kCacheFirst + i);
    }
    // host register that will receive guest GPR g, not yet written: the slot is
    // taken but stays clean (a path that leaves before the write must not store
    // it); mark_written(g) once the value is there
    Reg def_late(unsigned g, unsigned keep_a = 99, unsigned keep_b = 99) {
        int i = find(g);
        if (i < 0) {
            i = static_cast<int>(victim(keep_a, keep_b));
            slot[static_cast<unsigned>(i)] = static_cast<int>(g);
        }
        last_use[static_cast<unsigned>(i)] = ++clock;
        return static_cast<Reg>(kCacheFirst + i);
    }
    void mark_written(unsigned g) {
        const int i = find(g);
        if (i >= 0) dirty[static_cast<unsigned>(i)] = true;
    }
    void flush_dirty() {
        for (unsigned i = 0; i < kCacheCount; ++i)
            if (slot[i] >= 0 && dirty[i]) st(static_cast<Reg>(kCacheFirst + i), gpr_off(static_cast<unsigned>(slot[i])));
    }
    void after_flush_clean() { dirty.fill(false); }

    // --- exits --------------------------------------------------------------
    // Leave the block: guest PC (in register or constant), steps completed, kind.
    // JitExit::steps accumulates over linked blocks
    u32 exit_off = 0; // offset from x21 of Jit::exit_
    u32 rs_off = 0;   // offset from x21 of Jit::rs_base_ (rs_limit_ follows)
    bool return_stack = true;
    static constexpr u32 kReturnStackBytes = 64U * 16U;
    void add_steps(u32 steps) {
        if (steps != 0U) e.sub_imm(false, kBudget, kBudget, steps);
    }
    // x`d` = &Jit::exit_ (the out pointer of the memory helpers)
    void exit_ptr(Reg d) {
        if ((exit_off & 0xFFFU) != 0U || exit_off == 0U) e.add_imm(true, d, kSelf, exit_off & 0xFFFU);
        else e.mov(true, d, kSelf);
        if ((exit_off >> 12) != 0U) e.add_imm(true, d, d, exit_off >> 12, true);
    }
    void exit_const(u32 pc, u32 steps, u32 kind) {
        flush_dirty();
        add_steps(steps);
        e.mov_imm(false, T0, pc);
        st(T0, o.pc);
        e.mov_imm(false, 0, kind);
        to_epilogue.push_back(e.b());
    }
    // Normal exit to a constant guest address, linkable: the site
    //   movz w10, #context ; cmp w9 (current context), w10 ; b.ne stub ; b stub
    // gets the context id and the target block's linked entry patched in (Jit::link).
    // The stub returns to the dispatcher with the site's address in JitExit::site.
    std::vector<u32> sites; // word index of each site's MOVZ
    u32 link_ctx_off = 0;   // offset from x21 of Jit::link_context_
    u32 dispatch_off = 0;   // offset from x21 of Jit::dispatch_
    u32 time_off = 0;       // offset from x21 of Jit::time_ (0: time base reads are not translated)
    // Time base ticks the System would have added before instruction i of this
    // block when interpreting (see Jit::Time) into x13:
    //   ticks = (remainder + (steps_before_block + i) * cpi) / cycles_per_tick
    void ticks_before(u32 i) {
        e.ldr(8, 13, kSelf, time_off + 24U);            // steps run() completed before this C++ entry
        e.ldr(4, 14, kSelf, exit_off + 8U);             // + steps of the linked blocks before this one
        e.sub(false, 14, 14, kBudget);                  //   (limit - budget left)
        e.add(true, 13, 13, 14);
        if (i != 0U) {
            if (i < 4096U) e.add_imm(true, 13, 13, i);
            else { e.mov_imm(true, 14, i); e.add(true, 13, 13, 14); }
        }
        e.ldr(8, 14, kSelf, time_off + 8U);             // cycles per instruction
        e.mul(true, 13, 13, 14);
        e.ldr(8, 14, kSelf, time_off);                  // timebase remainder at run() entry
        e.add(true, 13, 13, 14);
        e.ldr(8, 14, kSelf, time_off + 16U);            // cycles per timebase tick
        e.udiv(true, 13, 13, 14);
    }
    // Exit to the guest address in `pc` (blr, bctr): look it up in Jit::dispatch_
    // and jump to the block's linked entry when the entry matches the address and
    // the current context; otherwise return to run(), which finds or compiles the
    // block and fills the entry. The linked entry checks the step budget.
    void exit_dispatch(Reg pc, u32 steps) {
        flush_dirty();
        st(pc, o.pc);
        add_steps(steps);
        e.ubfx(false, 13, pc, 2, 10);                   // index (kDispatchEntries = 1024)
        e.add(true, 14, kSelf, 13, Shift::LSL, 4);      // 16-byte entries
        // the table lies past the translation cache: its offset goes into the base
        if ((dispatch_off & 0xFFFU) != 0U) e.add_imm(true, 14, 14, dispatch_off & 0xFFFU);
        if ((dispatch_off >> 12) != 0U) e.add_imm(true, 14, 14, dispatch_off >> 12, true);
        e.ldr(4, 15, 14, 0);                            // entry EA
        e.cmp(false, 15, pc);
        const auto miss_ea = e.b_cond(Cond::NE);
        e.ldr(4, 15, 14, 4);                            // entry context
        e.ldr(4, 13, kSelf, link_ctx_off);
        e.cmp(false, 15, 13);
        const auto miss_ctx = e.b_cond(Cond::NE);
        e.ldr(8, 15, 14, 8);                            // linked entry of the block
        e.br(15);
        e.bind_here(miss_ea);
        e.bind_here(miss_ctx);
        e.movz(false, 0, 0);
        to_epilogue.push_back(e.b());
    }
    void exit_link(u32 target, u32 steps) {
        flush_dirty();
        add_steps(steps);
        e.ldr(4, T1, kSelf, link_ctx_off);
        const auto site = e.here();
        e.movz(false, T2, 0xFFFFU);
        e.cmp(false, T1, T2);
        const auto ne = e.b_cond(Cond::NE);
        const auto linked = e.b();
        e.bind_here(ne);
        e.bind_here(linked);
        e.adr(T1, -static_cast<s32>((e.here() - site) * 4U));
        e.str(8, T1, kSelf, exit_off + 16U);
        e.mov_imm(false, T0, target);
        st(T0, o.pc);
        e.movz(false, 0, 0);
        to_epilogue.push_back(e.b());
        sites.push_back(static_cast<u32>(site));
    }
    // The guest registers are all in CpuState and none is cached any more (the block
    // ends; code after this point runs after other blocks used the host registers).
    void flush_and_forget() {
        flush_dirty();
        for (unsigned c = 0; c < kCacheCount; ++c) { slot[c] = -1; dirty[c] = false; }
    }
    // bl to `target` (LR already set to pc + 4): with room on the return stack, a host
    // bl to a stub that pushes (pc + 4, host return address) and takes the linked exit
    // to the callee; a matching blr comes back with a host ret to the code after the bl,
    // which takes the linked exit to pc + 4.
    void call_link(u32 target, u32 pc, u32 steps) {
        flush_and_forget();
        e.ldr(8, 13, kSelf, rs_off + 8U);
        e.add_imm(true, 14, jit::SP, 0);
        e.cmp(true, 14, 13);
        const auto full = e.b_cond(Cond::LS);
        const auto call = e.bl();
        exit_link(pc + 4U, 0U);            // back from the callee (its steps are counted)
        cold_begin();
        e.bind_here(call);
        e.mov_imm(false, 13, pc + 4U);
        e.stp_pre(13, 30, jit::SP, -16);
        exit_link(target, steps);
        e.bind_here(full);
        exit_link(target, steps);
        cold_end();
    }
    // blr to the address in `t` (low bits clear): when it is the one on top of the
    // return stack, pop it and return there with a host ret; else the dispatch table.
    void return_link(Reg t, u32 steps) {
        flush_and_forget();
        e.ldr(8, 13, kSelf, rs_off);
        e.add_imm(true, 14, jit::SP, 0);
        e.cmp(true, 14, 13);
        const auto empty = e.b_cond(Cond::HS);
        e.ldp(13, 15, jit::SP, 0);
        e.cmp(false, 13, t);
        const auto other = e.b_cond(Cond::NE);
        e.add_imm(true, jit::SP, jit::SP, 16);
        add_steps(steps);
        e.ret(15);
        e.bind_here(empty);
        e.bind_here(other);
        exit_dispatch(t, steps);
    }
    // Linked entry, right after the prologue (the normal entry jumps over it): the
    // block runs only if its length still fits in JitExit::limit.
    Emitter::Label body_jump = 0, refuse = 0;
    u32 linked_entry = 0, count_word = 0;
    void linked_entry_begin() {
        body_jump = e.b();
        linked_entry = static_cast<u32>(e.here());
        count_word = static_cast<u32>(e.here());
        e.cmp_imm(false, kBudget, 0);      // budget left >= block length (patched at the end)
        refuse = e.b_cond(Cond::LO);
        e.bind_here(body_jump);
    }
    void linked_entry_finish(u32 start_pc, u32 count) {
        Emitter t;
        t.cmp_imm(false, kBudget, count);
        e.words()[count_word] = t.words()[0];
        e.bind_here(refuse);
        e.mov_imm(false, T0, start_pc);
        st(T0, o.pc);
        e.movz(false, 0, 0);
        to_epilogue.push_back(e.b());
    }

    // --- flags --------------------------------------------------------------
    // CR field f (0-7) = 4-bit value in register v
    void set_cr_field_reg(unsigned f, Reg v, bool alloc = false) {
        sinsert(kCR, v, 28U - 4U * f, 4, T4, alloc, kXER);
    }
    // After a CMP of (a, b): field from the condition flags (signed or unsigned) + SO
    void cr_from_flags(unsigned f, bool is_signed) {
        e.movz(false, T2, 4);
        e.movz(false, T3, 8);
        e.csel(false, T2, T3, T2, is_signed ? Cond::LT : Cond::LO);
        e.movz(false, T3, 2);
        e.csel(false, T2, T3, T2, Cond::EQ);
        // integer compares and record forms: nothing merges here, CR and XER may enter the cache
        if (find(kXER) < 0) (void)get(kXER);
        const Reg x = sread(kXER, T3);
        e.orr(false, T2, T2, x, Shift::LSR, 31);
        set_cr_field_reg(f, T2, true);
    }
    void cr0_of(Reg r) {
        e.cmp_imm(false, r, 0);
        cr_from_flags(0, true);
    }
    // XER[CA] = register c (0/1)
    void set_ca_reg(Reg c) { sinsert(kXER, c, 29, 1, T4, false); }
    // XER[OV] = c (0/1); SO |= c
    void set_ov_reg(Reg c) {
        const Reg x = sread(kXER, T4);
        if (x != T4) e.mov(false, T4, x);
        e.bfi(false, T4, c, 30, 1);
        e.orr(false, T4, T4, c, Shift::LSL, 31);
        swrite(kXER, T4);
    }
    void load_ca(Reg r) { const Reg x = sread(kXER, r); e.ubfx(false, r, x, 29, 1); }

    // value of a 32-bit constant in a temporary
    Reg imm(Reg t, u32 v) {
        if (v == 0U) return ZR;
        e.mov_imm(false, t, v);
        return t;
    }

    // --- helper call ---------------------------------------------------------
    void call(const void* fn) {
        e.mov(true, 0, kSelf);
        e.mov_imm(true, 16, reinterpret_cast<u64>(fn));
        e.blr(16);
    }

    // --- prologue / epilogue --------------------------------------------------
    void prologue() {
        e.stp_pre(29, 30, jit::SP, -96);
        e.stp(19, 20, jit::SP, 16);
        e.stp(21, 22, jit::SP, 32);
        e.stp(23, 24, jit::SP, 48);
        e.stp(25, 26, jit::SP, 64);
        e.stp(27, 28, jit::SP, 80);
        e.mov(true, kState, 0);
        e.ldr(4, kBudget, 1, 8);           // JitExit::limit (steps start at 0)
        e.mov(true, kSelf, 2);
        e.ldr(8, kFastmemBase, kSelf, fastmem_off);
        e.add_imm(true, 13, jit::SP, 0);   // the return stack starts empty here
        e.str(8, 13, kSelf, rs_off);
        e.sub_imm(true, 13, 13, kReturnStackBytes);
        e.str(8, 13, kSelf, rs_off + 8U);
    }
    void epilogue() {
        const auto at = e.here();
        for (auto l : to_epilogue) e.bind(l, at);
        e.ldr(4, 15, kSelf, exit_off + 8U);   // JitExit::steps = limit - budget left
        e.sub(false, 15, 15, kBudget);
        e.str(4, 15, kSelf, exit_off);
        e.ldr(8, 13, kSelf, rs_off);       // drop what is left on the return stack
        e.add_imm(true, jit::SP, 13, 0);
        e.ldp(19, 20, jit::SP, 16);
        e.ldp(21, 22, jit::SP, 32);
        e.ldp(23, 24, jit::SP, 48);
        e.ldp(25, 26, jit::SP, 64);
        e.ldp(27, 28, jit::SP, 80);
        e.ldp_post(29, 30, jit::SP, 96);
        e.ret();
    }

    // Translates instruction `ins` at `pc` (index `i` in the block). Returns false
    // when the instruction is not handled (nothing emitted). Sets `ends` when the
    // instruction leaves the block itself (branches).
    Reg value_reg_ = ZR; // store value, fetched by the caller of load_store
    bool native_fp = false; // host FPCR is the default (round to nearest, no flush to zero, no default NaN)
    bool fast_fp = false;   // Jit::set_fast_fp
    void fp_fast(fpu::Op op, bool single, u8 va, u8 vb, u8 vc, u8 out);
    u32 tlb_off = 0, salt_off = 0, epoch_off = 0; // offsets from x21 (Jit*) of tlb_ and bus_write_epoch_
    bool fastmem = false;           // Jit::set_fastmem: integer loads through Jit::fastmem_base_
    bool fast_stores = false;       // integer stores through the view too (store_map_base_ says where)
    std::array<u32, 8> gqr_now{};   // the GQRs when the block is compiled (psq_integer_fast)
    // stfs/stfd... through the view (8e15950): off again, as before the "green screen"
    // version, while the colour noise since that version is not explained
    bool fast_fp_stores = false;
    u32 fastmem_off = 0;            // offset from x21 of fastmem_base_
    u32 store_map_off = 0, stamps_off = 0; // offsets from x21 of store_map_base_ and page_stamps_
    std::vector<std::pair<u32, u32>> fm_sites; // (fastmem load, its slow path) word indices

    // Cold code (slow paths: translation-cache probes after a fastmem fault, bus
    // helpers, interpreter calls): marked between cold_begin() (right after the
    // unconditional branch that skips it) and cold_end() (right before that branch's
    // target is bound). relayout() moves every such region after the epilogue, so the
    // code that runs is contiguous in the instruction cache (a load was 4 words to run
    // among ~40). Nested marks belong to the outer region.
    struct ColdRegion { u32 begin, end, owner; }; // owner: index of the guest instruction
    std::vector<ColdRegion> cold;
    unsigned cold_depth = 0;
    u32 cold_start = 0;
    void cold_begin() { if (cold_depth++ == 0U) cold_start = static_cast<u32>(e.here()); }
    void cold_end() {
        if (cold_depth == 0U) return;
        if (--cold_depth == 0U && e.here() > cold_start)
            cold.push_back({cold_start, static_cast<u32>(e.here()), insn_words.empty() ? 0U : static_cast<u32>(insn_words.size() - 1U)});
    }
    bool relayout();
    // Conditional branches with a constant target that is not a loop back into this
    // block: the taken path leaves (a linkable side exit) and the block goes on with
    // the next instruction, so a not-taken bc costs a test instead of a block exit and
    // a block entry (RE0: bc, bclr, b and block entries were ~37 % of translated code).
    u32 block_pc = 0;
    bool continue_after_bc = true;
    // A forward b (or bl) to the same page: the block goes on at its target instead of
    // ending (one block entry and one link less; RE0: b ~10 %, block entries ~15 %).
    bool follow_branches = true;
    u32 redirect = 0; // set by branch(): the next instruction is there, not at pc + 4
    // Calls to small leaf functions compiled into the caller (Jit::leaf_callee): a bl
    // sets LR and goes on at the callee; its blr (LR still pc + 4: the callee does not
    // write LR) goes on at the instruction after the bl. RE0 spends ~25 % of its time
    // in OSDisableInterrupts / OSRestoreInterrupts and similar, each call a block exit
    // with every register stored, the callee's block, and a return into a new block.
    std::function<bool(u32, u32&)> leaf_callee;
    u32 inline_ret = 0;      // inside an inlined callee: the caller's pc + 4
    u32 inline_target = 0, inline_pa = 0, inline_end = 0; // inline_end: address of the callee's blr
    u32 inlined_calls = 0;
    bool side_exit(Emitter::Label not_taken, u32 pc, u32 target, u32 i, bool& ends) {
        if (!continue_after_bc || (target >= block_pc && target <= pc)) return false; // loops keep ending here
        const auto s0 = slot; const auto d0 = dirty; const auto u0 = last_use; const u32 c0 = clock;
        exit_link(target, i + 1U);
        slot = s0; dirty = d0; last_use = u0; clock = c0;
        e.bind_here(not_taken);
        ends = false;
        return true;
    }
    std::vector<u32> insn_words; // word where each guest instruction's code starts (profile)
    std::vector<std::pair<u32, u32>> cold_owners; // (first word of a moved region, its instruction)
    u32 hot_words = 0;           // words before the cold regions (relayout), else all
    u64 ext_line_addr = 0;          // address of Cpu::external_line_ (bool), read after mtmsr
    // Translation-cache probe for the EA in w1: on a hit x14 = host base of the page
    // (and x15 = its write stamp pointer for stores); otherwise branch to `miss`.
    void tlb_probe(unsigned size, bool write, std::vector<Emitter::Label>& miss);
    // fastmem stores (fast_stores): [x1, x1 + size) on a RAM page with no translated code
    // inside one page, else a branch to `fail`; x13 = the physical page for the stamp
    void fast_store_check(unsigned size, std::vector<Emitter::Label>& fail);
    void fast_store_stamp(); // ++epoch, stamp of page x13 = epoch (x14, x15)
    void psq_float_store_value(unsigned fs, unsigned w);
    void psq_integer_fast(u32 ins, unsigned fs, unsigned gq, bool indexed, Reg base, Reg index, bool store, unsigned w,
                          bool update, unsigned ra, std::vector<Emitter::Label>& generic, Emitter::Label& done);
    void psq_integer_element(unsigned fs, unsigned k, unsigned type, unsigned esize);
    void psq_integer_loads(unsigned fs, unsigned type, unsigned esize, unsigned count, unsigned w, std::vector<std::size_t>* fault_sites);
    bool insn(u32 ins, u32 pc, u32 i, bool& ends);
    bool load_store(u32 ins, u32 pc, u32 i, unsigned size, bool load, bool update, bool sign, bool reverse,
                    unsigned rt, unsigned ra, Reg ea_reg_or_zr, s32 disp, Reg rb_reg);
    bool op31(u32 ins, u32 pc, u32 i, bool& ends);

    // In-place execution by the interpreter's implementation (see helper_exec).
    // `clean`: the register cache is written back and marked clean (otherwise
    // dirty registers are stored but stay dirty, for code that merges with a
    // path that did not store them).
    void interp_call(u32 ins, u32 pc, u32 i, bool generic, bool update, unsigned ureg, bool clean,
                     bool keeps_fp_guards = false);

    // Floating point preconditions checked once per block (until an interpreter call
    // that may change them): MSR[FP], HID2[PSE] and [LSQE], and FPSCR with no enabled
    // exception and round to nearest. A failed check leaves the block for the
    // interpreter at that instruction, so the instructions after it rely on the check
    // instead of repeating it (Dolphin checks MSR[FP] once per block too).
    bool g_fp = false, g_pse = false, g_lsqe = false, g_fpscr = false;
    void fp_guards_reset() { g_fp = g_pse = g_lsqe = g_fpscr = false; }
    void fp_guard(u32 pc, u32 i, bool pse, bool lsqe, bool fpscr);

    // --- native floating point (see fp_native) -------------------------------
    std::vector<Emitter::Label> to_slow; // branches to the instruction's interpreter call
    void slow_if(Cond c) { to_slow.push_back(e.b_cond(c)); }
    u32 fpr_off(unsigned f, unsigned ps) const { return o.fpr + 16U * f + 8U * ps; }
    void exp_range(Reg bits, unsigned lo, unsigned hi, bool allow_zero);
    void fp_slot(fpu::Op op, bool single, u8 va, u8 vb, u8 vc, u8 out);
    void fp_commit(bool rc);
    void cr1_from_fpscr();
    bool fp_native(u32 ins, u32 pc, u32 i);
    bool fp_mem(u32 ins, u32 pc, u32 i);
    bool fp_psq(u32 ins, u32 pc, u32 i);
    bool multiple(u32 ins, u32 pc, u32 i);
    bool dcbz(u32 ins, u32 pc, u32 i);
    void psq_integer(u32 ins, unsigned fs, unsigned update_ra, bool indexed, Reg base, Reg index, bool store, unsigned w,
                     std::vector<Emitter::Label>& done);
    void single_to_double(Reg src, Reg dst, Reg t1, Reg t2);
    void double_to_single(Reg src, Reg dst);
    bool branch(u32 ins, u32 pc, u32 i, unsigned kind, bool& ends);
};

namespace {
constexpr unsigned F_RT(u32 i) { return (i >> 21) & 31U; }
constexpr unsigned F_RA(u32 i) { return (i >> 16) & 31U; }
constexpr unsigned F_RB(u32 i) { return (i >> 11) & 31U; }
constexpr s32 F_SIMM(u32 i) { return static_cast<s32>(static_cast<s16>(i & 0xFFFFU)); }
constexpr u32 F_UIMM(u32 i) { return i & 0xFFFFU; }
constexpr bool F_RC(u32 i) { return (i & 1U) != 0U; }
} // namespace

// Floating-point and paired-single instructions: executed inside the block by the
// interpreter's own implementation (Jit::helper_exec), so FPSCR, NaN and rounding
// behaviour are the reference ones. dcbz_l (opcode 4) is not part of this class.
bool fp_class(u32 ins, bool& update, unsigned& update_reg) {
    const unsigned op = ins >> 26, ra = (ins >> 16) & 31U;
    update = false;
    update_reg = ra;
    if (op >= 48U && op <= 55U) { update = (op & 1U) != 0U; return true; }
    if (op == 56U || op == 57U || op == 60U || op == 61U) { update = op == 57U || op == 61U; return true; }
    if (op == 59U || op == 63U) return true;
    if (op == 4U) {
        const unsigned xo10 = (ins >> 1) & 0x3FFU, xo6 = (ins >> 1) & 0x3FU;
        if (xo10 == 1014U) return false;
        update = xo6 == 38U || xo6 == 39U;
        return true;
    }
    if (op == 31U) {
        const unsigned xo = (ins >> 1) & 0x3FFU;
        switch (xo) {
        case 535: case 599: case 663: case 727: case 983: return true;
        case 567: case 631: case 695: case 759: update = true; return true;
        default: return false;
        }
    }
    return false;
}

// Other instructions the block runs through the interpreter's implementation, in place:
// multiple/string loads and stores, reservations, cache-block operations, barriers,
// traps. None of them reads the time base or changes MSR or the MMU.
// They may write any GPR, so the register cache is dropped after them.
// mfspr of an SPR that holds plain state. Not the time base, DEC or the
// performance counters: the System advances them only between run() calls, so
// read inside run() they would lag behind the instructions run so far.
bool plain_spr_read(u32 ins) {
    const unsigned n = ((ins >> 16) & 0x1FU) | (((ins >> 11) & 0x1FU) << 5);
    switch (n) {
    case 18: case 19: case 25: case 26: case 27:            // DSISR DAR SDR1 SRR0 SRR1
    case 272: case 273: case 274: case 275:                 // SPRG0-3
    case 282: case 287:                                     // EAR PVR
    case 912: case 913: case 914: case 915: case 916: case 917: case 918: case 919: // GQR0-7
    case 920: case 1008: case 1009: case 1011: case 1017:   // HID2 HID0 HID1 HID4 L2CR
        return true;
    default:
        return n >= 528U && n <= 543U;                      // IBAT/DBAT 0-3
    }
}

bool interp_class(u32 ins) {
    const unsigned op = ins >> 26;
    if (op == 46U || op == 47U || op == 3U) return true; // lmw, stmw, twi
    if (op == 19U && ((ins >> 1) & 0x3FFU) == 150U) return true; // isync
    if (op != 31U) return false;
    switch ((ins >> 1) & 0x3FFU) {
    case 20: case 150:                       // lwarx, stwcx.
    case 1014: case 982: case 278: case 246: // dcbz icbi dcbt dcbtst (dcbf, dcbst, dcbi: see op31)
    case 598: case 854:                      // sync, eieio
    case 4:                                  // tw
    case 533: case 597: case 661: case 725:  // lswx lswi stswx stswi
        return true;

    default:
        return false;
    }
}

// Data bytes an interp_class instruction may touch (as the interpreter computes them).
bool interp_memory_operand(u32 ins, const CpuState& s, u32& ea, u32& size, bool& store) {
    const unsigned op = ins >> 26, rt = (ins >> 21) & 31U, ra = (ins >> 16) & 31U, rb = (ins >> 11) & 31U;
    const u32 base = ra == 0U ? 0U : s.gpr[ra];
    if (op == 46U || op == 47U) {
        ea = base + static_cast<u32>(static_cast<s32>(static_cast<s16>(ins & 0xFFFFU)));
        size = (32U - rt) * 4U;
        store = op == 47U;
        return true;
    }
    if (op != 31U) return false;
    const unsigned xo = (ins >> 1) & 0x3FFU;
    switch (xo) {
    case 20: case 150: ea = base + s.gpr[rb]; size = 4; store = xo == 150U; return true;
    case 1014: ea = (base + s.gpr[rb]) & ~31U; size = 32; store = true; return true;
    case 597: case 725: ea = base; size = rb == 0U ? 32U : rb; store = xo == 725U; return true;
    case 533: case 661:
        ea = base + s.gpr[rb]; size = s.xer & XER_BYTE_COUNT; store = xo == 661U;
        return size != 0U;
    default: return false;
    }
}

// For FP/paired-single memory instructions: effective address, a size covering every
// byte the access can touch, and the direction. False for non-memory instructions.
bool fp_memory_operand(u32 ins, const CpuState& s, u32& ea, u32& size, bool& store) {
    const unsigned op = ins >> 26, ra = (ins >> 16) & 31U, rb = (ins >> 11) & 31U;
    const u32 base = ra == 0U ? 0U : s.gpr[ra];
    if (op >= 48U && op <= 55U) {
        ea = base + static_cast<u32>(static_cast<s32>(static_cast<s16>(ins & 0xFFFFU)));
        size = (op == 50U || op == 51U || op == 54U || op == 55U) ? 8U : 4U;
        store = op >= 52U;
        return true;
    }
    auto psq_size = [&](unsigned i, bool st, unsigned w) {
        const u32 gqr = s.gqr[i];
        const unsigned type = st ? (gqr & 7U) : ((gqr >> 16) & 7U);
        const unsigned el = type == 0U ? 4U : (type == 4U || type == 6U) ? 1U : (type == 5U || type == 7U) ? 2U : 4U;
        return el * (w != 0U ? 1U : 2U);
    };
    if (op == 56U || op == 57U || op == 60U || op == 61U) {
        const u32 d = ins & 0xFFFU;
        ea = base + ((d & 0x800U) != 0U ? (d | 0xFFFFF000U) : d);
        store = op >= 60U;
        size = psq_size((ins >> 12) & 7U, store, (ins >> 15) & 1U);
        return true;
    }
    if (op == 4U) {
        const unsigned xo6 = (ins >> 1) & 0x3FU;
        if (xo6 != 6U && xo6 != 7U && xo6 != 38U && xo6 != 39U) return false;
        ea = base + s.gpr[rb];
        store = xo6 == 7U || xo6 == 39U;
        size = psq_size((ins >> 7) & 7U, store, (ins >> 10) & 1U);
        return true;
    }
    if (op == 31U) {
        const unsigned xo = (ins >> 1) & 0x3FFU;
        if (xo != 535U && xo != 567U && xo != 599U && xo != 631U && xo != 663U && xo != 695U && xo != 727U && xo != 759U && xo != 983U)
            return false;
        ea = base + s.gpr[rb];
        size = (xo == 599U || xo == 631U || xo == 727U || xo == 759U) ? 8U : 4U;
        store = xo >= 663U;
        return true;
    }
    return false;
}

// Kind codes returned in w0: 0 = continue at state.pc, 1 = interpret the instruction at state.pc,
// 2 = continue at state.pc after re-checking the run() entry conditions (MSR changed).
static constexpr u32 kExitNormal = 0, kExitFallback = 1, kExitRecheck = 2;

void Jit::Compiler::tlb_probe(unsigned size, bool write, std::vector<Emitter::Label>& miss) {
    // entry index: page bits 0-9 xor 10-19 (Jit::tlb_index), so pages 4 MiB apart (a
    // buffer at 0x80400000 and the locked cache at 0xE0000000) do not evict each other
    e.lsr_imm(false, 13, 1, 22);
    e.eor(false, 13, 13, 1, Shift::LSR, 12);
    e.and_imm(false, 13, 13, kTlbEntries - 1U);
    e.add(true, 14, kSelf, 13, Shift::LSL, 5);      // 32-byte entries
    e.ldr(4, 15, 14, tlb_off + (write ? 4U : 0U));  // tag
    e.and_imm(false, 13, 1, 0xFFFFF000ULL);
    e.eor(false, 15, 15, 13);                        // tag ^ page: the context's salt on a hit
    e.ldr(4, 13, kSelf, salt_off);
    e.cmp(false, 15, 13);
    miss.push_back(e.b_cond(Cond::NE));
    if (size > 1U) {                                // the access stays inside the page
        e.and_imm(false, 13, 1, 0xFFFULL);
        e.cmp_imm(false, 13, 0x1000U - size);
        miss.push_back(e.b_cond(Cond::HI));
    }
    if (write) e.ldr(8, 15, 14, tlb_off + 16U);     // write stamp pointer
    e.ldr(8, 14, 14, tlb_off + 8U);                 // host base
}

void Jit::Compiler::fast_store_check(unsigned size, std::vector<Emitter::Label>& fail) {
    e.ubfx(false, 13, 1, 12, 17);                   // physical page (bits 12-28)
    e.ldr(8, 14, kSelf, store_map_off);
    e.ldr_reg(1, 14, 14, 13);
    fail.push_back(e.cbnz(false, 14));
    if (size > 1U) {
        e.and_imm(false, 15, 1, 0xFFF);
        e.cmp_imm(false, 15, 4096U - size);
        fail.push_back(e.b_cond(Cond::HI));
    }
}

// The page's stamp is epoch + 1, past any epoch taken before the store, without
// storing the epoch: no chain through memory from one store to the next (each store's
// load of the epoch waited for the previous store's write of it). Snapshots take the
// epoch with Bus::take_write_epoch, which moves it past the stamps already made.
void Jit::Compiler::fast_store_stamp() {
    e.ldr(8, 14, kSelf, epoch_off);
    e.ldr(8, 15, 14, 0);
    e.add_imm(true, 15, 15, 1);
    e.ldr(8, 14, kSelf, stamps_off);
    e.str_reg_scaled(8, 15, 14, 13);
}

bool Jit::Compiler::load_store(u32 ins, u32 pc, u32 i, unsigned size, bool load, bool update, bool sign, bool reverse,
                               unsigned rt, unsigned ra, Reg base, s32 disp, Reg rb_reg) {
    (void)ins;
    // The caller fetched every guest operand (base, index and, for stores, the value
    // in `value_reg_`) so no cache eviction can happen between here and the end.
    auto ea_into = [&](Reg d) {
        if (rb_reg != 255U) e.add(false, d, base, rb_reg);          // shifted-register ADD: 31 = ZR
        else if (base == ZR) e.mov_imm(false, d, static_cast<u32>(disp)); // ADD (immediate) would read SP
        else if (disp >= 0 && disp < 4096) e.add_imm(false, d, base, static_cast<u32>(disp));
        else if (disp < 0 && disp > -4096) e.sub_imm(false, d, base, static_cast<u32>(-disp));
        // scratch T2: T0 holds the loaded value when the EA is recomputed for an update
        else { e.mov_imm(false, T2, static_cast<u32>(disp)); e.add(false, d, base, T2); }
    };
    ea_into(1);
    std::vector<Emitter::Label> miss;
    if (load) {
        // the value goes straight into rt's cache register (not with the update forms:
        // the EA is recomputed from rA/rB afterwards, and rB may be rt)
        const Reg d = update ? T0 : def_late(rt, ra);
        std::size_t fm_site = 0;
        Emitter::Label after_load = 0;
        if (fastmem) {
            // fastmem: one load from the view of the address space; a fault there goes
            // to the translation-cache path below (once, or for good: jit_fastmem.cpp)
            fm_site = fm_sites.size();
            fm_sites.push_back({static_cast<u32>(e.here()), 0U});
            e.ldr_reg(size, d, kFastmemBase, 1);
            after_load = e.here();
        } else {
            // fast path: RAM through the translation cache (guest memory is big-endian)
            tlb_probe(size, false, miss);
            e.ldr_reg(size, d, 14, 1);
        }
        if (!reverse) {
            if (size == 4U) e.rev(false, d, d);
            else if (size == 2U) e.rev16(false, d, d);
            if (sign) e.sxth(false, d, d);
        }
        const auto join = e.b();
        cold_begin();
        if (fastmem) {
            // where a faulting fastmem load goes: the translation-cache probe, as
            // without fastmem (MMIO and the rest miss there and reach the bus below)
            fm_sites[fm_site].second = static_cast<u32>(e.here());
            tlb_probe(size, false, miss);
            e.ldr_reg(size, d, 14, 1);
            e.b_to(after_load);
        }
        for (auto l : miss) e.bind_here(l);
        e.movz(false, 2, static_cast<u16>(size));
        exit_ptr(3);
        call(reinterpret_cast<const void*>(&Jit::helper_load));
        const auto ok = e.cbnz(false, 0);
        exit_const(pc, i, kExitFallback);
        e.bind_here(ok);
        e.ldr(4, d, kSelf, exit_off + 4U);
        if (reverse) {
            if (size == 4U) e.rev(false, d, d);
            else { e.rev16(false, d, d); e.uxth(d, d); }
        } else if (sign) {
            e.sxth(false, d, d);
        }
        cold_end();
        e.bind_here(join);
        if (update) {
            ea_into(T1);
            e.mov(false, def(ra, rt), T1);
            e.mov(false, def(rt, ra), T0);
        } else {
            mark_written(rt);
        }
    } else {
        const Reg v = value_reg_;
        // fastmem store: a RAM page with no translated code (one byte of
        // store_map_base_ per physical page, EA & 0x1FFFFFFF in both views) is written
        // through the view and its write stamp set; anything else, and a fault in the
        // view, takes the translation-cache path below
        Emitter::Label fast_done = 0;
        bool have_fast = false;
        std::size_t fm_site = 0;
        std::vector<Emitter::Label> to_probe;
        if (fast_stores) {
            have_fast = true;
            e.ubfx(false, 13, 1, 12, 17);                   // physical page (bits 12-28)
            e.ldr(8, 14, kSelf, store_map_off);
            e.ldr_reg(1, 14, 14, 13);
            to_probe.push_back(e.cbnz(false, 14));
            if (size > 1U) { // a store across a page boundary stamps (and checks) two pages
                e.and_imm(false, 15, 1, 0xFFF);
                e.cmp_imm(false, 15, 4096U - size);
                to_probe.push_back(e.b_cond(Cond::HI));
            }
            if (!reverse && size == 4U) e.rev(false, 3, v);
            else if (!reverse && size == 2U) e.rev16(false, 3, v);
            else e.mov(false, 3, v);              // byte, or byte-reversed forms: as stored on the host
            fm_site = fm_sites.size();
            fm_sites.push_back({static_cast<u32>(e.here()), 0U});
            e.str_reg(size, 3, kFastmemBase, 1);
            e.ldr(8, 14, kSelf, epoch_off);                 // stamp of the page = epoch + 1 (fast_store_stamp)
            e.ldr(8, 15, 14, 0);
            e.add_imm(true, 15, 15, 1);
            e.ldr(8, 14, kSelf, stamps_off);
            e.str_reg_scaled(8, 15, 14, 13);
            if (update) e.movz(false, 0, 1);
            fast_done = e.b();
            cold_begin();
            fm_sites[fm_site].second = static_cast<u32>(e.here());
            for (auto l : to_probe) e.bind_here(l);
        }
        tlb_probe(size, true, miss);
        if (!reverse && size == 4U) e.rev(false, 3, v);
        else if (!reverse && size == 2U) e.rev16(false, 3, v);
        else e.mov(false, 3, v);
        e.str_reg(size, 3, 14, 1);
        // the bus's write stamps (texture cache): page stamp = epoch + 1 (see fast_store_stamp)
        e.ldr(8, 13, kSelf, epoch_off);
        e.ldr(8, 14, 13, 0);
        e.add_imm(true, 14, 14, 1);
        const auto untracked = e.cbz(true, 15);
        e.str(8, 14, 15, 0);
        e.bind_here(untracked);
        e.movz(false, 0, 1); // "stored, code untouched" (a write entry never maps a code page)
        const auto join = e.b();
        for (auto l : miss) e.bind_here(l);
        e.movz(false, 2, static_cast<u16>(size));
        if (reverse) {
            if (size == 4U) e.rev(false, 3, v);
            else { e.rev16(false, 3, v); e.uxth(3, 3); }
        } else {
            e.mov(false, 3, v);
        }
        e.mov_imm(false, 4, pc);
        call(reinterpret_cast<const void*>(&Jit::helper_store));
        const auto ok = e.cbnz(false, 0);
        exit_const(pc, i, kExitFallback);
        e.bind_here(ok);
        e.bind_here(join);
        if (have_fast && update) { cold_end(); e.bind_here(fast_done); } // with w0 = 1
        if (update) { ea_into(T1); e.mov(false, def(ra), T1); }
        // w0 == 2: the store hit this block's own code -> stop right after it
        e.cmp_imm(false, 0, 2);
        const auto same = e.b_cond(Cond::NE);
        exit_const(pc + 4U, i + 1U, kExitNormal);
        e.bind_here(same);
        if (have_fast && !update) { cold_end(); e.bind_here(fast_done); }
    }
    return true;
}

bool Jit::Compiler::branch(u32 ins, u32 pc, u32 i, unsigned kind, bool& ends) {
    // kind: 0 = bc, 1 = bclr, 2 = bcctr, 3 = b
    ends = true;
    const bool lk = (ins & 1U) != 0U;
    if (kind == 3U) {
        const s32 li = static_cast<s32>((ins & 0x03FFFFFCU) << 6) >> 6;
        const u32 target = (ins & 2U) != 0U ? static_cast<u32>(li) : pc + static_cast<u32>(li);
        if (lk) { e.mov_imm(false, T0, pc + 4U); st(T0, o.lr); }
        // a call to a small leaf function: compiled here (before following a forward bl
        // in the page, which would leave at the callee's blr)
        u32 tpa = 0;
        if (lk && inline_ret == 0U && leaf_callee && i + 2U < kMaxBlock && leaf_callee(target, tpa)) {
            inline_ret = pc + 4U;
            inline_target = target;
            inline_pa = tpa;
            ++inlined_calls;
            redirect = target;
            ends = false;
            return true;
        }
        if (inline_ret != 0U && !lk) { // inside an inlined callee: up to its blr, else leave
            if (follow_branches && target > pc && target <= inline_end && i + 1U < kMaxBlock) {
                redirect = target;
                ends = false;
                return true;
            }
            exit_link(target, i + 1U);
            return true;
        }
        if (follow_branches && target > pc && (target >> 12) == (block_pc >> 12) && i + 1U < kMaxBlock) {
            redirect = target; // forward only: no loop is ever unrolled into one block
            ends = false;
            return true;
        }
        if (lk && return_stack) call_link(target, pc, i + 1U);
        else exit_link(target, i + 1U);
        return true;
    }
    const unsigned bo = F_RT(ins), bi = F_RA(ins);
    // the blr that ends an inlined callee: LR is the caller's pc + 4 (set by the bl,
    // not written since); nothing to emit, the caller goes on
    if (kind == 1U && ins == 0x4E800020U && inline_ret != 0U) {
        redirect = inline_ret;
        inline_ret = 0;
        ends = false;
        return true;
    }
    if (kind == 2U && (bo & 4U) == 0U) return false; // invalid form: interpreter
    // target into T1 (captured before LR/CTR are written)
    if (kind != 0U) {
        ld(T1, kind == 1U ? o.lr : o.ctr);
        e.and_imm(false, T1, T1, 0xFFFFFFFCU);
    }
    if (kind == 1U && (bo & 0x14U) == 0x14U && !lk && return_stack) { // blr
        return_link(T1, i + 1U);
        return true;
    }
    // bc on one CR bit, CTR untouched, constant target: a test of the bit in the cached
    // CR register (no condition built in a register)
    if (kind == 0U && (bo & 4U) != 0U && (bo & 16U) == 0U) {
        if (lk) { e.mov_imm(false, T3, pc + 4U); st(T3, o.lr); }
        const Reg cr = sread(kCR, T3);
        const s32 disp = F_SIMM(ins & 0xFFFCU);
        const auto not_taken = (bo & 8U) != 0U ? e.tbz(cr, 31U - bi) : e.tbnz(cr, 31U - bi);
        const u32 target = (ins & 2U) != 0U ? static_cast<u32>(disp) : pc + static_cast<u32>(disp);
        if (side_exit(not_taken, pc, target, i, ends)) return true;
        exit_link(target, i + 1U);
        e.bind_here(not_taken);
        exit_link(pc + 4U, i + 1U);
        return true;
    }
    // condition into T2 (1 = taken)
    e.movz(false, T2, 1);
    if ((bo & 4U) == 0U) {
        ld(T3, o.ctr);
        e.sub_imm(false, T3, T3, 1);
        st(T3, o.ctr);
        e.cmp_imm(false, T3, 0);
        // ctr_ok = (ctr != 0) != BO[1]
        e.cset(false, T3, (bo & 2U) != 0U ? Cond::EQ : Cond::NE);
        e.and_(false, T2, T2, T3);
    }
    if ((bo & 16U) == 0U) {
        const Reg cr = sread(kCR, T3);
        e.ubfx(false, T3, cr, 31U - bi, 1);
        if ((bo & 8U) == 0U) e.eor_imm(false, T3, T3, 1);
        e.and_(false, T2, T2, T3);
    }
    if (lk) { e.mov_imm(false, T3, pc + 4U); st(T3, o.lr); }
    if (kind == 0U) { // constant target: two linkable exits
        const s32 disp = F_SIMM(ins & 0xFFFCU);
        const auto not_taken = e.cbz(false, T2);
        const u32 target = (ins & 2U) != 0U ? static_cast<u32>(disp) : pc + static_cast<u32>(disp);
        if (side_exit(not_taken, pc, target, i, ends)) return true;
        exit_link(target, i + 1U);
        e.bind_here(not_taken);
        exit_link(pc + 4U, i + 1U);
        return true;
    }
    e.mov_imm(false, T3, pc + 4U);
    e.cmp_imm(false, T2, 0);
    e.csel(false, T1, T1, T3, Cond::NE);
    exit_dispatch(T1, i + 1U);
    return true;
}

bool Jit::Compiler::op31(u32 ins, u32 pc, u32 i, bool& ends) {
    (void)ends;
    const unsigned rt = F_RT(ins), ra = F_RA(ins), rb = F_RB(ins);
    const unsigned xo10 = (ins >> 1) & 0x3FFU, xo9 = (ins >> 1) & 0x1FFU;
    const bool rc = F_RC(ins), oe = (ins & 0x400U) != 0U;
    auto ls = [&](unsigned size, bool load, bool update, bool sign, bool reverse) {
        if (update && ra == 0U) return false;
        if (update && load && ra == rt) return false;
        const Reg base = get0(ra, rb, rt);
        const Reg rbr = get(rb, ra, rt);
        if (!load) value_reg_ = get(rt, ra, rb); // stores read r0 itself, never zero
        return load_store(ins, pc, i, size, load, update, sign, reverse, rt, ra, base, 0, rbr);
    };
    switch (xo10) {
    case 54: case 86: case 470: { // dcbst / dcbf / dcbi
        // No data cache is modelled (as Dolphin's JIT, which only checks the block cache
        // here): all three only need a translation of the line (dcbi as a store, in
        // supervisor state). A translation-cache hit proves it; anything else (MMIO,
        // no translation, locked cache, problem state) runs the interpreter's
        // implementation, which raises the DSI or program exception where it applies.
        std::vector<Emitter::Label> slow;
        if (xo10 == 470U) { ld(T0, o.msr); slow.push_back(e.tbnz(T0, 14)); }
        const Reg a = get0(ra, rb), b = get(rb, ra);
        e.add(false, 1, a, b);
        tlb_probe(1, xo10 == 470U, slow);
        const auto done = e.b();
        cold_begin();
        for (auto l : slow) e.bind_here(l);
        interp_call(ins, pc, i, false, false, 0, false);
        cold_end();
        e.bind_here(done);
        return true;
    }
    case 23: return ls(4, true, false, false, false);   // lwzx
    case 55: return ls(4, true, true, false, false);    // lwzux
    case 87: return ls(1, true, false, false, false);   // lbzx
    case 119: return ls(1, true, true, false, false);   // lbzux
    case 279: return ls(2, true, false, false, false);  // lhzx
    case 311: return ls(2, true, true, false, false);   // lhzux
    case 343: return ls(2, true, false, true, false);   // lhax
    case 375: return ls(2, true, true, true, false);    // lhaux
    case 151: return ls(4, false, false, false, false); // stwx
    case 183: return ls(4, false, true, false, false);  // stwux
    case 215: return ls(1, false, false, false, false); // stbx
    case 247: return ls(1, false, true, false, false);  // stbux
    case 407: return ls(2, false, false, false, false); // sthx
    case 439: return ls(2, false, true, false, false);  // sthux
    case 534: return ls(4, true, false, false, true);   // lwbrx
    case 790: return ls(2, true, false, false, true);   // lhbrx
    case 662: return ls(4, false, false, false, true);  // stwbrx
    case 918: return ls(2, false, false, false, true);  // sthbrx
    case 0: case 32: { // cmp / cmpl
        if ((ins & (1U << 21)) != 0U) return false; // L = 1
        const Reg a = get(ra, rb), b = get(rb, ra);
        e.cmp(false, a, b);
        cr_from_flags(rt >> 2, xo10 == 0U);
        return true;
    }
    case 19: { // mfcr
        const Reg cr = sread(kCR, T0);
        if (cr != T0) e.mov(false, T0, cr);
        e.mov(false, def(rt), T0);
        return true;
    }
    case 144: { // mtcrf
        const u32 fxm = (ins >> 12) & 0xFFU;
        u32 mask = 0;
        for (unsigned k = 0; k < 8U; ++k) if ((fxm & (0x80U >> k)) != 0U) mask |= 0xF0000000U >> (k * 4U);
        const Reg s = get(rt);
        const Reg cr = sread(kCR, T0);
        if (cr != T0) e.mov(false, T0, cr);
        if (mask == 0xFFFFFFFFU) { e.mov(false, T0, s); }
        else if (mask != 0U) {
            e.mov_imm(false, T1, mask);
            e.bic(false, T0, T0, T1);
            e.and_(false, T2, s, T1);
            e.orr(false, T0, T0, T2);
        }
        swrite(kCR, T0);
        return true;
    }
    case 83: { // mfmsr (Dolphin JitArm64::mfmsr): a load of MSR; privileged, so in
               // problem state the block leaves and the interpreter raises the exception
        ld(T0, o.msr);
        const auto supervisor = e.tbz(T0, 14); // MSR[PR]
        exit_const(pc, i, kExitFallback);
        e.bind_here(supervisor);
        e.mov(false, def(rt), T0);
        return true;
    }
    case 146: { // mtmsr (Dolphin JitArm64::mtmsr, then its check for pending exceptions):
                // natively when only MSR[EE] changes (the SDK's OSDisableInterrupts /
                // OSRestoreInterrupts); any other change, or problem state, goes to the
                // interpreter outside the block. When EE turns on while the external line
                // or a decrementer interrupt is pending, the block leaves for run().
        ld(T0, o.msr);
        const auto supervisor = e.tbz(T0, 14);
        exit_const(pc, i, kExitFallback);
        e.bind_here(supervisor);
        const Reg s = get(rt);
        e.eor(false, T1, T0, s);
        e.mov_imm(false, T2, ~MSR_EE);
        e.and_(false, T1, T1, T2);
        const auto only_ee = e.cbz(false, T1);
        exit_const(pc, i, kExitFallback);
        e.bind_here(only_ee);
        st(s, o.msr);
        const auto ee_off = e.tbz(s, 15); // MSR[EE]
        e.mov_imm(true, T3, ext_line_addr);
        e.ldr(1, T3, T3, 0);
        e.ldr(1, T4, kState, o.dec_pending);
        e.orr(false, T3, T3, T4);
        const auto nothing_pending = e.cbz(false, T3);
        exit_const(pc + 4U, i + 1U, kExitRecheck);
        e.bind_here(nothing_pending);
        e.bind_here(ee_off);
        return true;
    }
    case 371: case 339: { // mftb and mfspr of TBL / TBU: computed as the interpreter sees them
        const unsigned n = ((ins >> 16) & 0x1FU) | (((ins >> 11) & 0x1FU) << 5);
        // (DEC stays with the interpreter: reading it is privileged in problem state)
        if (time_off != 0U && (n == 268U || n == 269U)) {
            ticks_before(i);
            e.ldr(8, 14, kState, o.tb);
            e.add(true, 13, 13, 14);
            if (n == 269U) e.lsr_imm(true, 13, 13, 32);
            e.mov(false, def(rt), 13);
            return true;
        }
        if (xo10 == 371U) return false;
        [[fallthrough]];
    }
    case 467: { // mfspr / mtspr: XER, LR, CTR, and the SPRs that are plain state with no
                // side effect in Cpu::read_spr / write_spr (GQRs, SPRGs, SRR0/1, DSISR, DAR,
                // EAR, HID0/1/4; HID2 read only: writing it can discard the locked cache).
                // The privileged ones in problem state leave for the interpreter, which
                // raises the exception, as mfmsr.
        const unsigned n = ((ins >> 16) & 0x1FU) | (((ins >> 11) & 0x1FU) << 5);
        u32 off;
        if (n == 1U) off = o.xer; else if (n == 8U) off = o.lr; else if (n == 9U) off = o.ctr;
        else {
            off = plain_spr_offset(n, xo10 == 339U);
            if (off == 0U) return false;
            ld(T0, o.msr);
            const auto supervisor = e.tbz(T0, 14); // MSR[PR]
            exit_const(pc, i, kExitFallback);
            e.bind_here(supervisor);
        }
        if (xo10 == 339U) {
            if (n == 1U) { const Reg x = sread(kXER, T0); if (x != T0) e.mov(false, T0, x); }
            else ld(T0, off);
            e.mov(false, def(rt), T0);
        } else {
            const Reg s = get(rt);
            if (n == 1U) { e.mov_imm(false, T1, XER_SO | XER_OV | XER_CA | 0x0000FF00U | XER_BYTE_COUNT); e.and_(false, T0, s, T1); swrite(kXER, T0); } // as Cpu (bits 16-23 kept)
            else st(s, off);
        }
        return true;
    }
    default: break;
    }
    // logical and shifts (X-form, Rc)
    {
        const unsigned rs = rt;
        bool handled = true;
        auto logical2 = [&](auto op) {
            const Reg a = get(rs, rb), b = get(rb, rs);
            const Reg d = def(ra, rs, rb); // operands read before the write (d may be one of them)
            op(d, a, b);
            if (rc) cr0_of(d);
        };
        switch (xo10) {
        case 28: logical2([&](Reg d, Reg a, Reg b) { e.and_(false, d, a, b); }); break;
        case 60: logical2([&](Reg d, Reg a, Reg b) { e.bic(false, d, a, b); }); break;
        case 124: logical2([&](Reg d, Reg a, Reg b) { e.orr(false, d, a, b); e.mvn(false, d, d); }); break;
        case 284: logical2([&](Reg d, Reg a, Reg b) { e.eon(false, d, a, b); }); break;
        case 316: logical2([&](Reg d, Reg a, Reg b) { e.eor(false, d, a, b); }); break;
        case 412: logical2([&](Reg d, Reg a, Reg b) { e.orn(false, d, a, b); }); break;
        case 444: logical2([&](Reg d, Reg a, Reg b) { e.orr(false, d, a, b); }); break;
        case 476: logical2([&](Reg d, Reg a, Reg b) { e.and_(false, d, a, b); e.mvn(false, d, d); }); break;
        case 922: case 954: case 26: { // extsh / extsb / cntlzw
            const Reg s = get(rs);
            const Reg d = def(ra, rs);
            if (xo10 == 922U) e.sxth(false, d, s); else if (xo10 == 954U) e.sxtb(false, d, s); else e.clz(false, d, s);
            if (rc) cr0_of(d);
            break;
        }
        case 24: case 536: { // slw / srw: 6-bit amount, 64-bit shift gives 0 for 32..63
            const Reg s = get(rs, rb), b = get(rb, rs);
            e.and_imm(false, T1, b, 0x3F);
            e.mov(false, T0, s); // zero-extends into x8
            if (xo10 == 24U) e.lslv(true, T0, T0, T1); else e.lsrv(true, T0, T0, T1);
            e.mov(false, def(ra, rs, rb), T0);
            if (rc) cr0_of(T0);
            break;
        }
        case 792: { // sraw
            const Reg s = get(rs, rb), b = get(rb, rs);
            e.and_imm(false, T1, b, 0x3F);
            e.sxtw(T0, s);
            e.asrv(true, T2, T0, T1);            // result (sign fill for >= 32)
            // CA = (rs < 0) && (rs & ((1 << n) - 1)) != 0, all 32 bits for n >= 32
            e.movz(true, T3, 1);
            e.lslv(true, T3, T3, T1);
            e.sub_imm(true, T3, T3, 1);
            e.mov(false, T4, s);                 // zero-extended rs
            e.and_(true, T3, T3, T4);
            e.cmp_imm(true, T3, 0);
            e.cset(false, T3, Cond::NE);
            e.and_(false, T3, T3, T4, Shift::LSR, 31);
            set_ca_reg(T3);
            e.mov(false, def(ra, rs, rb), T2);
            if (rc) cr0_of(T2);
            break;
        }
        case 824: { // srawi
            const unsigned sh = rb;
            const Reg s = get(rs);
            e.asr_imm(false, T2, s, sh);
            if (sh == 0U) {
                e.mov(false, T3, ZR);
            } else {
                e.mov_imm(false, T3, (1U << sh) - 1U);
                e.tst(false, s, T3);
                e.cset(false, T3, Cond::NE);
                e.and_(false, T3, T3, s, Shift::LSR, 31);
            }
            set_ca_reg(T3);
            e.mov(false, def(ra, rs), T2);
            if (rc) cr0_of(T2);
            break;
        }
        default: handled = false; break;
        }
        if (handled) return true;
    }
    // XO-form arithmetic
    const Reg zr = ZR;
    auto arith_tail = [&](Reg value, bool ov_valid) {
        e.mov(false, def(rt, ra, rb), value);
        if (oe && ov_valid) set_ov_reg(T3);
        if (rc) cr0_of(value);
    };
    // add / subf / neg without OE: one instruction into rT's register
    if (!oe && (xo9 == 266U || xo9 == 40U || xo9 == 104U)) {
        const Reg a = get(ra, rb);
        const Reg b = xo9 == 104U ? ZR : get(rb, ra);
        const Reg d = def(rt, ra, rb);
        if (xo9 == 266U) e.add(false, d, a, b);
        else if (xo9 == 40U) e.sub(false, d, b, a); // rB - rA
        else e.neg(false, d, a);
        if (rc) cr0_of(d);
        return true;
    }
    switch (xo9) {
    case 266: case 10: case 138: case 202: case 234: case 40: case 8: case 136: case 200: case 232: case 104: {
        // a + b + c with a = RA or ~RA, b = RB / 0 / -1, c = 0 / 1 / CA
        const bool neg_a = xo9 == 40U || xo9 == 8U || xo9 == 136U || xo9 == 200U || xo9 == 232U || xo9 == 104U;
        const bool b_rb = xo9 == 266U || xo9 == 10U || xo9 == 138U || xo9 == 40U || xo9 == 8U || xo9 == 136U;
        const bool b_ones = xo9 == 234U || xo9 == 232U;
        const bool c_ca = xo9 == 138U || xo9 == 202U || xo9 == 234U || xo9 == 136U || xo9 == 200U || xo9 == 232U;
        const bool c_one = xo9 == 40U || xo9 == 8U || xo9 == 104U;
        const bool sets_ca = !(xo9 == 266U || xo9 == 40U || xo9 == 104U);
        const Reg a = get(ra, rb);
        if (neg_a) e.mvn(false, T0, a); else e.mov(false, T0, a);
        Reg b = zr;
        if (b_rb) b = get(rb, ra);
        else if (b_ones) { e.movn(false, T1, 0); b = T1; }
        // carry-in into the C flag: CMP wzr? Use ADDS of carry-in with 0xFFFFFFFF (sets C iff c == 1)
        if (c_ca) {
            load_ca(T2);
            e.movn(false, T3, 0);
            e.adds(false, ZR, T2, T3);  // C = (ca + 0xFFFFFFFF) carries = (ca == 1)
        } else if (c_one) {
            e.cmp(false, ZR, ZR);       // 0 - 0: C = 1 (no borrow)
        } else {
            e.adds(false, ZR, ZR, ZR); // 0 + 0: C = 0
        }
        e.adcs(false, T0, T0, b);
        e.cset(false, T2, Cond::HS);
        e.cset(false, T3, Cond::VS);
        if (sets_ca) set_ca_reg(T2);
        arith_tail(T0, true);
        return true;
    }
    case 235: { // mullw
        const Reg a = get(ra, rb), b = get(rb, ra);
        e.smull(T1, a, b);
        if (oe) { e.sxtw(T2, T1); e.cmp(true, T1, T2); e.cset(false, T3, Cond::NE); } // product does not fit in 32 bits
        e.mov(false, T0, T1);
        arith_tail(T0, true);
        return true;
    }
    case 75: case 11: { // mulhw / mulhwu
        if (oe) return false;
        const Reg a = get(ra, rb), b = get(rb, ra);
        if (xo9 == 75U) e.smull(T1, a, b); else e.umull(T1, a, b);
        e.lsr_imm(true, T0, T1, 32);
        arith_tail(T0, false);
        return true;
    }
    case 491: { // divw: b == 0 or (INT_MIN / -1) -> a < 0 ? -1 : 0, OV = 1
        const Reg a = get(ra, rb), b = get(rb, ra);
        e.asr_imm(false, T2, a, 31);           // special result
        e.sdiv(false, T0, a, b);
        // special if b == 0 or (a == 0x80000000 and b == -1)
        e.cmp_imm(false, b, 0);
        e.cset(false, T3, Cond::EQ);
        e.mov_imm(false, T1, 0x80000000U);
        e.cmp(false, a, T1);
        e.cset(false, T4, Cond::EQ);
        e.adds_imm(false, ZR, b, 1);           // Z = (b == -1)
        e.cset(false, T1, Cond::EQ);
        e.and_(false, T4, T4, T1);
        e.orr(false, T3, T3, T4);
        e.cmp_imm(false, T3, 0);
        e.csel(false, T0, T2, T0, Cond::NE);
        arith_tail(T0, true);
        return true;
    }
    case 459: { // divwu: b == 0 -> 0, OV = 1
        const Reg a = get(ra, rb), b = get(rb, ra);
        e.udiv(false, T0, a, b);               // AArch64 gives 0 for /0
        e.cmp_imm(false, b, 0);
        e.cset(false, T3, Cond::EQ);
        arith_tail(T0, true);
        return true;
    }
    default: return false;
    }
}

void Jit::Compiler::interp_call(u32 ins, u32 pc, u32 i, bool generic, bool update, unsigned ureg, bool clean,
                                 bool keeps_fp_guards) {
    // an FP instruction whose checks passed cannot change MSR, HID2 or the FPSCR
    // enables and rounding mode when the interpreter runs it; anything else may
    if (!keeps_fp_guards) fp_guards_reset();
    flush_dirty();
    if (clean) after_flush_clean();
    e.mov_imm(false, 1, ins);
    e.mov_imm(false, 2, pc);
    call(reinterpret_cast<const void*>(&Jit::helper_exec));
    const auto ok = e.cbnz(false, 0);
    exit_const(pc, i, kExitFallback);
    e.bind_here(ok);
    if (generic) slot.fill(-1); // any GPR may have changed in memory
    else {
        if (update) { const int k = find(ureg); if (k >= 0) slot[static_cast<unsigned>(k)] = -1; } // rA changed in memory
        reload_flags(); // an FP compare or record form writes CR in the state
    }
    // 1: go on; 2: code was invalidated, leave; 3: MSR changed (mtmsr), leave
    // so that run() re-checks its entry conditions
    e.cmp_imm(false, 0, 1);
    const auto same = e.b_cond(Cond::EQ);
    e.cmp_imm(false, 0, 3);
    const auto invalidated = e.b_cond(Cond::NE);
    exit_const(pc + 4U, i + 1U, kExitRecheck);
    e.bind_here(invalidated);
    exit_const(pc + 4U, i + 1U, kExitNormal);
    e.bind_here(same);
}

// ---------------------------------------------------------------------------
// Native floating point
//
// The common case runs on the host FPU and produces exactly what the
// interpreter (fpu.cpp) produces, FPSCR included; everything else goes to the
// interpreter's implementation of the same instruction (the slow path), before
// anything was written. The native path requires: MSR[FP] (and HID2[PSE] for
// paired singles), FPSCR[VE,OE,UE,ZE,XE] = 0 (no enabled exception can arise)
// and RN = 0 (round to nearest), and a result that is a normal number well
// inside the format (or an exact zero where it can only be exact). Then the only
// possible exception is "inexact" and the result is the host's correctly
// rounded one. The exact error of the rounding, needed for FPSCR[FI] and [FR],
// is computed with error-free transformations, exact in that range:
//   add/sub: TwoSum (Knuth); mul: fma(a, c, -s); div: a - q*b with fma
//   (sign of the error = sign(r) xor sign(b)); fmadd family: ErrFma
//   (Boldo & Muller, "Exact and approximated error of the FMA", IEEE TC 2011).
// Single-precision results: the double result s is rounded once more to single;
// that equals rounding the exact value directly unless s lies exactly halfway
// between two singles while the first rounding was inexact (slow path then).
// tests/test_jit.cpp checks the same algorithm against fpu::arith on any host,
// and the generated code against the interpreter on AArch64.
// ---------------------------------------------------------------------------
namespace {
constexpr u64 kSign = 0x8000000000000000ULL, kMag = ~kSign;
constexpr u32 kFpEnables = fpu::VE | fpu::OE | fpu::UE | fpu::ZE | fpu::XE;
} // namespace

// Slow path unless the biased exponent of `bits` is in [lo, hi] (a zero passes when allowed).
void Jit::Compiler::exp_range(Reg bits, unsigned lo, unsigned hi, bool allow_zero) {
    Emitter::Label skip = 0;
    if (allow_zero) { e.ands_imm(true, ZR, bits, kMag); skip = e.b_cond(Cond::EQ); }
    e.ubfx(true, T0, bits, 52, 11);
    e.cmp_imm(false, T0, lo);
    slow_if(Cond::LO);
    e.cmp_imm(false, T0, hi);
    slow_if(Cond::HI);
    if (allow_zero) e.bind_here(skip);
}

// One arithmetic result. Inputs in d<va>, d<vb>, d<vc> (frA, frB, frC); result
// (double format, single-rounded when `single`) in d<out>; FI in w9, FR in w10.
// Clobbers d3-d7, d16-d21, x8, x11-x15.
void Jit::Compiler::fp_slot(fpu::Op op, bool single, u8 va, u8 vb, u8 vc, u8 out) {
    using F = fpu::Op;
    const bool negb = op == F::Sub || op == F::MSub || op == F::NMSub;
    u8 b = vb;
    if (negb) { e.fneg(4, vb); b = 4; }
    bool allow_zero = true;
    constexpr Reg S = 13, E = 14, X15 = 15;
    auto two_sum = [&](u8 s, u8 err, u8 x, u8 y, u8 t1, u8 t2) { // s = x + y already computed
        e.fsub(t1, s, x);     // bb
        e.fsub(t2, s, t1);
        e.fsub(t2, x, t2);    // x - (s - bb)
        e.fsub(t1, y, t1);    // y - bb
        e.fadd(err, t2, t1);
    };
    switch (op) {
    case F::Add: case F::Sub:
        e.fadd(3, va, b);
        two_sum(3, 5, va, b, 6, 7);
        e.fmov_to_x(E, 5);
        break;
    case F::Mul: {
        e.fmul(3, va, vc);
        e.fnmsub(5, va, vc, 3); // a*c - s
        e.fmov_to_x(E, 5);
        // a zero result is exact (error 0, sign as IEEE) when a factor is zero (then
        // both are finite: 0 * Inf is a NaN); a nonzero product that underflowed to
        // zero goes to the interpreter
        e.fmov_to_x(S, 3);
        e.ands_imm(true, ZR, S, kMag);
        const auto nonzero = e.b_cond(Cond::NE);
        e.fmov_to_x(6, va);
        e.fmov_to_x(7, vc);
        e.and_imm(true, 6, 6, kMag);
        e.and_imm(true, 7, 7, kMag);
        const auto zero_a = e.cbz(true, 6);
        const auto zero_c = e.cbz(true, 7);
        to_slow.push_back(e.b());
        e.bind_here(zero_a);
        e.bind_here(zero_c);
        e.bind_here(nonzero);
        break;
    }
    case F::Div:
        e.fmov_to_x(S, va);
        exp_range(S, 256, 2046, false); // |a| >= 2^-767: the remainder is exact
        e.fdiv(3, va, vb);
        e.fmsub(5, 3, vb, va);  // a - q*b (exact)
        e.fmov_to_x(E, 5);
        e.fmov_to_x(X15, vb);
        e.and_imm(true, X15, X15, kSign);
        e.eor(true, E, E, X15);  // error sign = sign(r) xor sign(b)
        allow_zero = false;
        break;
    case F::MAdd: case F::MSub: case F::NMAdd: case F::NMSub: {
        e.fmul(6, va, vc);       // u1
        e.fmov_to_x(S, 6);
        // u1 = 0 only for an exact zero product; otherwise u1 inside [2^-767, 2^1022]
        e.ands_imm(true, ZR, S, kMag);
        const auto nz = e.b_cond(Cond::NE);
        e.fmov_to_x(E, va);
        e.ands_imm(true, ZR, E, kMag);
        const auto zero_a = e.b_cond(Cond::EQ);
        e.fmov_to_x(E, vc);
        e.ands_imm(true, ZR, E, kMag);
        slow_if(Cond::NE);
        e.bind_here(zero_a);
        const auto checked = e.b();
        e.bind_here(nz);
        exp_range(S, 256, 2045, false);
        e.bind_here(checked);
        e.fmov_to_x(S, b);
        exp_range(S, 256, 2047, true); // addend zero or >= 2^-767 (Inf/NaN make s non-finite)
        e.fmadd(3, va, vc, b);   // s = RN(a*c + b)
        e.fnmsub(7, va, vc, 6);  // u2 = a*c - u1 (exact)
        e.fadd(16, b, 7);        // (alpha1, z) = TwoSum(b, u2)
        two_sum(16, 17, b, 7, 18, 19);
        e.fadd(18, 6, 16);       // (beta1, beta2) = TwoSum(u1, alpha1)
        two_sum(18, 19, 6, 16, 20, 21);
        e.fsub(20, 18, 3);       // gamma = (beta1 - s) + beta2
        e.fadd(20, 20, 19);
        e.fadd(5, 20, 17);       // (r2, r3) = Fast2Sum(gamma, z)
        e.fsub(21, 5, 20);
        e.fsub(21, 17, 21);
        e.fmov_to_x(E, 5);
        e.fmov_to_x(X15, 21);
        e.ands_imm(true, ZR, E, kMag);
        e.csel(true, E, E, X15, Cond::NE); // the error has the sign of r2, or of r3 when r2 = 0
        break;
    }
    case F::Round:
        e.fmov_d(3, vb);
        e.movz(true, E, 0);
        break;
    default:
        break;
    }
    e.fmov_to_x(S, 3);
    // FI and FR of the first rounding: error != 0, and the error's sign differs from the result's
    e.ands_imm(true, ZR, E, kMag);
    e.cset(false, T1, Cond::NE);
    e.eor(true, T2, E, S);
    e.lsr_imm(true, T2, T2, 63);
    e.and_(false, T2, T2, T1);
    if (!single) {
        exp_range(S, 256, 2045, allow_zero);
        e.fmov_d(out, 3);
    } else {
        if (!allow_zero) { e.ands_imm(true, ZR, S, kMag); slow_if(Cond::EQ); }
        // s exactly halfway between two singles after an inexact first rounding
        e.and_imm(true, T0, S, 0x1FFFFFFFULL);
        e.movz(false, T3, 0x1000, 16);
        e.cmp(true, T0, T3);
        const auto not_mid = e.b_cond(Cond::NE);
        to_slow.push_back(e.cbnz(false, T1));
        e.bind_here(not_mid);
        e.fcvt_s_from_d(out, 3);
        e.fcvt_d_from_s(out, out);
        e.fmov_to_x(X15, out);
        e.ands_imm(true, ZR, S, kMag);
        const auto s_zero = e.b_cond(Cond::EQ);
        exp_range(X15, 898, 1150, false); // 2^-125 <= |result| < 2^128: normal single, no underflow/overflow
        e.bind_here(s_zero);
        e.cmp(true, X15, S);
        e.cset(false, T3, Cond::NE);        // second rounding changed the value
        e.orr(false, T1, T1, T3);
        e.and_imm(true, T0, X15, kMag);
        e.and_imm(true, T4, S, kMag);
        e.cmp(true, T0, T4);
        e.cset(false, T4, Cond::HI);        // ... away from zero
        e.cmp_imm(false, T3, 0);
        e.csel(false, T2, T4, T2, Cond::NE);
    }
    if (op == F::NMAdd || op == F::NMSub) e.fneg(out, out);
}

// FPSCR after an arithmetic instruction: XX (and FX when XX was clear) from w11,
// FI from w9, FR from w10, FPRF from the result bits in x15; VX recomputed and FEX
// cleared (no exception is enabled on the native path). Rc: CR1.
void Jit::Compiler::fp_commit(bool rc) {
    ld(T0, o.fpscr);
    e.ubfx(false, T4, T0, 25, 1);
    e.bic(false, T4, T3, T4);
    e.orr(false, T0, T0, T4, Shift::LSL, 31);
    e.orr(false, T0, T0, T3, Shift::LSL, 25);
    e.and_imm(false, T0, T0, ~u64{fpu::FR | fpu::FI | fpu::FPRF_MASK} & 0xFFFFFFFFULL);
    e.orr(false, T0, T0, T2, Shift::LSL, 18);
    e.orr(false, T0, T0, T1, Shift::LSL, 17);
    // FPRF: normal 0x04 / 0x08, zero 0x02 / 0x12
    e.lsr_imm(true, 13, 15, 63);
    e.movz(false, T4, 4);
    e.lslv(false, T4, T4, 13);
    e.movz(false, 14, 2);
    e.orr(false, 14, 14, 13, Shift::LSL, 4);
    e.ands_imm(true, ZR, 15, kMag);
    e.csel(false, T4, T4, 14, Cond::NE);
    e.orr(false, T0, T0, T4, Shift::LSL, 12);
    e.and_imm(false, T0, T0, ~u64{fpu::VX | fpu::FEX} & 0xFFFFFFFFULL);
    e.mov_imm(false, T4, fpu::VX_ALL);
    e.tst(false, T0, T4);
    e.cset(false, T4, Cond::NE);
    e.orr(false, T0, T0, T4, Shift::LSL, 29);
    st(T0, o.fpscr);
    if (rc) { e.lsr_imm(false, 13, T0, 28); set_cr_field_reg(1, 13); }
}

// lfs/lfd/stfs/stfd (with update and indexed forms) and stfiwx over RAM: the access
// through the translation cache, the conversions of the interpreter (fpu::load_single,
// fpu::store_single) where they are plain bit moves; everything else (FP unavailable,
// unaligned EA, translation-cache miss, a single NaN or denormal to load, a double
// below the single range to store) runs the interpreter's implementation.
void Jit::Compiler::fp_guard(u32 pc, u32 i, bool pse, bool lsqe, bool fpscr) {
    if (!g_fp) {
        ld(T0, o.msr);
        const auto ok = e.tbnz(T0, 13); // MSR[FP]
        exit_const(pc, i, kExitFallback);
        e.bind_here(ok);
        g_fp = true;
    }
    if ((pse && !g_pse) || (lsqe && !g_lsqe)) {
        ld(T0, o.hid2);
        std::vector<Emitter::Label> fail;
        if (pse) fail.push_back(e.tbz(T0, 29));  // HID2[PSE]
        if (lsqe) fail.push_back(e.tbz(T0, 31)); // HID2[LSQE]
        const auto ok = e.b();
        for (auto l : fail) e.bind_here(l);
        exit_const(pc, i, kExitFallback);
        e.bind_here(ok);
        g_pse = g_pse || pse;
        g_lsqe = g_lsqe || lsqe;
    }
    if (fpscr && !g_fpscr) {
        ld(T0, o.fpscr);
        // FPSCR[NI] (non-IEEE: tiny results flushed to zero) is the interpreter's too, except
        // with fast floating point (which ignores it, as it ignores the flags)
        e.mov_imm(false, T1, kFpEnables | fpu::RN_MASK | (fast_fp ? 0U : fpu::NI));
        e.tst(false, T0, T1);
        const auto ok = e.b_cond(Cond::EQ);
        exit_const(pc, i, kExitFallback);
        e.bind_here(ok);
        g_fpscr = true;
    }
}

bool Jit::Compiler::fp_mem(u32 ins, u32 pc, u32 i) {
    enum class K { LoadS, LoadD, StoreS, StoreD, StoreIW };
    const unsigned op = ins >> 26, fs = F_RT(ins), ra = F_RA(ins), rb = F_RB(ins);
    K k = K::LoadS;
    bool update = false, indexed = false;
    if (op >= 48U && op <= 55U) {
        const K kinds[4] = {K::LoadS, K::LoadD, K::StoreS, K::StoreD};
        k = kinds[(op - 48U) / 2U];
        update = (op & 1U) != 0U;
    } else if (op == 31U) {
        indexed = true;
        switch ((ins >> 1) & 0x3FFU) {
        case 535: k = K::LoadS; break;  case 567: k = K::LoadS; update = true; break;
        case 599: k = K::LoadD; break;  case 631: k = K::LoadD; update = true; break;
        case 663: k = K::StoreS; break; case 695: k = K::StoreS; update = true; break;
        case 727: k = K::StoreD; break; case 759: k = K::StoreD; update = true; break;
        case 983: k = K::StoreIW; break;
        default: return false;
        }
    } else {
        return false;
    }
    if (update && ra == 0U) return false; // invalid form: the interpreter
    const bool store = k == K::StoreS || k == K::StoreD || k == K::StoreIW;
    const unsigned size = k == K::LoadD || k == K::StoreD ? 8U : 4U;
    to_slow.clear();
    // guest operands first: no cache eviction after the first branch to the slow path
    fp_guard(pc, i, false, false, false);
    const Reg base = get0(ra, rb);
    const Reg index = indexed ? get(rb, ra) : ZR;
    if (indexed) {
        e.add(false, 1, base, index);
    } else {
        const s32 disp = F_SIMM(ins);
        if (base == ZR) e.mov_imm(false, 1, static_cast<u32>(disp));
        else if (disp >= 0 && disp < 4096) e.add_imm(false, 1, base, static_cast<u32>(disp));
        else if (disp < 0 && disp > -4096) e.sub_imm(false, 1, base, static_cast<u32>(-disp));
        else { e.mov_imm(false, T2, static_cast<u32>(disp)); e.add(false, 1, base, T2); }
    }
    e.ands_imm(false, ZR, 1, 3);
    slow_if(Cond::NE);                // 750CL: FP accesses must be word aligned (alignment exception)
    // loads with fastmem: one load from the view (a fault goes to the probe below)
    const bool fm = fastmem && !store;
    std::size_t fm_site = 0;
    Emitter::Label after_load = 0;
    if (fm) {
        fm_site = fm_sites.size();
        fm_sites.push_back({static_cast<u32>(e.here()), 0U});
        e.ldr_reg(size, T0, kFastmemBase, 1);
        after_load = e.here();
    } else if (!(store && fast_fp_stores)) {
        tlb_probe(size, store, to_slow);  // x14 = host base of the page (x15 = write stamp pointer)
    }
    // fastmem stores: the value first, then the store-map check (probe in the cold path)
    const bool fast_store = store && fast_fp_stores;
    std::vector<Emitter::Label> to_probe;
    std::size_t store_site = 0;
    if (!store) {
        if (!fm) e.ldr_reg(size, T0, 14, 1);
        e.rev(size == 8U, T0, T0);
        if (k == K::LoadD) {
            e.str(8, T0, kState, fpr_off(fs, 0));
        } else if (fast_fp) {
            // fast floating point: the host's conversion (exact for every single but
            // a signalling NaN, which comes out quiet)
            e.fmov_s_from_w(16, T0);
            e.fcvt_d_from_s(16, 16);
            e.str_d(16, kState, fpr_off(fs, 0));
            e.str_d(16, kState, fpr_off(fs, 1));
        } else {
            // load_single: zero or a normal single -> sign | (exp + 896) << 52 | frac << 29
            e.and_imm(false, 13, T0, 0x7FFFFFFFULL);
            const auto zero = e.cbz(false, 13);
            e.sub_imm(false, 14, 13, 0x800U, true);  // exponent field 1..254 <=> m - 0x00800000 <= 0x7EFFFFFF
            e.mov_imm(false, T3, 0x7EFFFFFFU);
            e.cmp(false, 14, T3);
            slow_if(Cond::HI);                      // denormal, Inf or NaN (SNaN kept as such)
            e.lsl_imm(true, 13, 13, 29);
            e.mov_imm(true, T3, 896ULL << 52);
            e.add(true, 13, 13, T3);
            e.bind_here(zero);
            e.lsr_imm(false, 14, T0, 31);
            e.orr(true, 13, 13, 14, Shift::LSL, 63);
            e.str(8, 13, kState, fpr_off(fs, 0));
            e.str(8, 13, kState, fpr_off(fs, 1));
        }
    } else {
        e.ldr(8, T0, kState, fpr_off(fs, 0));
        if (k == K::StoreD) {
            e.rev(true, 3, T0);
        } else if (k == K::StoreIW) {
            e.rev(false, 3, T0);
        } else {
            // store_single: exponent above 896 or a zero -> WORD[0:1] = frS[0:1], WORD[2:31] = frS[5:34]
            e.ubfx(true, 13, T0, 52, 11);
            e.cmp_imm(false, 13, 896);
            const auto in_range = e.b_cond(Cond::HI);
            e.lsl_imm(true, 13, T0, 1);
            to_slow.push_back(e.cbnz(true, 13));    // below the single range: denormalised by the interpreter
            e.bind_here(in_range);
            e.lsr_imm(true, 3, T0, 29);
            e.and_imm(false, 3, 3, 0x3FFFFFFFULL);
            e.lsr_imm(true, 13, T0, 32);
            e.and_imm(false, 13, 13, 0xC0000000ULL);
            e.orr(false, 3, 3, 13);
            e.rev(false, 3, 3);
        }
        if (fast_store) {
            // through the view (GBIE08's menus: ~600k stfsx/s each missing the
            // translation cache and going to the interpreter)
            fast_store_check(size, to_probe);
            store_site = fm_sites.size();
            fm_sites.push_back({static_cast<u32>(e.here()), 0U});
            e.str_reg(size, 3, kFastmemBase, 1);
            fast_store_stamp();
        } else {
            e.str_reg(size, 3, 14, 1);
            // the bus's write stamps (texture cache): page stamp = epoch + 1 (see fast_store_stamp) (as load_store)
            e.ldr(8, 13, kSelf, epoch_off);
            e.ldr(8, 14, 13, 0);
            e.add_imm(true, 14, 14, 1);
            const auto untracked = e.cbz(true, 15);
            e.str(8, 14, 15, 0);
            e.bind_here(untracked);
        }
    }
    const Emitter::Label after_store = e.here();
    // update forms: rA = EA, written to the state (the slow path's interpreter call
    // writes it there too, and drops rA from the register cache on both paths)
    if (update) st(1, gpr_off(ra));
    const auto done = e.b();
    cold_begin();
    if (fast_store) {
        fm_sites[store_site].second = static_cast<u32>(e.here());
        for (auto l : to_probe) e.bind_here(l);
        tlb_probe(size, true, to_slow);   // x3 (the value) is kept
        e.str_reg(size, 3, 14, 1);
        e.ldr(8, 13, kSelf, epoch_off);
        e.ldr(8, 14, 13, 0);
        e.add_imm(true, 14, 14, 1);
        const auto untracked = e.cbz(true, 15);
        e.str(8, 14, 15, 0);
        e.bind_here(untracked);
        e.b_to(after_store);
    }
    if (fm) {
        fm_sites[fm_site].second = static_cast<u32>(e.here());
        tlb_probe(size, false, to_slow);
        e.ldr_reg(size, T0, 14, 1);
        e.b_to(after_load);
    }
    for (auto l : to_slow) e.bind_here(l);
    to_slow.clear();
    interp_call(ins, pc, i, false, update, ra, false, true);
    cold_end();
    e.bind_here(done);
    if (update) { const int c = find(ra); if (c >= 0) slot[static_cast<unsigned>(c)] = -1; }
    return true;
}

// fpu::load_single for a zero or a normal single (the word in w`src`) into x`dst`;
// anything else (denormal, Inf, NaN) branches to the slow path. dst != src.
void Jit::Compiler::single_to_double(Reg src, Reg dst, Reg t1, Reg t2) {
    if (fast_fp) {
        // fast floating point: the host's conversion (only a signalling NaN differs:
        // it comes out quiet)
        e.fmov_s_from_w(16, src);
        e.fcvt_d_from_s(16, 16);
        e.fmov_to_x(dst, 16);
        return;
    }
    e.and_imm(false, dst, src, 0x7FFFFFFFULL);
    const auto zero = e.cbz(false, dst);
    e.sub_imm(false, t1, dst, 0x800U, true);     // exponent field 1..254 <=> m - 0x00800000 <= 0x7EFFFFFF
    e.mov_imm(false, t2, 0x7EFFFFFFU);
    e.cmp(false, t1, t2);
    slow_if(Cond::HI);
    e.lsl_imm(true, dst, dst, 29);
    e.mov_imm(true, t2, 896ULL << 52);
    e.add(true, dst, dst, t2);
    e.bind_here(zero);
    e.lsr_imm(false, t1, src, 31);
    e.orr(true, dst, dst, t1, Shift::LSL, 63);
}

// fpu::store_single for a double (x`src`) with exponent above 896 or a zero, into
// w`dst`; below the single range branches to the slow path. Clobbers w13.
void Jit::Compiler::double_to_single(Reg src, Reg dst) {
    e.ubfx(true, 13, src, 52, 11);
    e.cmp_imm(false, 13, 896);
    const auto in_range = e.b_cond(Cond::HI);
    e.lsl_imm(true, 13, src, 1);
    to_slow.push_back(e.cbnz(true, 13));
    e.bind_here(in_range);
    e.lsr_imm(true, dst, src, 29);
    e.and_imm(false, dst, dst, 0x3FFFFFFFULL);
    e.lsr_imm(true, 13, src, 32);
    e.and_imm(false, 13, 13, 0xC0000000ULL);
    e.orr(false, dst, dst, 13);
}

// psq_l/psq_lu/psq_lx/psq_lux and psq_st/psq_stu/psq_stx/psq_stux over RAM when the
// GQR selects the single-precision float type (type 0): the conversions of
// Cpu::op_psq for that type (fpu::load_single / store_single, ps1 = 1.0 when W = 1).
// The GQR is read when the instruction runs; every other case (quantized integer
// types, paired singles or quantized loads/stores disabled in HID2, FP unavailable,
// unaligned EA, translation-cache miss -- the locked cache included --, a single
// that is not zero or normal, a double below the single range) runs the interpreter.
// x3 = the bytes psq_st writes for the float type: ps0 (and ps1 when W = 0) as
// singles, big-endian (x4-x7, x13; to_slow for what fpu::store_single does not do here)
void Jit::Compiler::psq_float_store_value(unsigned fs, unsigned w) {
    e.ldr(8, 5, kState, fpr_off(fs, 0));
    double_to_single(5, 6);
    if (w == 0U) {
        e.ldr(8, 7, kState, fpr_off(fs, 1));
        double_to_single(7, 4);
        e.orr(true, 3, 4, 6, Shift::LSL, 32);
        e.rev(true, 3, 3);
    } else {
        e.rev(false, 3, 6);
    }
}

// psq_l / psq_st with the integer GQR the block was compiled with (games keep a GQR for
// a routine): a check that the GQR still has that value, then the elements converted
// together in a vector register (Dolphin's quantized paths do the same): stores scale,
// FCVTZS (toward zero, saturating, NaN 0) and saturating narrowing to the type, as the
// clamp of Cpu::op_psq; loads widen, SCVTF and scale. The store-map check, a fault in
// the view or another GQR value go to `generic` (the general code right after).
void Jit::Compiler::psq_integer_fast(u32 ins, unsigned fs, unsigned gq, bool indexed, Reg base, Reg index, bool store,
                                     unsigned w, bool update, unsigned ra, std::vector<Emitter::Label>& generic, Emitter::Label& done) {
    const u32 g = gqr_now[gq];
    const unsigned type = store ? (g & 7U) : ((g >> 16) & 7U);
    const unsigned esize = (type == 4U || type == 6U) ? 1U : 2U;
    const unsigned count = w != 0U ? 1U : 2U;
    const bool sign = type >= 6U;
    const s32 scale = static_cast<s32>((store ? (g >> 8) : (g >> 24)) << 26) >> 26; // signed 6 bits
    ld(T0, o.gqr + 4U * gq);
    e.mov_imm(false, T1, g);
    e.cmp(false, T0, T1);
    generic.push_back(e.b_cond(Cond::NE));
    if (indexed) {
        e.add(false, 1, base, index);
    } else {
        const s32 disp = static_cast<s32>(static_cast<u32>(ins & 0xFFFU) << 20) >> 20;
        if (base == ZR) e.mov_imm(false, 1, static_cast<u32>(disp));
        else if (disp >= 0) e.add_imm(false, 1, base, static_cast<u32>(disp));
        else e.sub_imm(false, 1, base, static_cast<u32>(-disp));
    }
    // v1.2d = 2^scale (stores) / 2^-scale (loads), exact
    e.mov_imm(true, 3, static_cast<u64>(1023 + (store ? scale : -scale)) << 52);
    e.emit(0x4E080C00U | 3U << 5 | 1U);                      // dup v1.2d, x3
    const u32 fo = fpr_off(fs, 0);                           // ps0, ps1: 16 bytes
    const unsigned bytes = esize * count;                    // 1, 2 or 4
    const u32 ls_size = bytes == 1U ? 0x3C000000U : (bytes == 2U ? 0x7C000000U : 0xBC000000U);
    if (store) {
        std::vector<Emitter::Label> miss;
        fast_store_check(bytes, miss);
        e.emit(0x3DC00000U | (fo / 16U) << 10 | u32{kState} << 5 | 0U);   // ldr q0, [x19, ps0]
        e.emit(0x6E60DC00U | 1U << 16);                                   // fmul v0.2d, v0.2d, v1.2d
        e.emit(0x4EE1B800U);                                              // fcvtzs v0.2d, v0.2d
        e.emit(sign ? 0x0EA14800U : 0x2EA12800U);                         // sqxtn / sqxtun v0.2s, v0.2d
        e.emit(sign ? 0x0E614800U : 0x2E614800U);                         // sqxtn / uqxtn v0.4h, v0.4s
        if (esize == 1U) e.emit(sign ? 0x0E214800U : 0x2E214800U);        // sqxtn / uqxtn v0.8b, v0.8h
        else e.emit(0x0E201800U);                                         // rev16 v0.8b: big-endian halves
        const std::size_t site = fm_sites.size();
        fm_sites.push_back({static_cast<u32>(e.here()), 0U});
        e.emit(ls_size | 0x00206800U | 1U << 16 | u32{kFastmemBase} << 5); // str b0/h0/s0, [x29, x1]
        fast_store_stamp();
        if (update) st(1, gpr_off(ra));
        // a miss or a fault: the general code (it redoes the access), out of line
        const auto skip = e.b();
        cold_begin();
        fm_sites[site].second = static_cast<u32>(e.here());
        for (auto l : miss) e.bind_here(l);
        generic.push_back(e.b());
        cold_end();
        e.bind_here(skip);
        done = e.b();
    } else {
        const std::size_t site = fm_sites.size();
        fm_sites.push_back({static_cast<u32>(e.here()), 0U});
        e.emit(ls_size | 0x00606800U | 1U << 16 | u32{kFastmemBase} << 5); // ldr b0/h0/s0, [x29, x1]
        if (esize == 2U) e.emit(0x0E201800U);                             // rev16 v0.8b
        else e.emit(sign ? 0x0F08A400U : 0x2F08A400U);                    // sxtl / uxtl v0.8h, v0.8b
        e.emit(sign ? 0x0F10A400U : 0x2F10A400U);                         // sxtl / uxtl v0.4s, v0.4h
        e.emit(sign ? 0x0F20A400U : 0x2F20A400U);                         // sxtl / uxtl v0.2d, v0.2s
        e.emit(0x4E61D800U);                                              // scvtf v0.2d, v0.2d
        e.emit(0x6E60DC00U | 1U << 16);                                   // fmul v0.2d, v0.2d, v1.2d
        if (count == 2U) {
            e.emit(0x3D800000U | (fo / 16U) << 10 | u32{kState} << 5 | 0U); // str q0, [x19, ps0]
        } else {
            e.str_d(0, kState, fo);
            e.mov_imm(true, 6, 0x3FF0000000000000ULL);                     // ps1 = 1.0
            e.str(8, 6, kState, fpr_off(fs, 1));
        }
        if (update) st(1, gpr_off(ra));
        const auto skip = e.b();
        cold_begin();
        fm_sites[site].second = static_cast<u32>(e.here());
        generic.push_back(e.b());
        cold_end();
        e.bind_here(skip);
        done = e.b();
    }
}

bool Jit::Compiler::fp_psq(u32 ins, u32 pc, u32 i) {
    const unsigned op = ins >> 26, fs = F_RT(ins), ra = F_RA(ins), rb = F_RB(ins);
    bool indexed = false, update = false, store = false;
    if (op == 56U || op == 57U || op == 60U || op == 61U) {
        update = (op & 1U) != 0U;
        store = op >= 60U;
    } else if (op == 4U) {
        switch ((ins >> 1) & 0x3FU) {
        case 6: break;
        case 7: store = true; break;
        case 38: update = true; break;
        case 39: update = true; store = true; break;
        default: return false;
        }
        indexed = true;
    } else {
        return false;
    }
    if (update && ra == 0U) return false;
    const unsigned w = indexed ? (ins >> 10) & 1U : (ins >> 15) & 1U;
    const unsigned gq = indexed ? (ins >> 7) & 7U : (ins >> 12) & 7U;
    const unsigned size = w != 0U ? 4U : 8U;
    to_slow.clear();
    fp_guard(pc, i, true, true, false);
    const Reg base = get0(ra, rb);
    const Reg index = indexed ? get(rb, ra) : ZR;
    // the GQR this block was compiled with has an integer type: that exact GQR in
    // straight-line vector code, anything else in the general code after it
    std::vector<Emitter::Label> generic;
    Emitter::Label spec_done = 0;
    const unsigned ctype = store ? (gqr_now[gq] & 7U) : ((gqr_now[gq] >> 16) & 7U);
    const bool spec = ctype >= 4U && (store ? fast_stores : fastmem);
    if (spec) {
        psq_integer_fast(ins, fs, gq, indexed, base, index, store, w, update, ra, generic, spec_done);
        for (auto l : generic) e.bind_here(l);
    }
    ld(T0, o.gqr + 4U * gq);
    // the GQR type, at run time (games change GQRs between calls): float here, the
    // integer types in the code after this path
    if (store) e.ands_imm(false, ZR, T0, 7);                // ST_TYPE
    else e.ands_imm(false, ZR, T0, 0x70000ULL);             // LD_TYPE
    const auto integer = e.b_cond(Cond::NE);
    if (indexed) {
        e.add(false, 1, base, index);
    } else {
        const s32 disp = static_cast<s32>(static_cast<u32>(ins & 0xFFFU) << 20) >> 20;
        if (base == ZR) e.mov_imm(false, 1, static_cast<u32>(disp));
        else if (disp >= 0) e.add_imm(false, 1, base, static_cast<u32>(disp));
        else e.sub_imm(false, 1, base, static_cast<u32>(-disp));
    }
    e.ands_imm(false, ZR, 1, 3);
    slow_if(Cond::NE);
    const bool fm = fastmem && !store;   // loads: fastmem as fp_mem
    std::size_t fm_site = 0;
    Emitter::Label after_load = 0;
    if (store && fast_stores) {
        // fastmem store (RE0: psq_st ~6 % plus ~7 % in its slow paths): the value first,
        // then the store-map check, the store through the view and the page's stamp; a
        // miss or a fault in the view takes the translation-cache probe (cold)
        psq_float_store_value(fs, w);
        std::vector<Emitter::Label> to_probe;
        fast_store_check(size, to_probe);
        const std::size_t site = fm_sites.size();
        fm_sites.push_back({static_cast<u32>(e.here()), 0U});
        e.str_reg(size, 3, kFastmemBase, 1);
        fast_store_stamp();
        if (update) st(1, gpr_off(ra));
        std::vector<Emitter::Label> done{e.b()};
        cold_begin();
        fm_sites[site].second = static_cast<u32>(e.here());
        for (auto l : to_probe) e.bind_here(l);
        tlb_probe(size, true, to_slow);
        e.str_reg(size, 3, 14, 1);
        e.ldr(8, 13, kSelf, epoch_off);
        e.ldr(8, 14, 13, 0);
        e.add_imm(true, 14, 14, 1);
        const auto untracked = e.cbz(true, 15);
        e.str(8, 14, 15, 0);
        e.bind_here(untracked);
        if (update) st(1, gpr_off(ra));
        done.push_back(e.b());
        e.bind_here(integer);
        psq_integer(ins, fs, update ? ra : 0U, indexed, base, index, store, w, done);
        for (auto l : to_slow) e.bind_here(l);
        to_slow.clear();
        interp_call(ins, pc, i, false, update, ra, false, true);
        cold_end();
        for (auto l : done) e.bind_here(l);
        if (spec) e.bind_here(spec_done);
        if (update) { const int c = find(ra); if (c >= 0) slot[static_cast<unsigned>(c)] = -1; }
        return true;
    }
    if (fm) {
        fm_site = fm_sites.size();
        fm_sites.push_back({static_cast<u32>(e.here()), 0U});
        e.ldr_reg(size, T0, kFastmemBase, 1);
        after_load = e.here();
    } else {
        tlb_probe(size, store, to_slow);  // x14 = host base (x15 = write stamp pointer)
    }
    if (!store) {
        if (!fm) e.ldr_reg(size, T0, 14, 1);
        e.rev(size == 8U, T0, T0);
        if (w == 0U) {
            e.lsr_imm(true, 4, T0, 32);   // first element -> ps0
            single_to_double(4, 5, 13, 2);
            single_to_double(T0, 6, 13, 2);
        } else {
            single_to_double(T0, 5, 13, 2);
            e.mov_imm(true, 6, 0x3FF0000000000000ULL); // ps1 = 1.0
        }
        e.str(8, 5, kState, fpr_off(fs, 0));
        e.str(8, 6, kState, fpr_off(fs, 1));
    } else {
        psq_float_store_value(fs, w);
        e.str_reg(size, 3, 14, 1);
        e.ldr(8, 13, kSelf, epoch_off);
        e.ldr(8, 14, 13, 0);
        e.add_imm(true, 14, 14, 1);
        const auto untracked = e.cbz(true, 15);
        e.str(8, 14, 15, 0);
        e.bind_here(untracked);
    }
    if (update) st(1, gpr_off(ra));
    std::vector<Emitter::Label> done{e.b()};
    cold_begin(); // fault target, integer GQR types and the interpreter call
    if (fm) {
        fm_sites[fm_site].second = static_cast<u32>(e.here());
        tlb_probe(size, false, to_slow);
        e.ldr_reg(size, T0, 14, 1);
        e.b_to(after_load);
    }
    e.bind_here(integer);
    psq_integer(ins, fs, update ? ra : 0U, indexed, base, index, store, w, done);
    for (auto l : to_slow) e.bind_here(l);
    to_slow.clear();
    interp_call(ins, pc, i, false, update, ra, false, true);
    cold_end();
    for (auto l : done) e.bind_here(l);
    if (spec) e.bind_here(spec_done);
    if (update) { const int c = find(ra); if (c >= 0) slot[static_cast<unsigned>(c)] = -1; }
    return true;
}

// The integer GQR types of a psq_l / psq_st whose GQR is in T0 (type not 0), decided
// at run time: u8 (4), u16 (5), s8 (6), s16 (7), others to the interpreter (to_slow).
// Loads: int * 2^-scale (exact in double: SCVTF, FMUL by the power of two built from
// the scale field); stores: value * 2^scale, FCVTZS (toward zero, saturating, NaN 0)
// and the clamp to the type, as Cpu::op_psq. One bus stamp per access (store_raw).
// update_ra: the register written with the EA (0: none). Each type ends with a branch
// added to `done`.
// T2 = element k of fs for an integer psq_st type: value * 2^scale (d1), FCVTZS,
// clamped to the type, byte-swapped for 16 bits (T3 scratch)
void Jit::Compiler::psq_integer_element(unsigned fs, unsigned k, unsigned type, unsigned esize) {
    const s64 lo = type == 4U || type == 5U ? 0 : (type == 6U ? -128 : -32768);
    const s64 hi = type == 4U ? 255 : (type == 5U ? 65535 : (type == 6U ? 127 : 32767));
    e.ldr_d(0, kState, fpr_off(fs, k));
    e.fmul(0, 0, 1);
    e.fcvtzs_x_from_d(T2, 0);
    e.mov_imm(true, T3, static_cast<u64>(lo));
    e.cmp(true, T2, T3);
    e.csel(true, T2, T3, T2, Cond::LT);
    e.mov_imm(true, T3, static_cast<u64>(hi));
    e.cmp(true, T2, T3);
    e.csel(true, T2, T3, T2, Cond::GT);
    if (esize == 2U) e.rev16(false, T2, T2);
}

// Loads the elements of an integer psq_l type from x14 into fs (int * 2^-scale in d1;
// ps1 = 1.0 when W = 1). With `sites`: each load is a fastmem fault site.
void Jit::Compiler::psq_integer_loads(unsigned fs, unsigned type, unsigned esize, unsigned count, unsigned w,
                                      std::vector<std::size_t>* fault_sites) {
    const bool sign = type >= 6U;
    for (unsigned k = 0; k < count; ++k) {
        if (fault_sites != nullptr) {
            fault_sites->push_back(fm_sites.size());
            fm_sites.push_back({static_cast<u32>(e.here()), 0U});
        }
        e.ldr(esize, T2, 14, esize * k);
        if (esize == 2U) e.rev16(false, T2, T2);
        if (sign) { if (esize == 1U) e.sxtb(true, T2, T2); else e.sxth(true, T2, T2); }
        else if (esize == 2U) e.uxth(T2, T2);
        e.scvtf_d_from_x(0, T2);
        e.fmul(0, 0, 1);
        e.fmov_to_x(5, 0);
        e.str(8, 5, kState, fpr_off(fs, k));
    }
    if (w != 0U) {
        e.mov_imm(true, 6, 0x3FF0000000000000ULL); // ps1 = 1.0
        e.str(8, 6, kState, fpr_off(fs, 1));
    }
}

void Jit::Compiler::psq_integer(u32 ins, unsigned fs, unsigned update_ra, bool indexed, Reg base, Reg index, bool store, unsigned w,
                                std::vector<Emitter::Label>& done) {
    const unsigned count = w != 0U ? 1U : 2U;
    // the power of two in d1: 2^-scale (loads) / 2^scale (stores), scale = signed 6 bits
    e.sbfm(false, 2, T0, store ? 8U : 24U, store ? 13U : 29U);
    e.mov_imm(false, 3, 1023U);
    if (store) e.add(false, 3, 3, 2);
    else e.sub(false, 3, 3, 2);
    e.lsl_imm(true, 3, 3, 52);
    e.fmov_from_x(1, 3);
    e.ubfx(false, T1, T0, store ? 0U : 16U, 3);       // the type
    if (indexed) {
        e.add(false, 1, base, index);
    } else {
        const s32 disp = static_cast<s32>(static_cast<u32>(ins & 0xFFFU) << 20) >> 20;
        if (base == ZR) e.mov_imm(false, 1, static_cast<u32>(disp));
        else if (disp >= 0) e.add_imm(false, 1, base, static_cast<u32>(disp));
        else e.sub_imm(false, 1, base, static_cast<u32>(-disp));
    }
    for (unsigned type = 4; type <= 7U; ++type) {
        const unsigned esize = (type == 4U || type == 6U) ? 1U : 2U;
        e.cmp_imm(false, T1, type);
        const auto other = e.b_cond(Cond::NE);
        std::vector<Emitter::Label> to_probe;
        std::vector<std::size_t> fm_idx;
        if (store && fast_stores) {
            // fastmem: the elements through the view (each store a fault site; the
            // probe path below redoes them all), the page's stamp
            fast_store_check(esize * count, to_probe);
            e.add(true, 14, kFastmemBase, 1);
            for (unsigned k = 0; k < count; ++k) {
                psq_integer_element(fs, k, type, esize);
                fm_idx.push_back(fm_sites.size());
                fm_sites.push_back({static_cast<u32>(e.here()), 0U});
                e.str(esize, T2, 14, esize * k);
            }
            fast_store_stamp();
            if (update_ra != 0U) st(1, gpr_off(update_ra));
            done.push_back(e.b());
            for (std::size_t sidx : fm_idx) fm_sites[sidx].second = static_cast<u32>(e.here());
            for (auto l : to_probe) e.bind_here(l);
        } else if (!store && fastmem) {
            // fastmem loads: the elements from the view (each load a fault site; a
            // fault goes to the probe path below, which loads them all again)
            e.add(true, 14, kFastmemBase, 1);
            psq_integer_loads(fs, type, esize, count, w, &fm_idx);
            if (update_ra != 0U) st(1, gpr_off(update_ra));
            done.push_back(e.b());
            for (std::size_t sidx : fm_idx) fm_sites[sidx].second = static_cast<u32>(e.here());
        }
        tlb_probe(esize * count, store, to_slow);     // x14 = host base (x15 = write stamp pointer)
        e.add(true, 14, 14, 1);
        if (!store) {
            psq_integer_loads(fs, type, esize, count, w, nullptr);
        } else {
            for (unsigned k = 0; k < count; ++k) {
                psq_integer_element(fs, k, type, esize);
                e.str(esize, T2, 14, esize * k);
            }
            e.ldr(8, 13, kSelf, epoch_off);
            e.ldr(8, 14, 13, 0);
            e.add_imm(true, 14, 14, 1);
            const auto untracked = e.cbz(true, 15);
            e.str(8, 14, 15, 0);
            e.bind_here(untracked);
        }
        if (update_ra != 0U) st(1, gpr_off(update_ra));
        done.push_back(e.b());
        e.bind_here(other);
    }
    to_slow.push_back(e.b());                         // types 1-3
}

// dcbz on RAM through the translation cache, as Cpu's op31 1014: the 32-byte line
// zeroed with four 8-byte bus writes (four stamps). To the interpreter: a miss, a page
// whose WIMG has W or I (alignment exception), a page with locked-cache lines.
bool Jit::Compiler::dcbz(u32 ins, u32 pc, u32 i) {
    if ((ins >> 26) != 31U || ((ins >> 1) & 0x3FFU) != 1014U) return false;
    const unsigned ra = (ins >> 16) & 31U, rb = (ins >> 11) & 31U;
    to_slow.clear();
    const Reg base = get0(ra, rb);
    const Reg index = get(rb, ra);
    e.add(false, 1, base, index);
    e.and_imm(false, 1, 1, 0xFFFFFFE0ULL);
    tlb_probe(32, true, to_slow);                   // x13 = page offset, x14 = host base, x15 = stamp
    // the entry's uncached flag: x14 was the entry address before the probe replaced it
    e.lsr_imm(false, 13, 1, 22);
    e.eor(false, 13, 13, 1, Shift::LSR, 12);
    e.and_imm(false, 13, 13, kTlbEntries - 1U);
    e.add(true, 13, kSelf, 13, Shift::LSL, 5);
    e.ldr(4, 13, 13, tlb_off + 28U);
    to_slow.push_back(e.cbnz(false, 13));
    e.add(true, 14, 14, 1);
    for (unsigned k = 0; k < 4; ++k) e.str(8, ZR, 14, 8U * k);
    e.ldr(8, 13, kSelf, epoch_off);
    e.ldr(8, 14, 13, 0);
    e.add_imm(true, 14, 14, 1);
    const auto untracked = e.cbz(true, 15);
    e.str(8, 14, 15, 0);
    e.bind_here(untracked);
    const auto done = e.b();
    cold_begin();
    for (auto l : to_slow) e.bind_here(l);
    to_slow.clear();
    interp_call(ins, pc, i, false, false, 0, false);
    cold_end();
    e.bind_here(done);
    return true;
}

// lmw / stmw over RAM inside one page: Cpu::op_multiple's word copies between the
// guest registers in the state and memory through the translation cache. The cached
// copies of the registers involved are written back first (stmw reads them from the
// state) and dropped afterwards (lmw replaces them). Everything else (unaligned EA:
// alignment exception, translation-cache miss, a range crossing a page, a store into
// a page with translated code, lmw with RA in the loaded range) runs the interpreter.
bool Jit::Compiler::multiple(u32 ins, u32 pc, u32 i) {
    const unsigned op = ins >> 26;
    if (op != 46U && op != 47U) return false;
    const bool store = op == 47U;
    const unsigned rt = F_RT(ins), ra = F_RA(ins);
    if (!store && ra >= rt && ra != 0U) return false; // invalid form: the interpreter decides
    if (!store && ra == 0U && rt == 0U) return false;
    const unsigned count = 32U - rt;
    const unsigned bytes = 4U * count;
    to_slow.clear();
    const Reg base = get0(ra, 255U);
    // the registers of the range: values to the state (stmw reads them there; the
    // interpreter's slow path does too), cached copies clean
    for (unsigned c = 0; c < kCacheCount; ++c)
        if (slot[c] >= static_cast<int>(rt) && slot[c] < 32 && dirty[c]) {
            st(static_cast<Reg>(kCacheFirst + c), gpr_off(static_cast<unsigned>(slot[c])));
            dirty[c] = false;
        }
    const s32 disp = F_SIMM(ins);
    if (base == ZR) e.mov_imm(false, 1, static_cast<u32>(disp));
    else if (disp >= 0 && disp < 4096) e.add_imm(false, 1, base, static_cast<u32>(disp));
    else if (disp < 0 && disp > -4096) e.sub_imm(false, 1, base, static_cast<u32>(-disp));
    else { e.mov_imm(false, T2, static_cast<u32>(disp)); e.add(false, 1, base, T2); }
    e.ands_imm(false, ZR, 1, 3);
    slow_if(Cond::NE);
    tlb_probe(bytes, store, to_slow); // x14 = host base, x15 = write stamp pointer
    e.add(true, 14, 14, 1);           // host address of the first word
    for (unsigned k = 0; k < count; ++k) {
        if (store) {
            e.ldr(4, T0, kState, gpr_off(rt + k));
            e.rev(false, T0, T0);
            e.str(4, T0, 14, 4U * k);
        } else {
            e.ldr(4, T0, 14, 4U * k);
            e.rev(false, T0, T0);
            e.str(4, T0, kState, gpr_off(rt + k));
        }
    }
    if (store) {
        e.ldr(8, 13, kSelf, epoch_off);
        e.ldr(8, 14, 13, 0);
        e.add_imm(true, 14, 14, 1);
        const auto untracked = e.cbz(true, 15);
        e.str(8, 14, 15, 0);
        e.bind_here(untracked);
    }
    const auto done = e.b();
    cold_begin();
    for (auto l : to_slow) e.bind_here(l);
    to_slow.clear();
    interp_call(ins, pc, i, false, false, 0, false);
    cold_end();
    e.bind_here(done);
    // lmw: the loaded registers now live in the state only
    if (!store)
        for (unsigned c = 0; c < kCacheCount; ++c)
            if (slot[c] >= static_cast<int>(rt) && slot[c] < 32) { slot[c] = -1; dirty[c] = false; }
    return true;
}

void Jit::Compiler::cr1_from_fpscr() {
    ld(13, o.fpscr);
    e.lsr_imm(false, 13, 13, 28);
    set_cr_field_reg(1, 13);
}

// Jit::set_fast_fp: one operation with the host's instructions (a in va, b in vb, c in vc)
void Jit::Compiler::fp_fast(fpu::Op op, bool single, u8 va, u8 vb, u8 vc, u8 out) {
    using F = fpu::Op;
    if (single && (op == F::Mul || op == F::MAdd || op == F::MSub || op == F::NMAdd || op == F::NMSub)) {
        // Dolphin Force25Bit: C's mantissa rounded to 25 bits (half up at bit 27)
        e.fmov_to_x(13, vc);
        e.and_imm(true, 14, 13, 0x8000000ULL);
        e.and_imm(true, 13, 13, 0xFFFFFFFFF8000000ULL);
        e.add(true, 13, 13, 14);
        e.fmov_from_x(3, 13);
        vc = 3;
    }
    switch (op) {
    case F::Add: e.fadd(out, va, vb); break;
    case F::Sub: e.fsub(out, va, vb); break;
    case F::Mul: e.fmul(out, va, vc); break;
    case F::Div: e.fdiv(out, va, vb); break;
    case F::MAdd: e.fmadd(out, va, vc, vb); break;   // a*c + b
    case F::MSub: e.fnmsub(out, va, vc, vb); break;  // a*c - b
    case F::NMAdd: e.fnmadd(out, va, vc, vb); break; // -(a*c + b)
    case F::NMSub: e.fmsub(out, va, vc, vb); break;  // b - a*c
    case F::Round: e.fcvt_s_from_d(out, vb); e.fcvt_d_from_s(out, out); return;
    default: break;
    }
    if (single) {
        e.fcvt_s_from_d(out, out);
        e.fcvt_d_from_s(out, out);
    }
}

bool Jit::Compiler::fp_native(u32 ins, u32 pc, u32 i) {
    using F = fpu::Op;
    const unsigned op = ins >> 26, fd = F_RT(ins), fa = F_RA(ins), fb = F_RB(ins), fc = (ins >> 6) & 31U;
    const unsigned xo5 = (ins >> 1) & 31U, xo10 = (ins >> 1) & 0x3FFU;
    const bool rc = F_RC(ins);
    enum class K { None, Arith, Pair, Sum, Scalar, Move, Sel, Cmp, Merge, ToInt };
    K k = K::None;
    F aop = F::Add;
    bool single = false;
    auto arith5 = [&](unsigned x, F& r) {
        switch (x) {
        case 18: r = F::Div; return true;
        case 20: r = F::Sub; return true;
        case 21: r = F::Add; return true;
        case 25: r = F::Mul; return true;
        case 28: r = F::MSub; return true;
        case 29: r = F::MAdd; return true;
        case 30: r = F::NMSub; return true;
        case 31: r = F::NMAdd; return true;
        default: return false;
        }
    };
    if (op == 63U) {
        if (arith5(xo5, aop)) k = K::Arith;
        else if (xo5 == 23U) k = K::Sel;
        else if (xo10 == 12U) { k = K::Arith; aop = F::Round; single = true; }
        else if ((xo10 == 14U || xo10 == 15U) && fast_fp) k = K::ToInt; // fctiw / fctiwz
        else if (xo10 == 0U || xo10 == 32U) k = K::Cmp;
        else if (xo10 == 40U || xo10 == 72U || xo10 == 136U || xo10 == 264U) k = K::Move;
    } else if (op == 59U) {
        if (arith5(xo5, aop)) { k = K::Arith; single = true; }
    } else if (op == 4U) {
        if (arith5(xo5, aop)) { k = K::Pair; single = true; }
        else if (xo5 == 10U || xo5 == 11U) { k = K::Sum; aop = F::Add; single = true; }
        else if (xo5 >= 12U && xo5 <= 15U) { k = K::Scalar; aop = xo5 <= 13U ? F::Mul : F::MAdd; single = true; }
        else if (xo5 == 23U) k = K::Sel;
        else if (xo10 == 0U || xo10 == 32U || xo10 == 64U || xo10 == 96U) k = K::Cmp;
        else if (xo10 == 40U || xo10 == 72U || xo10 == 136U || xo10 == 264U) k = K::Move;
        else if (xo10 == 528U || xo10 == 560U || xo10 == 592U || xo10 == 624U) k = K::Merge;
    }
    if (k == K::None) return false;
    const bool ps = op == 4U;
    to_slow.clear();

    // availability and FPSCR preconditions, once per block (see fp_guard)
    fp_guard(pc, i, ps, false,
             k == K::Arith || k == K::Pair || k == K::Sum || k == K::Scalar || k == K::Cmp || k == K::ToInt);

    auto load3 = [&](unsigned slot_a, unsigned slot_b, unsigned slot_c) {
        e.ldr_d(0, kState, fpr_off(fa, slot_a));
        e.ldr_d(1, kState, fpr_off(fb, slot_b));
        e.ldr_d(2, kState, fpr_off(fc, slot_c));
    };
    switch (k) {
    case K::ToInt:
        // fctiw / fctiwz with fast floating point (Dolphin JitArm64::fctiwx): FCVTNS
        // (nearest, ties to even: FPSCR[RN] is 0 here) or FCVTZS, both saturating to the
        // int32 range as the PowerPC does; a NaN gives 0x80000000; the high word is
        // the interpreter's (kUndefinedHigh). FPSCR not updated (fast mode).
        e.ldr_d(1, kState, fpr_off(fb, 0));
        if (xo10 == 15U) e.fcvtzs_w_from_d(T0, 1);
        else e.fcvtns_w_from_d(T0, 1);
        e.fcmp(1, 1);
        e.mov_imm(false, T1, 0x80000000U);
        e.csel(false, T0, T1, T0, Cond::VS);
        // a zero result from a negative operand (-0, -0.4) sets bit 32 (hardware
        // tests; Dolphin's interpreter does the same)
        e.ldr(8, T1, kState, fpr_off(fb, 0));
        e.lsr_imm(true, T1, T1, 63);
        e.cmp_imm(false, T0, 0);
        e.csel(true, T1, T1, ZR, Cond::EQ);
        e.orr(true, T0, T0, T1, Shift::LSL, 32);
        e.mov_imm(true, T2, 0xFFF8000000000000ULL);
        e.orr(true, T0, T2, T0);
        e.str(8, T0, kState, fpr_off(fd, 0));
        if (rc) cr1_from_fpscr();
        break;
    case K::Arith:
        load3(0, 0, 0);
        if (fast_fp) {
            fp_fast(aop, single, 0, 1, 2, 24);
            e.str_d(24, kState, fpr_off(fd, 0));
            if (single) e.str_d(24, kState, fpr_off(fd, 1));
            if (rc) cr1_from_fpscr();
            break;
        }
        fp_slot(aop, single, 0, 1, 2, 24);
        e.str_d(24, kState, fpr_off(fd, 0));
        if (single) e.str_d(24, kState, fpr_off(fd, 1));
        e.fmov_to_x(15, 24);
        e.mov(false, T3, T1);
        fp_commit(rc);
        break;
    case K::Pair: case K::Scalar: {
        // slot 0, then slot 1; FPSCR: exceptions of both, FI/FR/FPRF of slot 0
        const unsigned cslot0 = k == K::Scalar ? (xo5 & 1U) : 0U, cslot1 = k == K::Scalar ? (xo5 & 1U) : 1U;
        if (fast_fp) {
            load3(0, 0, cslot0);
            fp_fast(aop, true, 0, 1, 2, 24);
            load3(1, 1, cslot1);
            fp_fast(aop, true, 0, 1, 2, 25);
            e.str_d(24, kState, fpr_off(fd, 0));
            e.str_d(25, kState, fpr_off(fd, 1));
            if (rc) cr1_from_fpscr();
            break;
        }
        load3(0, 0, cslot0);
        fp_slot(aop, true, 0, 1, 2, 24);
        e.mov(false, 0, T1);
        e.mov(false, 1, T2);
        load3(1, 1, cslot1);
        fp_slot(aop, true, 0, 1, 2, 25);
        e.orr(false, T3, 0, T1);
        e.mov(false, T1, 0);
        e.mov(false, T2, 1);
        e.str_d(24, kState, fpr_off(fd, 0));
        e.str_d(25, kState, fpr_off(fd, 1));
        e.fmov_to_x(15, 24);
        fp_commit(rc);
        break;
    }
    case K::Sum: {
        // ps_sum0: ps0 = A0 + B1, ps1 = C1; ps_sum1: ps0 = C0, ps1 = A0 + B1
        e.ldr_d(0, kState, fpr_off(fa, 0));
        e.ldr_d(1, kState, fpr_off(fb, 1));
        e.ldr_d(25, kState, fpr_off(fc, xo5 == 10U ? 1U : 0U));
        if (fast_fp) {
            fp_fast(F::Add, true, 0, 1, 2, 24);
            e.str_d(24, kState, fpr_off(fd, xo5 == 10U ? 0U : 1U));
            e.str_d(25, kState, fpr_off(fd, xo5 == 10U ? 1U : 0U));
            if (rc) cr1_from_fpscr();
            break;
        }
        fp_slot(F::Add, true, 0, 1, 2, 24);
        e.str_d(24, kState, fpr_off(fd, xo5 == 10U ? 0U : 1U));
        e.str_d(25, kState, fpr_off(fd, xo5 == 10U ? 1U : 0U));
        e.fmov_to_x(15, 24);
        e.mov(false, T3, T1);
        fp_commit(rc);
        break;
    }
    case K::Move: {
        const unsigned slots = ps ? 2U : 1U;
        for (unsigned s = 0; s < slots; ++s) {
            e.ldr(8, 13, kState, fpr_off(fb, s));
            if (xo10 == 40U) e.eor_imm(true, 13, 13, kSign);
            else if (xo10 == 136U) e.orr_imm(true, 13, 13, kSign);
            else if (xo10 == 264U) e.and_imm(true, 13, 13, kMag);
            e.str(8, 13, kState, fpr_off(fd, s));
        }
        if (rc) cr1_from_fpscr();
        break;
    }
    case K::Merge: {
        e.ldr(8, 13, kState, fpr_off(fa, xo10 == 592U || xo10 == 624U ? 1U : 0U));
        e.ldr(8, 14, kState, fpr_off(fb, xo10 == 560U || xo10 == 624U ? 1U : 0U));
        e.str(8, 13, kState, fpr_off(fd, 0));
        e.str(8, 14, kState, fpr_off(fd, 1));
        if (rc) cr1_from_fpscr();
        break;
    }
    case K::Sel: {
        // D = (A is not a NaN and A >= 0) ? C : B ("GE" is false for unordered)
        const unsigned slots = ps ? 2U : 1U;
        for (unsigned s = 0; s < slots; ++s) {
            e.ldr_d(0, kState, fpr_off(fa, s));
            e.ldr_d(1, kState, fpr_off(fb, s));
            e.ldr_d(2, kState, fpr_off(fc, s));
            e.fcmp_zero(0);
            e.fcsel(s == 0U ? 24 : 25, 2, 1, Cond::GE);
        }
        for (unsigned s = 0; s < slots; ++s) e.str_d(s == 0U ? 24 : 25, kState, fpr_off(fd, s));
        if (rc) cr1_from_fpscr();
        break;
    }
    case K::Cmp: {
        // ordered operands only (NaNs set VXSNAN/VXVC: slow path); Rc is reserved
        const unsigned which = ps && xo10 >= 64U ? 1U : 0U, crf = (ins >> 23) & 7U;
        e.ldr_d(0, kState, fpr_off(fa, which));
        e.ldr_d(1, kState, fpr_off(fb, which));
        e.fcmp(0, 1);
        slow_if(Cond::VS);
        e.movz(false, T3, 2);
        e.movz(false, T4, 8);
        e.csel(false, T3, T4, T3, Cond::MI);
        e.movz(false, T4, 4);
        e.csel(false, T3, T4, T3, Cond::GT);
        ld(T0, o.fpscr);
        e.bfi(false, T0, T3, 12, 4);
        e.and_imm(false, T0, T0, ~u64{fpu::VX | fpu::FEX} & 0xFFFFFFFFULL);
        e.mov_imm(false, T4, fpu::VX_ALL);
        e.tst(false, T0, T4);
        e.cset(false, T4, Cond::NE);
        e.orr(false, T0, T0, T4, Shift::LSL, 29);
        st(T0, o.fpscr);
        set_cr_field_reg(crf, T3);
        break;
    }
    case K::None:
        break;
    }

    if (to_slow.empty()) return true; // nothing goes to the interpreter (moves, merges, ...)
    const auto done = e.b();
    cold_begin();
    for (auto l : to_slow) e.bind_here(l);
    to_slow.clear();
    interp_call(ins, pc, i, false, false, 0, false, true);
    cold_end();
    e.bind_here(done);
    return true;
}

bool Jit::Compiler::insn(u32 ins, u32 pc, u32 i, bool& ends) {
    ends = false;
    // sync / eieio / isync: nothing to do for the in-order interpreter (Cpu: done()),
    // nor here; no call into it (RE0: ~35k a second)
    if (((ins >> 26) == 31U && (((ins >> 1) & 0x3FFU) == 598U || ((ins >> 1) & 0x3FFU) == 854U)) ||
        ((ins >> 26) == 19U && ((ins >> 1) & 0x3FFU) == 150U))
        return true;
    {
        bool update = false;
        unsigned ureg = 0;
        const bool generic = !fp_class(ins, update, ureg) && interp_class(ins);
        if (generic && multiple(ins, pc, i)) return true;
    if (generic && dcbz(ins, pc, i)) return true;
        if (!generic && fp_mem(ins, pc, i)) return true;
        if (!generic && fp_psq(ins, pc, i)) return true;
        if (!generic && native_fp && fp_native(ins, pc, i)) return true;
        if (generic || fp_class(ins, update, ureg)) {
            interp_call(ins, pc, i, generic, update, ureg, true);
            return true;
        }
    }
    const unsigned op = ins >> 26;
    const unsigned rt = F_RT(ins), ra = F_RA(ins);
    const s32 simm = F_SIMM(ins);
    const u32 uimm = F_UIMM(ins);
    auto add_const = [&](Reg d, Reg s, u32 v) {
        if (v == 0U) { e.mov(false, d, s); return; }
        if (v < 4096U) { e.add_imm(false, d, s, v); return; }
        if (-v < 4096U) { e.sub_imm(false, d, s, -v); return; }
        if ((v & 0xFFFU) == 0U && v < (4096U << 12)) { e.add_imm(false, d, s, v >> 12, true); return; }
        e.mov_imm(false, T1, v);
        e.add(false, d, s, T1);
    };
    switch (op) {
    case 14: case 15: { // addi / addis
        const u32 v = op == 14U ? static_cast<u32>(simm) : static_cast<u32>(simm) << 16;
        // straight into rt's register (operands first: def may evict, never rA)
        if (ra == 0U) { e.mov_imm(false, def(rt), v); }
        else { const Reg s = get(ra); add_const(def(rt, ra), s, v); }
        return true;
    }
    case 12: case 13: { // addic / addic.
        const Reg s = get(ra);
        e.mov_imm(false, T1, static_cast<u32>(simm));
        e.adds(false, T0, s, T1);
        e.cset(false, T2, Cond::HS);
        set_ca_reg(T2);
        e.mov(false, def(rt, ra), T0);
        if (op == 13U) cr0_of(T0);
        return true;
    }
    case 8: { // subfic: simm - ra, CA = no borrow
        const Reg s = get(ra);
        e.mov_imm(false, T1, static_cast<u32>(simm));
        e.subs(false, T0, T1, s);
        e.cset(false, T2, Cond::HS);
        set_ca_reg(T2);
        e.mov(false, def(rt, ra), T0);
        return true;
    }
    case 7: { // mulli
        const Reg s = get(ra);
        e.mov_imm(false, T1, static_cast<u32>(simm));
        e.mul(false, T0, s, T1);
        e.mov(false, def(rt, ra), T0);
        return true;
    }
    case 10: case 11: { // cmpli / cmpi
        if ((ins & (1U << 21)) != 0U) return false;
        const Reg s = get(ra);
        const u32 v = op == 10U ? uimm : static_cast<u32>(simm);
        if (v < 4096U) e.cmp_imm(false, s, v);                          // immediate forms: no move
        else if (op == 11U && simm < 0 && simm > -4096) e.adds_imm(false, jit::ZR, s, static_cast<u32>(-simm)); // cmn
        else { e.mov_imm(false, T1, v); e.cmp(false, s, T1); }
        cr_from_flags(rt >> 2, op == 11U);
        return true;
    }
    case 24: case 25: case 26: case 27: case 28: case 29: { // ori oris xori xoris andi. andis.
        const unsigned rs = rt;
        const u32 v = (op & 1U) != 0U ? uimm << 16 : uimm;
        const Reg s = get(rs);
        const Reg d = def(ra, rs);
        if (op <= 25U) { if (v == 0U) e.mov(false, d, s); else if (!e.orr_imm(false, d, s, v)) { e.mov_imm(false, T1, v); e.orr(false, d, s, T1); } }
        else if (op <= 27U) { if (v == 0U) e.mov(false, d, s); else if (!e.eor_imm(false, d, s, v)) { e.mov_imm(false, T1, v); e.eor(false, d, s, T1); } }
        else { if (v == 0U) e.mov(false, d, ZR); else if (!e.and_imm(false, d, s, v)) { e.mov_imm(false, T1, v); e.and_(false, d, s, T1); } }
        if (op >= 28U) cr0_of(d);
        return true;
    }
    case 21: case 23: case 20: { // rlwinm / rlwnm / rlwimi
        const unsigned rs = rt, sh = F_RB(ins), mb = (ins >> 6) & 31U, me = (ins >> 1) & 31U;
        const u32 m = ppc_mask(mb, me);
        if (op != 20U) { // rlwinm / rlwnm straight into rA's register
            Reg d;
            if (op == 23U) {
                const Reg s = get(rs, sh), b = get(sh, rs);
                e.neg(false, T1, b);
                d = def(ra, rs, sh);
                e.rorv(false, d, s, T1);
            } else {
                const Reg s = get(rs, ra);
                d = def(ra, rs);
                if (sh == 0U) e.mov(false, d, s); else e.ror_imm(false, d, s, 32U - sh);
            }
            if (m != 0xFFFFFFFFU) e.and_imm(false, d, d, m);
            if (F_RC(ins)) cr0_of(d);
            return true;
        }
        if (op == 23U) {
            const Reg s = get(rs, sh), b = get(sh, rs);
            e.neg(false, T1, b);
            e.rorv(false, T0, s, T1);
        } else {
            const Reg s = get(rs, ra);
            if (sh == 0U) e.mov(false, T0, s); else e.ror_imm(false, T0, s, 32U - sh);
        }
        if (m != 0xFFFFFFFFU) e.and_imm(false, T0, T0, m);
        if (op == 20U) {
            const Reg old = get(ra, rs);
            if (m != 0xFFFFFFFFU) {
                if (m == 0U) e.mov(false, T0, old);
                else { e.and_imm(false, T1, old, ~m); e.orr(false, T0, T0, T1); }
            }
        }
        e.mov(false, def(ra, rs), T0);
        if (F_RC(ins)) cr0_of(T0);
        return true;
    }
    case 32: case 33: case 34: case 35: case 40: case 41: case 42: case 43:
    case 36: case 37: case 38: case 39: case 44: case 45: { // D-form integer loads/stores
        const bool update = (op & 1U) != 0U;
        const bool load = op <= 35U || (op >= 40U && op <= 43U);
        const unsigned size = (op <= 33U || op == 36U || op == 37U) ? 4U : ((op >= 40U) ? 2U : 1U);
        if (update && ra == 0U) return false;
        if (update && load && ra == rt) return false;
        const Reg base = get0(ra, rt);
        if (!load) value_reg_ = get(rt, ra);
        return load_store(ins, pc, i, size, load, update, op == 42U || op == 43U, false, rt, ra, base, simm, 255U);
    }
    case 18: return branch(ins, pc, i, 3, ends);
    case 16: return branch(ins, pc, i, 0, ends);
    case 19: {
        const unsigned xo = (ins >> 1) & 0x3FFU;
        if (xo == 16U) return branch(ins, pc, i, 1, ends);
        if (xo == 528U) return branch(ins, pc, i, 2, ends);
        if (xo == 0U) { // mcrf
            const unsigned bf = (ins >> 23) & 7U, bfa = (ins >> 18) & 7U;
            const Reg cr = sread(kCR, T0);
            if (cr != T0) e.mov(false, T0, cr);
            e.ubfx(false, T1, T0, 28U - 4U * bfa, 4);
            e.bfi(false, T0, T1, 28U - 4U * bf, 4);
            swrite(kCR, T0);
            return true;
        }
        const unsigned bt = rt, ba = ra, bb = F_RB(ins);
        auto crop = [&](auto f) {
            const Reg cr = sread(kCR, T0);
            if (cr != T0) e.mov(false, T0, cr);
            e.ubfx(false, T1, T0, 31U - ba, 1);
            e.ubfx(false, T2, T0, 31U - bb, 1);
            f(T1, T2);
            e.bfi(false, T0, T1, 31U - bt, 1);
            swrite(kCR, T0);
            return true;
        };
        switch (xo) {
        case 257: return crop([&](Reg a, Reg b) { e.and_(false, a, a, b); });                       // crand
        case 129: return crop([&](Reg a, Reg b) { e.bic(false, a, a, b); });                        // crandc
        case 289: return crop([&](Reg a, Reg b) { e.eor(false, a, a, b); e.eor_imm(false, a, a, 1); }); // creqv
        case 225: return crop([&](Reg a, Reg b) { e.and_(false, a, a, b); e.eor_imm(false, a, a, 1); }); // crnand
        case 33: return crop([&](Reg a, Reg b) { e.orr(false, a, a, b); e.eor_imm(false, a, a, 1); });  // crnor
        case 449: return crop([&](Reg a, Reg b) { e.orr(false, a, a, b); });                        // cror
        case 417: return crop([&](Reg a, Reg b) { e.eor_imm(false, b, b, 1); e.orr(false, a, a, b); }); // crorc
        case 193: return crop([&](Reg a, Reg b) { e.eor(false, a, a, b); });                        // crxor
        default: return false;
        }
    }
    case 31: return op31(ins, pc, i, ends);
    default: return false;
    }
}

// ---------------------------------------------------------------------------
// Runtime
// ---------------------------------------------------------------------------
Jit::Jit(Cpu& cpu, mem::Bus& bus) : cpu_(cpu), bus_(bus) {
    bus_write_epoch_ = bus_.write_epoch_pointer();
    if (jit::host_can_execute()) code_ = std::make_unique<jit::CodeBuffer>();
    bus_.set_code_invalidation_handler([this](u32 address, u32 size) { invalidate(address, size); });
    // deferred RAM contents: cached host pointers must not bypass the bus
    lazy_listener_ = bus_.add_lazy_listener([this] { tlb_flush(); });
}

Jit::~Jit() {
    fastmem_release();
    bus_.set_code_invalidation_handler(nullptr);
    bus_.remove_lazy_listener(lazy_listener_);
}

bool Jit::can_execute() const noexcept { return code_ != nullptr && code_->ok(); }

void Jit::clear() {
    tlb_flush();
    dispatch_.fill(DispatchEntry{});
    sites_.clear();
    pending_site_ = nullptr;
    for (auto& [page, list] : page_blocks_) { bus_.unmark_code_page(page << 12); store_map_page(page); }
    no_block_.clear();
    blocks_.clear();
    page_blocks_.clear();
    retired_blocks_.clear();
    fastmem_sites_.clear();
    if (code_) code_->reset();
}

void Jit::invalidate(u32 address, u32 size) {
    const u32 first = address >> 12, last = static_cast<u32>((static_cast<u64>(address) + (size == 0U ? 1U : size) - 1U) >> 12);
    for (u32 p = first; p <= last; ++p) {
        auto it = page_blocks_.find(p);
        if (it == page_blocks_.end()) continue;
        for (Block* b : it->second) {
            if (!b->valid) continue;
            auto hits = [&](u32 lo, u32 len) { return !(static_cast<u64>(address) + size <= lo || address >= lo + len); };
            bool hit = hits(b->pa, b->bytes);
            for (const auto& [ipa, ibytes] : b->inlined) hit = hit || hits(ipa, ibytes);
            if (!hit) continue;
            b->valid = false;
            dispatch_drop(b);
            ++stats_.invalidations;
            if (b == running_ || (current_pc_valid_ && current_pc_ - b->ea < b->bytes)) running_invalidated_ = true;
            unlink_incoming(b);
            auto bi = blocks_.find(b->ea);
            if (bi != blocks_.end() && bi->second.get() == b) {
                retired_blocks_.push_back(std::move(bi->second));
                blocks_.erase(bi);
            }
        }
        std::erase_if(it->second, [](Block* b) { return !b->valid; });
        std::erase_if(no_block_, [p](const auto& kv) { return (kv.second >> 12) == p; });
        if (it->second.empty()) { bus_.unmark_code_page(p << 12); store_map_page(p); page_blocks_.erase(it); }
        if (p == 0xFFFFFU) break;
    }
}

u32 Jit::helper_load(Jit* self, u32 ea, u32 size, JitExit* out) {
    Cpu& c = self->cpu_;
    u32 lo = 0, hi = 0, split = 0; u8 wimg = 0;
    if (!c.translate_data(ea, size, false, lo, hi, split, wimg).ok() || split != size) return 0;
    const u8* p = nullptr;
    if (!c.locked_cache_.empty()) {
        if (const auto it = c.locked_cache_.find(lo & ~31U); it != c.locked_cache_.end()) {
            if ((lo & 31U) + size > 32U) return 0; // crosses a line: the interpreter
            p = it->second + (lo & 31U);
        }
    }
    if (p == nullptr) p = self->bus_.ram_pointer(lo, size);
    if (p == nullptr) {
        // a hardware register (or memory the bus serves itself): read it here and go
        // on in the block, instead of leaving it and coming back through run() and the
        // interpreter (RE0: ~110k such loads/s, each a block exit and re-entry). Not
        // in the translation cache: the next one comes here again.
        // (with locked-cache lines, as Cpu::load: no line holds these bytes -> the bus)
        if (!self->mmio_loads_) return 0;
        if (!c.locked_cache_.empty() && c.locked_cache_.find((lo + size - 1U) & ~31U) != c.locked_cache_.end()) return 0;
        u64 v = 0;
        if (self->bus_.read(lo, size, v) != mem::BusStatus::Ok) return 0;
        out->value = static_cast<u32>(v);
        ++self->stats_.mmio_loads;
        return 1;
    }
    u32 v = 0;
    for (u32 k = 0; k < size; ++k) v = (v << 8) | p[k];
    out->value = v;
    self->tlb_fill(ea, false);
    return 1;
}

u32 Jit::helper_exec(Jit* self, u32 ins, u32 pc) {
    Cpu& c = self->cpu_;
    const CpuState& s = c.state_;
    bool update = false;
    unsigned ureg = 0;
    const bool fp = fp_class(ins, update, ureg);
    // FP unavailable or enabled FP exceptions: the interpreter handles it outside the block
    if (fp && ((s.msr & MSR_FP) == 0U || (s.msr & (MSR_FE0 | MSR_FE1)) != 0U)) return 0;
    u32 ea = 0, size = 0;
    bool store = false;
    const bool memory = fp ? fp_memory_operand(ins, s, ea, size, store) : interp_memory_operand(ins, s, ea, size, store);
    if (memory) {
        u32 lo = 0, hi = 0, split = 0; u8 wimg = 0;
        if (!c.translate_data(ea, size, store, lo, hi, split, wimg).ok() || split != size) return 0;
        // RAM, or bytes all in locked-cache lines (the interpreter reads and writes those)
        bool in_cache = !c.locked_cache_.empty();
        for (u32 line = lo & ~31U; in_cache && line <= ((lo + size - 1U) & ~31U); line += 32U)
            in_cache = c.locked_cache_.count(line) != 0U;
        if (!in_cache) {
            if (!c.locked_cache_.empty())
                for (u32 line = lo & ~31U; line <= ((lo + size - 1U) & ~31U); line += 32U)
                    if (c.locked_cache_.count(line) != 0U) return 0; // part cache, part memory
            if (self->bus_.ram_pointer(lo, size) == nullptr && !(store && (lo & ~0xFFFU) == kGatherPipePage)) return 0;
        }
    }
    self->running_invalidated_ = false;
    self->current_pc_ = pc;
    self->current_pc_valid_ = true;
    const u32 msr_before = s.msr;
    const Cpu::Outcome o = c.execute_one_for_jit(ins, pc);
    self->current_pc_valid_ = false;
    if (!o.ok() || c.fp_program_pending_) return 0; // precise: nothing was changed
    ++self->stats_.helper_steps;
    ++self->helper_ops_[op_key(ins)];
    if (self->running_invalidated_) return 2U;
    // mtmsr (as Dolphin's JitArm64::mtmsr, which checks for pending exceptions
    // after it): the block goes on when only MSR[EE] changed and no interrupt
    // became deliverable (the SDK's OSDisableInterrupts / OSRestoreInterrupts).
    // Any other change, or an interrupt to take, leaves for run(), which
    // re-checks its entry conditions before the next block.
    if (s.msr != msr_before) {
        if ((s.msr ^ msr_before) != MSR_EE) return 3U;
        if ((s.msr & MSR_EE) != 0U && (c.external_line_ || s.dec_pending)) return 3U;
    }
    // an FP load or store went through here because the translation cache missed:
    // fill it, so the next ones on that page take the translated path
    if (fp && memory) self->tlb_fill(ea, store);
    // dcbz went through here: fill the translation cache for its line's page
    if ((ins >> 26) == 31U && ((ins >> 1) & 0x3FFU) == 1014U) {
        const unsigned ra = (ins >> 16) & 31U, rb = (ins >> 11) & 31U;
        self->tlb_fill(((ra == 0U ? 0U : s.gpr[ra]) + s.gpr[rb]) & ~31U, true);
    }
    // lmw / stmw went through here (translation cache miss): fill it for that page
    if ((ins >> 26) == 46U || (ins >> 26) == 47U) {
        const unsigned ra = (ins >> 16) & 31U;
        const u32 d = static_cast<u32>(static_cast<s32>(static_cast<s16>(ins & 0xFFFFU)));
        self->tlb_fill((ra == 0U ? 0U : s.gpr[ra]) + d, (ins >> 26) == 47U);
    }
    // dcbst / dcbf / dcbi went through here because the translation cache missed: fill
    // it, so the next ones on that page stay on the translated path (as loads do)
    if ((ins >> 26) == 31U) {
        const u32 xo = (ins >> 1) & 0x3FFU;
        if (xo == 54U || xo == 86U || xo == 470U) {
            const unsigned ra = (ins >> 16) & 31U, rb = (ins >> 11) & 31U;
            self->tlb_fill((ra == 0U ? 0U : s.gpr[ra]) + s.gpr[rb], xo == 470U);
        }
    }
    return 1U;
}

u32 Jit::helper_store(Jit* self, u32 ea, u32 size, u32 value, u32 pc) {
    Cpu& c = self->cpu_;
    u32 lo = 0, hi = 0, split = 0; u8 wimg = 0;
    if (!c.translate_data(ea, size, true, lo, hi, split, wimg).ok() || split != size) return 0;
    if (!c.locked_cache_.empty()) {
        if (const auto it = c.locked_cache_.find(lo & ~31U); it != c.locked_cache_.end()) {
            if ((lo & 31U) + size > 32U) return 0; // crosses a line: the interpreter
            for (u32 k = 0; k < size; ++k) it->second[(lo & 31U) + k] = static_cast<u8>(value >> ((size - 1U - k) * 8U));
            self->bus_.count_cache_write();      // as Cpu::phys_write
            self->tlb_fill(ea, true);
            return 1U;
        }
    }
    // the write-gather pipe (physical 0x0C008000-0x0C008FFF, hw::pi::kGatherPipeBase):
    // GX commands the game writes word by word; stored here through the bus as the
    // interpreter does, without leaving the block (Dolphin's JIT writes the pipe inline)
    const bool pipe = (lo & ~0xFFFU) == kGatherPipePage;
    if (!pipe && self->bus_.ram_pointer(lo, size) == nullptr) return 0;
    self->running_invalidated_ = false;
    self->current_pc_ = pc;
    self->current_pc_valid_ = true;
    const mem::BusStatus s = self->bus_.write(lo, size, value, mem::AccessSource::Cpu);
    self->current_pc_valid_ = false;
    if (s != mem::BusStatus::Ok) return 0; // cannot happen for RAM; keep the interpreter's handling
    if (self->running_invalidated_) return 2U;
    if (!pipe) self->tlb_fill(ea, true);
    else ++self->stats_.pipe_stores;
    // the store scheduled an event before the end of this run (the GPU's command
    // processor after a FIFO burst): leave the block after it, so that it fires on time
    if (self->stop_flag_ != nullptr && *self->stop_flag_) { ++self->stats_.event_exits; return 2U; }
    return 1U;
}

void Jit::tlb_fill(u32 ea, bool write) {
    ++stats_.tlb_fill_calls;
    const CpuState& s = cpu_.state_;
    const u32 page = ea & ~0xFFFU;
    Translation t;
    if (!translate_without_page_table(s, page, write ? AccessType::Write : AccessType::Read, cpu_.config_.extended_bats, t) ||
        t.status != TranslateStatus::Ok)
        return;
    const u32 pp = t.physical & ~0xFFFU;
    u8* host = bus_.ram_pointer(pp, 0x1000U);
    bool locked = false;
    if (!cpu_.locked_pages_.empty() && cpu_.locked_pages_.count(pp >> 12) != 0U) {
        // a page of the locked cache (as the games' 0xE0000000 scratchpad): mapped only
        // when all its 128 lines are locked; its bytes then live in the Cpu's store
        host = cpu_.locked_page_host(pp);
        locked = true;
    }
    if (host == nullptr) return;
    if (write && !locked && (bus_.is_code_page(pp) || bus_.observes_cpu_writes() || bus_.is_watched_page(pp))) return;
    TlbEntry& en = tlb_[tlb_index(ea)];
    const u32 tag = page | tlb_salt_;
    const u64 base = static_cast<u64>(reinterpret_cast<std::uintptr_t>(host)) - page;
    if (en.base != base || en.phys_page != pp) { en.read_tag = 0; en.write_tag = 0; } // another page: drop both kinds
    en.base = base;
    en.phys_page = pp;
    en.epoch = locked ? nullptr : bus_.page_epoch_pointer(pp); // the bus has no page stamp for the cache
    en.uncached = (t.wimg & 0xCU) != 0U ? 1U : 0U;          // WIMG W or I
    (write ? en.write_tag : en.read_tag) = tag;
    ++stats_.tlb_fills;
}

void Jit::tlb_drop_writes_to(u32 phys_page) noexcept {
    for (auto& en : tlb_)
        if (en.write_tag != 0U && en.phys_page == phys_page) en.write_tag = 0;
}

void Jit::tlb_flush() noexcept { tlb_.fill(TlbEntry{}); }

void Jit::tlb_check_context() {
    const CpuState& s = cpu_.state_;
    TlbContext now;
    now.msr = s.msr & (MSR_DR | MSR_PR);
    now.hid4 = cpu_.config_.extended_bats ? (s.hid4 & HID4_SBE) : 0U;
    now.dbat = s.dbat;
    now.locked = cpu_.locked_cache_generation_;
    now.cpu_observers = bus_.observes_cpu_writes();
    now.watch_page = bus_.watching() ? (bus_.watch_address() >> 12) + 1U : 0U;
    if (!(now == tlb_context_)) {
        // only MSR[DR]/[PR] changed (interrupts into real mode and rfi back): the entries
        // of every such context stay, told apart by the salt in their tags. Anything else
        // (BATs, HID4, the locked cache, CPU-write observers, a watched page) empties it.
        TlbContext now_key = now, old_key = tlb_context_;
        now_key.msr = old_key.msr = 0;
        if (now_key == old_key) ++tlb_swaps_;
        else tlb_flush();
        tlb_salt_ = 1U + 2U * (((now.msr & MSR_DR) != 0U ? 1U : 0U) | ((now.msr & MSR_PR) != 0U ? 2U : 0U));
        // the watched page (diagnostics: who writes 0x800000CC) takes the slow path for
        // stores, the other pages keep their fastmem stores (with the whole map slow,
        // RE0 spent ~25 % of its translated code in slow stw/sth/stwu)
        if (now.watch_page != tlb_context_.watch_page) {
            const u32 before = tlb_context_.watch_page;
            tlb_context_.watch_page = now.watch_page;
            if (before != 0U) store_map_page(before - 1U);
            if (now.watch_page != 0U) store_map_page(now.watch_page - 1U);
        }
        tlb_context_ = now;
        fastmem_check_context();
        // fastmem stores only while no one needs to see every CPU write
        if (store_map_) store_map_base_ = reinterpret_cast<u64>(now.cpu_observers ? store_slow_all_.get() : store_map_.get());
    }
}

namespace {
// The native FP code assumes the host's default floating-point control: round to
// nearest, no flush-to-zero, no default-NaN mode, no trapping. Jit::run checks it.
bool host_fp_control_is_default() noexcept {
#if defined(__aarch64__)
    u64 fpcr = 0;
    asm volatile("mrs %0, fpcr" : "=r"(fpcr));
    return (fpcr & 0x03C09F00ULL) == 0U; // DN, FZ, RMode, trap enables
#else
    return true;
#endif
}
} // namespace

namespace {
// PC-relative instructions the emitter makes: word offset to the target (ADR: byte
// offset / 4, always a multiple of 4 here), or false for any other instruction
bool pcrel_target(u32 w, s64& off) {
    auto sx = [](u32 v, unsigned bits) { return static_cast<s64>(static_cast<s32>(v << (32U - bits)) >> (32U - bits)); };
    if ((w & 0x7C000000U) == 0x14000000U) { off = sx(w & 0x03FFFFFFU, 26); return true; }       // B, BL
    if ((w & 0xFF000010U) == 0x54000000U) { off = sx((w >> 5) & 0x7FFFFU, 19); return true; }   // B.cond
    if ((w & 0x7E000000U) == 0x34000000U) { off = sx((w >> 5) & 0x7FFFFU, 19); return true; }   // CBZ, CBNZ
    if ((w & 0x7E000000U) == 0x36000000U) { off = sx((w >> 5) & 0x3FFFU, 14); return true; }    // TBZ, TBNZ
    if ((w & 0x9F000000U) == 0x10000000U) {                                                    // ADR
        const s64 bytes = sx(((w >> 5) & 0x7FFFFU) << 2 | ((w >> 29) & 3U), 21);
        if ((bytes & 3) != 0) return false;
        off = bytes / 4;
        return true;
    }
    return false;
}
bool pcrel_set(u32& w, s64 off) {
    auto fits = [&](unsigned bits) { return off >= -(s64{1} << (bits - 1U)) && off < (s64{1} << (bits - 1U)); };
    if ((w & 0x7C000000U) == 0x14000000U) { if (!fits(26)) return false; w = (w & 0xFC000000U) | (static_cast<u32>(off) & 0x03FFFFFFU); return true; }
    if ((w & 0xFF000010U) == 0x54000000U || (w & 0x7E000000U) == 0x34000000U) {
        if (!fits(19)) return false;
        w = (w & 0xFF00001FU) | (static_cast<u32>(off) & 0x7FFFFU) << 5;
        return true;
    }
    if ((w & 0x7E000000U) == 0x36000000U) { if (!fits(14)) return false; w = (w & 0xFFF8001FU) | (static_cast<u32>(off) & 0x3FFFU) << 5; return true; }
    if ((w & 0x9F000000U) == 0x10000000U) {
        const s64 bytes = off * 4;
        if (bytes < -(s64{1} << 20) || bytes >= (s64{1} << 20)) return false;
        const u32 imm = static_cast<u32>(bytes) & 0x1FFFFFU;
        w = (w & 0x9F00001FU) | (imm & 3U) << 29 | (imm >> 2) << 5;
        return true;
    }
    return false;
}
} // namespace

bool Jit::Compiler::relayout() {
    std::vector<u32>& w = e.words();
    const u32 n = static_cast<u32>(w.size());
    // keep the regions whose skip branch (the word before) is a B to their end
    std::vector<ColdRegion> rs;
    for (const ColdRegion& r : cold) {
        s64 off = 0;
        if (r.begin == 0U || r.end > n || (w[r.begin - 1U] & 0xFC000000U) != 0x14000000U || !pcrel_target(w[r.begin - 1U], off) ||
            static_cast<s64>(r.begin - 1U) + off != static_cast<s64>(r.end))
            continue;
        if (!rs.empty() && r.begin < rs.back().end) continue;
        rs.push_back(r);
    }
    if (rs.empty()) return true;
    // new order: hot words (minus the skip branches), then each region + a B back
    constexpr u32 kDeleted = 0xFFFFFFFFU;
    std::vector<u32> where(n + 1U, kDeleted); // old index -> new index
    std::vector<u32> order;                   // new index -> old index (kDeleted: an added B)
    std::vector<u32> back_to;                 // for added Bs: old index of the target
    order.reserve(n + rs.size());
    std::size_t k = 0;
    for (u32 i = 0; i < n; ++i) {
        if (k < rs.size() && i == rs[k].begin - 1U) continue; // skip branch: removed
        if (k < rs.size() && i == rs[k].begin) { i = rs[k].end - 1U; ++k; continue; }
        where[i] = static_cast<u32>(order.size());
        order.push_back(i);
    }
    std::vector<u32> added; // new index of each added B
    for (const ColdRegion& r : rs) {
        for (u32 i = r.begin; i < r.end; ++i) { where[i] = static_cast<u32>(order.size()); order.push_back(i); }
        added.push_back(static_cast<u32>(order.size()));
        order.push_back(kDeleted);
        back_to.push_back(r.end);
    }
    where[n] = static_cast<u32>(order.size()); // one past the end (unused)
    // a removed skip branch stands for its target
    for (const ColdRegion& r : rs) where[r.begin - 1U] = where[r.end];
    std::vector<u32> out(order.size());
    std::size_t a = 0;
    for (u32 j = 0; j < order.size(); ++j) {
        if (order[j] == kDeleted) {
            out[j] = 0x14000000U;
            if (!pcrel_set(out[j], static_cast<s64>(where[back_to[a]]) - j)) return false;
            ++a;
            continue;
        }
        const u32 i = order[j];
        u32 word = w[i];
        s64 off = 0;
        if (pcrel_target(word, off)) {
            const s64 t = static_cast<s64>(i) + off;
            // inside the block: follow the target; outside (none today): same address
            const s64 nt = (t >= 0 && t <= static_cast<s64>(n)) ? static_cast<s64>(where[static_cast<u32>(t)]) : t;
            if (nt == static_cast<s64>(kDeleted) || !pcrel_set(word, nt - j)) return false;
        }
        out[j] = word;
    }
    auto map = [&](u32 i) { return where[i]; };
    for (u32& iw : insn_words) iw = map(iw);
    for (const ColdRegion& r : rs) cold_owners.emplace_back(where[r.begin], r.owner);
    hot_words = added.empty() ? static_cast<u32>(out.size()) : static_cast<u32>(where[rs.front().begin]);
    linked_entry = map(linked_entry);
    count_word = map(count_word);
    for (u32& s : sites) s = map(s);
    for (auto& [site, slow] : fm_sites) { site = map(site); slow = map(slow); }
    w = std::move(out);
    return true;
}

bool Jit::compile(u32 pc, u32 pa, std::vector<u32>& words, u32& count, std::string& error, u32* linked_offset,
                  std::vector<u32>* sites, std::vector<std::pair<u32, u32>>* fastmem_sites, std::vector<u32>* insn_words,
                  u32* hot_words) {
    Compiler c;
    c.fastmem = fastmem();
    c.fastmem_off = static_cast<u32>(reinterpret_cast<const char*>(&fastmem_base_) - reinterpret_cast<const char*>(this));
    c.store_map_off = static_cast<u32>(reinterpret_cast<const char*>(&store_map_base_) - reinterpret_cast<const char*>(this));
    c.stamps_off = static_cast<u32>(reinterpret_cast<const char*>(&page_stamps_) - reinterpret_cast<const char*>(this));
    c.fast_stores = c.fastmem && store_map_ != nullptr && page_stamps_ != 0U;
    c.link_ctx_off = static_cast<u32>(reinterpret_cast<const char*>(&link_context_) - reinterpret_cast<const char*>(this));
    c.native_fp = native_fp_;
    c.fast_fp = fast_fp_;
    c.gqr_now = cpu_.state().gqr;
    c.tlb_off = static_cast<u32>(reinterpret_cast<const char*>(tlb_.data()) - reinterpret_cast<const char*>(this));
    c.salt_off = static_cast<u32>(reinterpret_cast<const char*>(&tlb_salt_) - reinterpret_cast<const char*>(this));
    c.ext_line_addr = reinterpret_cast<u64>(&cpu_.external_line_);
    c.epoch_off = static_cast<u32>(reinterpret_cast<const char*>(&bus_write_epoch_) - reinterpret_cast<const char*>(this));
    c.dispatch_off = static_cast<u32>(reinterpret_cast<const char*>(dispatch_.data()) - reinterpret_cast<const char*>(this));
    if (time_.cycles_per_tick != 0U)
        c.time_off = static_cast<u32>(reinterpret_cast<const char*>(&time_) - reinterpret_cast<const char*>(this));
    c.exit_off = static_cast<u32>(reinterpret_cast<const char*>(&exit_) - reinterpret_cast<const char*>(this));
    c.rs_off = static_cast<u32>(reinterpret_cast<const char*>(&rs_base_) - reinterpret_cast<const char*>(this));
    c.return_stack = return_stack_;
    // both must be reachable with scaled LDR offsets from x21 (they are the first members)
    if (c.fastmem_off >= 32768U || (c.fastmem_off & 7U) != 0U || c.store_map_off >= 32768U || (c.store_map_off & 7U) != 0U ||
        c.stamps_off >= 32768U || (c.stamps_off & 7U) != 0U || c.tlb_off + 24U >= 16384U || c.salt_off >= 16384U || (c.salt_off & 3U) != 0U || c.epoch_off >= 32768U || (c.tlb_off & 7U) != 0U || (c.epoch_off & 7U) != 0U ||
        c.link_ctx_off >= 16384U || (c.link_ctx_off & 3U) != 0U || c.dispatch_off >= (1U << 24) ||
        (c.dispatch_off & 7U) != 0U || c.time_off + 24U >= 32768U || (c.time_off & 7U) != 0U ||
        c.exit_off + 16U >= 16384U || (c.exit_off & 7U) != 0U || c.rs_off + 8U >= 32768U || (c.rs_off & 7U) != 0U) {
        error = "Jit layout: translation cache out of reach";
        return false;
    }
    c.block_pc = pc;
    c.continue_after_bc = continue_after_bc_;
    c.follow_branches = follow_branches_;
    insn_pas_out_.clear();
    inline_ranges_out_.clear();
    bytes_out_ = 0;
    if (inline_calls_ && link_context_ != kNoContext)
        c.leaf_callee = [this, &c](u32 ea, u32& tpa) {
            if (!leaf_callee(ea, tpa)) return false;
            c.inline_end = leaf_end_;
            return true;
        };
    c.prologue();
    c.linked_entry_begin();
    count = 0;
    bool ended = false;
    u32 cur = pc;
    while (count < kMaxBlock) {
        if (count > 0U && (cur & 0xFFFU) == 0U && !(c.inline_ret != 0U && cur == c.inline_target))
            break; // stay inside one page (one fetch translation); an inlined callee may start a page
        const bool in_callee = c.inline_ret != 0U;
        const u32 ipa = in_callee ? c.inline_pa + (cur - c.inline_target) : pa + (cur - pc);
        const u8* p = bus_.ram_pointer(ipa, 4);
        if (p == nullptr) break;
        const u32 ins = (u32{p[0]} << 24) | (u32{p[1]} << 16) | (u32{p[2]} << 8) | p[3];
        const std::size_t mark = c.e.size();
        c.insn_words.push_back(static_cast<u32>(mark));
        const auto saved_slot = c.slot; const auto saved_dirty = c.dirty; const auto saved_use = c.last_use;
        const bool saved_g[4] = {c.g_fp, c.g_pse, c.g_lsqe, c.g_fpscr};
        const auto saved_exits = c.to_epilogue.size();
        const auto saved_sites = c.sites.size();
        const auto saved_cold = c.cold.size();
        const auto saved_fm = c.fm_sites.size();
        bool ends = false;
        c.redirect = 0;
        if (!c.insn(ins, cur, count, ends)) {
            // not translated: undo anything emitted and stop before it
            c.e.words().resize(mark);
            c.slot = saved_slot; c.dirty = saved_dirty; c.last_use = saved_use;
            c.g_fp = saved_g[0]; c.g_pse = saved_g[1]; c.g_lsqe = saved_g[2]; c.g_fpscr = saved_g[3];
            c.to_epilogue.resize(saved_exits);
            c.sites.resize(saved_sites);
            c.cold.resize(saved_cold);
            c.fm_sites.resize(saved_fm);
            c.cold_depth = 0;
            c.insn_words.pop_back();
            break;
        }
        insn_pas_out_.push_back(ipa);
        if (in_callee) {
            if (inline_ranges_out_.empty() || inline_ranges_out_.back().first != c.inline_pa)
                inline_ranges_out_.push_back({c.inline_pa, 0U});
            inline_ranges_out_.back().second = std::max(inline_ranges_out_.back().second, ipa + 4U - c.inline_pa);
        } else {
            bytes_out_ = std::max(bytes_out_, cur + 4U - pc);
        }
        ++count;
        cur = c.redirect != 0U ? c.redirect : cur + 4U;
        if (ends) { ended = true; break; }
    }
    if (count == 0U) { error = "first instruction not translated"; return false; }
    if (!ended) {
        if (count < kMaxBlock && (cur & 0xFFFU) != 0U) c.exit_const(cur, count, kExitFallback);
        else c.exit_link(cur, count);
    }
    c.linked_entry_finish(pc, count);
    c.epilogue();
    c.hot_words = static_cast<u32>(c.e.size());
    if (cold_layout_) {
        // a copy to fall back on: relayout may refuse (a branch out of range)
        const std::vector<u32> plain = c.e.words();
        const auto plain_sites = c.sites;
        const auto plain_fm = c.fm_sites;
        const auto plain_insn = c.insn_words;
        const u32 plain_linked = c.linked_entry;
        if (!c.relayout()) {
            c.e.words() = plain;
            c.sites = plain_sites;
            c.fm_sites = plain_fm;
            c.insn_words = plain_insn;
            c.cold_owners.clear();
            c.linked_entry = plain_linked;
            c.hot_words = static_cast<u32>(plain.size());
        }
    }
    cold_owners_out_ = std::move(c.cold_owners);
    if (insn_words != nullptr) *insn_words = std::move(c.insn_words);
    if (hot_words != nullptr) *hot_words = c.hot_words;
    words = std::move(c.e.words());
    if (linked_offset != nullptr) *linked_offset = c.linked_entry;
    if (sites != nullptr) *sites = std::move(c.sites);
    if (fastmem_sites != nullptr) *fastmem_sites = std::move(c.fm_sites);
    return true;
}

bool Jit::translate_for_test(u32 pc, std::vector<u32>& words, u32& guest_instructions, std::string& error) {
    link_check_context(); // as run() does before compiling
    const Translation t = translate(cpu_.state_, bus_, pc, AccessType::Fetch, cpu_.config_.extended_bats);
    if (t.status != TranslateStatus::Ok) { error = "fetch translation failed"; return false; }
    return compile(pc, t.physical, words, guest_instructions, error);
}

namespace {
// A block that is a busy-wait loop: at most 16 instructions ending in a branch back
// to its own first instruction (b, or bc without CTR decrement or link), the others
// loads without update, compares, add/logical immediates, rlwinm and register
// logical operations. No instruction may read a GPR that the loop writes unless an
// earlier instruction of the same iteration wrote it: each iteration then computes
// the same values from the same memory, and only another agent (an interrupt, a
// device, DMA) can end the wait. The System proves it again before skipping
// (System::try_idle_skip runs one iteration and compares the state).
bool busy_wait_loop(const u8* p, u32 count, u32 pc) {
    if (p == nullptr || count < 2U || count > 16U) return false;
    auto word = [&](u32 k) { return (u32{p[4 * k]} << 24) | (u32{p[4 * k + 1]} << 16) | (u32{p[4 * k + 2]} << 8) | p[4 * k + 3]; };
    const u32 last = word(count - 1U), lop = last >> 26;
    const u32 at = pc + 4U * (count - 1U);
    if ((last & 3U) != 0U) return false; // AA or LK
    if (lop == 18U) {
        if (at + static_cast<u32>(static_cast<s32>((last & 0x03FFFFFCU) << 6) >> 6) != pc) return false;
    } else if (lop == 16U) {
        if ((((last >> 21) & 31U) & 4U) == 0U) return false; // decrements CTR
        if (at + static_cast<u32>(static_cast<s32>(static_cast<s16>(last & 0xFFFCU))) != pc) return false;
    } else {
        return false;
    }
    struct Use { u32 reads{0}, writes{0}; };
    std::array<Use, 16> u{};
    for (u32 k = 0; k + 1U < count; ++k) {
        const u32 ins = word(k), op = ins >> 26;
        const unsigned rt = (ins >> 21) & 31U, ra = (ins >> 16) & 31U, rb = (ins >> 11) & 31U;
        auto bit = [](unsigned r) { return 1U << r; };
        Use& x = u[k];
        switch (op) {
        case 32: case 34: case 40: case 42:                     // lwz lbz lhz lha
        case 14: case 15:                                       // addi addis (rA = 0: none)
            x.reads = ra != 0U ? bit(ra) : 0U; x.writes = bit(rt); break;
        case 10: case 11: x.reads = bit(ra); break;             // cmpli cmpi
        case 21: case 24: case 25: case 26: case 27: case 28: case 29: // rlwinm ori oris xori xoris andi. andis.
            x.reads = bit(rt); x.writes = bit(ra); break;
        case 31: {
            const u32 xo = (ins >> 1) & 0x3FFU;
            switch (xo) {
            case 23: case 87: case 279: case 343:               // lwzx lbzx lhzx lhax
                x.reads = (ra != 0U ? bit(ra) : 0U) | bit(rb); x.writes = bit(rt); break;
            case 0: case 32: x.reads = bit(ra) | bit(rb); break; // cmp cmpl
            case 28: case 60: case 124: case 316: case 412: case 444: // and andc nor xor orc or
                x.reads = bit(rt) | bit(rb); x.writes = bit(ra); break;
            default: return false;
            }
            break;
        }
        default: return false;
        }
    }
    u32 written = 0;
    for (u32 k = 0; k + 1U < count; ++k) written |= u[k].writes;
    u32 so_far = 0;
    for (u32 k = 0; k + 1U < count; ++k) {
        if ((u[k].reads & written & ~so_far) != 0U) return false; // value carried from the previous iteration
        so_far |= u[k].writes;
    }
    return true;
}
} // namespace

Jit::Block* Jit::lookup_or_compile(u32 pc, u32 pa, std::string& error) {
    if (auto nb = no_block_.find(pc); nb != no_block_.end()) {
        if (nb->second == pa) return nullptr;
        no_block_.erase(nb);
    }
    auto it = blocks_.find(pc);
    if (it != blocks_.end()) {
        if (it->second->valid && it->second->pa == pa &&
            (it->second->inline_ctx == kNoContext || it->second->inline_ctx == link_context_))
            return it->second.get();
        dispatch_drop(it->second.get());
        retired_blocks_.push_back(std::move(it->second));
        blocks_.erase(it);
    }
    std::vector<u32> words, site_words, insn_words;
    std::vector<std::pair<u32, u32>> fm_words;
    u32 count = 0, linked_offset = 0, hot_words = 0;
    if (!compile(pc, pa, words, count, error, &linked_offset, &site_words, &fm_words, &insn_words, &hot_words)) {
        no_block_[pc] = pa;
        page_blocks_[pa >> 12];                 // keep the page tracked so a write clears the entry
        bus_.mark_code_page(pa & ~0xFFFU);
        store_map_page(pa >> 12);
        tlb_drop_writes_to(pa & ~0xFFFU);
        return nullptr;
    }
    const u32* code = code_->append(words);
    if (code == nullptr) { // full: start over
        clear();
        code = code_->append(words);
        if (code == nullptr) { error = code_->error(); return nullptr; }
    }
    auto b = std::make_unique<Block>();
    b->ea = pc; b->pa = pa; b->count = count; b->code = code; b->linked_offset = linked_offset;
    b->bytes = bytes_out_;
    b->insn_pas = std::move(insn_pas_out_);
    b->inlined = std::move(inline_ranges_out_);
    if (!b->inlined.empty()) { b->inline_ctx = link_context_; ++stats_.inlined_blocks; }
    b->insn_words = std::move(insn_words);
    b->cold_owners = std::move(cold_owners_out_);
    b->hot_words = hot_words;
    b->words = static_cast<u32>(words.size());
    b->busy_wait = b->bytes == count * 4U && busy_wait_loop(bus_.ram_pointer(pa, count * 4U), count, pc);
    Block* raw = b.get();
    for (const u32 w : site_words) sites_[code + w] = raw;
    for (const auto& [load, slow] : fm_words) fastmem_sites_[code + load] = FastmemSite{code + slow, 0U};
    blocks_[pc] = std::move(b);
    const u32 first = pa >> 12, last = (pa + raw->bytes - 1U) >> 12;
    for (u32 p = first; p <= last; ++p) { page_blocks_[p].push_back(raw); bus_.mark_code_page(p << 12); store_map_page(p); tlb_drop_writes_to(p << 12); }
    // the inlined callees' code: a write there invalidates this block too
    for (const auto& [ipa, ibytes] : raw->inlined)
        for (u32 p = ipa >> 12; p <= (ipa + ibytes - 1U) >> 12; ++p) {
            if (p >= first && p <= last) continue;
            page_blocks_[p].push_back(raw); bus_.mark_code_page(p << 12); store_map_page(p); tlb_drop_writes_to(p << 12);
        }
    ++stats_.blocks_compiled;
    return raw;
}

// A callee that can be compiled into its caller: up to kLeafMax instructions in one
// page, none a branch, sc, rfi or other op 19 (the last one is a plain blr), none
// writing LR (mtspr LR), fetched with the current translation (the block then belongs
// to this fetch context only: Block::inline_ctx).
bool Jit::leaf_callee(u32 ea, u32& pa) {
    constexpr u32 kLeafMax = 12;
    if ((ea & 3U) != 0U) return false;
    Translation t;
    if (!translate_without_page_table(cpu_.state_, ea, AccessType::Fetch, cpu_.config_.extended_bats, t) ||
        t.status != TranslateStatus::Ok)
        return false;
    const u32 room = (0x1000U - (ea & 0xFFFU)) / 4U;
    const u32 n = std::min(kLeafMax, room);
    const u8* p = bus_.ram_pointer(t.physical, n * 4U);
    if (p == nullptr) return false;
    for (u32 k = 0; k < n; ++k) {
        const u32 ins = u32{p[4 * k]} << 24 | u32{p[4 * k + 1]} << 16 | u32{p[4 * k + 2]} << 8 | p[4 * k + 3];
        if (ins == 0x4E800020U) { pa = t.physical; leaf_end_ = ea + 4U * k; return true; } // blr
        const u32 op = ins >> 26;
        // forward branches without LK or AA: a bc leaves the block when taken (the
        // function goes on from there as usual); a b within the function is followed
        if (op == 16U || op == 18U) {
            if ((ins & 3U) != 0U) return false;
            const s32 disp = op == 16U ? static_cast<s32>(static_cast<s16>(ins & 0xFFFCU)) : static_cast<s32>((ins & 0x03FFFFFCU) << 6) >> 6;
            if (disp <= 0 || (op == 16U && ((ins >> 21) & 4U) == 0U)) return false; // backward, or a CTR loop
            continue;
        }
        if (op == 17U || op == 19U) return false;
        if (op == 31U && ((ins >> 1) & 0x3FFU) == 467U && (((ins >> 16) & 31U) | ((ins >> 6) & 0x3E0U)) == 8U) return false; // mtlr
    }
    return false;
}

void Jit::link_check_context() {
    const CpuState& s = cpu_.state_;
    FetchContext now;
    now.msr = s.msr & (MSR_IR | MSR_PR);
    now.hid4 = cpu_.config_.extended_bats ? (s.hid4 & HID4_SBE) : 0U;
    now.ibat = s.ibat;
    for (std::size_t k = 0; k < contexts_.size(); ++k)
        if (contexts_[k] == now) { link_context_ = static_cast<u32>(k); return; }
    if (contexts_.size() >= kNoContext) { link_context_ = kNoContext; return; } // no more ids: no new links
    contexts_.push_back(now);
    link_context_ = static_cast<u32>(contexts_.size() - 1U);
}

// Makes `b` reachable from dispatch exits in the current context, under the same
// rule as link(): its fetch translation must not use the page table.
void Jit::dispatch_fill(Block* b) {
    if (link_context_ == kNoContext || !b->valid) return;
    if (b->inline_ctx != kNoContext && b->inline_ctx != link_context_) return; // its callees were translated in another
    DispatchEntry& d = dispatch_[(b->ea >> 2) & (kDispatchEntries - 1U)];
    const u32* entry = b->code + b->linked_offset;
    if (d.ea == b->ea && d.context == link_context_ && d.entry == entry) return;
    Translation t;
    if (!translate_without_page_table(cpu_.state_, b->ea, AccessType::Fetch, cpu_.config_.extended_bats, t) ||
        t.status != TranslateStatus::Ok || t.physical != b->pa)
        return;
    d = DispatchEntry{b->ea, link_context_, entry};
    ++stats_.dispatch_fills;
}

void Jit::set_timing(u64 cycles_per_instruction, u64 cycles_per_tick) {
    if (time_.cycles_per_tick != cycles_per_tick || time_.cpi != cycles_per_instruction) clear(); // blocks embed whether TB reads are translated
    time_.cpi = cycles_per_instruction;
    time_.cycles_per_tick = cycles_per_tick;
}

void Jit::dispatch_drop(const Block* b) noexcept {
    DispatchEntry& d = dispatch_[(b->ea >> 2) & (kDispatchEntries - 1U)];
    if (d.entry != nullptr && d.entry == b->code + b->linked_offset) d = DispatchEntry{};
}

// Patches `site` (in a valid block) to jump straight to `target` while the current
// translation context is active. Only for targets whose fetch translation does not
// use the page table (it then depends on nothing but that context).
void Jit::link(const u32* site, Block* target) {
    if (link_context_ == kNoContext || !target->valid) return;
    if (target->inline_ctx != kNoContext && target->inline_ctx != link_context_) return;
    const auto it = sites_.find(site);
    if (it == sites_.end() || !it->second->valid) return;
    Translation t;
    if (!translate_without_page_table(cpu_.state_, target->ea, AccessType::Fetch, cpu_.config_.extended_bats, t) ||
        t.status != TranslateStatus::Ok || t.physical != target->pa)
        return;
    const u32* entry = target->code + target->linked_offset;
    const auto delta = static_cast<s64>(entry - (site + 3));
    if (delta < -(s64{1} << 25) || delta >= (s64{1} << 25)) return;
    if (!code_->patch(site, Emitter::movz_encoding(false, T2, static_cast<u16>(link_context_))) ||
        !code_->patch(site + 3, Emitter::b_encoding(delta)))
        return;
    target->incoming.push_back(site);
    ++stats_.links;
}

void Jit::unlink_incoming(Block* b) {
    for (const u32* site : b->incoming) {
        (void)code_->patch(site, Emitter::movz_encoding(false, T2, static_cast<u16>(kNoContext)));
        (void)code_->patch(site + 3, Emitter::b_encoding(1)); // back to the stub that follows
    }
    b->incoming.clear();
}

bool Jit::resumes_after_interpreting(u32 ins) noexcept {
    const u32 op = ins >> 26;
    if (op == 19U) return ((ins >> 1) & 0x3FFU) == 50U; // rfi
    if (op != 31U) return false;
    switch ((ins >> 1) & 0x3FFU) {
    case 83: case 146:              // mfmsr mtmsr
    case 595: case 659:             // mfsr mfsrin
        return true;
    case 339:                       // mfspr, not of the time base / DEC (see plain_spr_read)
        return plain_spr_read(ins);
    default:
        return false;
    }
}

u32 Jit::op_key(u32 ins) noexcept {
    const u32 op = ins >> 26;
    u32 xo = 0;
    if (op == 19U || op == 31U || op == 63U) xo = (ins >> 1) & 0x3FFU;
    else if (op == 59U) xo = (ins >> 1) & 0x1FU;
    else if (op == 4U) xo = (ins >> 1) & 0x3FU;
    if (op == 63U && (xo & 0x10U) != 0U) xo &= 0x1FU; // A-form: the low five bits
    return (op << 16) | xo;
}

Jit::Result Jit::interpret() {
    ++stats_.interpreter_steps;
    return {cpu_.step(), 1};
}

Jit::Result Jit::run(u64 max_steps, u64 timebase_remainder) {
    time_.remainder = timebase_remainder;
    if (!can_execute() || max_steps == 0U) return interpret();
    CpuState& s = cpu_.state_;
    u64 total = 0;
    // Inside the budget nothing outside the CPU changes (no scheduler event, no
    // decrementer underflow) and translated code never changes MSR, so the entry
    // conditions checked here stay true from one block to the next.
    if (s.halted) return interpret();
    if (!host_fp_control_is_default()) return interpret(); // the native FP path relies on it
    tlb_check_context();
    link_check_context();
    pending_site_ = nullptr;
    if ((s.msr & (MSR_SE | MSR_BE | MSR_LE)) != 0U) return interpret();
    if ((s.msr & MSR_EE) != 0U && (cpu_.external_line_ || s.dec_pending)) return interpret();
    if ((s.msr & MSR_POW) != 0U && (s.hid0 & 0x00E00000U) != 0U) return interpret();
    using Fn = u32 (*)(CpuState*, JitExit*, Jit*);
    while (total < max_steps) {
        if (stop_flag_ != nullptr && *stop_flag_) break; // an event is due before max_steps
        const u32 pc = s.pc;
        if ((pc & 3U) != 0U) break;
        const Translation t = translate(s, bus_, pc, AccessType::Fetch, cpu_.config_.extended_bats);
        if (t.status != TranslateStatus::Ok) break;
        std::string error;
        Block* b = lookup_or_compile(pc, t.physical, error);
        if (b == nullptr) break;
        // back at a busy-wait loop after other work (or after one iteration of it):
        // return, so that the System can skip the wait (never linked to itself)
        if (b->busy_wait && total != 0U) { ++stats_.busy_wait_returns; break; }
        if (pending_site_ != nullptr) { link(pending_site_, b); pending_site_ = nullptr; }
        dispatch_fill(b);
        bool past = false;
        if (b->count > max_steps - total) {
            if (!overshoot_ || total != 0U) break;
            past = true;                // the only block of this call: it may end past the event
            ++stats_.overshoots;
        }
        if (!code_->make_executable()) break;
        running_ = b;
        running_invalidated_ = false;
        time_.steps_before = total;
        exit_ = {};
        exit_.limit = static_cast<u32>(std::min<u64>(past ? b->count : max_steps - total, 0xFFFFFFFFULL));
        const u32 kind = reinterpret_cast<Fn>(reinterpret_cast<std::uintptr_t>(b->code))(&s, &exit_, this);
        running_ = nullptr;
        const u64 steps = exit_.steps;
        cpu_.retired_ += steps;
        ++stats_.block_runs;
        stats_.block_steps += steps;
        if (total != 0U) ++stats_.chained;
        total += steps;
        if (kind == kExitRecheck) {
            ++stats_.recheck_exits;
            if (s.halted || (s.msr & (MSR_SE | MSR_BE | MSR_LE)) != 0U) break;
            if ((s.msr & MSR_EE) != 0U && (cpu_.external_line_ || s.dec_pending)) break;
            if ((s.msr & MSR_POW) != 0U && (s.hid0 & 0x00E00000U) != 0U) break;
            tlb_check_context();
            link_check_context();
            pending_site_ = nullptr;
            continue;
        }
        if (kind == kExitFallback) {
            ++stats_.fallback_exits;
            // the instruction the block stopped at: interpret it here when that is
            // safe, instead of a round trip through the caller for every one
            if (total >= max_steps || (s.pc & 3U) != 0U) break;
            const Translation ft = translate(s, bus_, s.pc, AccessType::Fetch, cpu_.config_.extended_bats);
            if (ft.status != TranslateStatus::Ok) break;
            const u8* p = bus_.ram_pointer(ft.physical, 4);
            if (p == nullptr) break;
            const u32 ins = (u32{p[0]} << 24) | (u32{p[1]} << 16) | (u32{p[2]} << 8) | p[3];
            ++fallback_ops_[op_key(ins)];
            if (!resumes_after_interpreting(ins)) break;
            const StepResult r = cpu_.step();
            ++stats_.interpreter_steps;
            ++stats_.resumed;
            ++total;
            if (r != StepResult::Executed) return {r, total};
            // the step may have changed MSR (mtmsr, rfi): the same entry
            // conditions as above, else the caller takes over; the translation
            // and link contexts follow MSR
            if (s.halted || (s.msr & (MSR_SE | MSR_BE | MSR_LE)) != 0U) break;
            if ((s.msr & MSR_EE) != 0U && (cpu_.external_line_ || s.dec_pending)) break;
            if ((s.msr & MSR_POW) != 0U && (s.hid0 & 0x00E00000U) != 0U) break;
            tlb_check_context();
            link_check_context();
            pending_site_ = nullptr;
            continue;
        }
        if (steps == 0U) break;
        pending_site_ = reinterpret_cast<const u32*>(static_cast<std::uintptr_t>(exit_.site));
    }
    pending_site_ = nullptr;
    if (total == 0U) return interpret(); // nothing translated applies here: the interpreter takes one step
    return {StepResult::Executed, total};
}

} // namespace orca::ppc

namespace orca::ppc {

bool Jit::in_code(const void* host) const noexcept {
    if (!code_ || code_->base() == nullptr) return false;
    const u8* p = static_cast<const u8*>(host);
    return p >= code_->base() && p < code_->base() + code_->used();
}

u32 Jit::guest_block_at(const void* host) const {
    // blocks are appended one after another: the block whose code starts last at or before `host`
    const u32* best = nullptr;
    u32 ea = 0;
    for (const auto& [addr, b] : blocks_) {
        if (b->code != nullptr && static_cast<const void*>(b->code) <= host && (best == nullptr || b->code > best)) {
            best = b->code;
            ea = b->ea;
        }
    }
    return ea;
}

} // namespace orca::ppc

namespace orca::ppc {

void Jit::classify_samples(const std::vector<const void*>& pcs, std::vector<u32>& keys) const {
    std::vector<const Block*> bs;
    bs.reserve(blocks_.size());
    for (const auto& [addr, b] : blocks_)
        if (b->code != nullptr) bs.push_back(b.get());
    std::sort(bs.begin(), bs.end(), [](const Block* a, const Block* b) { return a->code < b->code; });
    keys.clear();
    for (const void* p : pcs) {
        const u32* w = static_cast<const u32*>(p);
        auto it = std::upper_bound(bs.begin(), bs.end(), w, [](const u32* x, const Block* b) { return x < b->code; });
        if (it == bs.begin()) { keys.push_back(kSampleUnknown); continue; }
        const Block* b = *std::prev(it);
        const auto off = static_cast<u32>(w - b->code);
        if (off >= b->words) { keys.push_back(kSampleUnknown); continue; }
        u32 idx = 0, cold_flag = 0;
        if (off >= b->hot_words) {
            // the slow path of which instruction
            auto ci = std::upper_bound(b->cold_owners.begin(), b->cold_owners.end(), std::make_pair(off, 0xFFFFFFFFU));
            if (ci == b->cold_owners.begin()) { keys.push_back(kSampleCold); continue; }
            idx = std::prev(ci)->second;
            cold_flag = kSampleColdFlag;
        } else {
            auto ii = std::upper_bound(b->insn_words.begin(), b->insn_words.end(), off);
            if (ii == b->insn_words.begin()) { keys.push_back(kSampleEntry); continue; }
            idx = static_cast<u32>(std::prev(ii) - b->insn_words.begin());
        }
        const u8* g = idx < b->insn_pas.size() ? bus_.ram_pointer(b->insn_pas[idx], 4) : nullptr;
        if (g == nullptr) { keys.push_back(kSampleUnknown); continue; }
        keys.push_back(cold_flag | op_key(u32{g[0]} << 24 | u32{g[1]} << 16 | u32{g[2]} << 8 | g[3]));
    }
}

std::vector<std::pair<const void*, u32>> Jit::block_starts() const {
    std::vector<std::pair<const void*, u32>> v;
    v.reserve(blocks_.size());
    for (const auto& [addr, b] : blocks_)
        if (b->code != nullptr) v.emplace_back(static_cast<const void*>(b->code), b->ea);
    std::sort(v.begin(), v.end());
    return v;
}

} // namespace orca::ppc
