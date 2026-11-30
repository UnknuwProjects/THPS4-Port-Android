// The in-game UI: the gear button and settings panel, the FPS meter and the watermark.
// Runs as app::kGame.ui inside the renderer's ImGui frame (native/vulkan.cpp), with the
// renderer's measured fps handed in. Settings write straight into app::Settings and
// game::Options, which the renderer and the frame pacer read every frame, so changes apply
// live; closing the panel saves them (app::Save, native/app_host.cpp).
#include "common/menu.h"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>

#include <SDL3/SDL.h>

#include "app/app.h"
#include "app/linknet.h"
#include "common/bridge.h"
#include "core/log.h"
#include "common/cheats.h"
#include "common/controls.h"
#include "common/gpu_info.h"
#include "common/menutouch.h"
#include "common/mymusic.h"
#include "common/qbkey.h"
#include "modshare.h"
#include "netplay.h"
#include "common/options.h"
#include "common/stats.h"
#include "host.h"
#include "imgui.h"
#include "imgui_internal.h"  // SetFocusID, for seeding the panel's nav focus

namespace game {

// the GPU name's storage (common/gpu_info.h): the renderer publishes it, the overlay reads it
namespace {
std::string g_gpu_name;
}  // namespace

void SetGpuName(const char* name) { g_gpu_name = name ? name : ""; }
const char* GpuName() { return g_gpu_name.c_str(); }

namespace {

bool g_open = false;
double g_saved_flash = 0;  // ImGui time until which the footer shows "Settings saved"

// the overlay's device stats, refreshed at most once a second. The temperatures, the
// battery, the load and the device memory share are measured by the activity and
// pushed in (common/stats.h) - Android's official APIs answer on phones whose
// kernels keep the sysfs nodes from apps. The app's own resident memory is read
// here, from /proc/self, which is always allowed. -1 leaves the segment out.
struct Stats {
    float cpu_temp = -1;     // degrees C
    int cpu_load = -1;       // the whole SoC's busy share, percent
    float gpu_temp = -1;     // degrees C
    int gpu_load = -1;       // the GPU's busy share, percent
    int battery = -1;        // percent
    float battery_temp = -1;
    int ram_pct = -1;        // the whole device's memory in use, percent
    int ram_mb = -1;         // the app's resident memory
    int ram_total_mb = -1;   // the phone's whole memory
};

const Stats& GetStats() {
    static Stats s;
    static uint64_t at = 0;
    uint64_t now = SDL_GetTicks();
    if (at && now - at < 1000) return s;
    at = now;
    const DeviceStats& d = game::Stats();
    s.cpu_temp = d.cpu_temp;
    s.cpu_load = d.cpu_load;
    s.gpu_temp = d.gpu_temp;
    s.gpu_load = d.gpu_load;
    if (s.gpu_load < 0) {
        // phones that keep the vendor counter from apps still get a
        // GPU figure: the renderer's own timestamp measurement of
        // the time the GPU spends on this game's frames (section 197)
        float own = host::VulkanGpuLoad();
        if (own >= 0) s.gpu_load = int(std::lround(own));
    }
    s.battery = d.battery;
    s.battery_temp = d.battery_temp;
    s.ram_pct = d.ram_pct;
    s.ram_mb = -1;
    if (FILE* f = std::fopen("/proc/self/status", "r")) {
        char line[128];
        while (std::fgets(line, sizeof(line), f)) {
            long kb = 0;
            if (std::sscanf(line, "VmRSS: %ld kB", &kb) == 1) {
                s.ram_mb = int(kb / 1024);
                break;
            }
        }
        std::fclose(f);
    }
    static long total_kb = -1;  // the phone's whole memory, for the usage percent
    FILE* mf = total_kb < 0 ? std::fopen("/proc/meminfo", "r") : nullptr;
    if (mf) {
        FILE* f = mf;
        char line[128];
        while (std::fgets(line, sizeof(line), f)) {
            long kb = 0;
            if (std::sscanf(line, "MemTotal: %ld kB", &kb) == 1) {
                total_kb = kb;
                break;
            }
        }
        std::fclose(f);
    }
    s.ram_total_mb = total_kb > 0 ? int(total_kb / 1024) : -1;
    return s;
}

// A slider drawn and driven by hand (sections 158, 163, 170, 171):
// the equalizer's faders. The drag is owned by the widget itself,
// not by ImGui's active ID: a press that lands on the fader (the
// hover + click evidence every working button in this panel acts
// on) claims the drag in a file-static, and from then on the value
// follows the finger until it lifts, whatever the page scroll or
// the routed click machinery does in between. The page scroll reads
// the same static and yields to it. Drawn upright: a dark track, a
// yellow fill rising from the bottom, a chunky grab.
ImGuiID g_slider_drag = 0;

bool TouchSlider(const char* id, ImVec2 size, int* v, int lo, int hi, bool vertical) {
    ImGuiIO& io = ImGui::GetIO();
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton(id, size);
    const ImGuiID my = ImGui::GetItemID();
    bool changed = false;
    if (g_slider_drag == 0 && ImGui::IsItemHovered() && io.MouseClicked[0]) {
        g_slider_drag = my;
        LOGI("menu: slider drag start value %d", *v);
    }
    if (g_slider_drag == my) {
        if (!io.MouseDown[0]) {
            g_slider_drag = 0;
            LOGI("menu: slider drag end value %d", *v);
        } else {
            const float t = vertical ? 1.0f - (io.MousePos.y - pos.y) / size.y
                                     : (io.MousePos.x - pos.x) / size.x;
            const float c = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
            const int nv = lo + int(std::lround(c * float(hi - lo)));
            if (nv != *v) {
                *v = nv;
                changed = true;
            }
        }
    }
    const bool hot = g_slider_drag == my || ImGui::IsItemActive() || ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImU32 track = ImGui::GetColorU32(ImGuiCol_FrameBg);
    const ImU32 fill = ImGui::GetColorU32(ImGuiCol_SliderGrab);
    const ImU32 grab = ImGui::GetColorU32(hot ? ImGuiCol_SliderGrabActive : ImGuiCol_SliderGrab);
    const float frac = hi > lo ? float(*v - lo) / float(hi - lo) : 0.0f;
    if (vertical) {
        const float cx = pos.x + size.x * 0.5f;
        const float gy = pos.y + size.y * (1.0f - frac);
        dl->AddRectFilled(ImVec2(cx - 8, pos.y), ImVec2(cx + 8, pos.y + size.y), track, 8.0f);
        dl->AddRectFilled(ImVec2(cx - 8, gy), ImVec2(cx + 8, pos.y + size.y), fill, 8.0f);
        if (lo < 0 && hi > 0) {  // the 0 line across the track (0 dB on the EQ)
            const float zy = pos.y + size.y * (1.0f - float(-lo) / float(hi - lo));
            dl->AddLine(ImVec2(pos.x + 8, zy), ImVec2(pos.x + size.x - 8, zy), IM_COL32(255, 255, 255, 70), 2.0f);
        }
        dl->AddRectFilled(ImVec2(pos.x + 5, gy - 14), ImVec2(pos.x + size.x - 5, gy + 14), grab, 7.0f);
        dl->AddLine(ImVec2(pos.x + 12, gy), ImVec2(pos.x + size.x - 12, gy), IM_COL32(0, 0, 0, 170), 3.0f);
    } else {
        dl->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), track, size.y * 0.5f);
        const float gx = pos.x + size.x * frac;
        if (gx > pos.x) dl->AddRectFilled(pos, ImVec2(gx, pos.y + size.y), fill, size.y * 0.5f);
        float gl = gx - 15.0f;
        if (gl < pos.x) gl = pos.x;
        if (gl + 30.0f > pos.x + size.x) gl = pos.x + size.x - 30.0f;
        dl->AddRectFilled(ImVec2(gl, pos.y + 3), ImVec2(gl + 30.0f, pos.y + size.y - 3), grab, 9.0f);
    }
    return changed;
}

// the plain sliders (render scale, sensitivities) are ImGui's own
// again (section 171, Connor's call: the other pages keep their
// original look - the hand-driven widget serves only the EQ faders).
// While one of them holds a drag it records its ID here, so the
// page's drag-scroll yields to it and to nothing else (section 172).
ImGuiID g_slider_active = 0;

bool GuardedSlider(const char* label, int* v, int lo, int hi, const char* fmt) {
    const bool changed = ImGui::SliderInt(label, v, lo, hi, fmt);
    if (ImGui::IsItemActive()) g_slider_active = ImGui::GetItemID();
    return changed;
}

// a slider in the panel's row shape (section 192, Connor: the
// name-after-the-bar layout clipped, then shrank the bar to a
// stub when it was given room - "you arrange it so it looks
// professional and fits the game"): the name on its own line like
// every other row's caption, the bar at full width under it, and
// the value inside the bar where the format draws it
bool SliderRow(const char* label, int* v, int lo, int hi, const char* fmt) {
    ImGui::Text("%s", label);
    ImGui::PushItemWidth(-18.0f);  // stop short of the scroll bar's strip
    char id[96];
    std::snprintf(id, sizeof(id), "##slider_%s", label);
    const bool changed = ImGui::SliderInt(id, v, lo, hi, fmt);
    ImGui::PopItemWidth();
    if (ImGui::IsItemActive()) g_slider_active = ImGui::GetItemID();
    return changed;
}

// how far a too-long line has scrolled at this moment (section 187,
// Connor: a long text should shift on its own instead of being cut
// off): rest at the start, glide to the end, rest, glide back - the
// seed staggers each line so a whole list does not march in step
float MarqueeShift(float excess, int seed) {
    if (excess <= 0.0f) return 0.0f;
    const float glide = excess / 45.0f;
    const float hold = 1.1f;
    const float cycle = 2.0f * (hold + glide);
    float t = std::fmod(float(ImGui::GetTime()) + float(seed) * 0.37f, cycle);
    if (t < hold) return 0.0f;
    t -= hold;
    if (t < glide) return excess * (t / glide);
    t -= glide;
    if (t < hold) return excess;
    t -= hold;
    return excess * (1.0f - t / glide);
}

// one line of text over a reserved line at the cursor, scrolling
// itself when it is wider than the space it gets
void MarqueeLine(const char* text, ImU32 color, int seed) {
    const float w = ImGui::GetContentRegionAvail().x;
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float lh = ImGui::GetTextLineHeight();
    ImGui::Dummy(ImVec2(w, lh));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->PushClipRect(p, ImVec2(p.x + w, p.y + lh + 4.0f), true);
    dl->AddText(ImVec2(p.x - MarqueeShift(ImGui::CalcTextSize(text).x - w, seed), p.y), color, text);
    dl->PopClipRect();
}

// "1:23" for the player's clock (or "1:02:03" past an hour)
void FormatClock(char* buf, size_t n, double sec) {
    const long s = sec > 0 ? long(sec) : 0;
    if (s >= 3600)
        std::snprintf(buf, n, "%ld:%02ld:%02ld", s / 3600, (s / 60) % 60, s % 60);
    else
        std::snprintf(buf, n, "%ld:%02ld", s / 60, s % 60);
}

// a combo over fixed values; returns true when the value changed
bool ComboValues(const char* label, uint32_t& value, const char* const* labels, const uint32_t* values, int count) {
    int cur = 0;
    for (int i = 0; i < count; i++)
        if (values[i] == value) cur = i;
    bool changed = false;
    if (ImGui::BeginCombo(label, labels[cur])) {
        // the popup is its own window: give it the panel's scale, or its
        // entries render a size smaller than everything around them
        ImGui::SetWindowFontScale(1.65f);
        for (int i = 0; i < count; i++)
            if (ImGui::Selectable(labels[i], i == cur)) {
                value = values[i];
                changed = true;
            }
        ImGui::EndCombo();
    }
    return changed;
}

