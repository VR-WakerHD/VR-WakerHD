// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 VR-WakerHD (https://github.com/VR-WakerHD/). VR mode by VR-WakerHD:
// credit required, see LICENSE-VR.md.
// VR mode's game hooks that need a function of their own (tools/recomp/hooks_vr.txt; vr/vr_game.h).
// Defined in every build: the recompiled code calls them whether or not VR is built in.
#include "runtime.h"
#include <algorithm>
#include <cstring>
#include <mutex>
#include "../j3d_draw_guard.h"
#include "guest_addr.h"
#include "interp.h"
#ifdef WWHD_VR
#include "vr/vr_game.h"
#include "vr/vr_ui.h"
#include "gfx/stereo.h"
#include "gx2/gx2_cmd.h"
#endif

extern "C" {
void f_0240EE28_orig(Cpu* c);  // daPy_Delete
void f_023DBBE4_orig(Cpu* c);  // daPy_Draw
void f_024F8018_orig(Cpu* c);  // dCam_getControledAngleY
void f_02403150_orig(Cpu* c);  // daPy_lk_c::jointCB1
void f_020C0E04_orig(Cpu* c);  // daBoko_Draw
void f_025A83AC_orig(Cpu* c);  // dPa_control_c::draw
void f_02506964_orig(Cpu* c);  // dCamera_c::CalcSubjectAngle
void f_02414834_orig(Cpu* c);  // daPy_sightPacket_c::draw
void f_023D8624_orig(Cpu* c);  // daPy_lk_c::setDrawHandModel
void f_0205244C_orig(Cpu* c);  // daArrow_c::setKeepMatrix
void f_020CDBFC_orig(Cpu* c);  // daBoomerang_sightPacket_c::draw
void f_027F8974_orig(Cpu* c);  // dOvlpFadeRenderer_c::draw
void f_02053188_orig(Cpu* c);  // daArrow_c::_draw
void f_0272CAE0_orig(Cpu* c);  // the snapshot's render with a matrix (d_ovlp_fade2)
void f_0272CF9C_orig(Cpu* c);  // the snapshot's blur (d_ovlp_fade4)
void f_0242FA80_orig(Cpu* c);  // daPy_lk_c::procBtJumpCut_init
void f_02430078_orig(Cpu* c);  // daPy_lk_c::procBtRollCut_init
void f_024306C8_orig(Cpu* c);  // daPy_lk_c::procBtVerticalJumpCut_init
void f_023EC370_orig(Cpu* c);  // daPy_lk_c::setSpecialBattle
void f_023E5400_orig(Cpu* c);  // daPy_lk_c::changeSpecialBattle
void f_026FD1DC_orig(Cpu* c);  // hdMsgWindow_updateWaitInput (the message window waiting for the button)
void f_026FCC10_orig(Cpu* c);  // hdMsgWindow_updateOpen (the message window typing)
void f_026FCEE0_orig(Cpu* c);  // hdMsgWindow_updateStop (a page's stop waiting for A)
void f_02517DEC_orig(Cpu* c);  // dCcS::ChkShield (is an attack's hit on a shield)
void f_02518798_orig(Cpu* c);  // dCcS::Move (the step's collision check)
void f_0241D5F0_orig(Cpu* c);  // daPy_lk_c::changeRopeSwingProc (falling: catch a rope his body touches)
}

// dCcS::Move(this) (02518798): VR, the physical sword's blade pushes the bodies it is inside of: found with every body
// of the step entered, added after the game's own corrections (vr::game::blade_push_before/after, vr_blade_push.h)
extern "C" void hook_02518798(Cpu* c) {
#ifdef WWHD_VR
    {
        const Cpu kept = *c;  // (its floor checks call the game: the original gets the registers it was called with)
        vr::game::blade_push_before(c, c->r[3]);
        *c = kept;
    }
#endif
    f_02518798_orig(c);
#ifdef WWHD_VR
    {
        const Cpu kept = *c;  // (its wall checks for an enemy moved directly call the game too)
        vr::game::blade_push_after(c);
        *c = kept;
    }
#endif
}

// dCcS::ChkShield(this, atObj, tgObj, atInf, tgInf) (02517DEC): VR first person, a hit on Link is on his shield only where
// it meets the tracked shield's front panel (vr::game::shield_check). Not on it: no (his collider's shielded bit cleared
// too, so an arrow that hit him is not taken for one knocked away by a shield). On it: the game's own answer with the
// bit set and the 90-degree front range off (the panel decided the side), so an attack that no guard stops still
// gets through; the bit kept for the arrow, the range as it was. Link's next execute sets the bit as the game has it
extern "C" void hook_02517DEC(Cpu* c) {
#ifdef WWHD_VR
    const uint32_t atInf = c->r[6], tgInf = c->r[7];
    const int answer = vr::game::shield_check(atInf, tgInf);
    if (answer >= 0) {
        constexpr uint32_t kTgSPrm = 0x94;  // dCcD_GObjInf::mGObjTg.mSPrm: bit 1 shielded, bit 8 its front range
        const uint32_t sprm = ld32(tgInf + kTgSPrm);
        if (answer == 0) {
            st32(tgInf + kTgSPrm, sprm & ~1u);
            c->r[3] = 0;
            return;
        }
        st32(tgInf + kTgSPrm, (sprm | 1u) & ~8u);
        f_02517DEC_orig(c);
        st32(tgInf + kTgSPrm, sprm | 1u);
        return;
    }
#endif
    f_02517DEC_orig(c);
}

