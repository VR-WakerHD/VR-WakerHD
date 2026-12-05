// Exact CPU-write tracking for guest memory (see write_watch.h for the protocol and its race argument).
#include "write_watch.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <vector>

#include "platform/host.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <signal.h>
#include <sys/mman.h>
#endif

namespace wwatch {
namespace {

// per page: kProt = read-only by us right now; kEver = armed at least once, so a write fault on the page
// is ours (guest memory is otherwise all read-write; the null-page guard is never armed)
constexpr uint8_t kProt = 1, kEver = 2;

uint8_t* g_base = nullptr;
uint64_t g_size = 0;
unsigned g_shift = 0;
uint64_t g_pages = 0;
std::atomic<uint64_t>* g_stamp = nullptr;  // newest write stamp per page
std::atomic<uint8_t>* g_flags = nullptr;
std::atomic<uint64_t> g_clock{1};
std::atomic<bool> g_active{false};
std::atomic<uint64_t> g_faults{0}, g_protected{0};
// (totals since the start, never reset: totals(), for the cheap always-on line; take_stats() resets the two above)
std::atomic<uint64_t> g_faultsTotal{0}, g_protectCallsTotal{0}, g_protectedTotal{0};
std::atomic<uint64_t> g_seq{0};                // advanced after each stamp is stored (write_seq)
std::atomic<uint64_t>* g_hint = nullptr;       // newest hint stamp per page (enable_hints)
std::atomic<bool> g_hints{false};
std::atomic<uint64_t> g_hint_calls{0}, g_hint_bytes{0};
// the two counters above only once a report has asked for them (take_hint_stats): two atomic adds less per hint
// (DCFlushRange and friends, about a thousand a frame) when no report reads them.
// WWHD_WWATCH_HINT_STATS=1: count from the start, as before.
std::atomic<bool> g_hint_stats{[] {
    const char* e = std::getenv("WWHD_WWATCH_HINT_STATS");
    return e && *e == '1';
}()};
std::atomic<uint64_t> g_protect_failures{0};  // pages arm() could not protect
// (probe, 2026-11-20: when the game first writes a watched page after a GX2DrawDone returned) armed by probe_mark,
// taken by the first write fault after it; ns of the steady clock
std::atomic<bool> g_probeArmed{false};
std::atomic<void (*)()> g_guard{nullptr};
std::atomic<void (*)()> g_faultGuard{nullptr};  // (not Windows: the signal handler's own, set_fault_guard)
std::atomic<int64_t> g_probeFirstNs{-1};
std::atomic<uint32_t> g_probeAddr{0};
std::atomic<int64_t> g_probeT0{0};
// arm() vs host writes: a page inside a pending kernel write must stay writable until the write ends
std::mutex g_m;
std::vector<std::pair<uint64_t, uint64_t>> g_pins;  // page ranges [first, last] of pending host writes

bool set_rw(uint64_t first, uint64_t count, bool writable) {
    void* p = g_base + (first << g_shift);
    size_t n = (size_t)(count << g_shift);
#ifdef _WIN32
    DWORD old;
    return VirtualProtect(p, n, writable ? PAGE_READWRITE : PAGE_READONLY, &old) != 0;
#else
    return mprotect(p, n, writable ? PROT_READ | PROT_WRITE : PROT_READ) == 0;
#endif
}

void stamp_page(uint64_t page, uint64_t v) {
    // monotonic: two threads faulting on one page may store out of order
    uint64_t cur = g_stamp[page].load(std::memory_order_relaxed);
    while (cur < v && !g_stamp[page].compare_exchange_weak(cur, v, std::memory_order_release, std::memory_order_relaxed)) {}
}

// a write fault at host address a: ours if the page was ever armed. Unprotect first, then stamp (the
// order the race argument in write_watch.h relies on). Async-signal-safe: atomics and one syscall.
bool on_write_fault(uintptr_t a) {
    if (!g_active.load(std::memory_order_acquire)) return false;
    uintptr_t off = a - (uintptr_t)g_base;
    if (a < (uintptr_t)g_base || off >= g_size) return false;
    uint64_t page = off >> g_shift;
    if (!(g_flags[page].load(std::memory_order_acquire) & kEver)) return false;
#ifdef _WIN32
    if (auto guard = g_guard.load(std::memory_order_acquire)) guard();  // (the frame overlap: before the write goes on)
#else
    if (auto guard = g_faultGuard.load(std::memory_order_acquire)) guard();  // (the same, async-signal-safe)
#endif
    if (!set_rw(page, 1, true)) return false;
    g_flags[page].fetch_and((uint8_t)~kProt, std::memory_order_acq_rel);
    stamp_page(page, g_clock.fetch_add(1, std::memory_order_acq_rel) + 1);
    g_seq.fetch_add(1, std::memory_order_acq_rel);
    g_faults.fetch_add(1, std::memory_order_relaxed);
    g_faultsTotal.fetch_add(1, std::memory_order_relaxed);
    if (g_probeArmed.load(std::memory_order_relaxed) && g_probeArmed.exchange(false, std::memory_order_acq_rel)) {
        g_probeFirstNs.store(std::chrono::steady_clock::now().time_since_epoch().count() - g_probeT0.load(), std::memory_order_release);
        g_probeAddr.store((uint32_t)off, std::memory_order_release);
    }
    return true;
}

#ifdef _WIN32
LONG CALLBACK veh(EXCEPTION_POINTERS* e) {
    const EXCEPTION_RECORD* r = e->ExceptionRecord;
    // ExceptionInformation[0] == 1: a write; [1]: the address
    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2 && r->ExceptionInformation[0] == 1 &&
        on_write_fault((uintptr_t)r->ExceptionInformation[1]))
        return EXCEPTION_CONTINUE_EXECUTION;
    return EXCEPTION_CONTINUE_SEARCH;
}
bool install_handler() { return AddVectoredExceptionHandler(1, veh) != nullptr; }
#else
struct sigaction g_old_segv, g_old_bus;
void handler(int sig, siginfo_t* si, void* uc) {
    // macOS reports a write to a read-only page as SIGBUS, Linux/Android as SIGSEGV
    if (on_write_fault((uintptr_t)si->si_addr)) return;
    // not ours: the crash handler (main.cpp) or whatever was installed before
    struct sigaction& o = sig == SIGBUS ? g_old_bus : g_old_segv;
    if (o.sa_flags & SA_SIGINFO) o.sa_sigaction(sig, si, uc);
    else if (o.sa_handler != SIG_DFL && o.sa_handler != SIG_IGN) o.sa_handler(sig);
    else { signal(sig, SIG_DFL); raise(sig); }
}
bool install_handler() {
    struct sigaction sa{};
    sa.sa_sigaction = handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    return sigaction(SIGSEGV, &sa, &g_old_segv) == 0 && sigaction(SIGBUS, &sa, &g_old_bus) == 0;
}
#endif

bool pinned(uint64_t page) {
    for (auto& [a, b] : g_pins)
        if (page >= a && page <= b) return true;
    return false;
}

bool page_range(uint32_t addr, uint32_t size, uint64_t& first, uint64_t& last) {
    if (!size || !g_active.load(std::memory_order_acquire)) return false;
    uint64_t end = std::min<uint64_t>((uint64_t)addr + size, g_size);
    if (addr >= end) return false;
    first = (uint64_t)addr >> g_shift;
    last = (end - 1) >> g_shift;
    return true;
}

}  // namespace

