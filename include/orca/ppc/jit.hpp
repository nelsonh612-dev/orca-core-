// Orca Core — PowerPC (Gekko/Broadway) to AArch64 JIT.
//
// Blocks of guest instructions are translated to native AArch64 code (emitter in
// orca/jit/a64_emitter.hpp, executable memory in orca/jit/code_buffer.hpp). The
// interpreter (Cpu) stays the reference and the fallback:
//   * A block contains only instructions the translator knows; it ends before the
//     first other instruction, which the interpreter then executes with Cpu::step().
//   * Translated code never raises a guest exception: a memory access that is not
//     plain RAM through a valid translation (MMIO, page crossing, locked cache, a
//     fault) leaves the block *before* that instruction, and the interpreter
//     executes it, exceptions included.
//   * run(max_steps) only enters a block whose length fits in max_steps, so the
//     System can keep scheduler events, the decrementer and interrupts exactly
//     where the interpreter would see them (see System::run).
//   * Guest stores into translated code invalidate the blocks of that page (bus
//     code-page tracking); a block that wrote into itself stops after the store.
// The generated code only runs on an AArch64 host (jit::host_can_execute()).
#pragma once
#include "orca/jit/a64_emitter.hpp"
#include "orca/jit/code_buffer.hpp"
#include "orca/ppc/cpu.hpp"

#include <array>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace orca::ppc {

// Written by translated code when it leaves a block.
struct JitExit {
    u32 steps{0};   // guest instructions completed (all blocks entered through links included)
    u32 value{0};   // scratch for memory helpers
    u32 limit{0};   // a linked block is entered only if steps + its length <= limit
    u32 unused{0};
    u64 site{0};    // link site of the exit taken (0: not a linkable exit)
};

class Jit {
public:
    Jit(Cpu& cpu, mem::Bus& bus);
    ~Jit();
    Jit(const Jit&) = delete;
    Jit& operator=(const Jit&) = delete;

    // True when translated code can run here (AArch64 host, executable memory).
    bool can_execute() const noexcept;

    struct Result {
        StepResult result{StepResult::Executed};
        u64 steps{0}; // interpreter-equivalent steps (each advances time by one instruction)
    };
    // Executes one translated block of at most max_steps instructions, or one
    // interpreter step when no block fits or applies. max_steps >= 1.
    // `timebase_remainder`: the caller's cycles not yet turned into time base ticks
    // (used with set_timing, see Time).
    Result run(u64 max_steps, u64 timebase_remainder = 0);
    // Off (default): run() never passes max_steps; a block longer than the steps left
    // is not entered and the interpreter steps up to the event, one call each. On: a
    // block run() starts with may end past max_steps (by less than its length), as
    // Dolphin's JIT lets the downcount go negative; the caller's event fires then.
    void set_overshoot(bool on) noexcept { overshoot_ = on; }

    // How the caller advances the time base: after every instruction it adds
    // `cycles_per_instruction` cycles and turns each `cycles_per_tick` of them into
    // a tick, but only between run() calls. With this set, mftb and mfspr of TBL /
    // TBU are translated and give the value the interpreter would read at that
    // instruction (Dolphin's JIT reads the time base inline too, from its timer
    // state). Without it (0) they end the block.
    void set_timing(u64 cycles_per_instruction, u64 cycles_per_tick);

    // After a block stops before an instruction it does not translate, run()
    // interprets that one instruction and goes on with the next block when it
    // cannot touch anything outside the CPU or the CPU's timing: MSR moves (the
    // SDK's OSDisableInterrupts / OSRestoreInterrupts), mfspr of plain SPRs, mfsr
    // and rfi. Not mtsr (segment registers are not part of the translation cache
    // key), not mftb or mfspr of the time base / DEC (the caller advances them
    // between calls), not memory accesses (MMIO) or mtspr (DEC, HID2, WPAR): those
    // go back to the caller, which accounts time and events first.
    static bool resumes_after_interpreting(u32 ins) noexcept;

    // Drops every block.
    void clear();