// dCamera_c::CalcSubjectAngle(this, s16* pitch, s16* yaw) (02506964): the first-person camera's aim from the sticks (and
// the GamePad's gyro); in VR an aimed item (bow, hookshot, boomerang, grappling hook) is aimed where the sword hand's
// controller points (docs/VR_AIMING.md). The game's own result is kept for everything else
// daPy_lk_c::setDrawHandModel (023D8624): Link's left hand kept drawn while the bow is aimed with its string relaxed.
// The HD game hides that hand (its material's flags & ~6) in the first-person bow aim (procedure 0x94, 0x8D on the boat) during the
// shoot animation, the bow's pose before an arrow is on it: in VR it is the player's hand (seen in the headset: the left
// hand invisible before the arrow was drawn). The procedure reads as another while the hand models are chosen (the
// function's only other reads of it are the demo tool's and the guard crash's), then is put back
extern "C" void hook_023D8624(Cpu* c) {
#ifdef WWHD_VR
    const uint32_t link = c->r[3];
    constexpr uint32_t kCurProc = 0x65F0;  // daPy_lk_c::mCurProc
    if (link && vr::game::keep_bow_hand(link)) {
        const uint32_t proc = ld32(link + kCurProc);
        st32(link + kCurProc, 0xFFFF);
        f_023D8624_orig(c);
        st32(link + kCurProc, proc);
        return;
    }
#endif
    f_023D8624_orig(c);
}

// daPy_sightPacket_c::draw (02414834): the aiming sight drawn smaller in VR. Its quad is placed by the packet's matrix
// (+0x14, built once a step by setSight); scaled about its centre for this draw only and put back, so the frames that
// draw it again do not shrink it further.
// It is a 2D mark as the boomerang's lock-on sights are (setSight projects mPos to the screen with the game's own camera
// and puts it on the 2D draw list), so in the eye pictures each eye drew it at the same pixel of a different field and
// it showed twice: the hookshot's, the bow's and the boomerang's aim mark in third person, on land and on the boat
// (reported, 2026-11-06: "double red dot sight"). In VR it is drawn once into the UI layer's image, as the boomerang's
// lock-on sights are (hook_020CDBFC)
extern "C" void hook_02414834(Cpu* c) {
#ifdef WWHD_VR
    const uint32_t packet = c->r[3];
    const float k = vr::game::sight_scale();
    const bool uiLayer = stereo::requestedXR.load(std::memory_order_relaxed);
    if (uiLayer) gx2::emit(gx2::OP_LAYOUT_CONTENT, {0u, 1u, 0u});  // (begin: no content clip, a layout, not a photograph)
    if (packet && k != 1.0f) {
        constexpr uint32_t kSightMtx = 0x14;
        uint32_t saved[12];
        for (int i = 0; i < 12; ++i) saved[i] = ld32(packet + kSightMtx + i * 4);
        for (int r = 0; r < 3; ++r)
            for (int col = 0; col < 3; ++col) {
                const uint32_t a = packet + kSightMtx + (r * 4 + col) * 4;
                stf32(a, float(ldf32(a)) * k);
            }
        f_02414834_orig(c);
        for (int i = 0; i < 12; ++i) st32(packet + kSightMtx + i * 4, saved[i]);
    } else {
        f_02414834_orig(c);
    }
    if (uiLayer) gx2::emit(gx2::OP_LAYOUT_CONTENT, {0u, 0u});  // (end)
    return;
#endif
    f_02414834_orig(c);
}

// the parry's window (setSpecialBattle 023EC370: the prompt; changeSpecialBattle 023E5400: the parry's start): in VR
// first person the locked-on enemy's window widened for the call and put back after it (vr::game::parry_widen;
// docs/VR_CONTROLS.md, "Parry attacks"). changeSpecialBattle's result (r3) is the game's
static void with_parry_widened(Cpu* c, void (*fn)(Cpu*)) {
#ifdef WWHD_VR
    uint32_t saved[3];
    const uint32_t enemy = vr::game::parry_widen(c->r[3], saved);
    fn(c);
    if (enemy) vr::game::parry_unwiden(enemy, saved);
#else
    fn(c);
#endif
}
extern "C" void hook_023EC370(Cpu* c) { with_parry_widened(c, f_023EC370_orig); }
extern "C" void hook_023E5400(Cpu* c) { with_parry_widened(c, f_023E5400_orig); }

