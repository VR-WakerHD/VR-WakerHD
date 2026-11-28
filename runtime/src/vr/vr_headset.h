// SPDX-License-Identifier: GPL-3.0-or-later
// The headset's profile (2026-11-25, the owner: "detect headset should be able to tell the difference between quest 3
// and quest 3s and set the correct profiles", with an override to choose Quest 3, Quest 3S, Steam Frame or PS VR2).
//
// One place says which headset this is, from what the OpenXR runtime reports (XrSystemProperties::systemName, the
// runtime's name), and why; the game's session (openxr_session.cpp) and the VR launcher's Detect Headset both use it.
// vr.headset.override with vr.headset.model chooses the profile instead. What a profile decides today: the controllers'
// calibration (vr.calibration.quest3 / quest3s / other) and the Quest fixes (tracking gaps, recentre events, one input
// sync a frame). The display's own numbers (each eye's recommended and largest image, the refresh rates offered and the
// one running, each eye's field of view and pose) are not in a profile: the runtime reports them for each session and
// the renderer uses those (docs/VR_HEADSET_PROFILES.md).
#pragma once
#include <cctype>
#include <string>

namespace vr {

enum class HeadsetModel { Generic, Quest3, Quest3S, SteamFrame, PSVR2 };
// the override's list, in the launcher's order (vr.headset.model)
constexpr HeadsetModel kOverrideModels[] = {HeadsetModel::Quest3, HeadsetModel::Quest3S, HeadsetModel::SteamFrame,
                                            HeadsetModel::PSVR2};

inline const char* headset_name(HeadsetModel m) {
    switch (m) {
    case HeadsetModel::Quest3: return "Quest 3";
    case HeadsetModel::Quest3S: return "Quest 3S";
    case HeadsetModel::SteamFrame: return "Steam Frame";
    case HeadsetModel::PSVR2: return "PS VR2";
    case HeadsetModel::Generic: break;
    }
    return "generic OpenXR headset";
}
// the settings' word (vr.headset.model)
inline const char* headset_key(HeadsetModel m) {
    switch (m) {
    case HeadsetModel::Quest3: return "quest3";
    case HeadsetModel::Quest3S: return "quest3s";
    case HeadsetModel::SteamFrame: return "steamFrame";
    case HeadsetModel::PSVR2: return "psvr2";
    case HeadsetModel::Generic: break;
    }
    return "generic";
}
inline bool parse_headset_key(const std::string& v, HeadsetModel& out) {
    for (HeadsetModel m : {HeadsetModel::Generic, HeadsetModel::Quest3, HeadsetModel::Quest3S, HeadsetModel::SteamFrame,
                           HeadsetModel::PSVR2})
        if (v == headset_key(m)) {
            out = m;
            return true;
        }
    return false;
}

struct HeadsetId {
    HeadsetModel model = HeadsetModel::Generic;
    std::string reason;  // (log, the launcher) why
};
// the headset from the runtime's words: its system name and the runtime's name; `deviceModel` the device's own model on
// a standalone headset (Android's ro.product.model: "Quest 3S", "Quest 3"; empty elsewhere), the second word when the
// runtime's name does not say; `steamFrameBuild` the Steam Frame's own build. A name that could be either Quest model,
// or none, is the generic profile: a Quest 3S is never given the Quest 3's
inline HeadsetId identify_headset(const std::string& systemName, const std::string& runtimeName, bool steamFrameBuild,
                                  const std::string& deviceModel = {}) {
    auto lower = [](std::string s) {
        for (char& c : s) c = char(std::tolower((unsigned char)c));
        return s;
    };
    const std::string n = lower(systemName), rt = lower(runtimeName);
    auto has = [&](const char* w) { return n.find(w) != std::string::npos; };
    HeadsetId id;
    const std::string said = "the runtime's name for it, \"" + systemName + "\"";
    // (the 3S before the 3: "Meta Quest 3S" contains "Meta Quest 3")
    if (has("quest 3s") || has("quest3s")) id = {HeadsetModel::Quest3S, said};
    else if (has("quest 3") || has("quest3")) id = {HeadsetModel::Quest3, said};
    else if (has("playstation") || has("psvr2") || has("ps vr2") || has("ps_vr2")) id = {HeadsetModel::PSVR2, said};
    else if (has("steam frame") || has("steamframe") || has("steam_frame")) id = {HeadsetModel::SteamFrame, said};
    else if (steamFrameBuild) id = {HeadsetModel::SteamFrame, "the Steam Frame's own build"};
    else if (const std::string d = lower(deviceModel); d.find("quest 3s") != std::string::npos || d.find("quest3s") != std::string::npos)
        id = {HeadsetModel::Quest3S, "the device's own model, \"" + deviceModel + "\" (the runtime's: \"" + systemName + "\")"};
    else if (d.find("quest 3") != std::string::npos || d.find("quest3") != std::string::npos)
        id = {HeadsetModel::Quest3, "the device's own model, \"" + deviceModel + "\" (the runtime's: \"" + systemName + "\")"};
    else if (has("oculus") || has("quest"))
        id = {HeadsetModel::Generic, said + " names a Quest but not which one (a Quest through SteamVR or another runtime): "
                                     "the generic profile, choose it with the headset override"};
    else
        id = {HeadsetModel::Generic, systemName.empty() ? std::string("the runtime gave no name")
                                                        : said + ": no profile of its own, the generic one"};
    if (!rt.empty()) id.reason += " (runtime " + runtimeName + ")";
    return id;
}

// what a profile decides (see the top)
struct HeadsetProfile {
    HeadsetModel model = HeadsetModel::Generic;
    bool questFixes = false;  // Meta's runtime's ways (tracking gaps, recentre events, one input sync a frame)
    enum class Calibration { Other, Quest3, Quest3S } calibration = Calibration::Other;  // vr.calibration.*
};
inline HeadsetProfile headset_profile(HeadsetModel m) {
    HeadsetProfile p;
    p.model = m;
    switch (m) {
    case HeadsetModel::Quest3: p.questFixes = true, p.calibration = HeadsetProfile::Calibration::Quest3; break;
    case HeadsetModel::Quest3S: p.questFixes = true, p.calibration = HeadsetProfile::Calibration::Quest3S; break;
    default: break;
    }
    return p;
}

// the profile used: the override's model while it is on, else the one identified
struct ChosenHeadset {
    HeadsetModel model = HeadsetModel::Generic;
    bool overridden = false;
};
inline ChosenHeadset choose_headset(const HeadsetId& detected, bool overrideOn, HeadsetModel overrideModel) {
    if (overrideOn && overrideModel != HeadsetModel::Generic) return {overrideModel, true};
    return {detected.model, false};
}

}  // namespace vr
