// Guest buffer cache: the renderer-independent part (Vulkan glue: buffer_cache.cpp; tests:
// runtime/tools/buffer_cache_test.cpp).
//
// Draws read vertex arrays, index arrays and uniform blocks straight from guest memory. Instead of
// copying those bytes into the per-submission upload arena for every draw, the cache keeps one GPU
// copy per guest range and hands out the same region until the range changes. Nothing is hashed or
// compared on the hot path; a range is current while none of its pages has a newer stamp in the page
// write tracker (write_watch.h):
//   - CPU writes (guest code, HLE memcpy, save-state restore, the renderer's own CopySurface writes)
//     fault once on the armed pages and stamp them;
//   - kernel writes into guest memory are bracketed by HostWrite (FSReadFile), which stamps;
//   - explicit guest signals stamp the hint array: DCFlushRange/DCStoreRange (coreinit) and
//     GX2Invalidate of attribute or uniform buffers (on the render thread, in command order);
//   - a save-state load drops everything (invalidate_all, any thread).
// There are no GPU writes into guest memory (no stream-out, render targets stay GPU images).
//
// Upload protocol, the same as the texture checks: arm the range (write-protect, take the stamp), then
// read guest memory. A write that lands before the protection is in the copy; one after it faults and
// carries a newer stamp, so the next lookup uploads again. A lookup returns data as of the last upload
// or newer; the uncached path copies at the same render-thread moment, so both see the same bytes
// unless the game writes the range while the draw is being prepared (a race the console GPU has too).
//
// Old regions are never overwritten: a changed range gets a fresh region and the old one is retired
// through the backing, which frees it after the GPU work that may read it has completed.
//
// Keys: the guest start address plus a kind and a parameter word (converted index data depends on the
// primitive, index type and count). A raw range serves every request with the same start whose size is
// not larger (a longer request uploads the longer range). Ranges with other starts are separate
// entries even when they overlap: each is validated against its own pages.
//
// Ranges written over and over (per-frame uniform blocks, dynamic vertex data) would fault on every
// write and upload on every use. After kChurnLimit uploads caused by writes, each within kChurnFrames
// of the previous one, the entry becomes dynamic: it is no longer armed, lookups return kBypass (the
// caller copies through the upload arena as before), and after a back-off (doubling, up to
// kMaxBackoff frames) it is tried again.
//
// With hintedDynamic (issue #1: the same dynamic vertex data was copied again in each of a logic step's three
// frames, 8.6 MiB a frame for 2.9 MiB of distinct bytes), a dynamic range is kept instead, unprotected: its copy is
// reused while no hint (the guest's DCFlushRange/DCStoreRange or GX2Invalidate of the range, which the console needs
// before its GPU reads CPU-written memory) and no fault of a page armed by another entry is newer than the copy
// (write_watch.h). A changed range gets a fresh region, as above. Without hints the bypass stays.
//
// stepScoped (2026-11-10): a kept dynamic range is reused only within the game step it was copied in (set_step); each
// new step copies it again. Not every range the game rewrites gets a hint: the conversation text's per-letter colours
// changed with none, so the copy stayed until the range's back-off (counted in drawn frames) ran out, and the letters
// stayed grey for part of each page. At 90 fps (3 frames a step) that was short enough to hide; at 45 and 30 the same
// frames span more steps (seen in the headset: part-grey text at Auto's 45, white with the buffer cache off). A
// step's frames still share one copy (issue #1's saving)
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <unordered_map>
#include <vector>

#include "write_watch.h"

