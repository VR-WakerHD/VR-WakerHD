// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// A picture drawn on the CPU by a thread of its own, for the render thread to upload (the item wheel's and the wrist
// HUD's). Drawn on the render thread, the wheel took 21 ms as it opened and the wrist 11 as a number changed, at 11.1 ms a
// refresh: the frame was late, and SteamVR's next few with it (a run's log, 2026-11-29: "screen jitter", 6 of 7 wheel
// openings). The render thread only says what it wants and takes the last finished picture: it never draws nor waits for
// the drawing. Standard library only.
#pragma once
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace vr {

template <class Want>
class AsyncPicture {
public:
    // draws `want` into its own picture and returns it; only ever called on the thread
    using Draw = const std::vector<uint8_t>& (*)(const Want& want);
    explicit AsyncPicture(Draw draw) : draw_(draw) {}
    // render thread: the picture for `want` from now on (the latest replaces one not begun)
    void want(const Want& w) {
        {
            std::lock_guard<std::mutex> l(m_);
            want_ = w;
            wanted_ = true;
            if (!started_) {
                started_ = true;
                std::thread([this] { loop(); }).detach();  // (lives as long as the process; only waits between drawings)
            }
        }
        cv_.notify_one();
    }
    // render thread: the last finished picture (empty: none yet) and what it was drawn for. Valid until the next call
    const std::vector<uint8_t>& picture() {
        std::lock_guard<std::mutex> l(m_);
        if (fresh_) {
            std::swap(shown_, done_);
            shownFor_ = doneFor_;
            fresh_ = false;
        }
        return shown_;
    }
    const Want& shown_for() const { return shownFor_; }  // (render thread)

private:
    void loop() {
        std::vector<uint8_t> spare;
        for (;;) {
            Want w;
            {
                std::unique_lock<std::mutex> l(m_);
                cv_.wait(l, [&] { return wanted_; });
                w = want_;
                wanted_ = false;
            }
            const std::vector<uint8_t>& p = draw_(w);
            spare.assign(p.begin(), p.end());  // (its own picture stays: the next drawing changes parts of it)
            std::lock_guard<std::mutex> l(m_);
            std::swap(done_, spare);
            doneFor_ = std::move(w);
            fresh_ = true;
        }
    }
    const Draw draw_;
    std::mutex m_;
    std::condition_variable cv_;
    Want want_{}, doneFor_{}, shownFor_{};
    std::vector<uint8_t> done_, shown_;
    bool wanted_ = false, fresh_ = false, started_ = false;
};

}  // namespace vr