bool init(uint8_t* base, uint64_t size) {
    static std::once_flag once;
    std::call_once(once, [&] {
        size_t ps = host::page_size();
        if (!ps || (ps & (ps - 1))) return;
        unsigned shift = 0;
        while (((size_t)1 << shift) < ps) shift++;
        g_base = base;
        g_size = size;
        g_shift = shift;
        g_pages = size >> shift;
        // zero-filled on demand by the OS (calloc of this size maps fresh pages); 9 bytes per host page
        g_stamp = (std::atomic<uint64_t>*)calloc(g_pages, sizeof(std::atomic<uint64_t>));
        g_flags = (std::atomic<uint8_t>*)calloc(g_pages, sizeof(std::atomic<uint8_t>));
        if (!g_stamp || !g_flags || !install_handler()) return;
        g_active.store(true, std::memory_order_release);
    });
    return active();
}

bool active() { return g_active.load(std::memory_order_acquire); }

uint64_t arm(uint32_t addr, uint32_t size) {
    uint64_t t0 = g_clock.load(std::memory_order_acquire), first, last;
    if (!page_range(addr, size, first, last)) return t0;
    // fast path: every page is still protected (nothing written since some earlier arm)
    uint64_t p = first;
    while (p <= last && (g_flags[p].load(std::memory_order_acquire) & kProt)) p++;
    if (p > last) return t0;
    std::lock_guard<std::mutex> lk(g_m);
    uint64_t run = 0, runStart = 0;
    auto flush = [&] {
        if (!run) return;
        if (set_rw(runStart, run, false)) {
            g_protected.fetch_add(run, std::memory_order_relaxed);
            g_protectedTotal.fetch_add(run, std::memory_order_relaxed);
            g_protectCallsTotal.fetch_add(1, std::memory_order_relaxed);
        } else {
            // not protected (Linux: too many mappings, vm.max_map_count): writes would go unseen, so
            // the pages count as written now and stay unflagged; callers see a change on every check
            uint64_t v = g_clock.fetch_add(1, std::memory_order_acq_rel) + 1;
            for (uint64_t q = runStart; q < runStart + run; q++) {
                g_flags[q].fetch_and((uint8_t)~kProt, std::memory_order_acq_rel);
                stamp_page(q, v);
            }
            g_seq.fetch_add(1, std::memory_order_acq_rel);
            g_protect_failures.fetch_add(run, std::memory_order_relaxed);
        }
        run = 0;
    };
    for (; p <= last; p++) {
        // flag before protecting: a protected-flagged page is never writable (see write_watch.h)
        if ((g_flags[p].load(std::memory_order_acquire) & kProt) || pinned(p)) { flush(); continue; }
        g_flags[p].fetch_or(kProt | kEver, std::memory_order_acq_rel);
        if (!run) runStart = p;
        run++;
    }
    flush();
    return t0;
}

