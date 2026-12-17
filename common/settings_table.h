#pragma once
// The saved settings: which config.ini / profile key is which header field, and how to put a saved
// file back into the header.
//
// One table for every process that restores settings. It used to live in the GTK window alone, so
// only the window put config.ini back: a helper started on its own (dlssnr-helper start) on a fresh
// header -- after a reboot clears /tmp, or after a protocol version bump re-initialises it -- ran
// with every default, the in-game keys among them. dlssnr-shmctl restore uses this same table, and
// the launcher runs it before the helper starts.
#include "shm_protocol.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <locale>
#include <sstream>
#include <string>

namespace dlssnr_cfg {

using Field = std::atomic<uint32_t> ShmHeader::*;
using PassField = std::atomic<uint32_t> PassControl::*;

struct SettingEntry {
    const char* key;
    Field field;
    bool isFloat;
    bool invert;
};

// Same keys as the Qt window, plus three it does not save (colour bound, relighting smoothing,
// motion pixel size). The Qt window ignores keys it does not know.
inline const SettingEntry kSettings[] = {
    {"set_enabled", &ShmHeader::enabled, false, false},
    {"set_passes", &ShmHeader::passes, false, false},
    {"set_rebuild_settle_ms", &ShmHeader::rebuildSettleMs, false, false},
    {"set_pipeline", &ShmHeader::pipeline, false, false},
    {"set_settle_percent", &ShmHeader::settlePercent, false, false},
    {"set_motion_smooth_percent", &ShmHeader::motionSmoothPercent, false, false},
    {"set_publish_stride", &ShmHeader::publishStride, false, false},
    {"set_model_resolution", &ShmHeader::workingScaleBits, true, false},
    {"set_down_leg_filter", &ShmHeader::scalingDownscaler, false, false},
    {"set_detail_strength", &ShmHeader::transferStrengthBits, true, false},
    {"set_colour_strength", &ShmHeader::colourStrengthBits, true, false},
    {"set_colour_trust", &ShmHeader::colourTrustPercent, false, false},
    {"set_ratio_smooth", &ShmHeader::ratioSmoothPercent, false, false},
    {"set_highlight_guard", &ShmHeader::maxRatioBits, true, false},
    {"set_enlargement", &ShmHeader::transfer, false, false},
    {"set_composition_enabled", &ShmHeader::compositionBypass, false, true},
    {"set_preset", &ShmHeader::preset, false, false},
    {"set_style", &ShmHeader::style, false, false},
    {"set_intensity", &ShmHeader::intensityBits, true, false},
    {"set_local_structure", &ShmHeader::localStructureBits, true, false},
    {"set_local_tone", &ShmHeader::localToneBits, true, false},
    {"set_skin_structure", &ShmHeader::skinStructureBits, true, false},
    {"set_auto_mask", &ShmHeader::autoMask, false, false},
    {"set_sharpness", &ShmHeader::sharpnessBits, true, false},
    {"set_motion_enabled", &ShmHeader::mvecEnabled, false, false},
    {"set_motion_quality", &ShmHeader::mvecQuality, false, false},
    {"set_motion_units", &ShmHeader::mvecScaleMode, false, false},
    {"set_motion_pixel_size", &ShmHeader::mvecPixelSize, false, false},
    {"set_colour_mode", &ShmHeader::colourMode, false, false},
    {"set_hdr_mode", &ShmHeader::hdrMode, false, false},
    {"set_sdr_16bit_multipass", &ShmHeader::sdr16Multipass, false, false},
    {"set_white_point_source", &ShmHeader::whitePointSource, false, false},
    {"set_paper_white", &ShmHeader::whitePointBits, true, false},
    {"set_white_point_scale", &ShmHeader::whitePointScaleBits, true, false},
    {"set_white_point_trim", &ShmHeader::whitePointTrimBits, true, false},
    {"set_apply_model", &ShmHeader::applyModel, false, false},
    {"set_proxy", &ShmHeader::reversibleMode, false, false},
    {"set_debug_view", &ShmHeader::debugView, false, false},
    {"set_debug_scale", &ShmHeader::debugScaleBits, true, false},
    {"set_compare", &ShmHeader::compareMode, false, false},
    {"set_compare_split", &ShmHeader::compareSplitBits, true, false},
    {"set_compare_zoom", &ShmHeader::compareZoomBits, true, false},
    {"set_compare_swap", &ShmHeader::compareSwap, false, false},
    {"set_toggle_key", &ShmHeader::toggleKey, false, false},
    {"set_compare_key", &ShmHeader::compareKey, false, false},
    {"set_frame_generation", &ShmHeader::fgMode, false, false},
    {"set_frame_generation_last", &ShmHeader::fgLastOn, false, false},
    {"set_display_hz", &ShmHeader::displayHzSet, false, false},
    {"set_osd", &ShmHeader::osdShown, false, false},
    {"set_osd_key", &ShmHeader::osdKey, false, false},
    {"set_inject_key", &ShmHeader::injectKey, false, false},
    {"set_fg_key", &ShmHeader::fgKey, false, false},
    {"set_compare_left_key", &ShmHeader::compareLeftKey, false, false},
    {"set_compare_right_key", &ShmHeader::compareRightKey, false, false},
    {"set_pass_up_key", &ShmHeader::passUpKey, false, false},
    {"set_pass_down_key", &ShmHeader::passDownKey, false, false},
    {"set_frame_warp", &ShmHeader::warpOn, false, false},
    {"set_frame_warp_key", &ShmHeader::warpKey, false, false},
    // Frame warp is NVIDIA latewarp since 0.8.0: the gain means something else, so it is saved under a new key
    // and old profiles' 1.0 (far too strong for it) is not read back.
    {"set_frame_warp_turn_gain", &ShmHeader::warpGainBits, true, false},
    {"set_frame_warp_fov", &ShmHeader::warpFovDeg, false, false},
    {"set_frame_warp_hud_top_left", &ShmHeader::warpHudTopLeft, false, false},
    {"set_frame_warp_hud_top_right", &ShmHeader::warpHudTopRight, false, false},
    {"set_frame_warp_hud_bottom_left", &ShmHeader::warpHudBottomLeft, false, false},
    {"set_frame_warp_hud_bottom_right", &ShmHeader::warpHudBottomRight, false, false},
    {"set_frame_warp_hud_width", &ShmHeader::warpHudWidthPct, false, false},
    {"set_frame_warp_hud_height", &ShmHeader::warpHudHeightPct, false, false},
};

struct PassSettingEntry {
    const char* suffix;
    bool isFloat;
    PassField field;
};

inline const PassSettingEntry kPassSettings[] = {
    {"override_mask", false, &PassControl::overrideMask},
    {"intensity", true, &PassControl::intensityBits},
    {"local_structure", true, &PassControl::localStructureBits},
    {"local_tone", true, &PassControl::localToneBits},
    {"skin_structure", true, &PassControl::skinStructureBits},
    {"sharpness", true, &PassControl::sharpnessBits},
    {"style", false, &PassControl::style},
    {"preset", false, &PassControl::preset},
    {"auto_mask", false, &PassControl::autoMask},
};

inline uint32_t CfgParseUint(const std::string& s) { return uint32_t(std::strtoul(s.c_str(), nullptr, 10)); }

// Always a decimal point, whatever the locale: GTK switches the process to the user's locale, and in
// many of them strtod would stop at the '.' the files are written with.
inline float CfgParseFloat(const std::string& s) {
    std::istringstream in(s);
    in.imbue(std::locale::classic());
    double v = 0.0;
    in >> v;
    return in.fail() ? 0.0f : float(v);
}

inline uint32_t SettingRaw(const SettingEntry& e, const std::string& value) {
    if (e.invert) return CfgParseUint(value) ? 0u : 1u;
    return e.isFloat ? FloatToBits(CfgParseFloat(value)) : CfgParseUint(value);
}

inline bool ApplyPassSetting(ShmHeader* hdr, const std::string& key, const std::string& value) {
    if (!hdr || key.rfind("set_pass_", 0) != 0) return false;
    const std::string rest = key.substr(9);
    const size_t us = rest.find('_');
    if (us == std::string::npos || us == 0) return false;
    const std::string num = rest.substr(0, us);
    if (num.find_first_not_of("0123456789") != std::string::npos) return false;
    const uint32_t pass = CfgParseUint(num);
    if (pass >= kMaxPasses) return false;
    const std::string suffix = rest.substr(us + 1);
    for (const PassSettingEntry& e : kPassSettings) {
        if (suffix != e.suffix) continue;
        (hdr->pass[pass].*e.field).store(e.isFloat ? FloatToBits(CfgParseFloat(value)) : CfgParseUint(value));
        return true;
    }
    return false;
}

// One saved key into the header. False for a key that is not a setting.
inline bool ApplySetting(ShmHeader* hdr, const std::string& key, const std::string& value) {
    if (!hdr) return false;
    for (const SettingEntry& e : kSettings) {
        if (key != e.key) continue;
        (hdr->*e.field).store(SettingRaw(e, value));
        return true;
    }
    return ApplyPassSetting(hdr, key, value);
}

// Every set_* line of a config.ini or profile into the header, then the two sequence numbers that
// make the layer and the helper re-read them. Returns how many were applied, -1 when the file cannot
// be read.
inline int RestoreSettingsFile(ShmHeader* hdr, const std::string& path) {
    std::ifstream in(path);
    if (!in || !hdr) return -1;
    int applied = 0;
    std::string line;
    while (std::getline(in, line)) {
        const size_t b = line.find_first_not_of(" \t\r");
        if (b == std::string::npos || line[b] == '#') continue;
        const size_t eq = line.find('=', b);
        if (eq == std::string::npos) continue;
        std::string key = line.substr(b, eq - b);
        std::string value = line.substr(eq + 1);
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.pop_back();
        while (!value.empty() && (value.back() == '\r' || value.back() == ' ' || value.back() == '\t'))
            value.pop_back();
        const size_t vb = value.find_first_not_of(" \t");
        value = vb == std::string::npos ? std::string() : value.substr(vb);
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"') value = value.substr(1, value.size() - 2);
        if (key.rfind("set_", 0) != 0) continue;
        if (ApplySetting(hdr, key, value)) ++applied;
    }
    if (applied) {
        hdr->controlSeq.fetch_add(1);
        hdr->tuningSeq.fetch_add(1);
    }
    return applied;
}

// The other way: the header's settings as the set_* lines of a config.ini or profile, in the same
// form the window writes (a '.' decimal point whatever the locale, up to nine significant digits).
// dlssnr-shmctl save uses it, so a launcher (ENV_MOD) can keep a game's settings without the window.
inline std::string CfgFloatText(float f) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out.precision(9);
    out << double(f);
    return out.str();
}

inline std::string CfgSettingText(const SettingEntry& e, uint32_t raw) {
    if (e.invert) return raw ? "0" : "1";
    return e.isFloat ? CfgFloatText(BitsToFloat(raw)) : std::to_string(raw);
}

inline void WriteSettingsText(const ShmHeader* hdr, std::ostream& out) {
    for (const SettingEntry& e : kSettings) out << e.key << "=" << CfgSettingText(e, (hdr->*e.field).load()) << "\n";
    for (uint32_t p = 0; p < kMaxPasses; ++p)
        for (const PassSettingEntry& e : kPassSettings) {
            const uint32_t raw = (hdr->pass[p].*e.field).load();
            out << "set_pass_" << p << "_" << e.suffix << "="
                << (e.isFloat ? CfgFloatText(BitsToFloat(raw)) : std::to_string(raw)) << "\n";
        }
}

}  // namespace dlssnr_cfg