    // Native floating point (default on). Off: FP and paired-single arithmetic go
    // through the in-block interpreter call only (comparisons and measurements).
    // Takes effect for blocks compiled afterwards (call clear() to recompile).
    void set_native_fp(bool on) noexcept { native_fp_ = on; }
    // Fast floating point, as Dolphin's JIT: arithmetic with the host's instructions
    // and a rounding to single for single ops (the C operand of single products
    // rounded to 25 bits first, Dolphin's Force25Bit), without FPSCR exception, FI/FR
    // or FPRF updates and with the host's NaN propagation. Off (default): every result
    // and FPSCR bit as the interpreter, at many more host instructions per operation.
    void set_fast_fp(bool on) noexcept { fast_fp_ = on; }
    void set_cold_layout(bool on) noexcept { cold_layout_ = on; } // slow paths moved after the block (default on)
    void set_continue_after_bc(bool on) noexcept { continue_after_bc_ = on; } // side exits for forward bc (default on)
    void set_follow_branches(bool on) noexcept { follow_branches_ = on; }
    // bl pushes (return address, host code after it) on the host stack with a host bl,
    // and blr to that address returns with a host ret: predicted by the CPU's return
    // stack, no dispatch-table lookup (default on)
    void set_return_stack(bool on) noexcept { return_stack_ = on; }
    // small leaf calls compiled into the caller (default on)
    void set_inline_calls(bool on) { if (on != inline_calls_) { inline_calls_ = on; clear(); } }
    // Loads from hardware registers inside the block (default on): at the scheduler
    // time of the run() call, as a fallback resumed in place would see it
    // A flag that something outside the CPU set (an event scheduled by a store to a
    // hardware register, see core::Scheduler::watch_deadline): run() stops at the next
    // block boundary, and a hardware store leaves its block right after it.
    void set_stop_flag(const bool* flag) noexcept { stop_flag_ = flag; }
    void set_mmio_loads(bool on) noexcept { mmio_loads_ = on; } // forward b/bl in the page go on in the block (default on)
    // Fastmem, as Dolphin's JIT: integer loads of blocks compiled afterwards read the
    // guest address straight from a view of the address space (RAM mapped again at
    // its guest addresses: the physical ones for translation off, the BAT aliases
    // 0x8/0xC (MEM1) and 0x9/0xD (Wii MEM2) when the BATs map them the standard way),
    // one load instead of the translation-cache probe. Anything else in that view
    // faults: the signal handler turns that load into a jump to its slow path (the
    // bus) for good, or, for RAM whose contents are deferred (Bus::set_lazy), sends
    // that one execution there. Off (default). Returns whether it is on (needs RAM
    // backed by shared memory objects and a 64-bit Linux host).
    bool set_fastmem(bool on);
    bool fastmem() const noexcept { return fm_ != nullptr && fastmem_on_; }

    // Translation without execution (tests on any host): the AArch64 words of the
    // block at `pc` and how many guest instructions it covers (0 = none).
    bool translate_for_test(u32 pc, std::vector<u32>& words, u32& guest_instructions, std::string& error);

    struct Stats {
        u64 blocks_compiled{0}, block_runs{0}, block_steps{0}, interpreter_steps{0}, invalidations{0},
            fallback_exits{0};
        u64 event_exits{0};  // blocks left after a hardware store scheduled an event within the run
        u64 mmio_loads{0};   // loads from outside RAM (hardware registers) done by helper_load, in the block
        u64 helper_steps{0}; // block instructions executed by the in-block interpreter call (FP, PS, lmw/stmw, ...)
        u64 chained{0};      // blocks entered directly after another one inside the same run()
        u64 tlb_fills{0};    // translation-cache entries created by the load/store helpers
        u64 tlb_fill_calls{0}; // fill attempts (a refused one leaves that page on the helper path)
        u64 links{0};        // direct jumps patched between blocks
        u64 resumed{0};      // fallbacks interpreted inside run() before the next block
        u64 recheck_exits{0}; // blocks left after an MSR change (mtmsr) for run() to re-check
        u64 dispatch_fills{0}; // dispatch-table entries written (see dispatch_)
        u64 inlined_blocks{0}; // blocks compiled with a leaf call inlined
        u64 busy_wait_returns{0}; // run() returned before re-entering a busy-wait loop
        u64 pipe_stores{0};       // stores to the write-gather pipe made from a block
        u64 overshoots{0};        // blocks run although longer than the steps left (set_overshoot)
        u64 fastmem_patches{0};   // fastmem loads turned into jumps to their slow path (MMIO, unmapped, ...)
        u64 fastmem_deferred{0};  // fastmem loads sent once to the slow path (deferred RAM contents)
        u64 fastmem_transient{0}; // ... sent once: RAM not mapped in the view in this BAT context
        u32 fastmem_aliases{0}, fastmem_aliases_mapped{0}; // BAT aliases of RAM in the translated view
        u32 fastmem_aliases_partial{0};                    // mapped only up to a non-standard tail
        // the first alias left unmapped at the last context change: an effective address
        // whose translation is not the standard one (physical, ~0 = no translation)
        u32 fastmem_unmapped_ea{0}, fastmem_unmapped_pa{0}, fastmem_unmapped_want{0};
    };
    const Stats& stats() const noexcept { return stats_; }
    // Which instructions the in-block interpreter ran, and at which ones blocks
    // were left (fallback exits), by opcode: key = primary opcode << 16 | extended
    // opcode (bits 1-10 for 19 / 31 / 59 / 63, bits 1-6 for 4; 0 for the rest).
    const std::unordered_map<u32, u64>& helper_ops() const noexcept { return helper_ops_; }
    const std::unordered_map<u32, u64>& fallback_ops() const noexcept { return fallback_ops_; }
    static u32 op_key(u32 ins) noexcept;