// A host code: a host's IPv4 address as eight base32 characters with a checksum
// folded in, so a player can carry an address through a chat message instead of
// typing dots and digits. The code is the address and nothing else - System
// Link's ports are the game's own, fixed ones.
bool ParseIpv4(const std::string& text, uint8_t out[4]) {
    unsigned a = 0, b = 0, c = 0, d = 0;
    char tail = 0;
    if (std::sscanf(text.c_str(), "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) != 4) return false;
    if (a > 255 || b > 255 || c > 255 || d > 255) return false;
    out[0] = uint8_t(a);
    out[1] = uint8_t(b);
    out[2] = uint8_t(c);
    out[3] = uint8_t(d);
    return true;
}

std::string Ipv4Text(const uint8_t ip[4]) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
    return buf;
}

uint8_t CodeChecksum(const uint8_t ip[4]) { return uint8_t(ip[0] + ip[1] * 3 + ip[2] * 5 + ip[3] * 7); }

std::string HostCode(const uint8_t ip[4]) {
    static const char kAlpha[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";  // Crockford base32
    uint64_t v = (uint64_t(ip[0]) << 32) | (uint64_t(ip[1]) << 24) | (uint64_t(ip[2]) << 16) |
                 (uint64_t(ip[3]) << 8) | CodeChecksum(ip);
    std::string code;
    for (int i = 7; i >= 0; i--) code += kAlpha[(v >> (i * 5)) & 31];
    return code.substr(0, 4) + "-" + code.substr(4);
}

bool DecodeHostCode(const std::string& text, uint8_t out[4]) {
    static const char kAlpha[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
    std::string norm;
    for (char c : text) {
        if (c == '-' || c == ' ') continue;
        char u = char(std::toupper(uint8_t(c)));
        if (u == 'O') u = '0';
        if (u == 'I' || u == 'L') u = '1';
        norm += u;
    }
    if (norm.size() != 8) return false;
    uint64_t v = 0;
    for (char c : norm) {
        const char* hit = std::strchr(kAlpha, c);
        if (!hit) return false;
        v = (v << 5) | uint64_t(hit - kAlpha);
    }
    uint8_t ip[4] = {uint8_t(v >> 32), uint8_t(v >> 24), uint8_t(v >> 16), uint8_t(v >> 8)};
    if (uint8_t(v) != CodeChecksum(ip)) return false;
    std::memcpy(out, ip, 4);
    return true;
}

// the meter and the watermark are separate drawings. The meter is THPS4's own: a
// smoked bar with a hazard-yellow stripe - the game's colour - carrying one line of
// stats, labels in yellow, values in white, at the place the player picked (any
// corner or either centre). The watermark stands apart along the bottom, its place
// picked separately. Both ride on the one FPS toggle - on shows both, off hides both.
// Both are drawn at a larger-than-default text size (kScale): at phone distance the
// plain ImGui font reads small, which the player called out.
void Overlay(double fps) {
    constexpr float kScale = 2.2f;    // the meter's text size against the base font
    constexpr float kWmScale = 2.8f;  // the watermark's (both raised again in section 37:
                                      // 1.4x/1.6x still read small on the player's phone)
    ImFont* font = ImGui::GetFont();
    const float fs = font->FontSize * kScale;
    auto text_w = [&](const char* t, float size) { return font->CalcTextSizeA(size, 1e9f, 0.0f, t).x; };
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    const Stats& st = GetStats();
    constexpr ImU32 kYellow = IM_COL32(255, 200, 0, 255);  // THPS4's hazard yellow
    constexpr ImU32 kWhite = IM_COL32(255, 255, 255, 242);
    constexpr ImU32 kDim = IM_COL32(168, 172, 180, 225);
    struct Seg {
        std::string label;  // yellow, may be empty
        std::string value;  // white
        ImU32 value_color = kWhite;
    };
    char buf[96];
    Seg segs[8];
    int n = 0;
    const Options& mo = Opt();  // each part of the bar is its own switch
    if (mo.meter_fps) {
        std::snprintf(buf, sizeof(buf), "%d", int(std::lround(fps)));
        segs[n++] = {"FPS", buf};
    }
    if (const int ping = linknet::PingMs(); ping >= 0) {
        // the room's round trip (section 308): the value only
        // stays fresh while an online room is running, so the
        // segment simply is not there in single player
        std::snprintf(buf, sizeof(buf), "%d ms", ping);
        segs[n++] = {"PING", buf,
                     ping <= 60 ? kWhite : ping <= 120 ? kYellow : IM_COL32(255, 120, 90, 255)};
    }
    if (mo.meter_gpu && *GpuName()) segs[n++] = {"", GpuName(), kDim};
    if (mo.meter_gpu_info && (st.gpu_load >= 0 || st.gpu_temp >= 0)) {
        std::string v;
        if (st.gpu_load >= 0) {
            std::snprintf(buf, sizeof(buf), "%d%%", st.gpu_load);
            v = buf;
        }
        if (st.gpu_temp >= 0) {
            std::snprintf(buf, sizeof(buf), "%.0fC", st.gpu_temp);
            if (!v.empty()) v += " ";
            v += buf;
        }
        segs[n++] = {"GPU", v};
    }
    if (mo.meter_cpu && (st.cpu_load >= 0 || st.cpu_temp >= 0)) {
        std::string v;
        if (st.cpu_load >= 0) {
            std::snprintf(buf, sizeof(buf), "%d%%", st.cpu_load);
            v = buf;
        }
        if (st.cpu_temp >= 0) {
            std::snprintf(buf, sizeof(buf), "%.0fC", st.cpu_temp);
            if (!v.empty()) v += " ";
            v += buf;
        }
        segs[n++] = {"CPU", v};
    }
    if (mo.meter_ram && (st.ram_mb >= 0 || st.ram_pct >= 0)) {
        // both figures describe the device (section 196, Connor: the
        // old pair mixed the device's percent with the app's own
        // resident size, so every phone showed the same 0.7 GB -
        // the game weighs the same everywhere). The gigabytes are
        // the device's used share of its total memory.
        int pct = st.ram_pct >= 0 ? st.ram_pct
                                  : (st.ram_total_mb > 0 ? int(std::lround(100.0 * st.ram_mb / st.ram_total_mb)) : -1);
        if (pct >= 0 && st.ram_total_mb > 0)
            std::snprintf(buf, sizeof(buf), "%d%% (%.1f GB)", pct, pct / 100.0 * st.ram_total_mb / 1024.0);
        else if (pct >= 0)
            std::snprintf(buf, sizeof(buf), "%d%%", pct);
        else
            std::snprintf(buf, sizeof(buf), "%.1f GB", st.ram_mb / 1024.0);
        segs[n++] = {"RAM", buf};
    }
    if (mo.meter_bat && st.battery >= 0) {
        std::string v;
        std::snprintf(buf, sizeof(buf), "%d%%", st.battery);
        v = buf;
        if (st.battery_temp >= 0) {
            std::snprintf(buf, sizeof(buf), "%.0fC", st.battery_temp);
            v += " ";
            v += buf;
        }
        segs[n++] = {"BAT", v};
    }
    // measure: labels, values and the " | " between segments
    float sep_w = text_w(" | ", fs);
    float all_w = 0;
    for (int i = 0; i < n; i++) {
        if (!segs[i].label.empty()) all_w += text_w(segs[i].label.c_str(), fs) + text_w(" ", fs);
        all_w += text_w(segs[i].value.c_str(), fs);
    }
    if (n > 1) all_w += sep_w * (n - 1);
    float lh = fs;
    float bar_w = n ? all_w + 28 * kScale : 0, bar_h = n ? lh + 15 * kScale : 0;
    // flush to the screen's edge in every position (section 203,
    // Connor: the old 14 px inset left the bar floating short of
    // the edge on all four sides). The one exception is the top
    // right's height: the gear button owns that corner, so the
    // bar still ducks under it - flush right, below the gear.
    float gear_bottom = 12 + std::min(76.0f, size.y * 0.075f) + 6;  // the meter ducks under the gear
    float x = 0, y = 0;
    switch (Opt().overlay_pos) {
        case 0: break;                                                 // top left
        case 1: x = size.x - bar_w; y = gear_bottom; break;            // top right
        case 2: y = size.y - bar_h; break;                             // bottom left
        case 3: x = size.x - bar_w; y = size.y - bar_h; break;         // bottom right
        case 5: x = (size.x - bar_w) / 2; y = size.y - bar_h; break;   // bottom centre
        default: x = (size.x - bar_w) / 2; break;                      // top centre
    }
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    if (n) {  // with every part switched off there is no bar at all
        dl->AddRectFilled(ImVec2(x, y), ImVec2(x + bar_w, y + bar_h), IM_COL32(8, 9, 13, 172), 7);
        dl->AddRectFilled(ImVec2(x + 7, y + 3), ImVec2(x + bar_w - 7, y + 5.5f), kYellow, 2);  // the hazard stripe
        float tx = x + 14 * kScale;
        float ty = y + 9 * kScale;
        for (int i = 0; i < n; i++) {
            if (i) {
                dl->AddText(font, fs, ImVec2(tx, ty), IM_COL32(255, 200, 0, 130), "|");
                tx += sep_w;
            }
            if (!segs[i].label.empty()) {
                dl->AddText(font, fs, ImVec2(tx, ty), kYellow, segs[i].label.c_str());
                tx += text_w(segs[i].label.c_str(), fs) + text_w(" ", fs);
            }
            dl->AddText(font, fs, ImVec2(tx, ty), segs[i].value_color, segs[i].value.c_str());
            tx += text_w(segs[i].value.c_str(), fs);
        }
    }
    // the watermark, apart along the bottom: "Port by " in quiet white, the name in yellow
    const char* wm_a = "Port by ";
    const char* wm_b = "UNKNUW";
    const float wm_fs = font->FontSize * kWmScale;
    float wm_w = text_w(wm_a, wm_fs) + text_w(wm_b, wm_fs);
    float wx = 0;  // flush like the meter (section 203)
    if (Opt().wm_pos == 1) wx = (size.x - wm_w) / 2;
    if (Opt().wm_pos == 2) wx = size.x - wm_w;
    float wy = size.y - wm_fs - 2;
    // when the watermark's spot collides with the meter's bar, it stacks directly
    // above the meter instead of drawing over it (the player's report: both set to
    // bottom left overlapped). Different sides never intersect, so nothing moves.
    if (n && wx < x + bar_w && wx + wm_w > x && wy < y + bar_h && wy + wm_fs > y) wy = y - wm_fs - 8;
    dl->AddText(font, wm_fs, ImVec2(wx + 1.5f, wy + 1.5f), IM_COL32(0, 0, 0, 170), wm_a);
    dl->AddText(font, wm_fs, ImVec2(wx + text_w(wm_a, wm_fs) + 1.5f, wy + 1.5f), IM_COL32(0, 0, 0, 170), wm_b);
    dl->AddText(font, wm_fs, ImVec2(wx, wy), IM_COL32(235, 238, 242, 205), wm_a);
    dl->AddText(font, wm_fs, ImVec2(wx + text_w(wm_a, wm_fs), wy), kYellow, wm_b);
}

// the gear, in the top-right corner. It lives in its own borderless window: a widget
// submitted with no window open lands in ImGui's implicit "Debug" window instead -
// the button then hit-tests in the wrong place and the empty window shows as a black
// box (the section-30 build's panel bug).
bool GearButton(const ImVec2& size) {
    float d = std::min(76.0f, size.y * 0.075f);
    ImVec2 pos(size.x - d - 12, 12);
    ImGui::SetNextWindowPos(pos);
    ImGui::SetNextWindowSize(ImVec2(d, d));
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground |
                                        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                                        ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoMove;
    bool clicked = false;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);  // no frame line around
                                                                // the gear, ever
    if (ImGui::Begin("##gear", nullptr, kFlags)) {
        ImGui::SetCursorScreenPos(pos);
        clicked = ImGui::InvisibleButton("##gearbtn", ImVec2(d, d));
        ImDrawList* dl = ImGui::GetForegroundDrawList();
        ImVec2 c(pos.x + d / 2, pos.y + d / 2);
        float r = d / 2 - 3;
        dl->AddCircleFilled(c, r, IM_COL32(16, 16, 20, 120));
        dl->AddCircle(c, r, IM_COL32(255, 200, 0, 200), 0, 3.0f);
        for (int i = 0; i < 6; i++) {  // the teeth
            float a = i * 1.0472f + 0.3f;
            dl->AddCircleFilled(ImVec2(c.x + std::cos(a) * r, c.y + std::sin(a) * r), r * 0.16f,
                                IM_COL32(255, 200, 0, 200));
        }
        dl->AddCircleFilled(c, r * 0.30f, IM_COL32(16, 16, 20, 255));
        dl->AddCircle(c, r * 0.30f, IM_COL32(255, 200, 0, 200), 0, 2.0f);
    }
    ImGui::End();
    ImGui::PopStyleVar();
    return clicked;
}

bool g_just_opened = false;

// the panel speaks the player's language: every user-visible string goes
// through L(en, id, es, pt) - the language the option names (0 English,
// 1 Indonesian, 2 Spanish, 3 Brazilian Portuguese). It is the same option
// the game's own translation follows; the panel flips the moment the
// option changes, the game's texts at the next start.
bool IdLang() { return Opt().language == 1; }
const char* L(const char* en, const char* id, const char* es = nullptr, const char* pt = nullptr) {
    switch (Opt().language) {
        case 1: return id;
        case 2: return es ? es : en;
        case 3: return pt ? pt : en;
        default: return en;
    }
}

// pick a whole label set (combo entries, page names) in the player's language
const char* const* PickLang(const char* const* en, const char* const* id,
                            const char* const* es, const char* const* pt) {
    switch (Opt().language) {
        case 1: return id;
        case 2: return es;
        case 3: return pt;
        default: return en;
    }
}

// a page's section heading: the game's hazard yellow over a hairline
void Caption(const char* text) {
    ImGui::Spacing();
    ImGui::TextColored(ImVec4(1.0f, 0.784f, 0.0f, 1.0f), "%s", text);
    ImGui::Separator();
}

void Hint(const char* a, const char* b = nullptr) {
    ImGui::TextDisabled("%s", a);
    if (b) ImGui::TextDisabled("%s", b);
}

void PageGraphics(app::Settings& s, Options& o) {
    ImGui::PushItemWidth(-1);
    Caption(L("LANGUAGE", "BAHASA", "IDIOMA", "IDIOMA"));
    ImGui::Text("%s", L("Game language", "Bahasa game", "Idioma del juego", "Idioma do jogo"));
    static const char* kLangLabels[] = {"English", "Bahasa Indonesia", "Español", "Português"};
    static const char* kLangLabelsId[] = {"Inggris", "Bahasa Indonesia", "Spanyol", "Portugis"};
    static const char* kLangLabelsEs[] = {"Inglés", "Indonesio", "Español", "Portugués"};
    static const char* kLangLabelsPt[] = {"Inglês", "Indonésio", "Espanhol", "Português"};
    static const uint32_t kLangValues[] = {0, 1, 2, 3};
    const char* const* lang_labels = o.language == 1 ? kLangLabelsId
                                   : o.language == 2 ? kLangLabelsEs
                                   : o.language == 3 ? kLangLabelsPt
                                                     : kLangLabels;
    ComboValues("##language", o.language, lang_labels, kLangValues, 4);  // applies at the next start; no mid-session patch rebuild (see bridge.cpp SetSetting)
    Hint(L("Applies after restarting the game.", "Berlaku setelah game dimulai ulang.", "Se aplica al reiniciar el juego.", "Vale ao reiniciar o jogo."));
    Caption(L("DISPLAY", "TAMPILAN", "PANTALLA", "TELA"));
    ImGui::Text("%s", L("Render scale", "Skala render", "Escala de render", "Escala de render"));
    int percent = int(s.render_percent);
    if (GuardedSlider("##scale", &percent, 50, 200, "%d%%")) s.render_percent = uint32_t(percent);
    {  // the scale in pixels, the way players judge it: screen size and render size
        const ImVec2 disp = ImGui::GetIO().DisplaySize;
        ImGui::TextDisabled(L("Screen %d x %d - renders at %d x %d", "Layar %d x %d - dirender pada %d x %d", "Pantalla %d x %d - se renderiza a %d x %d", "Tela %d x %d - renderiza a %d x %d"), int(disp.x), int(disp.y),
                            int(disp.x * percent / 100), int(disp.y * percent / 100));
    }
    ImGui::Text("%s", L("FPS cap", "Batas FPS", "Límite de FPS", "Limite de FPS"));
    static const char* kCapLabels[] = {"30", "60", "90", "120", "Unlimited"};
    static const char* kCapLabelsId[] = {"30", "60", "90", "120", "Tanpa batas"};
    static const char* kCapLabelsEs[] = {"30", "60", "90", "120", "Sin límite"};
    static const char* kCapLabelsPt[] = {"30", "60", "90", "120", "Sem limite"};
    static const uint32_t kCapValues[] = {30, 60, 90, 120, 0};
    ComboValues("##cap", s.fps_cap, PickLang(kCapLabels, kCapLabelsId, kCapLabelsEs, kCapLabelsPt), kCapValues, 5);
    ImGui::Checkbox("VSync", &s.vsync);
    ImGui::Checkbox(L("Dynamic resolution", "Resolusi dinamis", "Resolución dinámica", "Resolução dinâmica"), &o.dyn_res);
    Hint(L("Steps the render scale down on its own when the frame rate slips, back up when it recovers.", "Menurunkan skala render sendiri saat frame rate turun, naik lagi saat pulih.", "Baja la escala de render por sí sola cuando caen los FPS, y la sube al recuperarse.", "Baixa a escala de render sozinha quando os FPS caem, e sobe ao se recuperar."));
    if (ImGui::Button(L("Low-end preset", "Preset Low-end", "Ajuste ligero", "Ajuste leve"))) game::ApplyLowEndPreset();
    Hint(L("One tap: render scale 70% with dynamic resolution, 30 FPS cap, vsync on, effects off.", "Satu sentuh: skala render 70% dengan resolusi dinamis, batas 30 FPS, vsync nyala, efek mati.", "Un toque: escala de render 70% con resolución dinámica, límite de 30 FPS, vsync activado y efectos desactivados.", "Um toque: escala de render 70% com resolução dinâmica, limite de 30 FPS, vsync ligado e efeitos desligados."));
    ImGui::Checkbox(L("Sensor landscape", "Lanskap sensor", "Sensor horizontal", "Sensor horizontal"), &o.sensor_landscape);
    Caption(L("IMAGE", "GAMBAR", "IMAGEN", "IMAGEM"));
    ImGui::Text("%s", L("Anti-aliasing", "Anti-aliasing", "Anti-aliasing", "Anti-aliasing"));
    static const char* kAaLabels[] = {"Off", "FXAA", "SSAA"};
    static const char* kAaLabelsId[] = {"Nonaktif", "FXAA", "SSAA"};
    static const char* kAaLabelsEs[] = {"No", "FXAA", "SSAA"};
    static const char* kAaLabelsPt[] = {"Não", "FXAA", "SSAA"};
    static const uint32_t kAaValues[] = {kAaOff, kAaFxaa, kAaSsaa};
    ComboValues("##aa", o.anti_aliasing, PickLang(kAaLabels, kAaLabelsId, kAaLabelsEs, kAaLabelsPt), kAaValues, 3);
    ImGui::Text("%s", L("Screen filter", "Filter layar", "Filtro de pantalla", "Filtro de tela"));
    static const char* kFilterLabels[] = {"None", "Sharpen", "Vivid", "Scanlines", "CRT", "HDR"};
    static const char* kFilterLabelsId[] = {"Tidak ada", "Pertajam", "Vivid", "Garis pindai", "CRT", "HDR"};
    static const char* kFilterLabelsEs[] = {"Ninguno", "Nitidez", "Vivid", "Scanlines", "CRT", "HDR"};
    static const char* kFilterLabelsPt[] = {"Nenhum", "Nitidez", "Vivid", "Scanlines", "CRT", "HDR"};
    static const uint32_t kFilterValues[] = {0, 1, 2, 3, 4, 5};
    ComboValues("##filter", o.screen_filter, PickLang(kFilterLabels, kFilterLabelsId, kFilterLabelsEs, kFilterLabelsPt), kFilterValues, 6);
    ImGui::Text("%s", L("Aspect ratio", "Rasio aspek", "Relación de aspecto", "Proporção de tela"));
    static const char* kAspectLabels[] = {"Full screen", "4:3", "16:9"};
    static const char* kAspectLabelsId[] = {"Layar penuh", "4:3", "16:9"};
    static const char* kAspectLabelsEs[] = {"Pantalla completa", "4:3", "16:9"};
    static const char* kAspectLabelsPt[] = {"Tela cheia", "4:3", "16:9"};
    static const uint32_t kAspectValues[] = {0, 133, 177};
    ComboValues("##aspect", o.aspect_ratio, PickLang(kAspectLabels, kAspectLabelsId, kAspectLabelsEs, kAspectLabelsPt), kAspectValues, 3);
    ImGui::Checkbox(L("Ultrawide view", "Tampilan ultrawide", "Vista ultrawide", "Visão ultrawide"), &o.ultrawide);
    ImGui::Checkbox("Bloom", &o.bloom);
    ImGui::Checkbox(L("Fog", "Kabut", "Niebla", "Névoa"), &o.fog);
    Caption(L("FPS METER", "PENGUKUR FPS", "MEDIDOR FPS", "MEDIDOR FPS"));
    ImGui::Checkbox(L("FPS meter", "Pengukur FPS", "Medidor FPS", "Medidor FPS"), &o.show_fps);
    static const char* kPosLabels[] = {"Top left", "Top right", "Bottom left",
                                       "Bottom right", "Top centre", "Bottom centre"};
    static const char* kPosLabelsId[] = {"Kiri atas", "Kanan atas", "Kiri bawah",
                                         "Kanan bawah", "Tengah atas", "Tengah bawah"};
    static const char* kPosLabelsEs[] = {"Arriba izquierda", "Arriba derecha", "Abajo izquierda",
                                         "Abajo derecha", "Arriba centro", "Abajo centro"};
    static const char* kPosLabelsPt[] = {"Esquerda cima", "Direita cima", "Esquerda baixo",
                                         "Direita baixo", "Centro cima", "Centro baixo"};
    static const uint32_t kPosValues[] = {0, 1, 2, 3, 4, 5};
    static const char* kWmLabels[] = {"Bottom left", "Bottom center", "Bottom right"};
    static const char* kWmLabelsId[] = {"Kiri bawah", "Tengah bawah", "Kanan bawah"};
    static const char* kWmLabelsEs[] = {"Abajo izquierda", "Abajo centro", "Abajo derecha"};
    static const char* kWmLabelsPt[] = {"Esquerda baixo", "Centro baixo", "Direita baixo"};
    static const uint32_t kWmValues[] = {0, 1, 2};
    ImGui::BeginDisabled(!o.show_fps);
    ImGui::Text("%s", L("Show on the meter", "Tampilkan di pengukur", "Mostrar en el medidor", "Mostrar no medidor"));
    ImGui::Checkbox("FPS", &o.meter_fps);
    ImGui::Checkbox(L("GPU name", "Nama GPU", "Nombre de GPU", "Nome da GPU"), &o.meter_gpu);
    ImGui::Checkbox(L("GPU load & temperature", "Beban & suhu GPU", "Carga y temperatura GPU", "Uso e temperatura da GPU"), &o.meter_gpu_info);
    ImGui::Checkbox(L("CPU load & temperature", "Beban & suhu CPU", "Carga y temperatura CPU", "Uso e temperatura da CPU"), &o.meter_cpu);
    ImGui::Checkbox("RAM", &o.meter_ram);
    ImGui::Checkbox(L("Battery", "Baterai", "Batería", "Bateria"), &o.meter_bat);
    ImGui::Text("%s", L("Meter position", "Posisi pengukur", "Posición del medidor", "Posição do medidor"));
    ComboValues("##meterpos", o.overlay_pos, PickLang(kPosLabels, kPosLabelsId, kPosLabelsEs, kPosLabelsPt), kPosValues, 6);
    ImGui::Text("%s", L("Watermark position", "Posisi watermark", "Posición de la marca", "Posição da marca"));
    ComboValues("##wmpos", o.wm_pos, PickLang(kWmLabels, kWmLabelsId, kWmLabelsEs, kWmLabelsPt), kWmValues, 3);
    ImGui::EndDisabled();
    Caption(L("GPU DRIVER", "DRIVER GPU", "DRIVER GPU", "DRIVER GPU"));
    ImGui::TextDisabled("%s: %s", L("Graphics chip", "Chip grafis", "Chip gráfico", "Chip gráfico"), *GpuName() ? GpuName() : L("Unknown", "Tidak diketahui", "Desconocido", "Desconhecido"));
    ImGui::TextDisabled("%s", app::GpuDriverSummary().c_str());
    Hint(L("Custom driver: put its .so file in THPS4/Drivers, then restart.", "Driver kustom: taruh file .so di THPS4/Drivers, lalu mulai ulang.", "Driver personalizado: pon su archivo .so en THPS4/Drivers y reinicia.", "Driver personalizado: coloque o arquivo .so em THPS4/Drivers e reinicie."));
    ImGui::PopItemWidth();
}

// ---- the control profile's editing (common/controls.h): remapping, the touch
// layout, and the share code ----

const char* kActionNames[controls::kActionCount] = {
    "D-Pad Up", "D-Pad Down", "D-Pad Left", "D-Pad Right", "Start", "Back",
    "L3 (stick click)", "R3 (stick click)",
    "A (ollie)", "B (grind)", "X (grab)", "Y (flip)", "Black", "White", "LT", "RT",
    "Skate left", "Skate right", "Skate up", "Skate down",
    "Camera left", "Camera right", "Camera up", "Camera down"};

const char* kActionNamesId[controls::kActionCount] = {
    "D-Pad Atas", "D-Pad Bawah", "D-Pad Kiri", "D-Pad Kanan", "Start", "Kembali",
    "L3 (klik stik)", "R3 (klik stik)",
    "A (ollie)", "B (grind)", "X (grab)", "Y (flip)", "Hitam", "Putih", "LT", "RT",
    "Skate kiri", "Skate kanan", "Skate atas", "Skate bawah",
    "Kamera kiri", "Kamera kanan", "Kamera atas", "Kamera bawah"};

const char* kActionNamesEs[controls::kActionCount] = {
    "D-Pad Arriba", "D-Pad Abajo", "D-Pad Izquierda", "D-Pad Derecha", "Start", "Atrás",
    "L3 (clic stick)", "R3 (clic stick)",
    "A (ollie)", "B (grind)", "X (grab)", "Y (flip)", "Negro", "Blanco", "LT", "RT",
    "Skate izquierda", "Skate derecha", "Skate arriba", "Skate abajo",
    "Cámara izquierda", "Cámara derecha", "Cámara arriba", "Cámara abajo"};

const char* kActionNamesPt[controls::kActionCount] = {
    "D-Pad Cima", "D-Pad Baixo", "D-Pad Esquerda", "D-Pad Direita", "Start", "Voltar",
    "L3 (clique stick)", "R3 (clique stick)",
    "A (ollie)", "B (grind)", "X (grab)", "Y (flip)", "Preto", "Branco", "LT", "RT",
    "Skate esquerda", "Skate direita", "Skate cima", "Skate baixo",
    "Câmera esquerda", "Câmera direita", "Câmera cima", "Câmera baixo"};

const char* ActionName(int a) {
    switch (Opt().language) {
        case 1: return kActionNamesId[a];
        case 2: return kActionNamesEs[a];
        case 3: return kActionNamesPt[a];
        default: return kActionNames[a];
    }
}

const char* PadSourceName(int s) {
    switch (s) {
        case controls::kPadNone: return L("(none)", "(tidak ada)", "(ninguno)", "(nenhum)");
        case controls::kPadTrigL: return L("LT (trigger)", "LT (pemicu)", "LT (gatillo)", "LT (gatilho)");
        case controls::kPadTrigR: return L("RT (trigger)", "RT (pemicu)", "RT (gatillo)", "RT (gatilho)");
    }
    static const char* kNames[] = {"A / Cross", "B / Circle", "X / Square", "Y / Triangle", "Back", "Guide",
                                   "Start", "L3", "R3", "LB", "RB", "D-Pad Up", "D-Pad Down", "D-Pad Left", "D-Pad Right"};
    static const char* kNamesId[] = {"A / Cross", "B / Circle", "X / Square", "Y / Triangle", "Kembali", "Guide",
                                     "Start", "L3", "R3", "LB", "RB", "D-Pad Atas", "D-Pad Bawah", "D-Pad Kiri", "D-Pad Kanan"};
    static const char* kNamesEs[] = {"A / Cross", "B / Circle", "X / Square", "Y / Triangle", "Atrás", "Guide",
                                     "Start", "L3", "R3", "LB", "RB", "D-Pad Arriba", "D-Pad Abajo", "D-Pad Izquierda", "D-Pad Derecha"};
    static const char* kNamesPt[] = {"A / Cross", "B / Circle", "X / Square", "Y / Triangle", "Voltar", "Guide",
                                     "Start", "L3", "R3", "LB", "RB", "D-Pad Cima", "D-Pad Baixo", "D-Pad Esquerda", "D-Pad Direita"};
    if (0 <= s && s < 15) return PickLang(kNames, kNamesId, kNamesEs, kNamesPt)[s];
    return L("Button", "Tombol", "Botón", "Botão");
}

std::string KeyBindingText(const controls::Profile& p, int a) {
    std::string t;
    if (p.key[a] != controls::kKeyNone) {
        const char* n = SDL_GetScancodeName(SDL_Scancode(p.key[a]));
        t = n && *n ? n : L("Key", "Tombol", "Tecla", "Tecla");
    }
    if (a < 16 && p.mouse[a] != controls::kMouseNone) {
        if (!t.empty()) t += " / ";
        t += p.mouse[a] == 1 ? L("Mouse Left", "Mouse Kiri", "Ratón izquierdo", "Mouse esquerdo") : p.mouse[a] == 2 ? L("Mouse Middle", "Mouse Tengah", "Ratón central", "Mouse do meio") : p.mouse[a] == 3 ? L("Mouse Right", "Mouse Kanan", "Ratón derecho", "Mouse direito") : "Mouse";
    }
    return t.empty() ? L("(none)", "(tidak ada)", "(ninguno)", "(nenhum)") : t;
}

// the feel settings live in Options at runtime and in the profile on disk (and in
// the share code): these two keep them in step at the moments either side changes
void SyncProfileFromOptions(const Options& o) {
    controls::Profile& p = controls::Prof();
    p.pad_sens = uint16_t(o.pad_sens);
    p.touch_cam_sens = uint16_t(o.touch_cam_sens);
    p.dynamic_stick = o.dynamic_stick;
    p.invert_stick_y = o.invert_stick_y;
    p.invert_camera_x = o.invert_camera_x;
    p.invert_camera_y = o.invert_camera_y;
}

void SyncOptionsFromProfile(Options& o) {
    const controls::Profile& p = controls::Prof();
    o.pad_sens = p.pad_sens;
    o.touch_cam_sens = p.touch_cam_sens;
    o.dynamic_stick = p.dynamic_stick;
    o.invert_stick_y = p.invert_stick_y;
    o.invert_camera_x = p.invert_camera_x;
    o.invert_camera_y = p.invert_camera_y;
}

// while a binding capture listens, poll the devices directly for the first fresh
// press (the gamepad navigation feed stands down meanwhile, see native/ui.cpp).
// Runs from Panel() every frame, whichever page is showing.
void PollCapture() {
    int action = controls::CaptureAction();
    if (action < 0) return;
    const bool* keys = SDL_GetKeyboardState(nullptr);
    static bool esc_was = false;
    bool esc = keys[SDL_SCANCODE_ESCAPE];
    if (esc && !esc_was) {
        controls::CaptureAction() = -1;
        esc_was = esc;
        return;
    }
    esc_was = esc;
    controls::Profile& p = controls::Prof();
    if (controls::CaptureKind() == 0) {
        static uint32_t was = 0;
        static bool trig_was[2] = {};
        int count = 0;
        SDL_JoystickID* ids = SDL_GetGamepads(&count);
        uint32_t now = 0;
        bool trig[2] = {};
        bool any = false;
        for (int i = 0; i < count; i++) {
            SDL_Gamepad* pad = SDL_GetGamepadFromID(ids[i]);
            if (!pad) pad = SDL_OpenGamepad(ids[i]);
            if (!pad) continue;
            any = true;
            for (int b = 0; b < 22; b++)
                if (SDL_GetGamepadButton(pad, SDL_GamepadButton(b))) now |= 1u << b;
            trig[0] = trig[0] || SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16000;
            trig[1] = trig[1] || SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 16000;
        }
        SDL_free(ids);
        if (!any) return;
        uint32_t fresh = now & ~was;
        was = now;
        for (int b = 0; b < 22; b++)
            if (fresh & (1u << b)) {
                p.pad[action] = int8_t(b);
                controls::CaptureAction() = -1;
                return;
            }
        for (int t = 0; t < 2; t++)
            if (trig[t] && !trig_was[t]) {
                p.pad[action] = int8_t(t ? controls::kPadTrigR : controls::kPadTrigL);
                controls::CaptureAction() = -1;
                return;
            }
        trig_was[0] = trig[0];
        trig_was[1] = trig[1];
    } else {
        static bool was_key[512] = {};
        static uint32_t was_mouse = 0;
        float mx = 0, my = 0;
        uint32_t mouse = SDL_GetMouseState(&mx, &my);
        for (int s = 0; s < 512; s++) {
            if (keys[s] && !was_key[s] && s != SDL_SCANCODE_ESCAPE) {
                p.key[action] = int16_t(s);
                controls::CaptureAction() = -1;
                std::memcpy(was_key, keys, 512);
                was_mouse = mouse;
                return;
            }
        }
        std::memcpy(was_key, keys, 512);
        if (action < 16) {
            uint32_t fresh = mouse & ~was_mouse;
            for (int b = 1; b <= 5; b++)
                if (fresh & SDL_BUTTON_MASK(uint32_t(b))) {
                    p.mouse[action] = int8_t(b);
                    controls::CaptureAction() = -1;
                    was_mouse = mouse;
                    return;
                }
        }
        was_mouse = mouse;
    }
}

// one page of binding rows: an action, its current binding (tap to rebind), a clear
void BindingRows(int kind) {
    controls::Profile& p = controls::Prof();
    // the keyboard list stops at the stick directions: the camera is the
    // mouse's alone, so its rows are not offered (section 121)
    int last = kind == 0 ? 16 : controls::kStickDown + 1;
    for (int a = 0; a < last; a++) {
        ImGui::Text("%s", ActionName(a));
        bool capturing = controls::CaptureAction() == a && controls::CaptureKind() == kind;
        std::string label = capturing ? L("press now... (Esc cancels)", "tekan sekarang... (Esc batal)", "pulsa ahora... (Esc cancela)", "aperte agora... (Esc cancela)")
                                      : kind == 0 ? PadSourceName(p.pad[a]) : KeyBindingText(p, a);
        ImGui::PushID(kind * 1000 + a);
        // explicit widths, measured from the words themselves
        // (section 196, Connor: the negative-width pair still
        // clipped "Clear" at the edge - the same treatment the
        // slider rows got): Clear takes what its text needs plus
        // padding, the bind button takes the rest, and the pair
        // stops 18 short of the right edge where the panel's
        // scroll bar rides
        const char* clear_label = L("Clear", "Hapus", "Borrar", "Limpar");
        const float clear_w = ImGui::CalcTextSize(clear_label).x + ImGui::GetStyle().FramePadding.x * 2 + 12.0f;
        const float bind_w = ImGui::GetContentRegionAvail().x - clear_w - ImGui::GetStyle().ItemSpacing.x - 18.0f;
        if (ImGui::Button(label.c_str(), ImVec2(bind_w, 52))) {
            controls::CaptureAction() = a;
            controls::CaptureKind() = kind;
        }
        ImGui::SameLine();
        if (ImGui::Button(clear_label, ImVec2(clear_w, 52))) {
            if (kind == 0)
                p.pad[a] = int8_t(controls::kPadNone);
            else {
                p.key[a] = controls::kKeyNone;
                if (a < 16) p.mouse[a] = int8_t(controls::kMouseNone);
            }
            if (capturing) controls::CaptureAction() = -1;
        }
        ImGui::PopID();
    }
}

void PageControls(Options& o) {
    Caption(L("PLAYER ASSIGNMENT", "PENETAPAN PEMAIN", "ASIGNACIÓN DE JUGADOR", "ATRIBUIÇÃO DE JOGADOR"));
    static const char* kPlayerLabels[] = {"Player 1", "Player 2"};
    static const char* kPlayerLabelsId[] = {"Pemain 1", "Pemain 2"};
    static const char* kPlayerLabelsEs[] = {"Jugador 1", "Jugador 2"};
    static const char* kPlayerLabelsPt[] = {"Jogador 1", "Jogador 2"};
    static const uint32_t kPlayerValues[] = {1, 2};
    ImGui::Text("%s", L("Gamepad plays as", "Gamepad bermain sebagai", "El mando juega como", "O controle joga como"));
    ComboValues("##padplayer", o.pad_player, PickLang(kPlayerLabels, kPlayerLabelsId, kPlayerLabelsEs, kPlayerLabelsPt), kPlayerValues, 2);
    ImGui::Text("%s", L("Keyboard & Mouse", "Keyboard & Mouse", "Teclado y ratón", "Teclado e mouse"));
    ComboValues("##kbplayer", o.kb_player, PickLang(kPlayerLabels, kPlayerLabelsId, kPlayerLabelsEs, kPlayerLabelsPt), kPlayerValues, 2);
    Caption(L("INVERT", "BALIK", "INVERTIR", "INVERTER"));
    ImGui::Checkbox(L("Invert stick Y", "Balik stik Y", "Invertir Y del stick", "Inverter Y do stick"), &o.invert_stick_y);
    ImGui::Checkbox(L("Invert camera X", "Balik kamera X", "Invertir cámara X", "Inverter câmera X"), &o.invert_camera_x);
    ImGui::Checkbox(L("Invert camera Y", "Balik kamera Y", "Invertir cámara Y", "Inverter câmera Y"), &o.invert_camera_y);
    Caption(L("SENSITIVITY", "SENSITIVITAS", "SENSIBILIDAD", "SENSIBILIDADE"));
    int asens = int(o.pad_sens);
    if (SliderRow(L("Analog sensitivity", "Sensitivitas analog", "Sensibilidad stick", "Sensibilidade stick"), &asens, 25, 300, "%d%%"))
        o.pad_sens = uint32_t(std::clamp(asens, 25, 300));
    int tsens = int(o.touch_cam_sens);
    if (SliderRow(L("Touch Sensitivity", "Sensitivitas Sentuh", "Sensibilidad táctil", "Sensibilidade de toque"), &tsens, 25, 300, "%d%%"))
        o.touch_cam_sens = uint32_t(std::clamp(tsens, 25, 300));
    int msens = int(o.mouse_sens);
    if (SliderRow(L("Mouse sensitivity", "Sensitivitas mouse", "Sensibilidad del ratón", "Sensibilidade do mouse"), &msens, 25, 300, "%d%%"))
        o.mouse_sens = uint32_t(std::clamp(msens, 25, 300));
    Caption(L("TOUCH STICK", "STIK SENTUH", "STICK TÁCTIL", "STICK DE TOQUE"));
    ImGui::Checkbox(L("Dynamic Stick", "Stik Dinamis", "Stick dinámico", "Stick dinâmico"), &o.dynamic_stick);
    Caption(L("THIS PANEL", "PANEL INI", "ESTE PANEL", "ESTE PAINEL"));
    ImGui::TextDisabled("%s", L("Open/close: the gear (top right) or L3 + R3 on a controller.", "Buka/tutup: roda gigi (kanan atas) atau L3 + R3 di kontroler.", "Abrir/cerrar: el engranaje (arriba a la derecha) o L3 + R3 en un mando.", "Abrir/fechar: a engrenagem (canto superior direito) ou L3 + R3 em um controle."));
}

void PageMapping() {
    Caption(L("GAMEPAD MAPPING", "PEMETAAN GAMEPAD", "MAPEO DEL MANDO", "MAPEAMENTO DO CONTROLE"));
    Hint(L("Tap a binding, then press the button. Esc cancels.", "Ketuk binding, lalu tekan tombolnya. Esc membatalkan.", "Toca una asignación y pulsa el botón. Esc cancela.", "Toque em uma atribuição e aperte o botão. Esc cancela."));
    BindingRows(0);
    Caption(L("KEYBOARD & MOUSE MAPPING", "PEMETAAN KEYBOARD & MOUSE", "MAPEO DE TECLADO Y RATÓN", "MAPEAMENTO DE TECLADO E MOUSE"));
    Hint(L("Tap a binding, then press a key or click the mouse.", "Ketuk binding, lalu tekan tombol atau klik mouse.", "Toca una asignación y pulsa una tecla o haz clic.", "Toque em uma atribuição e aperte uma tecla ou clique."));
    BindingRows(1);
}

void PageTouch(Options& o) {
    Caption(L("TOUCH LAYOUT", "TATA LETAK SENTUH", "DISEÑO TÁCTIL", "LAYOUT DE TOQUE"));
    if (ImGui::Button(L("Edit layout on screen", "Edit tata letak di layar", "Editar el diseño en pantalla", "Editar o layout na tela"), ImVec2(-1, 58))) {
        controls::LayoutEdit() = true;
        g_open = false;  // the editor lives on the game screen, not in the panel
    }
    if (ImGui::Button(L("Reset layout", "Atur ulang tata letak", "Restablecer diseño", "Restaurar layout"), ImVec2(-1, 58))) {
        controls::Profile d = controls::DefaultProfile();
        std::memcpy(controls::Prof().spot, d.spot, sizeof(d.spot));
    }
    Hint(L("Drag to move, pinch to resize, tap a control to set its transparency.", "Seret untuk memindah, cubit untuk mengubah ukuran, ketuk kontrol untuk mengatur transparansinya.", "Arrastra para mover, pellizca para cambiar el tamaño, toca un control para ajustar su transparencia.", "Arraste para mover, pinçe para redimensionar, toque em um controle para ajustar sua transparência."));
    Caption(L("SHARE CODE", "KODE BERBAGI", "CÓDIGO PARA COMPARTIR", "CÓDIGO DE COMPARTILHAMENTO"));
    static char code_buf[512] = "";
    static const char* code_msg = "";
    if (ImGui::Button(L("Copy my code", "Salin kode saya", "Copiar mi código", "Copiar meu código"), ImVec2(-1, 58))) {
        SyncProfileFromOptions(o);
        SDL_SetClipboardText(controls::ToCode(controls::Prof()).c_str());
        code_msg = L("Copied - it is on the clipboard now.", "Tersalin - kode ada di clipboard sekarang.", "Copiado: ya está en el portapapeles.", "Copiado: já está na área de transferência.");
    }
    ImGui::InputText("##code", code_buf, sizeof(code_buf));
    if (ImGui::Button(L("Load this code", "Muat kode ini", "Cargar este código", "Carregar este código"), ImVec2(-1, 58))) {
        controls::Profile t;
        if (controls::FromCode(code_buf, t)) {
            controls::Prof() = t;
            SyncOptionsFromProfile(o);
            code_msg = L("Loaded - your controls now match the code.", "Termuat - kontrolmu sekarang sama dengan kode itu.", "Cargado: tus controles ahora coinciden con el código.", "Carregado: seus controles agora batem com o código.");
        } else {
            code_msg = L("That is not a valid THPS4 control code.", "Itu bukan kode kontrol THPS4 yang valid.", "Ese no es un código de controles THPS4 válido.", "Esse não é um código de controles THPS4 válido.");
        }
    }
    if (*code_msg) ImGui::TextDisabled("%s", code_msg);
    if (ImGui::Button(L("Reset all controls", "Atur ulang semua kontrol", "Restablecer los controles", "Restaurar os controles"), ImVec2(-1, 58))) {
        controls::Prof() = controls::DefaultProfile();
        SyncOptionsFromProfile(o);
        code_msg = L("Back to the original controls and layout.", "Kembali ke kontrol dan tata letak awal.", "Vuelve a los controles y el diseño originales.", "Volta aos controles e ao layout originais.");
    }
    Caption(L("MENU TOUCH", "SENTUH MENU", "MENÚ TÁCTIL", "MENU POR TOQUE"));
    ImGui::Checkbox(L("Tap menu items to choose", "Ketuk item menu untuk memilih", "Toca los elementos del menú para elegir", "Toque nos itens do menu para escolher"), &o.menu_touch);
}

// The port's own mini player (section 81): My Music's playlist lives here,
// not in the game's Soundtracks screen - the guest only knows its own WMA
// database, so it cannot list mp3/ogg/flac songs. The design is the panel's
// own THPS4 dress: hazard-yellow captions, the playing track in yellow, and
// plain transport buttons, in the spirit of (not a copy of) the sister
// port's player.
// the player's buttons as drawn symbols (sections 171/173, Connor's
// call): the transport and the play order in one row of same-size
// icon buttons - previous, play/pause, next, then in-order (straight
// arrows) and shuffle (crossed arrows) - drawn by hand so no font
// glyph is needed. The active order wears the hazard yellow like
// every other active choice in the panel.
enum class Glyph { Prev, Play, Pause, Next, Order, Shuffle };

bool IconButton(const char* id, Glyph g, bool active, float size = 64.0f) {
    if (active) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(1.0f, 0.784f, 0.0f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1.0f, 0.85f, 0.25f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.90f, 0.70f, 0.0f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.0f, 0.0f, 0.0f, 1.0f));
    }
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const bool pressed = ImGui::Button(id, ImVec2(size, size));
    const ImU32 ink = ImGui::GetColorU32(ImGuiCol_Text);
    if (active) ImGui::PopStyleColor(4);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    // the glyphs are drawn on a 64-unit grid and scale with the button
    const float k = size / 64.0f;
    auto P = [&](float x, float y) { return ImVec2(pos.x + x * k, pos.y + y * k); };
    switch (g) {
        case Glyph::Play:
            dl->AddTriangleFilled(P(22, 18), P(22, 46), P(46, 32), ink);
            break;
        case Glyph::Pause:
            dl->AddRectFilled(P(20, 18), P(29, 46), ink);
            dl->AddRectFilled(P(35, 18), P(44, 46), ink);
            break;
        case Glyph::Prev:
            dl->AddRectFilled(P(13, 18), P(19, 46), ink);
            dl->AddTriangleFilled(P(51, 18), P(51, 46), P(32, 32), ink);
            dl->AddTriangleFilled(P(38, 18), P(38, 46), P(19, 32), ink);
            break;
        case Glyph::Next:
            dl->AddTriangleFilled(P(13, 18), P(13, 46), P(32, 32), ink);
            dl->AddTriangleFilled(P(26, 18), P(26, 46), P(45, 32), ink);
            dl->AddRectFilled(P(45, 18), P(51, 46), ink);
            break;
        case Glyph::Order:
            dl->AddLine(P(14, 24), P(42, 24), ink, 4.0f * k);
            dl->AddTriangleFilled(P(36, 17), P(36, 31), P(50, 24), ink);
            dl->AddLine(P(22, 40), P(50, 40), ink, 4.0f * k);
            dl->AddTriangleFilled(P(14, 40), P(28, 33), P(28, 47), ink);
            break;
        case Glyph::Shuffle:
            dl->AddLine(P(14, 42), P(40, 22), ink, 4.0f * k);
            dl->AddTriangleFilled(P(36, 15), P(50, 22), P(36, 29), ink);
            dl->AddLine(P(14, 22), P(40, 42), ink, 4.0f * k);
            dl->AddTriangleFilled(P(36, 35), P(50, 42), P(36, 49), ink);
            break;
    }
    return pressed;
}