namespace gfxvk::bufcache {

// Best-fit allocator over [0, capacity) with coalescing of freed neighbours.
class RangeAllocator {
 public:
  static constexpr uint64_t kFail = ~uint64_t{0};
  explicit RangeAllocator(uint64_t capacity = 0) { reset(capacity); }
  void reset(uint64_t capacity) {
    byOffset_.clear(); bySize_.clear();
    capacity_ = capacity; used_ = 0;
    if (capacity) insert(0, capacity);
  }
  uint64_t allocate(uint64_t size) {
    if (!size) return kFail;
    auto it = bySize_.lower_bound(size);
    if (it == bySize_.end()) return kFail;
    const uint64_t length = it->first, offset = it->second;
    bySize_.erase(it);
    byOffset_.erase(offset);
    if (length > size) insert(offset + size, length - size);
    used_ += size;
    return offset;
  }
  void release(uint64_t offset, uint64_t size) {
    if (!size) return;
    used_ -= size;
    auto next = byOffset_.lower_bound(offset);
    if (next != byOffset_.end() && offset + size == next->first) {
      size += next->second;
      erase_size(next->second, next->first);
      next = byOffset_.erase(next);
    }
    if (next != byOffset_.begin()) {
      auto prev = std::prev(next);
      if (prev->first + prev->second == offset) {
        offset = prev->first;
        size += prev->second;
        erase_size(prev->second, prev->first);
        byOffset_.erase(prev);
      }
    }
    insert(offset, size);
  }
  uint64_t used() const { return used_; }
  uint64_t capacity() const { return capacity_; }
  size_t free_ranges() const { return byOffset_.size(); }