// A conversation's page waiting for the button (hdMsgWindow_updateWaitInput 026FD1DC, decomp d/hd_msg_window_base.cpp):
// in VR the white that the text turns as it is spoken stopped at a colour change ("aux <red>fleurs bombes</red>", the
// French Dragon Roost page, a Quest 3 player through Virtual Desktop, 2026-11-05: the page's arrow up, the rest faint until
// the next page; the same page had come out whole the first time it was shown). At the end of a page (the next stop
// offset negative: only the button is left) its letters are all shown, as the game shows them when a button skips the
// typing (mCharacterCount 0x14F). Logged with the window's count and stops when it was short, for the cause
#ifdef WWHD_VR
#include "vr/vr.h"
#endif
#ifdef WWHD_VR
// The VR text speed (WWHD_VR_TEXT_SPEED, 1..8): 1, the game's own, by default since 2026-11-09 (asked for: "lets make
// everything back to regular defaults for text"); 4 before. Above 1 the message windows type that much faster
// (hook_026FCC10) and a page's end shows all its letters (hook_026FD1DC)
// A page at its stop (hdMsgWindow_updateStop 026FCEE0, hdMsgWindow_updateWaitInput 026FD1DC: the page's end or a pause,
// waiting for A). While it waits the game updates its text each step (windowUpdatePane), and that is where the last
// letters turn white; an A in the first steps there closed the page with letters still dark (asked for, 2026-11-09:
// "not all text gets highlighted white", "the text is forwarding too fast"). In VR the first kStopSettle steps at a
// stop take no A (the window's confirm and skip flags cleared for that call); the page then closes on A as before
struct StopSeen { uint32_t window = 0, message = ~0u, stop = ~0u; uint64_t since = 0; };
static constexpr uint64_t kStopSettle = 6;  // steps (0.2 s)
static bool stop_settling(uint32_t s) {
    constexpr uint32_t kMessageId = 0x5C, kStopIndex = 0xE8;
    static StopSeen seen[4];
    const uint32_t message = ld32(s + kMessageId), stop = ld32(s + kStopIndex);
    const uint64_t now = interp::logic_steps();
    StopSeen* w = nullptr;
    for (auto& e : seen)
        if (e.window == s) w = &e;
    if (!w) {
        static int next = 0;
        w = &seen[next++ & 3];
        w->window = 0;
    }
    if (w->window != s || w->message != message || w->stop != stop || now < w->since || now > w->since + 600) {
        *w = {s, message, stop, now};  // (a new stop: or one left long ago and come back to)
    }
    return now < w->since + kStopSettle;
}
// clears a window's A (confirm) and skip input for this call while its stop settles; logged a few times
static void hold_input_while_settling(uint32_t s, const char* where) {
    constexpr uint32_t kInputFlags = 0x54, kConfirm = 1, kSkip = 2;
    if (!stop_settling(s)) return;
    const uint32_t flags = ld32(s + kInputFlags);
    if (!(flags & (kConfirm | kSkip))) return;
    st32(s + kInputFlags, flags & ~(kConfirm | kSkip));
    static int logged = 0;
    if (logged++ < 40)
        LOG("[vr] message window %08X: A at a %s's first steps held (the page still turning white; message %u, stop %u)",
            s, where, ld32(s + 0x5C), ld32(s + 0xE8));
}
static int vr_text_speed() {
    static const int speed = [] {
        const char* e = std::getenv("WWHD_VR_TEXT_SPEED");
        const int v = e && *e ? std::atoi(e) : 1;
        return v >= 1 && v <= 8 ? v : 1;
    }();
    return speed;
}
#endif
extern "C" void hook_026FD1DC(Cpu* c) {
#ifdef WWHD_VR
    constexpr uint32_t kCharacterCount = 0x90, kStopOffsets = 0x98, kStopCounts = 0xC0, kStopIndex = 0xE8;
    constexpr int32_t kAllShown = 0x14F;
    const uint32_t s = c->r[3];
    if (vr::active() && s) hold_input_while_settling(s, "page end");
    if (vr::active() && s) {
        const uint32_t next = ld32(s + kStopIndex) + 1;
        const int32_t nextOffset = int32_t(ld32(s + kStopOffsets + 4 * (next < 10 ? next : 0)));
        const int32_t count = int32_t(ld32(s + kCharacterCount));
        {
            // (diagnostics, 2026-11-09: a page left black, not turned white, with no "all shown" line) each page that
            // waits for the button, once: its window, message, letters shown and stops
            static uint32_t lastWindow = 0, lastMessage = ~0u, lastStop = ~0u, pages = 0;
            const uint32_t message = ld32(s + 0x5C), stop = ld32(s + kStopIndex);
            if ((s != lastWindow || message != lastMessage || stop != lastStop) && pages < 400) {
                lastWindow = s, lastMessage = message, lastStop = stop;
                ++pages;
                LOG("[vr] message window %08X: page waits for the button (message %u, stop %u, next offset %d): %d letters shown%s",
                    s, message, stop, nextOffset, count, count >= kAllShown ? " (all)" : "");
            }
        }
        if (vr_text_speed() > 1 && nextOffset < 0 && count < kAllShown) {  // (only with the speed-up: the game's own by default)
            static uint32_t logged = 0;
            if (logged < 40) {
                ++logged;
                LOG("[vr] message window %08X: page at its end with %d letters shown (stop %u; counts %d %d %d %d, offsets %d %d %d %d): "
                    "all shown", s, count, ld32(s + kStopIndex), int32_t(ld32(s + kStopCounts)),
                    int32_t(ld32(s + kStopCounts + 4)), int32_t(ld32(s + kStopCounts + 8)),
                    int32_t(ld32(s + kStopCounts + 12)), int32_t(ld32(s + kStopOffsets)),
                    int32_t(ld32(s + kStopOffsets + 4)), int32_t(ld32(s + kStopOffsets + 8)),
                    int32_t(ld32(s + kStopOffsets + 12)));
            }
            st32(s + kCharacterCount, uint32_t(kAllShown));
        }
    }
#endif
    f_026FD1DC_orig(c);
}