// One window's touch drag-scroll state (section 254): the page and
// the Music page's two track lists each carry one. A drag is
// recognised from the hovered window being the window itself, and
// the moment it engages, the widget the drag started on is made to
// let go (its active ID is cleared), so it neither keeps the
// gesture nor fires when the finger lifts. Who may keep a drag
// instead: only a widget whose whole job is the drag - a slider,
// which the GuardedSlider/EQ code records in the globals below.
// The drag tracks the finger from an anchor at the PRESS point
// (section 254, was the engage point in 252): the travel up to the
// engage threshold is not thrown away, so the content starts
// moving with the full finger travel the frame the drag engages -
// the lost first stretch is what read as the scroll sticking at
// the start of every drag. On release the flick's smoothed
// velocity carries on as a glide with friction.
struct DragScrollState {
    bool was_down = false, scrolling = false, start_bar = false;
    bool carrying = false;  // a press landed mid-glide: the glide
                            // runs on under the finger (section 256)
    float start_x = 0, start_y = 0, press_scroll = 0;
    float velocity = 0;  // scroll px per second, for the glide
    double glide_seen = 0;
    // the scroll position this helper last commanded. It must be
    // kept here, not read back: in this ImGui, SetScrollY only
    // sets a target the next frame applies, and GetScrollY returns
    // the applied value, so a glide that reads its own step back
    // sees no movement and kills itself (section 255, found by
    // re-running the simulation with the library's real target
    // semantics - the first harness applied writes at once and
    // hid this).
    float target = 0;
    float lead_v = 0;  // the finger's speed, tracked fast, for the
                       // one-frame lead's prediction (section 257)
    // the finger's recent positions, for the release velocity:
    // an average over the last stretch of the drag, which stays
    // steady when the input arrives in uneven batches, where a
    // per-frame delta average swings with the batching (255)
    double hist_t[8] = {};
    float hist_y[8] = {};
    int hist_n = 0;
};