    // Maximum guest instructions per block.
    static constexpr u32 kMaxBlock = 64;

    // Translation cache for loads and stores made by translated code (direct-mapped
    // by effective page). An entry maps a 4 KiB effective page that is decided
    // without the page table (translation off, or a BAT) onto RAM with no locked-cache
    // line; write entries also require a page without translated code. Tags are
    // (page | 1), 0 = empty; host address = base + EA.
    struct TlbEntry {
        u32 read_tag{0}, write_tag{0};
        u64 base{0};
        u64* epoch{nullptr}; // the page's write stamp in the bus (nullptr: not tracked)
        u32 phys_page{0};
        u32 uncached{0}; // the translation's WIMG has W or I (dcbz takes an alignment exception there)
    };
    static_assert(sizeof(TlbEntry) == 32, "the translated probe indexes 32-byte entries");
    static constexpr u32 kTlbEntries = 1024;
    // entry of a page: page-number bits 0-9 xor 10-19 (the translated probe computes the same)
    static constexpr u32 tlb_index(u32 ea) noexcept { return ((ea >> 12) ^ (ea >> 22)) & (kTlbEntries - 1U); }

private:
public:
    // Host profiler: whether `host` is in translated code, and the guest address of
    // the block it belongs to (0 if none).
    bool in_code(const void* host) const noexcept;
    u32 guest_block_at(const void* host) const;
    // (host code start, guest address) of every block, sorted by host address:
    // the profiler looks up many samples against one copy
    std::vector<std::pair<const void*, u32>> block_starts() const;
    // Host PCs inside translated code by what they run: op_key() of the guest
    // instruction, or kSampleEntry (block entry before the first instruction),
    // kSampleCold (slow paths after the epilogue), kSampleUnknown.
    static constexpr u32 kSampleEntry = 0xFFFFFFF0U, kSampleCold = 0xFFFFFFF1U, kSampleUnknown = 0xFFFFFFF2U;
    static constexpr u32 kSampleColdFlag = 0x80000000U; // | op_key: in that instruction's slow path
    void classify_samples(const std::vector<const void*>& pcs, std::vector<u32>& keys) const;
    const jit::CodeBuffer* code_buffer() const noexcept { return code_.get(); }

private:
    struct Block {
        u32 ea{0}, pa{0}, count{0};
        u32 bytes{0}; // guest bytes the block spans from pa (more than 4 * count when it followed a b)
        std::vector<u32> insn_pas; // physical address of each translated instruction
        // inlined leaf callees (their code's physical ranges) and the fetch context they
        // were translated in (0xFFFF: none inlined; only runs in that context)
        std::vector<std::pair<u32, u32>> inlined;
        u32 inline_ctx{0xFFFFU};
        const u32* code{nullptr};
        u32 linked_offset{0};                 // entry for linked jumps (after the prologue), in words
        bool valid{true};
        // a busy-wait loop (see busy_wait_loop in jit.cpp): run() returns to its
        // caller before entering it again, so the System can skip the wait
        bool busy_wait{false};
        std::vector<const u32*> incoming;     // link sites that jump here
        // profile: the word where each guest instruction's code starts, and where the
        // cold code (moved after the epilogue) starts (words().size() without any)
        std::vector<u32> insn_words;
        std::vector<std::pair<u32, u32>> cold_owners; // (first word of each slow-path region, its instruction)
        u32 hot_words{0}, words{0};
    };
    struct Compiler;
    friend struct Compiler;
    // Helpers called from translated code (AAPCS64, Jit* first).
    static u32 helper_load(Jit* self, u32 ea, u32 size, JitExit* out);
    static u32 helper_store(Jit* self, u32 ea, u32 size, u32 value, u32 pc);
    static u32 helper_exec(Jit* self, u32 ins, u32 pc);