bool written_since(uint32_t addr, uint32_t size, uint64_t stamp) {
    uint64_t first, last;
    if (!page_range(addr, size, first, last)) return false;
    for (uint64_t p = first; p <= last; p++)
        if (g_stamp[p].load(std::memory_order_acquire) > stamp) return true;
    return false;
}

void host_write_begin(uint32_t addr, uint32_t size) {
    uint64_t first, last;
    if (!page_range(addr, size, first, last)) return;
    std::lock_guard<std::mutex> lk(g_m);
    g_pins.push_back({first, last});
    for (uint64_t p = first; p <= last; p++)
        if (g_flags[p].load(std::memory_order_acquire) & kProt) {
            set_rw(p, 1, true);
            g_flags[p].fetch_and((uint8_t)~kProt, std::memory_order_acq_rel);
        }
    uint64_t v = g_clock.fetch_add(1, std::memory_order_acq_rel) + 1;
    for (uint64_t p = first; p <= last; p++) stamp_page(p, v);
    g_seq.fetch_add(1, std::memory_order_acq_rel);
}

void host_write_end(uint32_t addr, uint32_t size) {
    uint64_t first, last;
    if (!page_range(addr, size, first, last)) return;
    std::lock_guard<std::mutex> lk(g_m);
    auto it = std::find(g_pins.begin(), g_pins.end(), std::make_pair(first, last));
    if (it != g_pins.end()) g_pins.erase(it);
    // stamped again after the data is in: a texture checked during the write is checked once more
    uint64_t v = g_clock.fetch_add(1, std::memory_order_acq_rel) + 1;
    for (uint64_t p = first; p <= last; p++) stamp_page(p, v);
    g_seq.fetch_add(1, std::memory_order_acq_rel);
}