void DragScrollWindow(DragScrollState& st) {
    ImGuiIO& io = ImGui::GetIO();
    ImGuiWindow* self = ImGui::GetCurrentWindow();
    // the stale-velocity guard measures the time since this
    // helper last RAN, so the timestamp updates on every call,
    // touched or not (section 254, found by simulation: with the
    // timestamp kept only in the untouched branch it measured the
    // drag's own length, and any drag over a tenth of a second
    // killed the flick's velocity as "stale" - the glide never
    // fired on device at all)
    if (ImGui::GetTime() - st.glide_seen > 0.1) {
        st.velocity = 0.0f;
        st.carrying = false;
    }
    st.glide_seen = ImGui::GetTime();
    // one glide step, shared by the free glide and the carried
    // glide under a resting finger: advance our own target, the
    // clamp is the real one, an eaten step ends the glide
    auto glide_step = [&]() {
        const float want = st.target + st.velocity * io.DeltaTime;
        const float max_y = ImGui::GetScrollMaxY();
        st.target = want < 0.0f ? 0.0f : (want > max_y ? max_y : want);
        ImGui::SetScrollY(st.target);
        if (st.target != want)
            st.velocity = 0.0f;
        else
            st.velocity *= std::exp(-2.6f * io.DeltaTime);
        if (std::abs(st.velocity) < 12.0f) st.velocity = 0.0f;
    };
    const bool widget_held = g_slider_drag != 0 ||
                             (ImGui::GetActiveID() != 0 && ImGui::GetActiveID() == g_slider_active);
    const bool touching = ui::LastDevice() == 0 && io.MouseDown[0];
    const bool down = touching && ImGui::GetCurrentContext()->HoveredWindow == self;
    if (down && !st.was_down && !st.scrolling) {
        st.start_x = io.MousePos.x;
        st.start_y = io.MousePos.y;
        st.press_scroll = ImGui::GetScrollY();
        st.scrolling = false;
        st.hist_n = 0;
        st.lead_v = 0.0f;
        // the scrollbar keeps its own drags (section 173): a press
        // that starts on the window's scrollbar strip is the
        // scrollbar's, never the content scroll's - and it is a
        // grab, so it never carries a glide either
        st.start_bar = io.MousePos.x >= self->Rect().Max.x - self->ScrollbarSizes.x - 2.0f;
        if (st.velocity != 0.0f && !st.start_bar) {
            // a press that lands mid-glide CARRIES the glide
            // (section 256, Connor: on the second scroll the page
            // stopped dead): zeroing the velocity here froze the
            // page under the finger until the drag engaged, every
            // re-touch. The glide now runs on under the resting
            // finger, the drag re-bases its anchor when it
            // engages, and a plain tap still stops the page -
            // that decision sits in the release branch.
            st.carrying = true;
        } else {
            // no glide to carry (or a scrollbar grab, which is a
            // grab like any other): the glide dies, and the target
            // pins to what is on screen so nothing pending can
            // land under the press
            st.velocity = 0.0f;
            st.target = st.press_scroll;
            ImGui::SetScrollY(st.target);
        }
    }
    if (st.carrying && touching && !st.scrolling) glide_step();
    if ((down && st.was_down) || st.scrolling) {
        if (!st.scrolling && !widget_held && !st.start_bar &&
            std::abs(io.MousePos.y - st.start_y) > 10.0f &&
            std::abs(io.MousePos.y - st.start_y) > std::abs(io.MousePos.x - st.start_x)) {
            st.scrolling = true;
            if (st.carrying) {
                // the drag takes over where the carried glide
                // has brought the page: the anchor re-bases to
                // the current target and finger position, and
                // the carried velocity stands until the drag's
                // own samples replace it
                st.press_scroll = st.target;
                st.start_x = io.MousePos.x;
                st.start_y = io.MousePos.y;
                st.carrying = false;
            } else {
                st.velocity = 0;
            }
            ImGui::SetActiveID(0, self);
        }
        if (st.scrolling && touching) {
            st.target = st.press_scroll - (io.MousePos.y - st.start_y);
            // record the finger, then read the release velocity
            // back as the average over the last stretch (up to
            // 120 ms): a finger held still fills the window with
            // one position and the velocity reads zero, so a slow
            // drag never flings
            if (st.hist_n == 8) {
                for (int i = 1; i < 8; i++) {
                    st.hist_t[i - 1] = st.hist_t[i];
                    st.hist_y[i - 1] = st.hist_y[i];
                }
                st.hist_n = 7;
            }
            st.hist_t[st.hist_n] = ImGui::GetTime();
            st.hist_y[st.hist_n] = io.MousePos.y;
            st.hist_n++;
            int oldest = 0;
            while (oldest + 1 < st.hist_n &&
                   ImGui::GetTime() - st.hist_t[oldest] > 0.12)
                oldest++;
            const double span = st.hist_t[st.hist_n - 1] - st.hist_t[oldest];
            if (span > 0.03) {
                const float measured =
                    float(-(st.hist_y[st.hist_n - 1] - st.hist_y[oldest]) / span);
                // blend toward the measurement: a one-frame jump
                // in the estimate - the carried glide's speed
                // giving way to the finger's at the seam, a batch
                // of input landing at once - must not jerk the
                // lead or the release velocity (section 257)
                st.velocity += (measured - st.velocity) * 0.5f;
            }
            // command one frame AHEAD of the finger (section
            // 257): a scroll set this frame is only laid out on
            // the next - proven against the vendored ImGui, whose
            // items keep the scroll their Begin saw, and a direct
            // Scroll.y write mid-frame moves nothing either. At
            // 30 fps the page therefore trailed the finger by a
            // full frame of travel, which reads as unresponsive
            // even with exact tracking. Aiming where the finger
            // will be next frame cancels the lag. The prediction
            // tracks the finger's latest speed with a fast blend,
            // not the 120 ms average, so when the finger stops
            // the lead collapses within a couple of frames
            // instead of creeping back. st.target keeps the true
            // position for the catch and glide maths, and the
            // release branch absorbs the lead into it.
            const float inst = io.DeltaTime > 0.0f ? -io.MouseDelta.y / io.DeltaTime : 0.0f;
            st.lead_v += (inst - st.lead_v) * 0.6f;
            ImGui::SetScrollY(st.target + st.lead_v * io.DeltaTime);
        }
    }
    if (!touching) {
        const bool was_scrolling = st.scrolling;
        st.scrolling = false;
        if (was_scrolling && st.lead_v != 0.0f) {
            // absorb the drag's one-frame lead (section 257):
            // the page on screen sits at target + lead, so the
            // glide continues from there, not a step behind it
            st.target += st.lead_v * io.DeltaTime;
            st.lead_v = 0.0f;
        }
        if (st.carrying) {
            // a tap on a gliding page stops it: the finger never
            // dragged, so the carried glide dies with the touch
            st.carrying = false;
            st.velocity = 0.0f;
        } else if (st.velocity != 0.0f && ui::LastDevice() == 0) {
            glide_step();
        } else {
            st.velocity = 0.0f;
        }
    }
    st.was_down = down;
}