// a page's stop waiting for A (hdMsgWindow_updateStop 026FCEE0): its first steps take no A in VR (stop_settling above)
extern "C" void hook_026FCEE0(Cpu* c) {
#ifdef WWHD_VR
    const uint32_t s = c->r[3];
    if (vr::active() && s) hold_input_while_settling(s, "stop");
#endif
    f_026FCEE0_orig(c);
}

// (diagnostics, the same) a message window's typing (hdMsgWindow_updateOpen 026FCC10): each window's letter count going
// back to the start, logged with the window, the count it had and the message: a page typed whole was seen typed again
// from the start in the two videos, and that second typing is what stopped
extern "C" void hook_026FCC10(Cpu* c) {
#ifdef WWHD_VR
    constexpr uint32_t kCharacterCount = 0x90, kMessageId = 0x5C;
    const uint32_t s = c->r[3];
    const int32_t before = s ? int32_t(ld32(s + kCharacterCount)) : 0;
    // The text typed faster in VR (WWHD_VR_TEXT_SPEED, 1..8; default 1, the game's own: vr_text_speed): the step's typing speed added
    // (speed - 1) more times to the window's accumulator (mTypingAccumulator +0x94) before the game types, so its own
    // hdMsgWindow_advanceTyping counts that many more letters and its own update (the window's 0x434, which turns each
    // letter white as it is spoken) runs over all of them, with the game's own pauses and page ends (mStopCounts).
    // Before (2026-11-05 .. 11-09) the count was raised after the game's update: the letters jumped over were never
    // turned white, and a page looked done with half of it dark (seen in the headset, 2026-11-09: "the text is
    // forwarding too fast and not all text gets highlighted white"; also the Quest reports of the white stopping)
    if (vr::active() && s) {
        const int speed = vr_text_speed();
        constexpr uint32_t kTypingAccumulator = 0x94, kTypingSpeed = 0x980;
        constexpr int32_t kAllShown = 0x14F;
        const uint32_t core = ld32(GD(0x101F4B5C));  // the message windows' core (l_windowCore), its mTypingSpeed +0x980
        if (speed > 1 && core && before < kAllShown) {
            const float step = float(ldf32(core + kTypingSpeed));
            const float acc = float(ldf32(s + kTypingAccumulator));
            if (std::isfinite(step) && step > 0.0f && step < 64.0f && std::isfinite(acc)) {
                stf32(s + kTypingAccumulator, acc + step * float(speed - 1));
                static bool logged = false;
                if (!logged) {
                    logged = true;
                    LOG("[vr] conversation text: typed %dx as fast in VR (WWHD_VR_TEXT_SPEED), by the game's own typing", speed);
                }
            }
        }
    }
    f_026FCC10_orig(c);
    // (diagnostics, 2026-11-10: the text left part grey at 45 and 30 fps, right at 90) how often the typing runs for each
    // logic step and on passes without logic, the letters it adds and the typing speed, once every 150 calls. Measured at
    // 45 fps: once a step, never on passes without logic, 4 letters a call, as at 90
    if (vr::active() && s) {
        static uint64_t lastStep = ~0ull;
        static uint32_t callsThisStep = 0, perStep[4] = {}, holdCalls = 0, calls = 0, lettersAdded = 0, logs = 0;
        const uint64_t stepNow = interp::logic_steps();
        if (stepNow != lastStep) {
            if (lastStep != ~0ull) ++perStep[std::min<uint32_t>(callsThisStep, 3)];
            lastStep = stepNow;
            callsThisStep = 0;
        }
        ++callsThisStep;
        ++calls;
        if (interp::frame_is_hold()) ++holdCalls;
        const int32_t after = int32_t(ld32(s + 0x90));
        if (after > before) lettersAdded += uint32_t(after - before);
        if (calls >= 150 && logs < 60) {
            ++logs;
            const uint32_t core = ld32(GD(0x101F4B5C));
            LOG("[vr] message typing: %u calls, %u on passes without logic; steps with 1 call %u, 2 %u, 3+ %u; %u letters "
                "added; typing speed %.3f a call; drawn at %d fps",
                calls, holdCalls, perStep[1], perStep[2], perStep[3], lettersAdded, core ? double(ldf32(core + 0x980)) : 0.0,
                interp::output_fps());
            calls = holdCalls = lettersAdded = 0;
            perStep[0] = perStep[1] = perStep[2] = perStep[3] = 0;
        }
    }
    if (vr::active() && s) {
        struct Seen { uint32_t window; int32_t most; uint32_t message; };
        static Seen seen[4] = {};
        Seen* w = nullptr;
        for (auto& e : seen)
            if (e.window == s) w = &e;
        const uint32_t message = ld32(s + kMessageId);
        static uint32_t typedLogged = 0;
        if (!w) {
            static int next = 0;
            w = &seen[next++ & 3];
            *w = {s, 0, message};
            if (typedLogged++ < 400) LOG("[vr] message window %08X typing (message %u)", s, message);
        } else if (w->message != message) {
            // (each message, not only a window's first: the black-text report, 2026-11-09, had none for later talks)
            w->message = message;
            w->most = 0;
            if (typedLogged++ < 400) LOG("[vr] message window %08X typing (message %u)", s, message);
        }
        int32_t now = int32_t(ld32(s + kCharacterCount));
        // The same page typed again (Quest videos, 2026-11-05: a page typed whole and white, then typed again from the
        // start, faint, and that second typing stalled): the same window, message and page (stop index) going back
        // below what it had reached, within kRetypeSteps, keeps what it had reached, so the page stays white. A page
        // shown again later (talking again) types as the game types it
        {
            constexpr uint32_t kStopIndex = 0xE8;
            constexpr uint64_t kRetypeSteps = 90;  // (3 s)
            struct Page { uint32_t window = 0, message = ~0u, stop = ~0u; int32_t most = 0; uint64_t at = 0; };
            static Page pages[4];
            const uint32_t stopNow = ld32(s + kStopIndex);
            const uint64_t stepNow = interp::logic_steps();
            Page* p = nullptr;
            for (auto& e : pages)
                if (e.window == s) p = &e;
            if (!p) {
                static int nextPage = 0;
                p = &pages[nextPage++ & 3];
                *p = {};
            }
            if (p->window != s || p->message != message || p->stop != stopNow || stepNow > p->at + kRetypeSteps) {
                *p = {s, message, stopNow, now, stepNow};
            } else if (now < p->most && p->most > 4 && now < before) {
                static uint32_t logged = 0;
                if (logged++ < 40)
                    LOG("[vr] message window %08X: the page typed again from %d (it had %d; message %u, stop %u): kept",
                        s, now, p->most, message, stopNow);
                st32(s + kCharacterCount, uint32_t(p->most));
                now = p->most;
            } else {
                p->most = std::max(p->most, now);
                p->at = stepNow;
            }
        }
        if (now < before && before > 4) {
            static uint32_t logged = 0;
            if (logged++ < 40)
                LOG("[vr] message window %08X: typing back to %d from %d (message %u)", s, now, before, ld32(s + kMessageId));
        }
        w->most = std::max(w->most, now);
    }
#else
    f_026FCC10_orig(c);
#endif
}