    Result interpret();
    void tlb_fill(u32 ea, bool write);
    // Empties the translation cache and the one kept for the other context.
    void tlb_flush() noexcept;
    void tlb_drop_writes_to(u32 phys_page) noexcept;
    void tlb_check_context();
    void link_check_context();
    void link(const u32* site, Block* target);
    void unlink_incoming(Block* b);
    Block* lookup_or_compile(u32 pc, u32 pa, std::string& error);
    bool compile(u32 pc, u32 pa, std::vector<u32>& words, u32& count, std::string& error, u32* linked_offset = nullptr,
                 std::vector<u32>* sites = nullptr, std::vector<std::pair<u32, u32>>* fastmem_sites = nullptr,
                 std::vector<u32>* insn_words = nullptr, u32* hot_words = nullptr);
    // fastmem (jit_fastmem.cpp)
    struct Fastmem;
    Fastmem* fm_{nullptr}; // owned (fastmem_release)
    bool fastmem_on_{false};
    struct FastmemSite {
        const u32* slow;     // its translation-cache path
        u32 transient{0};    // faults while its RAM was not mapped the standard way
    };
    std::unordered_map<const u32*, FastmemSite> fastmem_sites_; // fastmem load -> where faults go
    void fastmem_check_context();
    void fastmem_lazy(u32 address, u32 size, bool added);
    void fastmem_release() noexcept;
public:
    // SIGSEGV/SIGBUS handler body: true when the fault was a fastmem load of a Jit
    static bool fastmem_fault(void* address, void* ucontext) noexcept;
private:
    void invalidate(u32 address, u32 size);