void PageMusic(Options& o) {
    Caption(L("MUSIC SOURCE", "SUMBER MUSIK", "FUENTE DE MÚSICA", "FONTE DA MÚSICA"));
    const bool mine = o.music_source == mymusic::kSourceMine;
    const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
    if (!mine) {  // the active source wears the hazard yellow, like the page tabs
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(1.0f, 0.784f, 0.0f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1.0f, 0.85f, 0.25f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.90f, 0.70f, 0.0f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.0f, 0.0f, 0.0f, 1.0f));
    }
    if (ImGui::Button(L("Game Soundtrack", "Soundtrack Game", "Banda sonora del juego", "Trilha sonora do jogo"), ImVec2(half, 58))) o.music_source = mymusic::kSourceGame;
    if (!mine) ImGui::PopStyleColor(4);
    ImGui::SameLine();
    if (mine) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(1.0f, 0.784f, 0.0f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1.0f, 0.85f, 0.25f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.90f, 0.70f, 0.0f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.0f, 0.0f, 0.0f, 1.0f));
    }
    if (ImGui::Button(L("My Music", "Musik Saya", "Mi música", "Minha música"), ImVec2(half, 58))) o.music_source = mymusic::kSourceMine;
    if (mine) ImGui::PopStyleColor(4);
    if (!mine) {
        // the game's own soundtrack, listed for reference (section
        // 192, Connor: the Game side of this page was a bare note
        // next to My Music's full player). The titles are the disc's
        // own playlist, read out of skater_sfx.qb - the game plays
        // them itself, so the rows are display-only: which songs
        // are on or off is set in the game's Sound Options, and the
        // transport and EQ below belong to My Music's own player.
        Caption(L("PLAYLIST - GAME SOUNDTRACK", "DAFTAR PUTAR - SOUNDTRACK GAME", "LISTA - BANDA SONORA DEL JUEGO",
                  "PLAYLIST - TRILHA SONORA DO JOGO"));
        static const char* const kGameTracks[] = {
            "AC/DC: TNT",
            "Aesop Rock: Labor",
            "Agent Orange: Speed Kills (Darkness Version)",
            "Avail: Simple Song",
            "Bouncing Souls: Manthem",
            "City Stars: Bad Dreams",
            "De La Soul: Oodles of O's",
            "Delinquent Habits: House of the Rising Drum",
            "Eyedea & Abilities: Big Shots",
            "Flogging Molly: Drunken Lullabies",
            "Gang Starr: Mass Appeal",
            "Goldfinger: Spokesman",
            "Haiku De'Etat: Non Compos Mentis",
            "Hot Water Music: Freightliner",
            "Iron Maiden: The Number of the Beast",
            "JFA: Beach Blanket Bongload",
            "Less Than Jake: All My Friends Are Metalheads",
            "Lootpack: Whenimondamic",
            "Muskabeatz-Biz Markie: Body Rock",
            "Muskabeatz-Jeru the Damaja: Verses of Doom",
            "Muskabeatz-Melle Mel: Im a Star",
            "Nebula: Giant",
            "NWA: Express Yourself",
            "Public Enemy: By the Time I Get to Arizona",
            "Rocket From The Crypt: Savoir Faire",
            "Run DMC: My Addidas",
            "System of a Down: Shimmy",
            "The Cult: Bad Fun",
            "The Distillers: Seneca Falls",
            "The Faction: Skate and Destroy",
            "The Offspring: Blackball",
            "The Sex Pistols: Anarchy in the UK",
            "Toy Dolls: Dig That Groove Baby",
            "U.S. Bombs: Yer Country",
            "Zeke: Death Alley",
        };
        // now playing (section 196, Connor: the list alone did not
        // say what was on): the file layer watches the soundtrack
        // archive's reads - the song whose range is streaming is
        // the song playing - and its row wears the yellow too
        const int playing = mymusic::GameTrackIndex();
        if (playing >= 0 && playing < int(sizeof(kGameTracks) / sizeof(kGameTracks[0]))) {
            char np[512];
            std::snprintf(np, sizeof(np), "%s %02d  %s",
                          L("Now playing:", "Sedang diputar:", "Sonando ahora:", "Tocando agora:"), playing + 1,
                          kGameTracks[playing]);
            MarqueeLine(np, IM_COL32(255, 200, 0, 255), 977);
        }
        ImGui::BeginChild("##game_tracks", ImVec2(0, 360), true);
        ImGui::SetWindowFontScale(1.65f);
        { static DragScrollState game_list_drag; DragScrollWindow(game_list_drag); }
        const ImU32 col = ImColor(ImGui::GetStyle().Colors[ImGuiCol_Text]);
        const ImU32 col_playing = IM_COL32(255, 200, 0, 255);
        for (int i = 0; i < int(sizeof(kGameTracks) / sizeof(kGameTracks[0])); i++) {
            char row[512];
            std::snprintf(row, sizeof(row), "%02d  %s", i + 1, kGameTracks[i]);
            const ImVec2 rp = ImGui::GetCursorScreenPos();
            const float rw = ImGui::GetContentRegionAvail().x;
            const float rh = ImGui::GetTextLineHeight() + 12.0f;
            ImGui::Dummy(ImVec2(rw, rh));
            const float inner = rw - 16.0f;
            ImDrawList* dl = ImGui::GetWindowDrawList();
            dl->PushClipRect(ImVec2(rp.x + 8, rp.y), ImVec2(rp.x + 8 + inner, rp.y + rh), true);
            dl->AddText(ImVec2(rp.x + 8 - MarqueeShift(ImGui::CalcTextSize(row).x - inner, i), rp.y + 6),
                        i == playing ? col_playing : col, row);
            dl->PopClipRect();
        }
        ImGui::EndChild();
        Hint(L("The game plays these itself - turn songs on or off in the game's Sound Options. Playback controls and the EQ on this page work with My Music.",
               "Game memutar lagu-lagu ini sendiri - nyala/matikan lagu di Sound Options game. Kontrol putar dan EQ di halaman ini berlaku untuk Musik Saya.",
               "El juego las reproduce por su cuenta: activa o desactiva canciones en sus Opciones de sonido. Los controles y el ecualizador de esta página funcionan con Mi música.",
               "O jogo toca essas músicas por conta própria - ligue ou desligue músicas nas Opções de som do jogo. Os controles e o EQ desta página funcionam com Minha música."));
        return;
    }
    std::vector<mymusic::TrackInfo> tracks = mymusic::Tracks();
    if (tracks.empty()) {
        ImGui::TextDisabled("%s", mymusic::Summary().c_str());
        Hint(L("Put songs (mp3, m4a, ogg, opus, flac, wav) in THPS4/Music.", "Taruh lagu (mp3, m4a, ogg, opus, flac, wav) di THPS4/Music.", "Pon canciones (mp3, m4a, ogg, opus, flac, wav) en THPS4/Music.", "Coloque músicas (mp3, m4a, ogg, opus, flac, wav) em THPS4/Music."));
        return;
    }
    const int cur = mymusic::CurrentIndex();
    const bool paused = mymusic::Paused();
    Caption(L("NOW PLAYING", "SEDANG DIPUTAR", "REPRODUCIENDO", "TOCANDO AGORA"));
    ImGui::BeginChild("##nowplaying", ImVec2(0, 168), true);
    if (cur >= 0) {
        // the playing song's name on a line of its own that scrolls
        // when the name is longer than the card (section 187)
        char np[512];
        std::snprintf(np, sizeof(np), "%s %s", paused ? L("(paused)", "(jeda)", "(en pausa)", "(pausado)") : ">>",
                      tracks[size_t(cur)].label.c_str());
        MarqueeLine(np, IM_COL32(255, 200, 0, 255), 7);
        ImGui::TextDisabled(L("Track %d of %d", "Lagu %d dari %d", "Tema %d de %d", "Faixa %d de %d"), cur + 1, int(tracks.size()));
        // the running clock every player shows (section 170): what has
        // been heard of the song, the song's whole length, and a bar
        // that fills between them
        const double pos_s = mymusic::PositionSeconds();
        const double dur_s = mymusic::DurationSeconds();
        char pt[24], dt[24];
        FormatClock(pt, sizeof(pt), pos_s);
        if (dur_s > 0)
            FormatClock(dt, sizeof(dt), dur_s);
        else
            std::snprintf(dt, sizeof(dt), "--:--");
        ImGui::Text("%s / %s", pt, dt);
        if (dur_s > 0) {
            ImGui::PushStyleColor(ImGuiCol_PlotHistogram, ImVec4(1.0f, 0.784f, 0.0f, 1.0f));
            ImGui::ProgressBar(float(pos_s / dur_s), ImVec2(-1, 16), "");
            ImGui::PopStyleColor();
        }
    } else {
        ImGui::TextDisabled("%s", L("Starting...", "Memulai...", "Iniciando...", "Iniciando..."));
    }
    ImGui::EndChild();
    // one row of icons: previous, play/pause, next, then the play
    // order - in-order and shuffle, the chosen one in yellow. The
    // buttons keep a fixed, modest size and the row is centred
    // (section 185, Connor: section 179's grow-to-fill made them
    // far too big, and the spread-apart row before it looked
    // empty - a plain centred row of 56-unit buttons is the
    // settled shape).
    const bool shuffle_now = o.music_shuffle != 0;
    const float avail = ImGui::GetContentRegionAvail().x;
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    const float btn = 56.0f;
    const float row_w = 5.0f * btn + 4.0f * spacing;
    if (row_w < avail) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (avail - row_w) * 0.5f);
    if (IconButton("##tp_prev", Glyph::Prev, false, btn)) mymusic::Prev();
    ImGui::SameLine();
    if (IconButton("##tp_play", paused ? Glyph::Play : Glyph::Pause, false, btn)) mymusic::SetPaused(!paused);
    ImGui::SameLine();
    if (IconButton("##tp_next", Glyph::Next, false, btn)) mymusic::Next();
    ImGui::SameLine();
    if (IconButton("##ord_seq", Glyph::Order, !shuffle_now, btn)) o.music_shuffle = 0;
    ImGui::SameLine();
    if (IconButton("##ord_shf", Glyph::Shuffle, shuffle_now, btn)) o.music_shuffle = 1;
    // the playlist right under the transport (section 177): it used
    // to sit below the equalizer, which left the first screen of
    // this page half empty - the songs are what the page is for
    ImGui::Spacing();
    ImGui::TextColored(ImVec4(1.0f, 0.784f, 0.0f, 1.0f), "%s",
                       L("PLAYLIST - MY MUSIC", "DAFTAR PUTAR - MUSIK SAYA", "LISTA - MI MÚSICA", "PLAYLIST - MINHA MÚSICA"));
    ImGui::Separator();
    const float list_h = std::min(360.0f, 20.0f + float(tracks.size()) * 46.0f);
    ImGui::BeginChild("##mymusic_tracks", ImVec2(0, list_h), true);
    // the child does not inherit the panel's font scale, which left
    // the song names a size below everything else on the page
    // (section 185, Connor) - set it explicitly
    ImGui::SetWindowFontScale(1.65f);
    { static DragScrollState my_list_drag; DragScrollWindow(my_list_drag); }
    for (int i = 0; i < int(tracks.size()); i++) {
        char row[512];
        std::snprintf(row, sizeof(row), "%02d  %s", i + 1, tracks[size_t(i)].label.c_str());
        // a plain selectable strip with the name drawn over it, so
        // a name longer than the list scrolls itself instead of
        // being cut off at the edge (section 187)
        ImGui::PushID(i);
        const ImVec2 rp = ImGui::GetCursorScreenPos();
        const float rw = ImGui::GetContentRegionAvail().x;
        const float rh = ImGui::GetTextLineHeight() + 12.0f;
        if (ImGui::Selectable("##track", i == cur, 0, ImVec2(rw, rh))) mymusic::PlayIndex(i);
        ImU32 col = ImColor(ImGui::GetStyle().Colors[ImGuiCol_Text]);
        if (i == cur) col = IM_COL32(255, 200, 0, 255);
        const float inner = rw - 16.0f;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->PushClipRect(ImVec2(rp.x + 8, rp.y), ImVec2(rp.x + 8 + inner, rp.y + rh), true);
        dl->AddText(ImVec2(rp.x + 8 - MarqueeShift(ImGui::CalcTextSize(row).x - inner, i), rp.y + 6), col,
                    row);
        dl->PopClipRect();
        ImGui::PopID();
    }
    ImGui::EndChild();
    // the equalizer (sections 156, 170): five upright faders,
    // -12..+12 dB per band, stored as dB + 12 in the options.
    Caption(L("EQUALIZER", "EQUALIZER", "ECUALIZADOR", "EQUALIZADOR"));
    {
        uint32_t* band[5] = {&o.music_eq0, &o.music_eq1, &o.music_eq2, &o.music_eq3, &o.music_eq4};
        // presets: one tap sets all five bands; the faders below stay
        // free for a mix of the player's own afterwards
        struct Preset {
            const char* label;
            int db[5];
        };
        const Preset presets[] = {
            {L("Flat", "Rata", "Plano", "Plano"), {0, 0, 0, 0, 0}},
            {L("Bass", "Bass", "Graves", "Graves"), {8, 5, 1, 0, 0}},
            {L("Treble", "Treble", "Agudos", "Agudos"), {0, 0, 1, 5, 8}},
            {L("Rock", "Rock", "Rock", "Rock"), {6, 3, -1, 3, 6}},
            {L("Pop", "Pop", "Pop", "Pop"), {-2, 2, 4, 2, -1}},
            {L("Jazz", "Jazz", "Jazz", "Jazz"), {4, 2, 1, 2, 4}},
            {L("Dance", "Dansa", "Dance", "Dance"), {7, 4, 0, 2, 3}},
            {L("Vocal", "Vokal", "Vocal", "Vocal"), {-3, 1, 5, 4, 1}},
        };
        // the preset the bands currently spell out, if any: it wears the
        // hazard yellow like every other active choice on this page; a
        // mix set by hand matches none of them and none lights up
        int active = -1;
        for (int i = 0; i < 8; i++) {
            bool same = true;
            for (int b = 0; b < 5; b++) same = same && int(*band[b]) - 12 == presets[i].db[b];
            if (same) active = i;
        }
        const float pw = (ImGui::GetContentRegionAvail().x - 3 * ImGui::GetStyle().ItemSpacing.x) / 4.0f;
        for (int i = 0; i < 8; i++) {
            if (i % 4) ImGui::SameLine();
            if (i == active) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(1.0f, 0.784f, 0.0f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1.0f, 0.85f, 0.25f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.90f, 0.70f, 0.0f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.0f, 0.0f, 0.0f, 1.0f));
            }
            if (ImGui::Button(presets[i].label, ImVec2(pw, 58)))
                for (int b = 0; b < 5; b++) *band[b] = uint32_t(presets[i].db[b] + 12);
            if (i == active) ImGui::PopStyleColor(4);
        }
        // the five faders upright and side by side, like a real
        // equalizer (section 170): the gain over each fader, the band's
        // frequency under it
        const char* names[5] = {"60 Hz", "250 Hz", "1 kHz", "4 kHz", "12 kHz"};
        const float colw = ImGui::GetContentRegionAvail().x / 5.0f;
        ImGui::Dummy(ImVec2(0, 10));
        for (int b = 0; b < 5; b++) {
            int db = int(*band[b]) - 12;
            ImGui::BeginGroup();
            const float gx = ImGui::GetCursorPosX();
            char dbtxt[16];
            std::snprintf(dbtxt, sizeof(dbtxt), "%+d dB", db);
            ImGui::SetCursorPosX(gx + (colw - ImGui::CalcTextSize(dbtxt).x) * 0.5f);
            ImGui::Text("%s", dbtxt);
            ImGui::SetCursorPosX(gx + (colw - 76.0f) * 0.5f);
            ImGui::PushID(b);
            if (TouchSlider("##fader", ImVec2(76, 220), &db, -12, 12, true)) *band[b] = uint32_t(db + 12);
            ImGui::PopID();
            ImGui::SetCursorPosX(gx + (colw - ImGui::CalcTextSize(names[b]).x) * 0.5f);
            ImGui::TextDisabled("%s", names[b]);
            ImGui::EndGroup();
            if (b < 4) ImGui::SameLine();
        }
    }
}

