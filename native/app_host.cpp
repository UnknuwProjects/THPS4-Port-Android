// The app layer the SDK runtime expects from the host (sdk/runtime/app/app.h), Android side.
// The Windows app layer (settings window, splash, relaunch handover) does not exist here: the
// settings live in a toml file the in-game panel edits (src/common/menu.cpp), there is no
// splash and no second instance to hand over to.
// What is real: the output mode is the phone's display, widescreen follows it, and Pace holds
// the frame rate cap for the game's thread.
#include <SDL3/SDL.h>
#include <SDL3/SDL_system.h>
#include <jni.h>
#include <sys/system_properties.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <thread>

#include <toml++/toml.hpp>

#include "app/app.h"
#include "build_info.h"
#include "common/menu.h"
#include "host.h"
#include "common/options.h"
#include "core/log.h"
#include "image_symbols.h"

namespace app {

Settings& Get() {
    static Settings s;
    return s;
}

// the app's own external folder (Android/data/<package>/files): SDL keeps the path
std::filesystem::path ExeDir() {
    static const std::filesystem::path dir = [] {
        const char* p = SDL_GetAndroidExternalStoragePath();
        return p ? std::filesystem::path(p) : std::filesystem::path();
    }();
    return dir;
}

// hand the sensor-landscape choice to the activity, which owns the window's
// orientation: on, the game follows the phone between the two landscape sides; off,
// it sits in the one fixed landscape. Called when the settings land and whenever
// they are saved (the panel closing), which is when a toggle takes hold.
void PushOrientation() {
    // Section 92: app::Save() calls this on every save, and the bridge's
    // PortSetSetting saves per change - two presses in a row meant two
    // JNI orientation pushes inside a second, from inside the guest's
    // script execution, and the device logs end right after the second
    // one. Only push when the value actually changed (the first push
    // after boot always goes through).
    static bool s_pushed = false;
    static bool s_last = false;
    const bool on = game::Opt().sensor_landscape;
    if (s_pushed && s_last == on) return;
    s_pushed = true;
    s_last = on;
    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    jobject activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (!env || !activity) return;
    jclass cls = env->GetObjectClass(activity);
    if (!cls) return;
    if (jmethodID mid = env->GetMethodID(cls, "applySensorLandscape", "(Z)V"))
        env->CallVoidMethod(activity, mid, on ? JNI_TRUE : JNI_FALSE);
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cls);
}

// the settings file (settings.toml in the app's folder): the app's own fields plus the
// game's, through the kGame.options table. Read once before the window opens, written
// when the settings panel closes.
void Load() {
    std::filesystem::path path = ExeDir() / kGame.settings;
    toml::table t;
    try {
        t = toml::parse_file(path.string());
    } catch (const toml::parse_error&) {
        LOGI("settings: defaults (no readable settings file)");
        PushOrientation();
        return;
    }
    Settings& s = Get();
    if (auto v = t["render_percent"].value<int64_t>()) s.render_percent = uint32_t(*v);
    if (auto v = t["fps_cap"].value<int64_t>()) s.fps_cap = uint32_t(*v);
    if (auto v = t["vsync"].value<bool>()) s.vsync = *v;
    if (auto v = t["aniso"].value<int64_t>()) s.aniso = uint32_t(*v);
    if (auto v = t["join_ip"].value<std::string>()) s.join_ip = *v;
    if (auto v = t["relay_addr"].value<std::string>()) s.relay_addr = *v;
    if (auto v = t["online_lan"].value<bool>()) s.online_lan = *v;
    if (auto v = t["room_name"].value<std::string>()) s.room_name = *v;
    for (const Option& o : kGame.options) {
        if (o.flag) {
            if (auto v = t[o.key].value<bool>()) *o.flag = *v;
        } else if (o.value) {
            if (auto v = t[o.key].value<int64_t>()) *o.value = uint32_t(*v);
        }
    }
    if (kGame.load) kGame.load(&t);
    LOGI("settings: loaded %s", path.string().c_str());
    PushOrientation();
}

void Save() {
    toml::table t;
    const Settings& s = Get();
    t.insert("render_percent", int64_t(s.render_percent));
    t.insert("fps_cap", int64_t(s.fps_cap));
    t.insert("vsync", s.vsync);
    t.insert("aniso", int64_t(s.aniso));
    t.insert("join_ip", s.join_ip);
    t.insert("relay_addr", s.relay_addr);
    t.insert("online_lan", s.online_lan);
    t.insert("room_name", s.room_name);
    for (const Option& o : kGame.options) {
        if (o.flag)
            t.insert(o.key, *o.flag);
        else if (o.value)
            t.insert(o.key, int64_t(*o.value));
    }
    if (kGame.save) kGame.save(&t);
    std::filesystem::path path = ExeDir() / kGame.settings;
    std::ofstream out(path);
    if (out) {
        out << t;
        LOGI("settings: saved %s", path.string().c_str());
    }
    PushOrientation();
}

namespace {

std::string Property(const char* name) {
    char v[PROP_VALUE_MAX] = {};
    __system_property_get(name, v);
    return v;
}

}  // namespace

void LogSystem() {
    LOGR("%ls (%s), build %s (%s)", kGame.title, IMAGE_XBE, BUILD_VERSION, BUILD_COMMIT);
    LOGR("Port by UNKNUW - github.com/UnknuwProjects");
    LOGR("device: %s %s, Android %s (API %s)", Property("ro.product.manufacturer").c_str(),
         Property("ro.product.model").c_str(), Property("ro.build.version.release").c_str(),
         Property("ro.build.version.sdk").c_str());
}

Mode Desktop() {
    const SDL_DisplayMode* m = SDL_GetDesktopDisplayMode(SDL_GetPrimaryDisplay());
    if (!m) return {0, 0};
    return {uint32_t(m->w), uint32_t(m->h)};
}