    // First members: translated code reaches them with small offsets from x21 (this);
    // the translation cache follows them (its entries are indexed from its start).
    u64* bus_write_epoch_{nullptr};
    u64 fastmem_base_{0}; // view of the address space used by fastmem loads (see set_fastmem)
    JitExit exit_{};      // near x21: the blocks reach it with scaled offsets (exit_off)
    // Return stack (Compiler::call_link / return_link): host sp at the C++ entry (the
    // stack is empty there; the epilogue goes back to it) and the lowest sp a push may
    // leave (kReturnStackBytes below)
    u64 rs_base_{0}, rs_limit_{0};
    // fastmem stores: byte per physical page (EA & 0x1FFFFFFF) >> 12, 0 = RAM with no
    // translated code that a store may write directly (then it stamps the page's write
    // epoch at page_stamps_); store_slow_all_ while the bus wants to see CPU writes
    u64 store_map_base_{0};
    u64 page_stamps_{0};
    // Block linking: a link site jumps to its target only while link_context_ (the
    // current instruction-translation context) equals the id patched into the site.
    u32 link_context_{kNoContext};
    static constexpr u32 kNoContext = 0xFFFFU;
    // Time base inputs read by translated code (offsets fixed: see ticks_before)
    struct Time {
        u64 remainder{0};        // + 0: caller's cycles not yet in the time base (run() entry)
        u64 cpi{0};              // + 8
        u64 cycles_per_tick{0};  // +16: 0 = time base reads not translated
        u64 steps_before{0};     // +24: steps run() completed before the current C++ block entry
    } time_{};
    // 1024 entries (4 MiB of guest pages): with 256 the working sets of RE0 and the
    // GBIE08 mansion kept evicting each other (over a million refills per second)
    // The data context (MSR[DR], MSR[PR]) in the low bits of each entry's tags: a page's
    // entry answers only in the context that filled it, so the entries of both contexts
    // stay when interrupts go to real mode and back with rfi (RE0: ~23k per s; emptying
    // the cache each time cost ~110k refills per s). The translated probe compares
    // tag ^ page with this value (odd: 1, 3, 5, 7; 0 is an empty tag).
    u32 tlb_salt_{1};
    std::array<TlbEntry, kTlbEntries> tlb_{};
    u64 tlb_swaps_{0};
public:
    u64 tlb_context_swaps() const noexcept { return tlb_swaps_; }
private:
    bool overshoot_{false};
    // Dispatch table for exits whose target is only known at run time (blr, bctr):
    // translated code looks the target up here and jumps to its linked entry
    // without returning to run() (as Dolphin's ARM64 dispatcher does with its
    // fast block map). Direct-mapped by (EA >> 2); an entry is used only while
    // link_context_ equals its context, under the same rule as a link.
    struct DispatchEntry {
        u32 ea{0}, context{kNoContext};
        const u32* entry{nullptr};
    };
    static constexpr u32 kDispatchEntries = 1024;
    std::array<DispatchEntry, kDispatchEntries> dispatch_{};
    void dispatch_fill(Block* b);
    void dispatch_drop(const Block* b) noexcept;
    struct FetchContext {
        u32 msr{0}, hid4{0};
        std::array<BatPair, 8> ibat{};
        bool operator==(const FetchContext&) const = default;
    };
    std::vector<FetchContext> contexts_;                  // id = index
    std::unordered_map<const u32*, Block*> sites_;        // link site -> block containing it
    const u32* pending_site_{nullptr};
    u32 current_pc_{0};                                   // store/in-block instruction being executed by a helper
    bool current_pc_valid_{false};
    // What the cached translations depend on (checked at every run())
    struct TlbContext {
        u32 msr{0}, hid4{0};
        std::array<BatPair, 8> dbat{};
        u64 locked{0};
        bool cpu_observers{false};
        u32 watch_page{0}; // watched physical page + 1, 0 = none
        bool operator==(const TlbContext&) const = default;
    } tlb_context_{};

    Cpu& cpu_;
    mem::Bus& bus_;
    std::unique_ptr<jit::CodeBuffer> code_;
    std::unordered_map<u32, std::unique_ptr<Block>> blocks_;     // by guest effective address
    std::unordered_map<u32, std::vector<Block*>> page_blocks_;   // physical page -> blocks
    // Addresses (effective -> physical) whose first instruction is not translated:
    // the interpreter runs them without a new translation attempt. Dropped with the
    // page's blocks when its code changes.
    std::unordered_map<u32, u32> no_block_;
    std::vector<std::unique_ptr<Block>> retired_blocks_;         // invalid, kept until clear()
    Block* running_{nullptr};
    bool running_invalidated_{false};
    bool native_fp_{true};
    bool fast_fp_{false};
    std::size_t lazy_listener_{0};
    bool cold_layout_{true}; // slow paths after the epilogue (Compiler::relayout)
    bool continue_after_bc_{true}; // blocks go on after a forward bc (Compiler::side_exit)
    bool follow_branches_{true};   // blocks go on at the target of a forward b/bl in the same page
    bool return_stack_{true};
    const bool* stop_flag_{nullptr};
    bool mmio_loads_{true};        // helper_load reads hardware registers itself (no exit to the interpreter)
    std::vector<std::pair<u32, u32>> cold_owners_out_; // compile() -> lookup_or_compile
    std::vector<u32> insn_pas_out_;     // compile() -> lookup_or_compile
    std::vector<std::pair<u32, u32>> inline_ranges_out_;
    bool inline_calls_{true};
    bool leaf_callee(u32 ea, u32& pa);
    u32 leaf_end_{0}; // leaf_callee: address of the callee's blr
    u32 bytes_out_{0};
    static constexpr u32 kStoreMapPages = 0x20000; // 512 MiB of physical space
    std::unique_ptr<u8[]> store_map_, store_slow_all_;
    void store_map_page(u32 page); // recompute one entry (code marked or unmarked)
    std::size_t lazy_range_listener_{0};
    Stats stats_;
    std::unordered_map<u32, u64> helper_ops_, fallback_ops_;
};

} // namespace orca::ppc