// The game's own cheats, all of them (section 83): each switch flips the
// same global flag the game's built-in Cheats menu flips - no codes, and
// flipping one unlocks the whole list in the game's menu too. The states
// are the game's live ones, mirrored every frame, so changes made in the
// game's own menu show up here as well.
void PageCheats(Options& o) {
    Caption(L("CHEATS", "CHEAT", "TRUCOS", "TRUQUES"));
    if (!cheats::Ready()) {
        ImGui::TextDisabled("%s", L("Waiting for the game...", "Menunggu game...", "Esperando al juego...", "Esperando o jogo..."));
        return;
    }
    const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
    if (ImGui::Button(L("All on", "Semua nyala", "Todo activado", "Tudo ligado"), ImVec2(half, 58))) cheats::SetAll(true);
    ImGui::SameLine();
    if (ImGui::Button(L("All off", "Semua mati", "Todo desactivado", "Tudo desligado"), ImVec2(half, 58))) cheats::SetAll(false);
    for (int i = 0; i < cheats::kCount; i++) {
        bool on = cheats::Current(i);
        if (ImGui::Checkbox(cheats::Name(i), &on)) cheats::Set(i, on);
    }
    ImGui::Checkbox(L("Infinite cash", "Cash tak terbatas", "Dinero infinito", "Grana infinita"), &o.inf_cash);
    ImGui::Checkbox(L("Full Pro Points", "Pro Points penuh", "Puntos Pro completos", "Pontos Pro completos"), &o.inf_pro_points);
    Hint(L("Model cheats apply to the skater right away.", "Cheat model langsung diterapkan ke skater.", "Los trucos de modelo se aplican al skater al instante.", "As trapaças de modelo se aplicam ao skater na hora."));
    Caption(L("ONE-TAP EXTRAS", "BONUS SEKALI KETUK", "EXTRAS DE UN TOQUE", "EXTRAS DE UM TOQUE"));
    if (ImGui::Button(L("Unlock all movies", "Buka semua film", "Desbloquear los vídeos", "Desbloquear os vídeos"), ImVec2(-1, 58)))
        cheats::QueueExtra(cheats::kExtraMovies);
    if (ImGui::Button(L("Unlock secret skaters", "Buka skater rahasia", "Desbloquear skaters secretos", "Desbloquear skaters secretos"), ImVec2(-1, 58)))
        cheats::QueueExtra(cheats::kExtraSkaters);
    if (ImGui::Button(L("Unlock all levels", "Buka semua level", "Desbloquear los niveles", "Desbloquear as fases"), ImVec2(-1, 58)))
        cheats::QueueExtra(cheats::kExtraLevels);
    if (ImGui::Button(L("Give 50 stat points", "Beri 50 poin stat", "Dar 50 puntos de stat", "Dar 50 pontos de stat"), ImVec2(-1, 58)))
        cheats::QueueExtra(cheats::kExtraStatPoints);
    if (ImGui::Button(L("UNLOCK EVERYTHING", "BUKA SEMUANYA", "DESBLOQUEAR TODO", "DESBLOQUEAR TUDO"), ImVec2(-1, 58)))
        cheats::QueueExtra(cheats::kExtraAll);
}