 private:
  void insert(uint64_t offset, uint64_t size) {
    byOffset_[offset] = size;
    bySize_.emplace(size, offset);
  }
  void erase_size(uint64_t size, uint64_t offset) {
    auto [a, b] = bySize_.equal_range(size);
    for (; a != b; ++a)
      if (a->second == offset) { bySize_.erase(a); return; }
  }
  std::map<uint64_t, uint64_t> byOffset_;
  std::multimap<uint64_t, uint64_t> bySize_;
  uint64_t capacity_ = 0, used_ = 0;
};

// GPU memory of one entry: a range of one of the backing's buffers.
struct Region {
  uint32_t block = UINT32_MAX;
  uint64_t offset = 0, size = 0;
  uint8_t* mapped = nullptr;
  bool valid() const { return block != UINT32_MAX; }
};

struct Backing {
  virtual ~Backing() = default;
  // false: no memory within the budget (the caller falls back to its uncached path)
  virtual bool allocate(uint64_t size, Region& out) = 0;
  // free once the GPU work that may read the region has completed
  virtual void retire(const Region& region) = 0;
};

enum Kind : uint32_t { kRaw = 0, kIndexNative = 1, kIndexConverted = 2 };

struct Key {
  uint32_t addr = 0;
  uint32_t kind = kRaw;
  uint64_t params = 0;  // part of the identity: converted index data depends on these
  uint32_t extra = 0;
  bool operator==(const Key& o) const {
    return addr == o.addr && kind == o.kind && params == o.params && extra == o.extra;
  }
};
struct KeyHash {
  size_t operator()(const Key& k) const {
    uint64_t h = (uint64_t(k.kind) << 32 | k.addr) * 0x9E3779B97F4A7C15ull;
    h ^= (k.params + (uint64_t(k.extra) << 17)) * 0xC2B2AE3D27D4EB4Full;
    return size_t(h ^ (h >> 29));
  }
};

struct Entry {
  uint32_t addr = 0, size = 0;  // guest source range [addr, addr + size) of the current region
  uint32_t outSize = 0;         // bytes in the region
  Region region;
  uint64_t stamp = 0;           // write_watch stamp of the upload (arm)
  uint64_t checkedSeq = 0;      // write_seq() of the last clean check
  uint32_t epoch = 0;
  uint64_t lastUse = 0, uploadFrame = 0, dynamicUntil = 0;
  uint32_t churn = 0, backoffs = 0;
  bool armed = false;           // lookup armed the range for the upload that follows
  uint64_t armStamp = 0, armSeq = 0;
  uint32_t armSize = 0;
  // caller memo of data derived from the region's bytes (index extents); cleared on upload
  uint64_t memoKey = ~uint64_t{0};
  uint32_t memo[3] = {};
  std::vector<uint8_t> shadow;  // CPU copy of the uploaded bytes (verify mode: Cache::keepShadow)
  bool hinted = false;          // a dynamic range's region, validated by hints alone (Cache::hintedDynamic)
  bool firstSight = false;      // copied on its first use, not armed: armed only if used again in a later step
  uint64_t copyStep = 0;        // the game step its hinted copy was made in (Cache::stepScoped)
};

struct Stats {
  uint64_t lookups = 0, hits = 0, uploads = 0, uploadBytes = 0;
  uint64_t staleWrites = 0, staleHintOnly = 0, grows = 0, newEntries = 0;
  uint64_t bypassDynamic = 0, bypassNoMemory = 0, becameDynamic = 0;
  uint64_t verifyChecks = 0, verifyMismatches = 0, verifyRaced = 0;
  uint64_t evictions = 0, epochDrops = 0;
  uint64_t hintedHits = 0, hintedUploads = 0;  // (hintedDynamic)
  uint64_t firstSight = 0, firstSightKept = 0;  // new ranges copied unarmed; of them used again in a later step (armed)
};

enum Status { kHit, kMiss, kBypass };

// The cache's entries by key (2026-12-02, a Quest 3S player's profile: the std::unordered_map's try_emplace was 4 % of
// the render thread, its bucket from a division by a prime and a list of nodes, each new entry its own allocation). Entries
// live in a deque (their addresses stay put: lookup hands out Entry pointers valid until end_frame), found through an
// open-addressed table of slot numbers, a power of two in size (a mask, no division), linear probing. Removed only in
// end_frame and clear: a removed slot leaves a tombstone, and the table is rebuilt when the tombstones and live slots
// fill three quarters of it
class EntryMap {
 public:
  // the entry for key, made (value-initialized) when there is none; second: made now
  std::pair<Entry*, bool> try_emplace(const Key& key) {
    if ((live_ + tombs_ + 1) * 4 > table_.size() * 3) rebuild(std::max<size_t>(64, live_ * 2 + 2));
    const size_t mask = table_.size() - 1;
    size_t i = KeyHash{}(key) & mask, tomb = SIZE_MAX;
    for (;; i = (i + 1) & mask) {
      const uint32_t s = table_[i];
      if (s == kEmpty) break;
      if (s == kTomb) { if (tomb == SIZE_MAX) tomb = i; continue; }
      if (slots_[s - 1].key == key) return {&slots_[s - 1].entry, false};
    }
    uint32_t slot;
    if (!free_.empty()) {
      slot = free_.back();
      free_.pop_back();
      slots_[slot] = Slot{key, Entry{}, true};
    } else {
      slot = uint32_t(slots_.size());
      slots_.push_back(Slot{key, Entry{}, true});
    }
    if (tomb != SIZE_MAX) { i = tomb; --tombs_; }
    table_[i] = slot + 1;
    ++live_;
    return {&slots_[slot].entry, true};
  }
  template <class F> void for_each(F&& f) {
    for (Slot& s : slots_) if (s.used) f(s.key, s.entry);
  }
  // removes the entries pred(key, entry) is true for, after calling it on each entry (as for_each)
  template <class P> void erase_if(P&& pred) {
    const size_t mask = table_.size() - 1;
    for (uint32_t n = 0; n < slots_.size(); ++n) {
      Slot& s = slots_[n];
      if (!s.used || !pred(s.key, s.entry)) continue;
      for (size_t i = KeyHash{}(s.key) & mask;; i = (i + 1) & mask)
        if (table_[i] == n + 1) { table_[i] = kTomb; break; }
      s.used = false;
      s.entry = Entry{};
      free_.push_back(n);
      --live_, ++tombs_;
    }
  }
  void clear() { slots_.clear(); free_.clear(); table_.assign(table_.size(), kEmpty); live_ = tombs_ = 0; }
  size_t size() const { return live_; }

