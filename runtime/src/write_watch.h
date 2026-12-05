// Exact CPU-write tracking for guest memory ranges (texture change detection, Vulkan buffer cache).
//
// The game writes textures in place without always announcing it: GX2Invalidate(TEXTURE) on the exact
// range is optional on the console (the GPU reads memory directly), and the game mostly sends the
// "invalidate everything" form, which says nothing about which memory changed. Hashing every sampled
// texture every frame is too slow, and sampling it sparsely misses changes (stale textures for up to
// the periodic full check). Instead the renderers write-protect the host pages of each texture they
// have uploaded: the first CPU write to such a page (guest code, HLE memcpy, save-state restore ...)
// faults once, the handler records a write stamp for the page and makes it writable again, and the
// next lookup of a texture on that page sees the newer stamp and re-hashes the texture in full.
// Untouched textures cost one stamp comparison per page per frame and no hashing at all.
//
// Correctness of the race between arm() (render thread) and the fault handler (any thread): arm()
// reads the clock, then protects; the handler unprotects, then stamps. A write that slips in before
// the protection lands before the caller's hash (which follows arm()); a write after it faults and is
// stamped later than the clock value arm() returned. A page flagged protected is always read-only
// (the handler clears the flag only after unprotecting; arm() sets it before protecting).
//
// Kernel writes into protected pages fail instead of faulting (read(2) returns EFAULT, ReadFile
// ERROR_NOACCESS): host code that lets the kernel write guest memory brackets the call with
// HostWrite (fs.cpp's FSReadFile does).
//
// Debugging: the faults are expected. lldb stops on each one unless told otherwise
// (`process handle -p true -s false -n false SIGBUS SIGSEGV`, and on macOS
// `settings set platform.plugin.darwin.ignored-exceptions EXC_BAD_ACCESS`).
//
// Not covered: GPU writes into guest memory (neither renderer has any: render targets stay in GPU
// textures, marked gpuWritten). If page protection is unavailable, active() is false and the renderers
// keep their sampling fallback.
//
// Explicit guest signals (hints): DCFlushRange/DCStoreRange and GX2Invalidate of vertex or uniform
// buffers say "this range was written". Once a consumer calls enable_hints(), hint() stamps the pages
// in a second stamp array; changed_since() checks both arrays, written_since() (textures) only the
// fault stamps, so texture checks do not change. Hints are redundant with the faults for CPU writes
// into armed pages; they are the explicit second line (Cemu's buffer cache uses them alone).
//
// write_seq() advances after every stamp (fault, host write, hint) is stored: a consumer that saw no
// change of a range while write_seq() read S, and reads S again later, knows that nothing was stamped
// in between and can skip the page scan.
#pragma once
#include <cstddef>
#include <cstdint>

namespace wwatch {

// Tracks [base, base + size) (the guest address space). Called once; later calls are ignored.
// Returns false when write tracking cannot be used on this host.
bool init(uint8_t* base, uint64_t size);
bool active();

// Write-protects the pages of [addr, addr + size) (guest addresses) and returns the stamp to keep:
// a later written_since(..., stamp) on the same range is true iff a write may have reached it after
// this call. Hash the range only after arming it.
uint64_t arm(uint32_t addr, uint32_t size);
bool written_since(uint32_t addr, uint32_t size, uint64_t stamp);
// written_since, or a hint for one of the pages newer than stamp
bool changed_since(uint32_t addr, uint32_t size, uint64_t stamp);
uint64_t write_seq();
// the stamp clock now, without protecting anything: a range copied after this call and checked later with
// changed_since(..., stamp) shows the hints (and the faults of pages armed by others) since (Vulkan buffer cache: its
// dynamic ranges, validated by the guest's hints alone)
uint64_t clock_now();

// Explicit guest signals (see above). hint() is a no-op until enable_hints(); any thread. Ranges of
// 256 MiB or more ("everything") are ignored, as GX2Invalidate's texture handling does.
void enable_hints();
void hint(uint32_t addr, uint32_t size);

// Brackets a kernel write (fread/ReadFile) into guest memory: the pages stay writable meanwhile and
// count as written.
void host_write_begin(uint32_t addr, uint32_t size);
void host_write_end(uint32_t addr, uint32_t size);
struct HostWrite {
    uint32_t addr, size;
    HostWrite(uint32_t a, uint32_t n) : addr(a), size(n) { host_write_begin(a, n); }
    ~HostWrite() { host_write_end(addr, size); }
};

// (probe, 2026-11-20) probe_mark: from now, the first write fault on an armed page records its time; probe_take: that
// time in ns after the mark (false: none yet) and its guest address. Used to measure how soon the game rewrites the
// render thread's inputs after a GX2DrawDone returns
// (2026-11-20, the frame overlap: gx2_core.cpp overlap_wait) called at the start of every hint, and of every write
// fault on Windows, while set: the game thread may have to wait there for the render thread before it writes on
void set_write_guard(void (*guard)());
// (2026-11-27, Linux and Android) called in the write fault's signal handler, before the page is made writable: the
// same wait as set_write_guard's, which cannot run there (a mutex and condition variable). The guard must be
// async-signal-safe: atomics, clock_gettime and nanosleep only
void set_fault_guard(void (*guard)());
void probe_mark();
bool probe_take(int64_t& ns, uint32_t& addr);
// statistics for the renderers' periodic report: write faults and pages protected since the last call
void take_stats(uint64_t& faults, uint64_t& protectedPages);
// hints since the last call: calls and bytes covered (counted from the first call on; WWHD_WWATCH_HINT_STATS=1: always)
void take_hint_stats(uint64_t& calls, uint64_t& bytes);
// pages arm() failed to protect so far (they are reported as written on every check instead)
uint64_t protect_failures();
// totals since the start (never reset): write faults, protecting calls (mprotect / VirtualProtect) and pages protected
void totals(uint64_t& faults, uint64_t& protectCalls, uint64_t& protectedPages);

}  // namespace wwatch