void PageAbout() {
    // the About page wears grey, by request: quiet text, a quiet button
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.82f, 0.82f, 0.84f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.23f, 0.23f, 0.25f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.31f, 0.31f, 0.34f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.38f, 0.38f, 0.41f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Separator, ImVec4(0.45f, 0.45f, 0.48f, 0.6f));
    ImGui::Spacing();
    ImGui::Text("Tony Hawk's Pro Skater 4 - Android Port");
    ImGui::Separator();
    ImGui::Spacing();
    ImGui::Text("Port by UNKNUW");
    ImGui::Spacing();
    if (ImGui::Button("GitHub - UnknuwProjects", ImVec2(-1, 58)))
        SDL_OpenURL("https://github.com/UnknuwProjects");
    ImGui::Spacing();
    ImGui::TextDisabled("%s", L("Support the port:", "Dukung port ini:", "Apoya el port:", "Apoie o port:"));
    if (ImGui::Button("Sociabuzz - sociabuzz.com/unknuw/tribe", ImVec2(-1, 58)))
        SDL_OpenURL("https://sociabuzz.com/unknuw/tribe");
    ImGui::Spacing();
    if (ImGui::Button("Saweria - saweria.co/Unknuw", ImVec2(-1, 58)))
        SDL_OpenURL("https://saweria.co/Unknuw");
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Text("%s", L("Mods", "Mod", "Mods", "Mods"));
    ImGui::Checkbox(L("Enable mods", "Aktifkan mod", "Activar mods", "Ativar mods"), &game::Opt().enable_mods);
    ImGui::TextDisabled("%s", app::ModsSummary().c_str());
    ImGui::TextDisabled("%s", L("Mods replace game files at boot. Restart to apply.", "Mod menggantikan file game saat boot. Mulai ulang untuk menerapkan.", "Los mods reemplazan archivos del juego al iniciar. Reinicia para aplicar.", "Os mods substituem arquivos do jogo ao iniciar. Reinicie para aplicar."));
    ImGui::Checkbox(L("Dump textures as PNG", "Dump tekstur sebagai PNG", "Volcar texturas como PNG", "Exportar texturas como PNG"), &game::Opt().dump_textures);
    ImGui::TextDisabled("%s", app::TextureModSummary().c_str());
    ImGui::Spacing();
    ImGui::TextDisabled("%s", L("Built on XboxXBE-Recomp. Not affiliated with Activision.", "Dibangun di atas XboxXBE-Recomp. Tidak berafiliasi dengan Activision.", "Hecho sobre XboxXBE-Recomp. Sin afiliación con Activision.", "Feito sobre o XboxXBE-Recomp. Sem afiliação com a Activision."));
    ImGui::Spacing();
    ImGui::PopStyleColor(5);
}