 private:
  struct Slot { Key key; Entry entry; bool used = false; };
  static constexpr uint32_t kEmpty = 0, kTomb = UINT32_MAX;
  void rebuild(size_t want) {
    size_t cap = 64;
    while (cap < want * 2) cap *= 2;
    table_.assign(cap, kEmpty);
    tombs_ = 0;
    const size_t mask = cap - 1;
    for (uint32_t n = 0; n < slots_.size(); ++n) {
      if (!slots_[n].used) continue;
      size_t i = KeyHash{}(slots_[n].key) & mask;
      while (table_[i] != kEmpty) i = (i + 1) & mask;
      table_[i] = n + 1;
    }
  }
  std::deque<Slot> slots_;
  std::vector<uint32_t> free_, table_;
  size_t live_ = 0, tombs_ = 0;
};

class Cache {
 public:
  // verify mode: keep a CPU copy of every upload, so verify() never reads the mapped GPU memory
  bool keepShadow = false;
  // dynamic ranges kept and validated by the guest's hints (see the header comment); set while hints are enabled
  bool hintedDynamic = false;
  // a hinted dynamic range reused only within the game step it was copied in (see the header comment)
  bool stepScoped = false;
  static constexpr uint32_t kChurnLimit = 3, kChurnFrames = 4;
  static constexpr uint64_t kFirstBackoff = 64, kMaxBackoff = 2048;
  static constexpr uint64_t kIdleFrames = 1800;  // evicted after this many frames without use
  // (2026-12-04, the owner's log at a busy island: draws 780 -> 2,500 a frame, the render thread 9.4 -> 24 ms a pass, 13-18 %
  // of it in mprotect and 20-35 % in memcpy, the game thread waiting 8.8 ms a pass for it, the GPU 31 % busy. Every range
  // seen for the first time was armed (write-protected, one mprotect, and a write fault when the game wrote it again):
  // the actors' per-draw uniform blocks and vertex data the game puts at new addresses every frame were armed, faulted
  // and never reused, about a thousand a frame there; the churn rule (note_write) keeps its history per address, so it
  // never learned them) a new range is copied once for its step, unprotected, as a dynamic range's hinted copy is
  // (hintedDynamic with stepScoped); only a range used again in a later step is armed and cached. A range seen once is
  // dropped after kFirstSightFrames without use
  static constexpr uint64_t kFirstSightFrames = 8;
  static constexpr uint64_t kFirstSightSweep = 4096;  // ranges seen once and kept that start a sweep early
  static constexpr uint64_t kAlign = 256;        // minUniformBufferOffsetAlignment is at most 256

  explicit Cache(Backing& backing) : backing_(backing) {}
  ~Cache() { clear(); }

  void set_frame(uint64_t frame) { frame_ = frame; }
  void set_step(uint64_t step) { step_ = step; }  // the game's logic step (stepScoped)
  uint64_t frame() const { return frame_; }
  // any thread (save-state load): every entry is re-uploaded on its next use
  void invalidate_all() { epoch_.fetch_add(1, std::memory_order_acq_rel); }

