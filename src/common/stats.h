#pragma once

// The device readings the activity measures and pushes into native every couple of
// seconds (native/stats.cpp). The readings
// belong to Android's official APIs, which answer on every phone - the battery's
// sticky broadcast, ActivityManager's memory, the thermal zones ranked by how
// CPU-like their names are, /proc/stat with the clock speeds as its fallback.
// The overlay (common/menu.cpp) reads them here. -1 means the phone would not say.
namespace game {

struct DeviceStats {
    float cpu_temp = -1;     // degrees C
    float battery_temp = -1;
    float gpu_temp = -1;     // degrees C, from the GPU's thermal zone
    int cpu_load = -1;       // the whole SoC's busy share, percent
    int gpu_load = -1;       // the GPU's busy share, percent
    int ram_pct = -1;        // the whole device's memory in use, percent
    int battery = -1;        // percent
};

const DeviceStats& Stats();

}  // namespace game
