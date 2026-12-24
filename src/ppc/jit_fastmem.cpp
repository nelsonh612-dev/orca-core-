// Orca Core — fastmem for the JIT (see Jit::set_fastmem).
//
// As Dolphin's JIT: the guest address space is reserved once (4 GiB, no access) and
// RAM is mapped into it again, read only, at the guest addresses where it is seen.
// A translated integer load then reads `view + EA` directly. Two views:
//   * real: RAM at its physical addresses, for translation off (MSR[DR] = 0);
//   * translated: RAM at its BAT aliases 0x80000000 / 0xC0000000 | physical (MEM1 and
//     Wii MEM2 at 0x90000000 / 0xD0000000), each alias mapped only while the DBATs
//     translate all of it to that RAM (checked every 128 KiB, the smallest BAT block).
// Everything else in a view faults (MMIO, the locked cache, unmapped or non-standard
// addresses). The fault handler finds the load in fastmem_sites_ and rewrites it into a
// jump to the load's translation-cache path (the probe used without fastmem, whose
// misses reach the bus), which the compiler put after the block's fast paths. Without
// the rewrite, only that one execution goes there: for a page whose contents are
// deferred (Bus::set_lazy, protected in the views until filled), and for RAM that the
// current BATs do not show the standard way (up to 64 times per load, then the rewrite).
// When a locked-cache page lies on RAM the views cannot be used: a third, empty view
// (every load faults) is used then.
#include "orca/ppc/jit.hpp"
#include "orca/ppc/mmu.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>

#if defined(__linux__)
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>
#endif