  // Finds the entry for key covering size source bytes. kHit: e->region holds current bytes. kMiss: the
  // range is armed; read guest memory now (not earlier) and call upload(). kBypass: dynamic range, use
  // the uncached path. e stays valid until the next end_frame().
  Status lookup(const Key& key, uint32_t size, Entry*& e) {
    ++stats.lookups;
    const uint32_t epoch = epoch_.load(std::memory_order_acquire);
    auto [entry, inserted] = map_.try_emplace(key);
    e = entry;
    Entry& x = *e;
    x.lastUse = frame_;
    if (x.hinted) {
      // (a dynamic range kept unprotected: reused while nothing stamped it since its copy)
      if (hintedDynamic && frame_ < x.dynamicUntil && x.epoch == epoch && x.region.valid() && size <= x.size &&
          (!stepScoped || x.copyStep == step_) && !wwatch::changed_since(x.addr, x.size, x.stamp)) {
        ++stats.hits;
        ++stats.hintedHits;
        return kHit;
      }
      x.hinted = false;
      drop_region(x);
      if (x.firstSight) {  // (used again after its first step: a lasting range, armed and cached below)
        x.firstSight = false;
        x.dynamicUntil = 0;
        ++stats.firstSightKept;
        --firstLive_;
      }
    }
    if (inserted) {
      ++stats.newEntries;
      x.addr = key.addr;
      if (hintedDynamic && stepScoped && step_ > 0) {
        x.firstSight = true;
        x.dynamicUntil = frame_ + kFirstSightFrames;  // (the hinted copy below, valid for its step)
        ++stats.firstSight;
        ++firstLive_;
      }
    } else if (x.region.valid()) {
      if (x.epoch != epoch) {
        ++stats.epochDrops;
        drop_region(x);
      } else if (size <= x.size) {
        if (current(x)) { ++stats.hits; return kHit; }
        ++stats.staleWrites;
        const bool hintOnly = !wwatch::written_since(x.addr, x.size, x.stamp);
        stats.staleHintOnly += hintOnly;
        if (note_write(x) && onDynamic) onDynamic(key, x, hintOnly);
        drop_region(x);
      } else {
        // a longer request: not a write, but a range asked for longer again and again was armed again each time and never
        // became dynamic (2026-12-04): it counts toward the churn as a write does
        ++stats.grows;
        if (note_write(x) && onDynamic) onDynamic(key, x, false);
        drop_region(x);
      }
    }
    if (frame_ < x.dynamicUntil) {
      if (hintedDynamic) {
        // copied now and kept, unprotected: the clock first, then the caller reads guest memory (as arm())
        x.armSeq = wwatch::write_seq();
        x.armStamp = wwatch::clock_now();
        x.armSize = size;
        x.armed = true;
        x.hinted = true;
        x.copyStep = step_;
        ++stats.hintedUploads;
        return kMiss;
      }
      ++stats.bypassDynamic;
      x.armed = false;
      return kBypass;
    }
    // arm first, then the caller reads guest memory (see the header comment)
    x.armSeq = wwatch::write_seq();
    x.armStamp = wwatch::arm(key.addr, size);
    x.armSize = size;
    x.armed = true;
    return kMiss;
  }

  // After kMiss: copies outSize bytes into a new region. false: no memory (use the uncached path).
  bool upload(Entry& e, const void* bytes, uint32_t outSize) {
    if (!e.armed) return false;
    e.armed = false;
    Region region;
    if (!outSize || !backing_.allocate(round(outSize), region)) {
      ++stats.bypassNoMemory;
      pressure_ = true;
      return false;
    }
    std::memcpy(region.mapped, bytes, outSize);
    if (keepShadow) {
      const auto* b = static_cast<const uint8_t*>(bytes);
      e.shadow.assign(b, b + outSize);
    } else {
      e.shadow.clear();
    }
    e.region = region;
    e.size = e.armSize;
    e.outSize = outSize;
    e.stamp = e.armStamp;
    e.checkedSeq = e.armSeq;
    e.epoch = epoch_.load(std::memory_order_acquire);
    e.uploadFrame = frame_;
    e.memoKey = ~uint64_t{0};
    resident_ += region.size;
    ++stats.uploads;
    stats.uploadBytes += outSize;
    return true;
  }

  // Verify mode: compares the region's first n bytes with freshly computed ones. A difference with a
  // newer stamp on the range is a write racing this check (counted, not a mismatch). Diagnostics only
  // (WWHD_VK_BUFFER_CACHE_VERIFY=1). It compares against the CPU copy of the upload (keepShadow): the
  // mapped GPU memory is uncached or write-combined on discrete GPUs, and reading it made verify mode
  // run at ~1 fps on an RX 6700 XT (issue #91). Without a copy it falls back to the mapped bytes.
  bool verify(Entry& e, const void* expected, uint32_t n, uint32_t* firstDiff = nullptr) {
    ++stats.verifyChecks;
    n = std::min(n, e.outSize);
    const auto* a = static_cast<const uint8_t*>(expected);
    const uint8_t* have = e.shadow.size() >= n ? e.shadow.data() : e.region.mapped;
    if (!std::memcmp(a, have, n)) return true;
    if (wwatch::changed_since(e.addr, e.size, e.stamp)) { ++stats.verifyRaced; return true; }
    ++stats.verifyMismatches;
    if (firstDiff) {
      uint32_t i = 0;
      while (i < n && a[i] == have[i]) ++i;
      *firstDiff = i;
    }
    return false;
  }