bool changed_since(uint32_t addr, uint32_t size, uint64_t stamp) {
    uint64_t first, last;
    if (!page_range(addr, size, first, last)) return false;
    std::atomic<uint64_t>* hints = g_hints.load(std::memory_order_acquire) ? g_hint : nullptr;
    for (uint64_t p = first; p <= last; p++)
        if (g_stamp[p].load(std::memory_order_acquire) > stamp ||
            (hints && hints[p].load(std::memory_order_acquire) > stamp))
            return true;
    return false;
}

uint64_t write_seq() { return g_seq.load(std::memory_order_acquire); }
uint64_t clock_now() { return g_clock.load(std::memory_order_acquire); }

void enable_hints() {
    static std::once_flag once;
    std::call_once(once, [] {
        if (!active()) return;
        g_hint = (std::atomic<uint64_t>*)calloc(g_pages, sizeof(std::atomic<uint64_t>));
        if (g_hint) g_hints.store(true, std::memory_order_release);
    });
}

void hint(uint32_t addr, uint32_t size) {
    if (auto guard = g_guard.load(std::memory_order_acquire)) guard();  // (the frame overlap)
    if (!g_hints.load(std::memory_order_acquire) || size >= 0x10000000u) return;
    uint64_t first, last;
    if (!page_range(addr, size, first, last)) return;
    // a stamp newer than every arm() so far, the same order as a fault: stamp, then the sequence
    uint64_t v = g_clock.fetch_add(1, std::memory_order_acq_rel) + 1;
    for (uint64_t p = first; p <= last; p++) {
        uint64_t cur = g_hint[p].load(std::memory_order_relaxed);
        while (cur < v && !g_hint[p].compare_exchange_weak(cur, v, std::memory_order_release, std::memory_order_relaxed)) {}
    }
    g_seq.fetch_add(1, std::memory_order_acq_rel);
    if (!g_hint_stats.load(std::memory_order_relaxed)) return;
    g_hint_calls.fetch_add(1, std::memory_order_relaxed);
    g_hint_bytes.fetch_add(size, std::memory_order_relaxed);
    // (probe: a hint is the game's own "this range was written", for the ranges the buffer cache keeps by hints alone)
    if (g_probeArmed.load(std::memory_order_relaxed) && g_probeArmed.exchange(false, std::memory_order_acq_rel)) {
        g_probeFirstNs.store(std::chrono::steady_clock::now().time_since_epoch().count() - g_probeT0.load(), std::memory_order_release);
        g_probeAddr.store(addr, std::memory_order_release);
    }
}

void set_write_guard(void (*guard)()) { g_guard.store(guard, std::memory_order_release); }
void set_fault_guard(void (*guard)()) { g_faultGuard.store(guard, std::memory_order_release); }
void probe_mark() {
    g_probeFirstNs.store(-1, std::memory_order_relaxed);
    g_probeT0.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
    g_probeArmed.store(true, std::memory_order_release);
}
bool probe_take(int64_t& ns, uint32_t& addr) {
    g_probeArmed.store(false, std::memory_order_release);
    ns = g_probeFirstNs.exchange(-1, std::memory_order_acq_rel);
    addr = g_probeAddr.load(std::memory_order_acquire);
    return ns >= 0;
}
void take_stats(uint64_t& faults, uint64_t& protectedPages) {
    faults = g_faults.exchange(0, std::memory_order_relaxed);
    protectedPages = g_protected.exchange(0, std::memory_order_relaxed);
}

uint64_t protect_failures() { return g_protect_failures.load(std::memory_order_relaxed); }
void totals(uint64_t& faults, uint64_t& protectCalls, uint64_t& protectedPages) {
    faults = g_faultsTotal.load(std::memory_order_relaxed);
    protectCalls = g_protectCallsTotal.load(std::memory_order_relaxed);
    protectedPages = g_protectedTotal.load(std::memory_order_relaxed);
}

void take_hint_stats(uint64_t& calls, uint64_t& bytes) {
    g_hint_stats.store(true, std::memory_order_relaxed);
    calls = g_hint_calls.exchange(0, std::memory_order_relaxed);
    bytes = g_hint_bytes.exchange(0, std::memory_order_relaxed);
}

}  // namespace wwatch