// a parry's finishing cut (procBtJumpCut_init 0242FA80, procBtRollCut_init 02430078, procBtVerticalJumpCut_init
// 024306C8): in VR first person it waits for the player's own swing (vr::game::parry_cut_wait; docs/VR_CONTROLS.md,
// "Parry attacks"). Its callers try again each step while the move lasts: the jump until he lands, the roll held at its
// end, the leap until he lands; after 1.5 s the game's own cut. Returns TRUE as the cut's start does
#ifdef WWHD_VR
static bool parry_cut_waits(Cpu* c) {
    if (!vr::game::parry_cut_wait()) return false;
    c->r[3] = 1;
    return true;
}
#endif
extern "C" void hook_0242FA80(Cpu* c) {
#ifdef WWHD_VR
    if (parry_cut_waits(c)) return;
#endif
    f_0242FA80_orig(c);
}
extern "C" void hook_02430078(Cpu* c) {
#ifdef WWHD_VR
    if (parry_cut_waits(c)) return;
#endif
    f_02430078_orig(c);
}
extern "C" void hook_024306C8(Cpu* c) {
#ifdef WWHD_VR
    if (parry_cut_waits(c)) return;
#endif
    f_024306C8_orig(c);
}

// daBoomerang_sightPacket_c::draw (020CDBFC): the boomerang's lock-on sights, drawn flat at the targets' places on the
// screen (setSight projects each target with the game's own camera, the symmetric field). In the eye pictures each eye
// drew them at the same pixel of a different field, so they showed twice (reported in the headset, 2026-11-04). In VR
// they are drawn as the game's layouts are, once, into the UI layer's image (head-locked, the symmetric field: the
// targets' places as the game computed them; docs/VR_EYE_PROJECTION.md, "The game's UI as its own layer")
extern "C" void hook_020CDBFC(Cpu* c) {
#ifdef WWHD_VR
    if (stereo::requestedXR.load(std::memory_order_relaxed)) {
        gx2::emit(gx2::OP_LAYOUT_CONTENT, {0u, 1u, 0u});  // (begin: no content clip, a layout, not a photograph)
        f_020CDBFC_orig(c);
        gx2::emit(gx2::OP_LAYOUT_CONTENT, {0u, 0u});  // (end)
        return;
    }
#endif
    f_020CDBFC_orig(c);
}

