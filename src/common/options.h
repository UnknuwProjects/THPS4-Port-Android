#pragma once
#include <cstdint>
#include <string>

// The game's own options, as the renderer reads them (native/vulkan.cpp) and the settings
// panel changes them (common/menu.cpp). Modelled on the sister ports' options.h. They are
// backed by the settings file: app::Load fills them through the kGame.options table
// (common/game_info.cpp) before the window opens, and the panel saves changes back.
namespace game {

// SSAA renders at twice the height, the presenter averages it down
inline constexpr uint32_t kAaOff = 0, kAaFxaa = 1, kAaSsaa = 2;

struct Options {
    uint32_t screen_filter = 0;  // the present's look: 0 none, 1 sharpen, 2 vivid, 3 scanlines, 4 CRT, 5 HDR
    uint32_t anti_aliasing = 0;  // kAaOff, kAaFxaa or kAaSsaa
    uint32_t aspect_ratio = 0;   // the frame's shape in hundredths (133 is 4:3), 0 the whole screen; common/aspect.h
    bool ultrawide = false;      // a frame wider than 4:3 shows more of the sides instead of stretching, common/aspect.h
    bool bloom = true;           // the glow added over the frame, native/vulkan.cpp skips it when off
    bool fog = true;             // the distance fog, native/vulkan.cpp draws without it when off
    bool dyn_res = false;        // dynamic resolution: the host steps the render scale to hold the frame rate
    bool show_fps = true;        // the FPS meter, on until the player turns it off; the port's watermark rides on it
    bool meter_fps = true;       // the meter's parts, each switchable on its own (the player's ask:
    bool meter_gpu = true;       // one bar, but FPS / GPU name / GPU info / CPU / RAM / battery
    bool meter_gpu_info = true;  // are separate checks; GPU info = load % + temperature
    bool meter_cpu = true;
    bool meter_ram = true;
    bool meter_bat = true;
    uint32_t overlay_pos = 4;    // the meter's place: 0 top left, 1 top right, 2 bottom left, 3 bottom right,
                                 // 4 top centre, 5 bottom centre
    uint32_t wm_pos = 0;         // the watermark's place along the bottom: 0 left, 1 centre, 2 right
    bool invert_stick_y = false;   // the touch stick pushes the other way (the panel's Controls section)
    bool invert_camera_x = false;  // every camera source turns the other way: the pad's camera
    bool invert_camera_y = false;  // stick, the touch drag, the mouse and the camera keys
    uint32_t pad_sens = 100;       // the analog sticks' sensitivity, percent (the pad's two
                                   // sticks and the touch stick)
    uint32_t touch_cam_sens = 100; // the touch camera drag's sensitivity, percent
    uint32_t mouse_sens = 100;     // the mouse camera's sensitivity, percent (the mouse
                                   // is the keyboard player's right stick, section 121);
                                   // an Options field, not a profile one: it depends on
                                   // the player's own mouse, not on a shared layout
    bool menu_touch = true;        // tap a menu item to choose it while a game menu is up (phase 1: observe + log)
                                   // (src/game/menutouch.cpp, section 82; experimental)
    bool dynamic_stick = true;     // the touch stick's base lands where the thumb lands; off,
                                   // it stays fixed at its home in the lower left
    bool sensor_landscape = true;  // the game follows the phone between the two landscape sides
    uint32_t language = 0;         // the game's own texts: 0 English, 1 Bahasa Indonesia
                                   // (src/common/translation.cpp, applied at boot)
    bool enable_mods = true;       // the Mods folder beside the game replaces game files
                                   // at boot (native/game_files.cpp LoadMods, docs/MODS.md)
    bool dump_textures = false;    // write every game texture to Textures/Dump as a PNG,
                                   // named by its content hash - the modder's starting
                                   // point for a replacement in Mods/Textures
    std::string mods_order;        // the launcher's mod priority: pack folder names,
                                   // '|'-separated, highest first ("<loose>" is the
                                   // Mods folder itself); empty = name order
    std::string mods_disabled;     // pack folder names the launcher switched off,
                                   // '|'-separated
    std::string music_disabled;    // custom tracks the launcher switched off:
                                   // paths relative to the Music folder ('Album/Song.wma',
                                   // loose songs by file name), '|'-separated
    uint32_t music_source = 0;     // what plays: 0 the game's own soundtrack (its built-in
                                   // songs, plus the .wma custom soundtrack above), 1 My
                                   // Music - the host itself plays the Music folder's
                                   // other songs (mp3/ogg/flac/wav...; src/common/mymusic.h)
    uint32_t music_shuffle = 0;    // My Music's play order: 0 in order, 1 shuffled
                                   // (section 156)
    uint32_t music_eq0 = 12;       // My Music's equalizer gains, one per band
    uint32_t music_eq1 = 12;       // (60, 250, 1k, 4k, 12k Hz), stored as
    uint32_t music_eq2 = 12;       // dB + 12, so 0..24 means -12..+12 dB and
    uint32_t music_eq3 = 12;       // 12 is flat (section 156)
    uint32_t music_eq4 = 12;
    uint32_t cheat_mask = 0;       // the panel's cheat toggles, one bit per cheat
                                   // (src/common/cheats.h kCount): written by the panel,
                                   // re-applied to the game's flags at boot
                                   // (src/game/cheats.cpp, section 118)
    bool inf_cash = false;         // cheat pin: keep the career cash topped up
                                   // (src/game/cheats.cpp, section 123)
    bool inf_pro_points = false;   // cheat pin: keep the career Pro Points at
                                   // the game's full 190 (section 123)
    uint32_t pad_player = 1;       // which player the first gamepad plays as (1 or 2);
                                   // further pads take the next free ports and the touch
                                   // controls take the first port nobody claimed
    uint32_t kb_player = 1;        // which player the keyboard and mouse play as (1 or 2)
    bool panel_toggle = false;   // L3+R3 together asked for the panel to flip (runtime only)
    bool panel_open = false;     // the settings panel is up (runtime only, never saved): the
                                 // touch controls stand down while it is
};

inline Options& Opt() {
    static Options o;
    return o;
}

// the low-end preset (section 222): one tap sets the recipe a weak
// phone holds steady - a 70% render scale with dynamic resolution
// guarding it, a 30 FPS display cap, vsync on, and the fullscreen
// effects off. Defined in game_info.cpp; the panel button and the
// Port Settings row both call it.
void ApplyLowEndPreset();

}  // namespace game