namespace orca::ppc {

struct Jit::Fastmem {
    u8* real{nullptr};
    u8* xlat{nullptr};
    u8* empty{nullptr};
    std::size_t host_page{4096};
    std::vector<mem::Bus::RamBlock> blocks;
    // aliases in the translated view: one per (block, 0x8 / 0xC)
    struct Alias {
        u32 address{0}; // guest address of the block's first byte
        u32 block{0};   // index into blocks
        u32 mapped{0};  // bytes mapped from the block's start (the standard prefix; 0 = none)
    };
    std::vector<Alias> aliases;
    // deferred pages (guest physical, 4 KiB), protected in the views
    std::vector<u8> lazy;
    // memo of the last DBAT configuration checked
    bool have_key{false};
    std::array<BatPair, 8> dbat{};
    u32 hid4{0}, pr{0};
};

namespace {

#if defined(__linux__)
constexpr u64 kViewSize = 1ULL << 32;
constexpr int kMaxJits = 8;
std::atomic<Jit*> g_jits[kMaxJits];
struct sigaction g_old_segv {}, g_old_bus {};
std::atomic<bool> g_installed{false};

void chain(int sig, siginfo_t* info, void* ctx) {
    const struct sigaction& old = sig == SIGSEGV ? g_old_segv : g_old_bus;
    if ((old.sa_flags & SA_SIGINFO) != 0 && old.sa_sigaction != nullptr) { old.sa_sigaction(sig, info, ctx); return; }
    if (old.sa_handler == SIG_IGN) return;
    if (old.sa_handler == SIG_DFL || old.sa_handler == nullptr) {
        // re-raise with the default action: returning re-executes the faulting access
        struct sigaction dfl {};
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        sigaction(sig, &dfl, nullptr);
        return;
    }
    old.sa_handler(sig);
}

void on_fault(int sig, siginfo_t* info, void* ctx) {
    if (Jit::fastmem_fault(info->si_addr, ctx)) return;
    chain(sig, info, ctx);
}

void install_handler() {
    bool expected = false;
    if (!g_installed.compare_exchange_strong(expected, true)) return;
    struct sigaction sa {};
    sa.sa_sigaction = &on_fault;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &g_old_segv);
    sigaction(SIGBUS, &sa, &g_old_bus);
}

u8* reserve_view() {
    void* p = ::mmap(nullptr, kViewSize, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? nullptr : static_cast<u8*>(p);
}
bool map_ram_at(u8* at, const mem::Bus::RamBlock& b, u32 size = 0) {
    return ::mmap(at, size != 0U ? size : b.size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, b.fd, 0) != MAP_FAILED;
}
bool unmap_at(u8* at, u32 size) {
    return ::mmap(at, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) != MAP_FAILED;
}
#endif

} // namespace

bool Jit::set_fastmem(bool on) {
#if defined(__linux__) && (defined(__aarch64__) || defined(__x86_64__))
    if (!on) { fastmem_on_ = false; return false; }
    if (fm_) { fastmem_on_ = true; return true; }
    auto fm = std::make_unique<Fastmem>();
    fm->blocks = bus_.ram_blocks();
    if (fm->blocks.empty()) return false;
    for (const auto& b : fm->blocks)
        if (b.fd < 0) return false;
    const long hp = ::sysconf(_SC_PAGESIZE);
    fm->host_page = hp > 0 ? static_cast<std::size_t>(hp) : 4096U;
    for (const auto& b : fm->blocks)
        if ((b.base % fm->host_page) != 0U || (b.size % fm->host_page) != 0U) return false;
    fm->real = reserve_view();
    fm->xlat = reserve_view();
    fm->empty = reserve_view();
    auto fail = [&] {
        for (u8* v : {fm->real, fm->xlat, fm->empty})
            if (v != nullptr) ::munmap(v, kViewSize);
        return false;
    };
    if (fm->real == nullptr || fm->xlat == nullptr || fm->empty == nullptr) return fail();
    for (u32 k = 0; k < fm->blocks.size(); ++k) {
        const auto& b = fm->blocks[k];
        if (!map_ram_at(fm->real + b.base, b)) return fail();
        if (b.base < 0x20000000U && static_cast<u64>(b.base) + b.size <= 0x20000000U) {
            fm->aliases.push_back({0x80000000U | b.base, k, false});
            fm->aliases.push_back({0xC0000000U | b.base, k, false});
        }
    }
    fm->lazy.assign(mem::Bus::kEpochPages, 0);
    int slot = -1;
    for (int k = 0; k < kMaxJits; ++k) {
        Jit* expected = nullptr;
        if (g_jits[k].compare_exchange_strong(expected, this)) { slot = k; break; }
    }
    if (slot < 0) return fail();
    install_handler();
    fm_ = fm.release();
    // deferred ranges registered before: protect their pages
    if (bus_.lazy_ranges() != 0U)
        for (u32 p = 0; p < mem::Bus::kEpochPages; ++p)
            if (bus_.lazy_covers(p << 12, 0x1000U)) fastmem_lazy(p << 12, 0x1000U, true);
    lazy_range_listener_ = bus_.add_lazy_range_listener([this](u32 a, u32 s, bool added) { fastmem_lazy(a, s, added); });
    // stores: which physical pages a store may write through the view
    store_map_ = std::make_unique<u8[]>(kStoreMapPages);
    store_slow_all_ = std::make_unique<u8[]>(kStoreMapPages);
    std::memset(store_slow_all_.get(), 1, kStoreMapPages);
    for (u32 p = 0; p < kStoreMapPages; ++p) store_map_page(p);
    page_stamps_ = reinterpret_cast<u64>(bus_.page_epoch_pointer(0));
    store_map_base_ = reinterpret_cast<u64>(store_slow_all_.get()); // until the next context check
    fastmem_on_ = true;
    tlb_context_ = TlbContext{}; // the next run() picks the view
    tlb_context_.msr = 0xFFFFFFFFU;
    return true;
#else
    (void)on;
    return false;
#endif
}

void Jit::fastmem_release() noexcept {
#if defined(__linux__)
    if (!fm_) return;
    bus_.remove_lazy_range_listener(lazy_range_listener_);
    for (auto& j : g_jits) {
        Jit* expected = this;
        j.compare_exchange_strong(expected, nullptr);
    }
    for (u8* v : {fm_->real, fm_->xlat, fm_->empty})
        if (v != nullptr) ::munmap(v, kViewSize);
    delete fm_;
    fm_ = nullptr;
#endif
}

void Jit::store_map_page(u32 page) {
    if (!store_map_ || page >= kStoreMapPages) return;
    const u32 a = page << 12;
    const bool direct = page < mem::Bus::kEpochPages && bus_.is_ram(a, 0x1000U) && !bus_.is_code_page(a) &&
                        !bus_.is_watched_page(a) &&
                        bus_.page_epoch_pointer(a) != nullptr;
    store_map_[page] = direct ? 0U : 1U;
}

// Called from tlb_check_context when the data translation context changed.
void Jit::fastmem_check_context() {
#if defined(__linux__)
    if (!fm_) { fastmem_base_ = 0; return; }
    Fastmem& fm = *fm_;
    const CpuState& s = cpu_.state_;
    // a locked-cache page on RAM: the views would show RAM where the cache answers
    for (const auto& [page, lines] : cpu_.locked_pages_) {
        (void)lines;
        if (bus_.is_ram(page << 12, 0x1000U)) { fastmem_base_ = reinterpret_cast<u64>(fm.empty); return; }
    }
    if ((s.msr & MSR_DR) == 0U) { fastmem_base_ = reinterpret_cast<u64>(fm.real); return; }
    const u32 hid4 = cpu_.config_.extended_bats ? (s.hid4 & HID4_SBE) : 0U, pr = s.msr & MSR_PR;
    if (!fm.have_key || fm.dbat != s.dbat || fm.hid4 != hid4 || fm.pr != pr) {
        fm.have_key = true;
        fm.dbat = s.dbat;
        fm.hid4 = hid4;
        fm.pr = pr;
        stats_.fastmem_unmapped_ea = 0;
        for (auto& al : fm.aliases) {
            const auto& b = fm.blocks[al.block];
            // the standard prefix: 128 KiB chunks from the block's start whose translation
            // is the block's own physical address (a BAT may cover only part of a block, or
            // send its tail elsewhere: Wii games map EA 0x93800000 to MEM1). The rest of the
            // alias stays unmapped (faults go to the translation cache).
            u32 prefix = 0;
            for (u64 off = 0; off < b.size; off += 0x20000U) {
                const u32 at = static_cast<u32>(off);
                bool ok = true;
                for (const u32 o : {at, std::min<u32>(at + 0x1F000U, b.size - 0x1000U)}) {
                    Translation t;
                    if (!translate_without_page_table(s, al.address + o, AccessType::Read, cpu_.config_.extended_bats, t) ||
                        t.status != TranslateStatus::Ok || t.physical != b.base + o) {
                        ok = false;
                        if (stats_.fastmem_unmapped_ea == 0U) {
                            stats_.fastmem_unmapped_ea = al.address + o;
                            stats_.fastmem_unmapped_pa = t.status == TranslateStatus::Ok ? t.physical : 0xFFFFFFFFU;
                            stats_.fastmem_unmapped_want = b.base + o;
                        }
                        break;
                    }
                }
                if (!ok) break;
                prefix = static_cast<u32>(std::min<u64>(off + 0x20000U, b.size));
            }
            prefix = static_cast<u32>(prefix / fm.host_page * fm.host_page);
            if (prefix == al.mapped) continue;
            u8* at = fm.xlat + al.address;
            if (al.mapped != 0U) {
                if (!unmap_at(at, b.size)) continue;
                al.mapped = 0;
            }
            if (prefix == 0U || !map_ram_at(at, b, prefix)) continue;
            al.mapped = prefix;
            // deferred pages of the block stay hidden here too
            for (u32 off = 0; off < prefix; off += 0x1000U) {
                const u32 p = (b.base + off) >> 12;
                if (p < fm.lazy.size() && fm.lazy[p] != 0U) {
                    const std::size_t h = (off / fm.host_page) * fm.host_page;
                    ::mprotect(at + h, fm.host_page, PROT_NONE);
                }
            }
        }
    }
    fastmem_base_ = reinterpret_cast<u64>(fm.xlat);
    stats_.fastmem_aliases = static_cast<u32>(fm.aliases.size());
    stats_.fastmem_aliases_mapped = static_cast<u32>(std::count_if(fm.aliases.begin(), fm.aliases.end(), [&fm](const Fastmem::Alias& al) { return al.mapped == fm.blocks[al.block].size; }));
    stats_.fastmem_aliases_partial = static_cast<u32>(std::count_if(fm.aliases.begin(), fm.aliases.end(), [&fm](const Fastmem::Alias& al) { return al.mapped != 0U && al.mapped != fm.blocks[al.block].size; }));
#endif
}

// Deferred RAM contents added (hide the pages in the views) or gone (show them again
// when no deferred range is left on them).
void Jit::fastmem_lazy(u32 address, u32 size, bool added) {
#if defined(__linux__)
    if (!fm_ || size == 0U) return;
    Fastmem& fm = *fm_;
    const u32 first = address >> 12;
    const u32 last = static_cast<u32>((static_cast<u64>(address) + size - 1U) >> 12);
    for (u32 p = first; p <= last && p < fm.lazy.size(); ++p) {
        if (added) fm.lazy[p] = 1U;
        else if (!bus_.lazy_covers(p << 12, 0x1000U)) fm.lazy[p] = 0U;
    }
    // host pages of the range, in each view where the block is mapped
    const std::size_t hp = fm.host_page;
    for (const auto& b : fm.blocks) {
        const u64 lo = std::max<u64>(address, b.base), hi = std::min<u64>(static_cast<u64>(address) + size, static_cast<u64>(b.base) + b.size);
        if (lo >= hi) continue;
        // runs of host pages with the same protection: one mprotect per run and view
        // (an EFB copy covers ~150 pages; one call per page showed in the profile)
        auto apply = [&](u64 from, u64 to, int prot) {
            ::mprotect(fm.real + b.base + from, to - from, prot);
            for (const auto& al : fm.aliases)
                if (al.mapped != 0U && fm.blocks[al.block].base == b.base && from < al.mapped)
                    ::mprotect(fm.xlat + al.address + from, std::min<u64>(to, al.mapped) - from, prot);
        };
        u64 run_start = 0;
        int run_prot = -1;
        const u64 end = hi - b.base;
        u64 h = (lo - b.base) / hp * hp;
        for (; h < end; h += hp) {
            bool hidden = false;
            for (u64 g = h; g < h + hp; g += 0x1000U) {
                const u64 p = (b.base + g) >> 12;
                if (p < fm.lazy.size() && fm.lazy[p] != 0U) { hidden = true; break; }
            }
            const int prot = hidden ? PROT_NONE : PROT_READ | PROT_WRITE;
            if (prot != run_prot) {
                if (run_prot >= 0) apply(run_start, h, run_prot);
                run_start = h;
                run_prot = prot;
            }
        }
        if (run_prot >= 0) apply(run_start, h, run_prot);
    }
#else
    (void)address; (void)size; (void)added;
#endif
}

bool Jit::fastmem_fault(void* address, void* ucontext) noexcept {
#if defined(__linux__) && defined(__aarch64__)
    auto* uc = static_cast<ucontext_t*>(ucontext);
    const u64 pc = uc->uc_mcontext.pc;
    const u8* a = static_cast<const u8*>(address);
    for (auto& slot : g_jits) {
        Jit* j = slot.load(std::memory_order_acquire);
        if (j == nullptr || !j->fm_) continue;
        const Fastmem& fm = *j->fm_;
        const u8* view = nullptr;
        for (const u8* v : {fm.real, fm.xlat, fm.empty})
            if (a >= v && a < v + kViewSize) { view = v; break; }
        if (view == nullptr) continue;
        const auto it = j->fastmem_sites_.find(reinterpret_cast<const u32*>(pc));
        if (it == j->fastmem_sites_.end()) return false;
        const u32* slow = it->second.slow;
        const u64 off = static_cast<u64>(a - view);
        // RAM, and is it mapped in this view now?
        bool ram = false, mapped = false;
        u64 phys = off;
        if (view == fm.real) {
            for (const auto& b : fm.blocks)
                if (off >= b.base && off < static_cast<u64>(b.base) + b.size) { ram = mapped = true; break; }
        } else if (view == fm.xlat) {
            for (const auto& al : fm.aliases) {
                const auto& b = fm.blocks[al.block];
                if (off >= al.address && off < static_cast<u64>(al.address) + b.size) {
                    ram = true;
                    mapped = off - al.address < al.mapped;
                    phys = b.base + (off - al.address);
                    break;
                }
            }
        } else {
            ram = true; // the empty view (a locked-cache page on RAM): any address may be RAM
        }
        constexpr u32 kTransientLimit = 64;
        if (ram && mapped && (phys >> 12) < fm.lazy.size() && fm.lazy[phys >> 12] != 0U) {
            ++j->stats_.fastmem_deferred; // this time through the bus, which fills the range
        } else if (ram && !mapped && it->second.transient < kTransientLimit) {
            // RAM not shown in this context (BATs being set up, translation of a
            // locked-cache page): this time through the translation cache; a load that
            // keeps faulting so is moved there for good below
            ++it->second.transient;
            ++j->stats_.fastmem_transient;
        } else {
            const s64 d = (reinterpret_cast<const char*>(slow) - reinterpret_cast<const char*>(pc)) / 4;
            (void)j->code_->patch(reinterpret_cast<const u32*>(pc), 0x14000000U | (static_cast<u32>(d) & 0x03FFFFFFU));
            ++j->stats_.fastmem_patches;
        }
        uc->uc_mcontext.pc = reinterpret_cast<u64>(slow);
        return true;
    }
    return false;
#else
    (void)address; (void)ucontext;
    return false;
#endif
}

} // namespace orca::ppc