// The game's picture transitions (story cutscenes, the Song of Passing's day/night change, scene changes with a
// snapshot wipe) capture the picture once and draw it over the whole screen while it fades, spins or blurs. A flat
// full-screen picture in each eye's own view showed double in the headset (a player, 2026-11-14: "the transition screen
// is mirrored (Double image)", then "all story transition cutscenes are doing the mirrored screen thing ... Jabun island
// cutscene"). In VR each of their drawing calls goes into the UI layer, as the game's other flat pictures: one picture
// ahead of the head. Only the drawing of the captured picture: its capture (dOvlpFadeRenderer_c::capture 027F84A4) is
// the eye's picture as it is. The three ways the game draws it:
//   - dOvlpFadeRenderer_c::draw (027F8974): the snapshot fade (d_ovlp_fade3, wipe 6) and the HD fade code's own draws;
//   - the snapshot's render with a matrix (0272CAE0): the spinning fade (d_ovlp_fade2, captureSnapshot);
//   - the snapshot's blur (0272CF9C): the blurring fade (d_ovlp_fade4).
// Logged once per calling place: which transitions a run used
namespace {
void snapshot_into_ui_layer(Cpu* c, void (*orig)(Cpu*), const char* what) {
#ifdef WWHD_VR
    if (stereo::requestedXR.load(std::memory_order_relaxed)) {
        static std::mutex m;
        static uint32_t seen[24] = {};
        static int nseen = 0;
        {
            std::lock_guard<std::mutex> l(m);
            if (nseen < 24 && std::find(seen, seen + nseen, c->lr) == seen + nseen) {
                seen[nseen++] = c->lr;
                LOG("[vr] picture transition (%s, from %08X): its picture drawn into the UI layer", what, c->lr);
            }
        }
        // (begin: no content clip, a layout, not a photograph, a whole-screen picture: it fills the UI layer, 2026-11-14)
        gx2::emit(gx2::OP_LAYOUT_CONTENT, {0u, 1u, 0u, 1u});
        orig(c);
        gx2::emit(gx2::OP_LAYOUT_CONTENT, {0u, 0u});  // (end)
        {  // (diagnostics: the frame's pictures saved, vr_vulkan.cpp; not on the title or the file select)
            const char* st = reinterpret_cast<const char*>(mem::ptr(GD(0x1046F0B0) + 0x5134));
            if (st[0] && std::strncmp(st, "sea_T", 8) != 0 && std::strncmp(st, "Name", 8) != 0)
                stereo::transitionDrawn.store(true);
        }
        return;
    }
#endif
    (void)what;
    orig(c);
}
}  // namespace
extern "C" void hook_027F8974(Cpu* c) { snapshot_into_ui_layer(c, f_027F8974_orig, "snapshot fade"); }
extern "C" void hook_0272CAE0(Cpu* c) { snapshot_into_ui_layer(c, f_0272CAE0_orig, "spinning snapshot"); }
extern "C" void hook_0272CF9C(Cpu* c) { snapshot_into_ui_layer(c, f_0272CF9C_orig, "blurred snapshot"); }

// daArrow_c::setKeepMatrix (0205244C): the arrow on Link's hand, each step until shot; its procWait shoots it right
// after, along the angles this sets. In VR the arrow lies along the bow (docs/VR_AIMING.md, "The arrow along the bow"):
// its angles and place are set to that line afterwards, so it flies where its red laser points (reported in the
// headset: with the bow lowered the shots went elsewhere)
extern "C" void hook_0205244C(Cpu* c) {
#ifdef WWHD_VR
    const uint32_t arrow = c->r[3];
    f_0205244C_orig(c);
    vr::game::arrow_kept(arrow);
#else
    f_0205244C_orig(c);
#endif
}

extern "C" void hook_02506964(Cpu* c) {
#ifdef WWHD_VR
    const uint32_t cam = c->r[3], pitch = c->r[4], yaw = c->r[5];
    f_02506964_orig(c);
    const uint32_t result = c->r[3];
    vr::game::subject_angle(cam, pitch, yaw);
    c->r[3] = result;
#else
    f_02506964_orig(c);
#endif
}