  // Once per frame: evicts idle entries (and, over budget or after an allocation failure, the least
  // recently used ones down to 3/4 of the budget). Invalidates Entry pointers.
  void end_frame(uint64_t budgetBytes) {
    const bool over = resident_ > budgetBytes || pressure_;
    if (!over && frame_ - lastSweep_ < 64 && firstLive_ < kFirstSightSweep) return;  // (many seen once: swept sooner)
    lastSweep_ = frame_;
    pressure_ = false;
    map_.erase_if([&](const Key&, Entry& x) {
      const bool onceOnly = x.firstSight && x.lastUse + kFirstSightFrames < frame_;  // (seen once: not kept)
      if (!onceOnly && !(x.lastUse + kIdleFrames < frame_ && frame_ >= x.dynamicUntil)) return false;
      if (x.firstSight) --firstLive_;
      if (x.region.valid()) ++stats.evictions;
      drop_region(x);
      return true;
    });
    const uint64_t target = budgetBytes / 4 * 3;
    if (resident_ <= target && !over) return;
    std::vector<std::pair<uint64_t, Entry*>> lru;
    map_.for_each([&](const Key&, Entry& x) {
      if (x.region.valid() && x.lastUse < frame_) lru.push_back({x.lastUse, &x});
    });
    std::sort(lru.begin(), lru.end(), [](auto& a, auto& b) { return a.first < b.first; });
    for (auto& [use, x] : lru) {
      if (resident_ <= target) break;
      ++stats.evictions;
      drop_region(*x);
    }
  }

  void clear() {
    map_.for_each([&](const Key&, Entry& x) { drop_region(x); });
    map_.clear();
    firstLive_ = 0;
  }

  uint64_t resident_bytes() const { return resident_; }
  size_t entries() const { return map_.size(); }
  Stats stats;
  // diagnostics: called when an entry becomes dynamic (hintOnly: its last invalidation was a hint, not
  // a write fault)
  void (*onDynamic)(const Key& key, const Entry& entry, bool hintOnly) = nullptr;

 private:
  static uint64_t round(uint64_t n) { return (std::max<uint64_t>(n, 16) + kAlign - 1) / kAlign * kAlign; }
  bool current(Entry& e) {
    const uint64_t seq = wwatch::write_seq();
    if (seq == e.checkedSeq) return true;  // nothing stamped anywhere since the last clean check
    if (wwatch::changed_since(e.addr, e.size, e.stamp)) return false;
    e.checkedSeq = seq;
    return true;
  }
  // returns true when the entry just became dynamic
  bool note_write(Entry& e) {
    const uint64_t age = frame_ - e.uploadFrame;
    if (age > kMaxBackoff) e.backoffs = 0;  // was stable for long: start the back-off over
    e.churn = age <= kChurnFrames ? e.churn + 1 : 1;
    if (e.churn < kChurnLimit) return false;
    e.churn = 0;
    e.dynamicUntil = frame_ + std::min<uint64_t>(kFirstBackoff << std::min<uint32_t>(e.backoffs, 16), kMaxBackoff);
    ++e.backoffs;
    ++stats.becameDynamic;
    return true;
  }
  void drop_region(Entry& e) {
    if (!e.region.valid()) return;
    backing_.retire(e.region);
    resident_ -= e.region.size;
    e.region = {};
    std::vector<uint8_t>().swap(e.shadow);
    e.memoKey = ~uint64_t{0};
  }

  Backing& backing_;
  EntryMap map_;
  std::atomic<uint32_t> epoch_{0};
  uint64_t frame_ = 0, lastSweep_ = 0, resident_ = 0;
  uint64_t firstLive_ = 0;  // entries seen once and kept (firstSight)
  uint64_t step_ = 0;  // (set_step)
  bool pressure_ = false;
};

}  // namespace gfxvk::bufcache
