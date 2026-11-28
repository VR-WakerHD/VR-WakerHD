// The GamePad touch panel's coordinates (hle/system_stubs.cpp VPADRead, VPADGetTPCalibratedPoint*): a touch as 0..1
// of the GamePad screen from its top left (input::PadState tx / ty) to the raw values the hardware reports (mapping
// from Cemu), and raw values back to a screen of w x h pixels as the calibration calls give the game. Pure: tested in
// vr_test.cpp (the handheld GamePad's touch, docs/VR_HANDHELD_GAMEPAD.md)
#pragma once
#include <algorithm>
#include <cstdint>

namespace vpad_touch {

inline void raw_from_uv(float u, float v, uint16_t& rx, uint16_t& ry) {
    rx = (uint16_t)(u * 3883.0f + 92.0f);
    ry = (uint16_t)(4095.0f - v * 3694.0f - 254.0f);
}
inline void screen_from_raw(uint16_t rx, uint16_t ry, int w, int h, uint16_t& x, uint16_t& y) {
    const int dx = std::max<int>(rx - 92, 0), dy = std::max<int>(4095 - (int)ry - 254, 0);
    x = (uint16_t)(dx / 3883.0 * w);
    y = (uint16_t)(dy / 3694.0 * h);
}

}  // namespace vpad_touch