// dCam_getControledAngleY (024F8018): the angle Link's stick is relative to; in VR the head's heading
extern "C" void hook_024F8018(Cpu* c) {
    f_024F8018_orig(c);
#ifdef WWHD_VR
    c->r[3] = uint32_t(int32_t(vr::game::controlled_angle_hook(int16_t(c->r[3] & 0xFFFF))));
#endif
}

// daPy_lk_c::jointCB1 (02403150), right after Link's model calc: in VR his arms posed towards the controllers
extern "C" void hook_02403150(Cpu* c) {
#ifdef WWHD_VR
    const uint32_t link = c->r[3];
    f_02403150_orig(c);
    const uint32_t result = c->r[3];
    vr::game::link_arms(link);
    c->r[3] = result;
#else
    f_02403150_orig(c);
#endif
}

// daPy_lk_c::changeRopeSwingProc (0241D5F0): falling, Link catches any rope his body touches. VR first person: not the one
// he has just jumped off (vr::game::rope_catch_blocked; a player's video: caught again 1 or 2 steps after each jump)
extern "C" void hook_0241D5F0(Cpu* c) {
#ifdef WWHD_VR
    if (vr::game::rope_catch_blocked(c, c->r[3])) {
        c->r[3] = 0;
        return;
    }
#endif
    f_0241D5F0_orig(c);
}

// daArrow_c::_draw (02053188): the arrow on the bow (its procWait, 02053D24: nocked, placed by setKeepMatrix) is drawn
// as Link's (2026-11-14 in the headset: "the bow when you are moving and turning and the arrow is out the arrow begins
// to flicker", at a low capped frame rate). It enters Link's list (dComIfGd_setListP1) from its own draw, so the hands
// layer (steady hands, 30/45 fps) drew it with the world while the bow and the hands holding it were in the layer: the
// two are turned and kept differently between the game's frames, and the arrow jumped against the bow. Shot, it is
// the world's again
extern "C" void hook_02053188(Cpu* c) {
#ifdef WWHD_VR
    const uint32_t arrow = c->r[3];
    constexpr uint32_t kArrowProc = 0x7A8 + 4;  // mCurrProcFunc's function (GHS member pointer: delta, index, function)
    if (arrow && ld32(arrow + kArrowProc) == GC(0x02053D24)) {
        j3d_draw_guard::link_draw(true);
        f_02053188_orig(c);
        j3d_draw_guard::link_draw(false);
        return;
    }
#endif
    f_02053188_orig(c);
}

// daPy_Delete (0240EE28): Link is deleted (a stage change); VR and the camera forget him before his memory is freed
namespace mods { void camera_link_deleted(uint32_t link); }  // camera.cpp
extern "C" void hook_0240EE28(Cpu* c) {
    mods::camera_link_deleted(c->r[3]);
#ifdef WWHD_VR
    vr::game::link_deleting(c->r[3]);
#endif
    f_0240EE28_orig(c);
}

// daPy_Draw (023DBBE4): Link's draw; VR's first-person presentation around it (head hidden, tracked sword)
extern "C" void hook_023DBBE4(Cpu* c) {
#ifdef WWHD_VR
    const uint32_t link = c->r[3];
    // the Free Roam Camera: his whole body not drawn (the draw skipped, its result TRUE as the game's own draw returns)
    if (vr::game::link_hidden()) {
        c->r[3] = 1;
        return;
    }
    vr::game::link_draw_begin(link);
    j3d_draw_guard::link_draw(true);  // (the packets he enters are his: the hands layer, j3d_draw_guard.cpp)
    f_023DBBE4_orig(c);
    j3d_draw_guard::link_draw(false);
    vr::game::link_draw_end(link);
#else
    f_023DBBE4_orig(c);
#endif
}

// daBoko_Draw (020C0E04): a weapon picked up from an enemy; in VR the one Link holds is placed at the tracked hand
// before its own draw (it may be drawn before Link, whose draw places it too)
extern "C" void hook_020C0E04(Cpu* c) {
#ifdef WWHD_VR
    vr::game::weapon_drawing(c->r[3]);
#endif
    f_020C0E04_orig(c);
}