Mode Output() {
    // the window is the screen: the output is the display's own mode
    return Desktop();
}

bool Widescreen() {
    // A fixed 4:3 frame means a 4:3 TV: reporting widescreen there makes the game
    // render an anamorphic 16:9 picture that the 4:3 letterbox then squeezes thin.
    if (game::Opt().aspect_ratio == 133) return false;
    if (game::Opt().aspect_ratio == 177 || game::Opt().aspect_ratio == 178) return true;
    // 3:2 or wider and the console reports a widescreen TV (app.h); the host runs landscape, so
    // the long edge is the width. Without a display answer yet, a phone in landscape is wide.
    Mode o = Output();
    if (!o.width || !o.height) return true;
    uint32_t w = o.width > o.height ? o.width : o.height;
    uint32_t h = o.width > o.height ? o.height : o.width;
    return w * 2 >= h * 3;
}

// dynamic resolution (section 222): while the option is on, Pace
// walks this effective percent between 50 and the player's own
// render percent, judged on the frames' real work time - down in
// 5-point steps when the work crowds the frame budget, back up
// when there is clear headroom. 0 = not engaged.
std::atomic<uint32_t> g_dyn_percent{0};

// how much bigger (or smaller) than the guest's frame the renderer draws it: the output's
// height at the render percent, SSAA doubling it for the presenter to average back down
float RenderScale(uint32_t guest_height) {
    uint32_t percent = Get().render_percent;
    if (game::Opt().dyn_res) {
        const uint32_t eff = g_dyn_percent.load();
        if (eff && eff < percent) percent = eff;
    }
    float h = Output().height * (percent / 100.0f);
    if (game::Opt().anti_aliasing == game::kAaSsaa) h *= 2.0f;
    return guest_height ? std::max(h / guest_height, 0.1f) : 1.0f;
}

int Instance() { return 0; }  // a second copy for system-link tests is a PC concept

// no splash beside the exe and no relaunch handover on Android
void SplashFirstFrame() {}
bool HandingOver() { return false; }
void FinishHandover() {}

std::recursive_mutex& UiLock() {
    static std::recursive_mutex m;
    return m;
}

// the display's refresh rate, 0 when unreadable; re-read every
// few seconds so a display change is picked up without asking
// SDL every frame
uint32_t DisplayRefreshRate() {
    using clock = std::chrono::steady_clock;
    static uint32_t cached = 0;
    static clock::time_point last{};
    const auto now = clock::now();
    if (cached && now - last < std::chrono::seconds(5)) return cached;
    last = now;
    SDL_Window* w = host::Window();
    const SDL_DisplayMode* m =
        SDL_GetCurrentDisplayMode(w ? SDL_GetDisplayForWindow(w) : SDL_GetPrimaryDisplay());
    if (m && m->refresh_rate > 1.0f) cached = uint32_t(std::lround(m->refresh_rate));
    return cached;
}

uint32_t EffectiveFpsCap() {
    const uint32_t cap = Get().fps_cap;
    if (!cap || !game::PanelOpen()) return cap;
    // while the panel is open it steps at the present rate, and a
    // 30/60 cap over a faster display made it feel a generation
    // behind the finger even with exact tracking (section 258);
    // the sister ports present their panels at the display's
    // rate for the same reason. The player's cap returns the
    // moment the panel closes
    const uint32_t rate = DisplayRefreshRate();
    return rate > cap ? rate : cap;
}

void Pace() {
    using clock = std::chrono::steady_clock;
    static clock::time_point next = clock::now();
    // dynamic resolution (section 222): the work time of the frame
    // that just finished - from the end of the last Pace to this
    // entry, so the pacing sleep itself never counts as headroom -
    // feeds a slow average; every 45 frames the effective percent
    // steps 5 points toward holding the frame budget
    static clock::time_point work_start{};
    static double work_ema_ms = 0.0;
    static uint32_t dyn_frames = 0;
    {
        const auto entry = clock::now();
        if (work_start.time_since_epoch().count()) {
            const double ms = std::chrono::duration<double, std::milli>(entry - work_start).count();
            work_ema_ms = work_ema_ms ? work_ema_ms * 0.95 + ms * 0.05 : ms;
        }
        if (!game::Opt().dyn_res) {
            g_dyn_percent.store(0);
            dyn_frames = 0;
        } else if (++dyn_frames >= 45) {
            dyn_frames = 0;
            uint32_t target = Get().fps_cap;
            if (!target || target < 60) target = 60;
            const double period = 1000.0 / target;
            const uint32_t user = Get().render_percent;
            uint32_t eff = g_dyn_percent.load();
            if (!eff || eff > user) eff = user;
            if (work_ema_ms > period * 0.95 && eff > 50) eff = eff > 55 ? eff - 5 : 50;
            else if (work_ema_ms < period * 0.75 && eff < user) eff = std::min(eff + 5, user);
            g_dyn_percent.store(eff);
        }
    }
    // The guest's world is built for 60 updates a second (the Xbox
    // original runs at 60), so the loop is never paced below 60: a
    // lower FPS cap is a DISPLAY cap, applied in the backend's
    // Present (section 117) - pacing the loop itself at 30 made the
    // game run in slow motion.
    uint32_t cap = EffectiveFpsCap();
    if (cap && cap < 60) cap = 60;
    auto now = clock::now();
    if (!cap) {
        next = now;
        work_start = clock::now();
        return;
    }
    auto period = std::chrono::nanoseconds(1000000000ull / cap);
    next += period;
    if (next < now - period) next = now;
    while (clock::now() + std::chrono::milliseconds(2) < next) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    while (clock::now() < next) std::this_thread::yield();
    work_start = clock::now();
}

}  // namespace app