// the panel: one page per menu, in the game's own colours - near-black glass and
// hazard yellow - big enough to read and to land a thumb on, with a fat scrollbar.
// The style is pushed only around the panel; the gear and the meter keep their own.
void Panel() {
    PollCapture();  // a binding capture may be listening, whichever page is up
    static int page = 0;
    // a controller drives the panel too: L1/R1 walk the pages, the right stick
    // scrolls the page, B closes - polled here like the capture, edges only,
    // and never while a capture or a popup owns the pad. Esc closes for keys.
    static bool prev_shl = false, prev_shr = false, prev_east = false;
    static float stick_scroll = 0;
    {
        bool shl = false, shr = false, east = false;
        float rsy = 0;
        if (controls::CaptureAction() < 0) {
            int count = 0;
            SDL_JoystickID* ids = SDL_GetGamepads(&count);
            for (int i = 0; i < count; i++) {
                SDL_Gamepad* gp = SDL_OpenGamepad(ids[i]);
                if (!gp) continue;
                shl |= SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
                shr |= SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
                east |= SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_EAST);
                float y = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHTY) / 32767.0f;
                if (std::abs(y) > std::abs(rsy)) rsy = y;
            }
            SDL_free(ids);
            if (!ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId)) {
                if (shl && !prev_shl) page = (page + 7) % 8;
                if (shr && !prev_shr) page = (page + 1) % 8;
                if (east && !prev_east) g_open = false;
            }
            if (ImGui::IsKeyPressed(ImGuiKey_Escape)) g_open = false;
        }
        prev_shl = shl;
        prev_shr = shr;
        prev_east = east;
        if (std::abs(rsy) > 0.35f) stick_scroll += rsy * 1000.0f * ImGui::GetIO().DeltaTime;
    }
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    constexpr ImVec4 kYellow(1.0f, 0.784f, 0.0f, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.96f, 0.96f, 0.97f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_TextDisabled, ImVec4(0.58f, 0.60f, 0.64f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.045f, 0.045f, 0.055f, 0.97f));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.06f, 0.06f, 0.07f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.07f, 0.07f, 0.085f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 0.784f, 0.0f, 0.35f));
    ImGui::PushStyleColor(ImGuiCol_TitleBg, ImVec4(0.07f, 0.07f, 0.08f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_TitleBgActive, ImVec4(0.10f, 0.10f, 0.11f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.13f, 0.13f, 0.15f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.22f, 0.19f, 0.05f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.30f, 0.25f, 0.0f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_CheckMark, kYellow);
    ImGui::PushStyleColor(ImGuiCol_SliderGrab, kYellow);
    ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, ImVec4(1.0f, 0.88f, 0.35f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.13f, 0.13f, 0.15f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.24f, 0.20f, 0.04f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.32f, 0.26f, 0.0f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(0.20f, 0.17f, 0.03f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(0.30f, 0.25f, 0.0f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImVec4(0.38f, 0.31f, 0.0f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0.08f, 0.08f, 0.09f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, ImVec4(0.35f, 0.28f, 0.0f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, ImVec4(0.55f, 0.44f, 0.0f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, kYellow);
    ImGui::PushStyleColor(ImGuiCol_Separator, ImVec4(1.0f, 0.784f, 0.0f, 0.28f));
    ImGui::PushStyleColor(ImGuiCol_NavHighlight, ImVec4(1.0f, 0.784f, 0.0f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 12.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 8.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarRounding, 10.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_GrabRounding, 6.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18, 16));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(16, 13));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(12, 12));
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 24.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_GrabMinSize, 26.0f);
    ImGui::SetNextWindowPos(ImVec2(size.x / 2, size.y / 2), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(1080.0f, size.x * 0.94f), size.y * 0.92f), ImGuiCond_Always);
    if (ImGui::Begin(L("THPS4 Settings", "Pengaturan THPS4", "Ajustes THPS4", "Ajustes THPS4"), &g_open,
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar)) {
        ImGui::SetWindowFontScale(1.65f);
        bool seed_focus = false;
        if (g_just_opened) {
            ImGui::SetWindowFocus();
            g_just_opened = false;
            seed_focus = true;
        }
        app::Settings& s = app::Get();
        Options& o = Opt();
        float side_w = std::clamp(size.x * 0.23f, 190.0f, 300.0f);
        // Both panes are plain children (section 172): the NavFlattened
        // experiment (section 122) still left the gamepad's focus stuck
        // in the tab column on most pages, so the panes go back to
        // stock nav scopes, whose directional moves cross child
        // windows by geometry.
        ImGui::BeginChild("##pages", ImVec2(side_w, -220), 0);
        static const char* kPages[] = {"Graphics", "Controls", "Mapping", "Touch", "Music", "Cheats", "About"};
        static const char* kPagesId[] = {"Grafis", "Kontrol", "Pemetaan", "Sentuh", "Musik", "Cheat", "Tentang"};
        static const char* kPagesEs[] = {"Gráficos", "Controles", "Mapeo", "Táctil", "Música", "Trucos", "Acerca de"};
        static const char* kPagesPt[] = {"Gráficos", "Controles", "Mapeamento", "Toque", "Música", "Truques", "Sobre"};
        const char* const* pages = PickLang(kPages, kPagesId, kPagesEs, kPagesPt);
        for (int i = 0; i < 7; i++) {
            bool selected = i == page;
            if (selected) {
                ImGui::PushStyleColor(ImGuiCol_Button, kYellow);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1.0f, 0.85f, 0.25f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.90f, 0.70f, 0.0f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.0f, 0.0f, 0.0f, 1.0f));
            }
            bool hit = ImGui::Button(pages[i], ImVec2(-1, 62));
            if (seed_focus && i == page) {
                // land the controller's focus on a known item: without a
                // seed, ImGui's nav init can leave the panel with no focus
                // at all - the pad then switches pages (this panel's own
                // polling) but selects nothing (section 49 device report)
                ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
                seed_focus = false;
            }
            if (hit) page = i;
            if (selected) ImGui::PopStyleColor(4);
        }
        ImGui::EndChild();
        ImGui::SameLine();
        // the page's scrollbar gets a thumb-wide strip (section
        // 259, Connor's ask): the size is captured by the window
        // at Begin, so the push only wraps the BeginChild and the
        // Music track lists inside keep the panel's 24
        ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 44.0f);
        ImGui::BeginChild("##page", ImVec2(0, -220), 0,
                          ImGuiWindowFlags_AlwaysVerticalScrollbar);
        ImGui::PopStyleVar();
        // scrolling without the scrollbar: a mostly-vertical touch
        // drag anywhere on the page scrolls it - DragScrollWindow
        // above carries the mechanics, and the Music page's nested
        // track lists run the same helper on themselves (section
        // 254: a drag that starts on a track list's text used to
        // land on a window with no drag handling at all, so the
        // list could not be scrolled from its own text).
        // The mouse wheel works as always; a controller's right
        // stick arrives as stick_scroll from the top.
        {
            static DragScrollState page_drag;
            DragScrollWindow(page_drag);
            if (stick_scroll != 0) {
                ImGui::SetScrollY(ImGui::GetScrollY() + stick_scroll);
                stick_scroll = 0;
            }
        }
        ImGui::PushTextWrapPos(0.0f);
        switch (page) {
            case 0: PageGraphics(s, o); break;
            case 1: PageControls(o); break;
            case 2: PageMapping(); break;
            case 3: PageTouch(o); break;
            case 4: PageMusic(o); break;
            case 5: PageCheats(o); break;
            default: PageAbout(); break;
        }
        ImGui::PopTextWrapPos();
        ImGui::EndChild();
        // pad focus tracing (section 172): while the gamepad is the
        // last device used, log where its focus actually sits whenever
        // it changes - the tab column and the page are separate child
        // windows and the crossing between them is what the device
        // reports blame.
        if (ui::LastDevice() == 1) {
            static ImGuiID nav_seen = 0;
            ImGuiContext* g = ImGui::GetCurrentContext();
            if (g->NavId != nav_seen) {
                nav_seen = g->NavId;
                LOGI("menu: pad focus %08X in %s", nav_seen,
                     g->NavWindow ? g->NavWindow->Name : "?");
            }
        }
        ImGui::Separator();
        ImGui::PushTextWrapPos(0.0f);
        if (ImGui::GetTime() < g_saved_flash) {
            ImGui::TextColored(kYellow, "%s", L("Saved.", "Tersimpan.", "Guardado.", "Salvo."));
        }
        // each device gets its own hint, and only its own
        switch (ui::LastDevice()) {
            case 1:
                ImGui::TextDisabled("%s", L("D-Pad/stick: move - A: choose - L1/R1: page - B: close", "D-Pad/stik: gerak - A: pilih - L1/R1: halaman - B: tutup", "D-Pad/stick: mover - A: elegir - L1/R1: página - B: cerrar", "D-Pad/stick: mover - A: escolher - L1/R1: página - B: fechar"));
                break;
            case 2:
                ImGui::TextDisabled("%s", L("Arrows + Enter: navigate - Esc: close", "Panah + Enter: navigasi - Esc: tutup", "Flechas + Enter: navegar - Esc: cerrar", "Setas + Enter: navegar - Esc: fechar"));
                break;
            default:
                ImGui::TextDisabled("%s", L("Tap to choose, drag to scroll.", "Ketuk untuk memilih, seret untuk menggulir.", "Toca para elegir, arrastra para desplazar.", "Toque para escolher, arraste para rolar."));
                break;
        }
        ImGui::PopTextWrapPos();
        ImGui::PushStyleColor(ImGuiCol_Button, kYellow);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1.0f, 0.85f, 0.25f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.90f, 0.70f, 0.0f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.0f, 0.0f, 0.0f, 1.0f));
        if (ImGui::Button(L("Save", "Simpan", "Guardar", "Salvar"), ImVec2(200, 64))) {
            app::Save();  // the explicit save: the settings land now, panel stays up
            g_saved_flash = ImGui::GetTime() + 2.0;
        }
        ImGui::SameLine();
        if (ImGui::Button(L("Default", "Bawaan", "Por defecto", "Padrão"), ImVec2(200, 64))) {
            // the port's factory state, saved at once. The launcher's own lists
            // (mod order, switched-off packs and tracks) are the launcher's to
            // keep, not the panel's to wipe, so they ride through the reset.
            game::Options& o = game::Opt();
            const std::string mo = o.mods_order, md = o.mods_disabled, mu = o.music_disabled;
            o = game::Options{};
            o.mods_order = mo;
            o.mods_disabled = md;
            o.music_disabled = mu;
            controls::Prof() = controls::DefaultProfile();
            app::Settings& s = app::Get();
            s.render_percent = 100;
            s.fps_cap = 60;
            s.vsync = true;
            s.aniso = 0;
            s.join_ip.clear();
            app::Save();
            g_saved_flash = ImGui::GetTime() + 2.0;
        }
        ImGui::SameLine();
        if (ImGui::Button(L("Close", "Tutup", "Cerrar", "Fechar"), ImVec2(200, 64))) g_open = false;
        ImGui::PopStyleColor(4);
    }
    ImGui::End();
    ImGui::PopStyleColor(26);
    ImGui::PopStyleVar(11);
}

}  // namespace

bool PanelOpen() { return g_open; }

void MenuUi(double fps) {
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    if (size.x <= 0 || size.y <= 0) return;
    if (Opt().panel_toggle) {  // L3+R3 on a controller asked for the panel to flip
        Opt().panel_toggle = false;
        g_open = !g_open;
    }
    if (GearButton(size)) g_open = !g_open;
    if (Opt().show_fps) Overlay(fps);
    bool was_open = Opt().panel_open;
    if (g_open && !was_open) g_just_opened = true;
    if (g_open) Panel();
    Opt().panel_open = g_open;
    if (was_open && !g_open) {
        controls::CaptureAction() = -1;  // a capture left pending would mute
                                         // the gamepad navigation feed for good
        app::Save();  // closing the panel writes the settings file
    }
}

}  // namespace game