// dPa_control_c::draw(this, info, group) (025A83AC): in VR the 2D particle groups are not drawn (vr_ui.h
// draws_particle_group: the HUD's sparkles floated in the view as stars), nor the projection group while dialogue or a
// cutscene is shown (it bent the text). With Disable heat haze, only the haze's own emitters are left out of the
// world's groups: each is marked "stop draw" (JPABaseEmitter +0x254 bit 0x4, which JPAEmitterManager::draw 02821C28
// skips) for this draw only, found in the group's emitter list (manager +0x50 + 12 * group; a link: +0 emitter, +0xC next)
#ifdef WWHD_VR
namespace vr::ui {
namespace {
HazeEmitters g_haze;
GhostFireEmitters g_ghostFire;
}
void particle_emitter_made(uint32_t emitter, uint16_t id) {
    g_haze.made(emitter, id);
    g_ghostFire.made(emitter, id);
    static int logged = 0;
    if (heat_haze_effect(id) && emitter && logged < 20) {
        ++logged;
        LOG("[vr] heat haze: effect 0x%04X made (emitter %08X): left out while Disable heat haze is on, the rest of its "
            "draw group drawn", id, emitter);
    }
}
}  // namespace vr::ui
#endif
#ifdef WWHD_VR
// the ghost ship's fire on the sea (vr_ui.h GhostFireEmitters): its emitters' children list (JPABaseEmitter +0x1B8, a
// JSUPtrList: head, tail, count) emptied for this group's draw, then put back as it was
struct HiddenChildren {
    static constexpr int kMax = 64;
    uint32_t emitter[kMax], words[kMax][3];
    int n = 0;
    void hide(uint32_t group) {
        constexpr uint32_t kManager = 0x1047B2D4, kGroupLists = 0x50, kNext = 0xC, kChildren = 0x1B8;
        static const uint32_t kStage = GD(0x1046F0B0) + 0x5134;  // dStage_startStage_c's stage name (savestate.cpp)
        if (!vr::ui::g_ghostFire.count || std::strncmp(reinterpret_cast<const char*>(mem::ptr(kStage)), "sea", 8) != 0) return;
        const uint32_t manager = ld32(GD(kManager));
        if (!manager) return;
        for (uint32_t link = ld32(manager + kGroupLists + 12 * group), k = 0; link && k < 4096 && n < kMax;
             link = ld32(link + kNext), ++k) {
            const uint32_t e = ld32(link);
            if (!e || !vr::ui::g_ghostFire.has(e) || !ld32(e + kChildren)) continue;
            emitter[n] = e;
            for (int w = 0; w < 3; ++w) words[n][w] = ld32(e + kChildren + 4 * w), st32(e + kChildren + 4 * w, 0);
            ++n;
        }
        static bool logged = false;
        if (n && !logged) {
            logged = true;
            LOG("[vr] ghost ship fire (effect 0x8306) on the sea: its orange child sparks left out of the draw (%d emitters "
                "in particle group %u)", n, group);
        }
    }
    void restore() {
        for (int i = 0; i < n; ++i)
            for (int w = 0; w < 3; ++w) st32(emitter[i] + 0x1B8 + 4 * w, words[i][w]);
        n = 0;
    }
};
#endif
extern "C" void hook_025A83AC(Cpu* c) {
#ifdef WWHD_VR
    const uint32_t group = c->r[5];
    const vr::ui::State s = vr::ui::state();
    if (!vr::ui::draws_particle_group(group, s)) return;
    HiddenChildren children;
    if (s.vr && group < 7) children.hide(group);
    struct Restore { HiddenChildren& h; ~Restore() { h.restore(); } } restoreChildren{children};
    if (vr::ui::hides_heat_haze(s) && group < 7 && vr::ui::g_haze.count) {
        constexpr uint32_t kManager = 0x1047B2D4, kGroupLists = 0x50, kNext = 0xC, kStatus = 0x254, kStopDraw = 4;
        const uint32_t manager = ld32(GD(kManager));
        uint32_t hidden[vr::ui::HazeEmitters::kMax];
        int n = 0;
        if (manager)
            for (uint32_t link = ld32(manager + kGroupLists + 12 * group), k = 0; link && k < 4096; link = ld32(link + kNext), ++k) {
                const uint32_t e = ld32(link);
                if (!e || !vr::ui::g_haze.has(e)) continue;
                const uint32_t st = ld32(e + kStatus);
                if (st & kStopDraw) continue;  // (not drawn already: left as the game set it)
                if (n == vr::ui::HazeEmitters::kMax) break;
                st32(e + kStatus, st | kStopDraw);
                hidden[n++] = e;
            }
        f_025A83AC_orig(c);
        for (int i = 0; i < n; ++i) st32(hidden[i] + kStatus, ld32(hidden[i] + kStatus) & ~kStopDraw);
        static bool logged = false;
        if (n && !logged) {
            logged = true;
            LOG("[vr] heat haze: %d of its emitters left out of particle group %u's draw (the group's other effects, the "
                "fire jets' columns among them, drawn)", n, group);
        }
        return;
    }
#endif
    f_025A83AC_orig(c);
}

#ifndef WWHD_VR
// (a build without VR) hooks.txt lists these for the VR first person (vr_game.cpp): the game's own code here
extern "C" void f_023EDD9C_orig(Cpu* c);
extern "C" void hook_023EDD9C(Cpu* c) { f_023EDD9C_orig(c); }  // daPy_lk_c::procBottleSwing_init
extern "C" void f_023EFF20_orig(Cpu* c);
extern "C" void hook_023EFF20(Cpu* c) { f_023EFF20_orig(c); }  // daPy_lk_c::checkNextActionFromButton
#endif
