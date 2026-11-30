// The landing end of the activity's readings (src/common/stats.h): MainActivity's
// stats thread calls in through JNI every couple of seconds while the game is in
// front, and the overlay reads the latest values back. Written by the UI thread,
// read by the render thread - plain floats and ints under a lock are plenty.
#include "common/stats.h"

#include <jni.h>

#include <atomic>
#include <mutex>

#include "core/log.h"

namespace game {

DeviceStats g_stats;
std::mutex g_lock;

const DeviceStats& Stats() {
    static DeviceStats snapshot;
    std::lock_guard lock(g_lock);
    snapshot = g_stats;
    return snapshot;
}

}  // namespace game

extern "C" JNIEXPORT void JNICALL
Java_com_unknuw_thps4_unofficial_MainActivity_nativeSetStats(JNIEnv*, jobject, jfloat cpu_temp, jfloat bat_temp,
                                                             jint cpu_load, jint ram_pct, jint bat_level,
                                                             jfloat gpu_temp, jint gpu_load) {
    std::lock_guard lock(game::g_lock);
    game::g_stats.cpu_temp = cpu_temp;
    game::g_stats.battery_temp = bat_temp;
    game::g_stats.cpu_load = cpu_load;
    game::g_stats.ram_pct = ram_pct;
    game::g_stats.battery = bat_level;
    game::g_stats.gpu_temp = gpu_temp;
    game::g_stats.gpu_load = gpu_load;
}

extern "C" JNIEXPORT void JNICALL
Java_com_unknuw_thps4_unofficial_MainActivity_nativeLogStats(JNIEnv* env, jobject, jstring line) {
    // the activity sends the probe on its first three cycles, and the
    // first can land before the log is up (logx::Init runs after SDL_Init
    // in native main) — a write before then only reaches stderr, so the
    // once-only latch is set only by a copy sent once the file is open;
    // an early cycle is skipped outright and the next one gets its chance
    static std::atomic<bool> printed{false};
    if (printed.load()) return;
    if (!logx::Ready()) return;
    const char* s = line ? env->GetStringUTFChars(line, nullptr) : nullptr;
    if (s) {
        LOGI("stats: %s", s);
        env->ReleaseStringUTFChars(line, s);
        printed.store(true);
    }
}
