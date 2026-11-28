#pragma once
#include <cstdint>
namespace gfxvk {
// (2026-11-27) what the render thread waits for while it repeats frames ("frame N repeated while a shader or pipeline is
// made", backend.cpp): set by each waiting place before it presents, logged with the repeat. `what` is a literal (never
// freed); `key` its hash or address, or 0. A Quest 3S player's logs had a frame repeated 9 times in play, in a second
// session as in the first, and the log did not say what for
struct PendingCause {
    const char* what = nullptr;
    uint64_t key = 0;
};
PendingCause& pending_cause();  // (per thread)
}  // namespace gfxvk
