// The QB bridge: script builtins registered into the game's own symbol
// table at startup, so scripts inside the game can reach the port's
// settings and the author's links. PortSettingIs, PortSetSetting and
// PortOpenUrl are the host half of the in-game Port Settings screen
// (authored in QB in translation.cpp), which puts the port's settings,
// language choice and credit inside the game's own Options menu; the
// overlay panel is only a fallback. PortNetAct and PortNetIs do the
// same job for the in-game Main Online room screens (section 140):
// actions that start or stop the server session work, and bool probes
// the room screen branches on - the multiplayer machinery itself lives
// in netplay / linknet / modshare, unchanged. PortUiAct and PortUiIs
// (section 145) cover the rest of the Port Settings category screens:
// one-tap actions (music transport, cheat extras, control resets, the
// clipboard share code) and the probes those screens gate rows on.
//
// Registration mirrors the game's own registrar (sub_00017930): the
// interpreter resolves a name token through the symbol table
// (sub_0001EB10) and, for a type-0x08 entry, calls the handler VA at
// [symbol+0x0C] through x86_icall, which routes VAs >= 0xFD000000 to
// host functions registered with dispatch::HostThunk. So registering is
// get-or-create the symbol, set type 0x08, store a host thunk as the
// handler. The 879 real builtins are untouched. The registrar hook
// hangs on sub_00017980 because by then the symbol table exists and the
// CFunc table has been registered.
//
// Handler ABI: cdecl, [esp+4] = params CStruct*, [esp+8] = CScript*,
// bool result in AL, plain ret - the host thunk pops the return address
// (esp += 4) and cleans nothing else; the interpreter cleans the args.
// Params are read by walking the CStruct component list directly
// (type@0, name CRC@4, value@8, next@0xC). Handlers never write into
// the calling script's output struct: a host-side write there through
// the game's setter froze the game on device. Scripts read settings
// through the bool-return probe PortSettingIs instead.

#include <SDL3/SDL.h>

#include <atomic>
#include <cstdint>
#include <cstring>

#include "app/app.h"
#include "app/linknet.h"
#include "build_info.h"
#include "common/cheats.h"
#include "common/controls.h"
#include "common/loadscrn.h"
#include "common/menutouch.h"
#include "common/mymusic.h"
#include "common/options.h"
#include "common/qbkey.h"
#include "common/text_input.h"
#include "core/log.h"
#include "cpu/x86_context.h"
#include "host.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "modshare.h"
#include "netplay.h"
#include "portnet.h"

// dispatch.cpp defines this but no header declares it (bridge-research.md
// section 6); libmain links the runtime into one binary, so it resolves.
namespace dispatch {
uint32_t HostThunk(X86Func*);
}

namespace {

// The guest functions the bridge calls (VAs in the recompiled image).
constexpr uint32_t kGetOrCreateSymbol = 0x1EF50;  // sub_0001EF50(crc) -> symbol*
constexpr uint32_t kLookupSymbol = 0x1EB10;       // sub_0001EB10(crc) -> symbol* or 0

// The settings the in-game screens may read and write, keyed by the
// QbKey of the name the script passes. Everything is an int on the
// wire; the bools travel as 0/1. Since section 145 the table covers
// every panel setting the category screens offer: the game options,
// the app settings (render scale, FPS cap, VSync) and the cheats
// (cheat = the cheat's index, read and written through the cheat
// queue). A setting with a map talks in list indexes on the wire
// while the field holds a real value (the FPS cap's 30/60/120/0).
struct Setting {
    const char* name;
    uint32_t* u32 = nullptr;
    bool* flag = nullptr;
    int32_t lo = 0, hi = 0x7FFFFFFF;  // accepted range for writes
    const int32_t* map = nullptr;     // wire index -> stored value
    int map_count = 0;
    int cheat = -1;
};

const Setting* FindSetting(uint32_t crc) {
    game::Options& o = game::Opt();
    app::Settings& a = app::Get();
    static const int32_t kFpsCapMap[] = {30, 60, 90, 120, 0};
    static const int32_t kAspectMap[] = {0, 133, 177};
    static const Setting kSettings[] = {
        {"language", &o.language, nullptr, 0, 3},
        {"render_scale", &a.render_percent, nullptr, 50, 200},
        {"fps_cap", &a.fps_cap, nullptr, 0, 4, kFpsCapMap, 5},
        {"dyn_res", nullptr, &o.dyn_res},
        {"vsync", nullptr, &a.vsync},
        {"ultrawide", nullptr, &o.ultrawide},
        {"bloom", nullptr, &o.bloom},
        {"fog", nullptr, &o.fog},
        {"anti_aliasing", &o.anti_aliasing, nullptr, 0, 2},
        {"screen_filter", &o.screen_filter, nullptr, 0, 5},
        {"aspect_ratio", &o.aspect_ratio, nullptr, 0, 2, kAspectMap, 3},
        {"show_fps", nullptr, &o.show_fps},
        {"meter_fps", nullptr, &o.meter_fps},
        {"meter_gpu", nullptr, &o.meter_gpu},
        {"meter_gpu_info", nullptr, &o.meter_gpu_info},
        {"meter_cpu", nullptr, &o.meter_cpu},
        {"meter_ram", nullptr, &o.meter_ram},
        {"meter_bat", nullptr, &o.meter_bat},
        {"overlay_pos", &o.overlay_pos, nullptr, 0, 5},
        {"wm_pos", &o.wm_pos, nullptr, 0, 2},
        {"sensor_landscape", nullptr, &o.sensor_landscape},
        {"pad_player", &o.pad_player, nullptr, 1, 2},
        {"kb_player", &o.kb_player, nullptr, 1, 2},
        {"invert_stick_y", nullptr, &o.invert_stick_y},
        {"invert_camera_x", nullptr, &o.invert_camera_x},
        {"invert_camera_y", nullptr, &o.invert_camera_y},
        {"pad_sens", &o.pad_sens, nullptr, 25, 300},
        {"touch_cam_sens", &o.touch_cam_sens, nullptr, 25, 300},
        {"mouse_sens", &o.mouse_sens, nullptr, 25, 300},
        {"dynamic_stick", nullptr, &o.dynamic_stick},
        {"menu_touch", nullptr, &o.menu_touch},
        {"music_source", &o.music_source, nullptr, 0, 1},
        {"music_shuffle", &o.music_shuffle, nullptr, 0, 1},
        {"inf_cash", nullptr, &o.inf_cash},
        {"inf_pro_points", nullptr, &o.inf_pro_points},
    };
    for (const Setting& s : kSettings)
        if (QbKey(s.name) == crc) return &s;
    // cheat_0 .. cheat_18, the panel's cheat toggles by index
    static Setting cheat_setting;
    for (int i = 0; i < cheats::kCount; i++) {
        char nm[16];
        std::snprintf(nm, sizeof(nm), "cheat_%d", i);
        if (QbKey(nm) == crc) {
            cheat_setting = Setting{};
            cheat_setting.cheat = i;
            return &cheat_setting;
        }
    }
    return nullptr;
}

bool GetSetting(uint32_t crc, int32_t* out) {
    const Setting* s = FindSetting(crc);
    if (!s) return false;
    if (s->cheat >= 0) {
        *out = cheats::Current(s->cheat) ? 1 : 0;
        return true;
    }
    const int32_t raw = s->u32 ? int32_t(*s->u32) : (*s->flag ? 1 : 0);
    if (s->map) {
        *out = 0;
        for (int i = 0; i < s->map_count; i++)
            if (s->map[i] == raw) *out = i;
        return true;
    }
    *out = raw;
    return true;
}

// Set by SetSetting, consumed by PortBridgePumpSave.
std::atomic<bool> g_save_dirty{false};

// The feel settings live in the control profile too (and in its share
// code): keep the profile in step when a screen changes one, the same
// sync the panel runs on edit (menu.cpp SyncProfileFromOptions).
void SyncFeelToProfile(const char* name) {
    game::Options& o = game::Opt();
    controls::Profile& p = controls::Prof();
    if (!std::strcmp(name, "pad_sens")) p.pad_sens = uint16_t(o.pad_sens);
    else if (!std::strcmp(name, "touch_cam_sens")) p.touch_cam_sens = uint16_t(o.touch_cam_sens);
    else if (!std::strcmp(name, "dynamic_stick")) p.dynamic_stick = o.dynamic_stick;
    else if (!std::strcmp(name, "invert_stick_y")) p.invert_stick_y = o.invert_stick_y;
    else if (!std::strcmp(name, "invert_camera_x")) p.invert_camera_x = o.invert_camera_x;
    else if (!std::strcmp(name, "invert_camera_y")) p.invert_camera_y = o.invert_camera_y;
}

bool SetSetting(uint32_t crc, int32_t value) {
    const Setting* s = FindSetting(crc);
    if (!s) return false;
    if (s->cheat >= 0) {
        cheats::Set(s->cheat, value != 0);
        g_save_dirty.store(true);
        return true;
    }
    if (value < s->lo) value = s->lo;
    if (value > s->hi) value = s->hi;
    if (s->map) value = s->map[value];
    if (s->u32) *s->u32 = uint32_t(value);
    else *s->flag = value != 0;
    SyncFeelToProfile(s->name);
    // A set is only the value write plus this dirty flag - deliberately
    // nothing else inside a CFunc handler. No patch rebuild: qb.prx is
    // parsed once at boot, so a language change applies from the next
    // start (the screen says so). No save either: app::Save() does file
    // I/O and ends in a JNI orientation push; PortBridgePumpSave runs it
    // from the D3D swap hook, on the guest thread but outside the
    // guest's script execution.
    g_save_dirty.store(true);
    return true;
}

// The script-facing parameters, pulled out of the params CStruct: the
// setting (or link) arrives as an unnamed name reference (type 0x0D, the
// value is its QbKey) or as a string literal (type 3/4, CRC'd here); the
// new value for PortSetSetting is an unnamed int (type 1) or float
// (type 2, rounded).
struct Params {
    bool has_key = false;
    uint32_t key_crc = 0;
    bool has_value = false;
    int32_t value = 0;
};

Params ReadParams(uint32_t pParams) {
    Params out;
    if (!pParams) return out;
    uint32_t comp = kernel::G<uint32_t>(pParams);
    for (int i = 0; comp && i < 64; i++) {
        const uint8_t type = kernel::G<uint8_t>(comp);
        const uint32_t value = kernel::G<uint32_t>(comp + 8);
        if (!out.has_key && type == 0x0D) {
            out.has_key = true;
            out.key_crc = value;
        } else if (!out.has_key && (type == 3 || type == 4) && value) {
            char buf[64];
            size_t n = 0;
            while (n + 1 < sizeof(buf)) {
                const char c = char(kernel::G<uint8_t>(value + uint32_t(n)));
                if (!c) break;
                buf[n++] = c;
            }
            buf[n] = 0;
            if (n) {
                out.has_key = true;
                out.key_crc = QbKey(buf);
            }
        }
        if (!out.has_value && type == 1) {
            out.has_value = true;
            out.value = int32_t(value);
        } else if (!out.has_value && type == 2) {
            float f;
            std::memcpy(&f, &value, 4);
            out.has_value = true;
            out.value = int32_t(f + (f >= 0 ? 0.5f : -0.5f));
        }
        comp = kernel::G<uint32_t>(comp + 0x0C);
    }
    return out;
}

// The plain-ret epilogue every handler shares: bool into AL, pop the
// return address the interpreter's call pushed, clean nothing else.
void FinishCall(X86Context& ctx, bool ok) {
    ctx.eax = (ctx.eax & ~0xFFu) | (ok ? 1u : 0u);
    ctx.esp += 4;
}

// ---- the room screens' bridge (section 140) ----

// PortNetAct's parameters, classified by the component's name CRC
// (act = <name>, value = <int>, name = <string>) with a positional
// fallback (first name ref, first int, first string) in case a call
// site ever passes them unnamed.
struct NetParams {
    uint32_t act_crc = 0;
    bool has_value = false;
    int32_t value = 0;
    bool has_name = false;
    char name[25] = "";
};

NetParams ReadNetParams(uint32_t pParams) {
    NetParams out;
    if (!pParams) return out;
    const uint32_t kAct = QbKey("act"), kValue = QbKey("value"), kName = QbKey("name");
    struct Comp {
        uint8_t type;
        uint32_t name_crc;
        uint32_t value;
    };
    Comp comps[16];
    int ncomp = 0;
    uint32_t comp = kernel::G<uint32_t>(pParams);
    bool named = false;
    for (int i = 0; comp && i < 64 && ncomp < 16; i++) {
        comps[ncomp].type = kernel::G<uint8_t>(comp);
        comps[ncomp].name_crc = kernel::G<uint32_t>(comp + 4);
        comps[ncomp].value = kernel::G<uint32_t>(comp + 8);
        if (comps[ncomp].name_crc == kAct || comps[ncomp].name_crc == kValue ||
            comps[ncomp].name_crc == kName)
            named = true;
        ncomp++;
        comp = kernel::G<uint32_t>(comp + 0x0C);
    }
    for (int i = 0; i < ncomp; i++) {
        const Comp& c = comps[i];
        const bool is_act = named ? c.name_crc == kAct : !out.act_crc;
        const bool is_value = named ? c.name_crc == kValue : !out.has_value;
        const bool is_name = named ? c.name_crc == kName : !out.has_name;
        if (is_act && c.type == 0x0D && !out.act_crc) {
            out.act_crc = c.value;
        } else if (is_value && (c.type == 1 || c.type == 2)) {
            out.has_value = true;
            if (c.type == 1) {
                out.value = int32_t(c.value);
            } else {
                float f;
                std::memcpy(&f, &c.value, 4);
                out.value = int32_t(f + (f >= 0 ? 0.5f : -0.5f));
            }
        } else if (is_name && (c.type == 3 || c.type == 4) && c.value) {
            out.has_name = true;
            size_t n = 0;
            while (n + 1 < sizeof(out.name)) {
                const char ch = char(kernel::G<uint8_t>(c.value + uint32_t(n)));
                if (!ch) break;
                out.name[n++] = ch;
            }
            out.name[n] = 0;
        } else if (is_name && c.type == 0x0D) {
            // a name reference instead of a string (the script passed
            // the current_skater_name global itself): the pump's
            // mirror holds the string, and PortNetAct falls back to it
            out.has_name = true;
        }
    }
    return out;
}

// The room-row texts: the QB patch defines eight string globals
// (port_room_text_0..7), each padded to 40 bytes, and the room screen
// reads them as its row labels. PortNetPump looks their buffers up
// fresh on every write (section 159): the game's script files reload
// as it moves between its front end and its sessions, a reloaded
// global's buffer lives at a new address, and an address cached from
// the earlier load would take the write into whatever the game has
// since put there.
char g_room_text_shown[8][40] = {};
char g_room_seed_shown[40] = {};  // the room-name seed last mirrored
bool g_auto_role_armed = false;  // Start on the room screen arms the net
                                 // games menu's one-shot auto-role (157)
bool g_join_enter = false;       // a room row was pressed: when the join
                                 // lands, the pump fires the room screen's
                                 // Start so the press carries the player
                                 // into the game (section 251)
int g_direct_frames = 0;         // frames in the current drive stage
int g_direct_retries = 0;        // enumeration rounds this drive
uint32_t g_direct_ads = 0;       // the ad counter when the round began
uint32_t g_direct_connects = 0;  // the connect counter at the drive's start
int g_drive_step = 0;            // the list splice's step (section
                                 // 325): 0 nothing served, 1 the
                                 // describe served, 2 the row press
                                 // served - read by the link_drive
                                 // probe inside update_lobby_server_list
uint32_t g_drive_step_at = 0;    // SDL ticks when the describe served
bool g_drive_press_served = false; // the row press was handed out
                                 // for this arming (section 332)
uint32_t g_drive_press_at = 0;   // SDL ticks when it was handed out
int g_direct_dialog_cool = 0;    // frames until the connecting
                                 // dialog may be stood up again -
                                 // the re-assert repeats for the
                                 // whole drive, not once (section
                                 // 333: Connor - guard it for
                                 // repetitions too, not just once)
int g_direct_noanchor = 0;       // frames the games menu has been
                                 // gone mid-drive (section 329)
bool g_direct_close_pending = false;  // the skater select came back
                                 // mid-drive (section 351): the pump
                                 // closes the connecting dialog
int g_direct_stage = 0;          // the direct join's drive (section
                                 // 321): 0 idle, 1 kick the
                                 // enumeration, 2 wait for the host's
                                 // answer, 3 let the describe land,
                                 // 4 run the row press, 5 the press is
                                 // out and the engine owns the join.
                                 // The direct_join act starts it; the
                                 // session boundaries (a fresh room
                                 // press, the door, Leave, the main
                                 // menu) reset it too - a drive left
                                 // standing would walk a later
                                 // journey's join uninvited (the
                                 // lockout sections 297-320 taught)

// The room screen lists rooms a player could join. A player who is
// hosting - a link room of his own, or a 2P room - is already in a
// room: other people's rooms are not a choice he needs, so the list
// reads empty while he hosts (Connor's call, section 297). The text
// pump, the row probe and the screen-height count all read through
// this one gate so they can never disagree.
bool HostingOwnRoom() {
    return linknet::IsHost() || netplay::UiState() == 1;
}
int ListedRoomCount() {
    return HostingOwnRoom() ? 0 : int(netplay::Rooms().size());
}
int g_join_enter_frames = 0;     // frames waited, for the give-up
int g_room_shown_state = -1;     // the (UiState, connection) pair the
int g_room_shown_conn = -1;      // room screen was last built with
int g_room_candidate_frames = 0; // stability count for the pair above
uint32_t g_room_shown_struct = 0; // the room screen's structure signature
bool g_room_shown_rejected = false; // the rejection flag in its status

// The Start row's gate (sections 233 + 251): a link member (the
// slot gate sits at press time in the link_auto probes), a paired
// or linked 2P guest - and a 2P host, who starts first and waits
// in the game. Gating the host on the pairing locked the row
// away until a guest had already joined, and the room screen is
// built once and never rebuilds, so a waiting host had no Start
// to press at all (Connor's beta-1.63 session: the room screen
// offered only Leave, Refresh and Done).
bool RoomCanStart() {
    return linknet::Active() || netplay::GetRole() == netplay::Role::Host ||
           netplay::RelayPaired() || netplay::Linked();
}

// The current player name, mirrored from the game's own
// current_skater_name global by the pump: a room takes its host's
// player name (no typing screen), and a script passing the global to
// PortNetAct delivers a name reference, not the string - so the
// handler reads the name from this mirror instead.
char g_player_name[25] = "";
// Which door opened the room screen (1 = 2 Pemain, 2 = Main Online),
// set by the door scripts through PortNetAct. Host-side on purpose:
// the screens' earlier mode gates compared a script global against an
// int, and those comparisons do not gate - both branches ran on the
// device (section 144). Every screen condition now reads a probe.
int g_online_mode = 0;

// ---- the Port Settings category screens' host state (section 145) ----

// Which Port Settings door is open (0 = the pause menu's, 1 = the
// front-end's), set by the index screens through PortUiAct: the
// category screens are shared, and their way back reads the
// settings_fe probe instead of a script global (section 144's law).
int g_port_door_fe = 0;
// Which binding list the pump writes into the port_bind_text globals:
// 0 the gamepad's, 1 the keyboard's, 2 neither. The two mapping
// screens set it as they build.
int g_bind_screen = 2;

// The screens' dynamic texts, the room rows' mechanism: the QB patch
// defines the globals (24 binding values of 48 bytes, the My Music
// line of 64, the version line of 32) and the pump rewrites them,
// resolving each buffer fresh on every write (section 159).
char g_bind_text_shown[24][48] = {};
char g_music_text_shown[64] = "";
char g_version_text_shown[32] = "";

// The panel's binding names (menu.cpp PadSourceName / KeyBindingText),
// mirrored here so the mapping screens read the same words.
const char* BindLang(const char* const* t) {
    uint32_t lang = game::Opt().language;
    if (lang > 3) lang = 0;
    return t[lang];
}

void ComposeBindText(int kind, int action, char* out, size_t cap) {
    const controls::Profile& p = controls::Prof();
    static const char* kNone[4] = {"(none)", "(tidak ada)", "(ninguno)", "(nenhum)"};
    if (kind == 0) {
        const int s = p.pad[action];
        if (s == controls::kPadNone) {
            std::snprintf(out, cap, "%s", BindLang(kNone));
        } else if (s == controls::kPadTrigL) {
            std::snprintf(out, cap, "LT (trigger)");
        } else if (s == controls::kPadTrigR) {
            std::snprintf(out, cap, "RT (trigger)");
        } else if (0 <= s && s < 15) {
            static const char* kNames[4][15] = {
                {"A / Cross", "B / Circle", "X / Square", "Y / Triangle", "Back", "Guide",
                 "Start", "L3", "R3", "LB", "RB", "D-Pad Up", "D-Pad Down", "D-Pad Left", "D-Pad Right"},
                {"A / Cross", "B / Circle", "X / Square", "Y / Triangle", "Kembali", "Guide",
                 "Start", "L3", "R3", "LB", "RB", "D-Pad Atas", "D-Pad Bawah", "D-Pad Kiri", "D-Pad Kanan"},
                {"A / Cross", "B / Circle", "X / Square", "Y / Triangle", "Atrás", "Guide",
                 "Start", "L3", "R3", "LB", "RB", "D-Pad Arriba", "D-Pad Abajo", "D-Pad Izquierda", "D-Pad Derecha"},
                {"A / Cross", "B / Circle", "X / Square", "Y / Triangle", "Voltar", "Guide",
                 "Start", "L3", "R3", "LB", "RB", "D-Pad Cima", "D-Pad Baixo", "D-Pad Esquerda", "D-Pad Direita"}};
            uint32_t lang = game::Opt().language;
            if (lang > 3) lang = 0;
            std::snprintf(out, cap, "%s", kNames[lang][s]);
        } else {
            static const char* kButton[4] = {"Button", "Tombol", "Botón", "Botão"};
            std::snprintf(out, cap, "%s", BindLang(kButton));
        }
        return;
    }
    // the keyboard & mouse list: the key's name, the mouse button
    // behind a slash when the action carries both
    char tmp[48] = "";
    if (p.key[action] != controls::kKeyNone) {
        const char* n = SDL_GetScancodeName(SDL_Scancode(p.key[action]));
        static const char* kKey[4] = {"Key", "Tombol", "Tecla", "Tecla"};
        std::snprintf(tmp, sizeof(tmp), "%s", n && *n ? n : BindLang(kKey));
    }
    if (action < 16 && p.mouse[action] != controls::kMouseNone) {
        static const char* kML[4] = {"Mouse Left", "Mouse Kiri", "Ratón izquierdo", "Mouse esquerdo"};
        static const char* kMM[4] = {"Mouse Middle", "Mouse Tengah", "Ratón central", "Mouse do meio"};
        static const char* kMR[4] = {"Mouse Right", "Mouse Kanan", "Ratón derecho", "Mouse direito"};
        const char* m = p.mouse[action] == 1   ? BindLang(kML)
                        : p.mouse[action] == 2 ? BindLang(kMM)
                        : p.mouse[action] == 3 ? BindLang(kMR)
                                               : "Mouse";
        std::snprintf(out, cap, "%s%s%s", tmp, tmp[0] ? " / " : "", m);
        return;
    }
    std::snprintf(out, cap, "%s", tmp[0] ? tmp : BindLang(kNone));
}

// The My Music screen's status line, the panel's shape: the playing
// track, marked when paused, or the starting note before the first.
void ComposeMusicText(char* out, size_t cap) {
    if (game::Opt().music_source != mymusic::kSourceMine) {
        out[0] = 0;
        return;
    }
    const std::vector<mymusic::TrackInfo> tracks = mymusic::Tracks();
    const int cur = mymusic::CurrentIndex();
    if (cur >= 0 && cur < int(tracks.size())) {
        static const char* kPaused[4] = {"(paused)", "(jeda)", "(en pausa)", "(pausado)"};
        std::snprintf(out, cap, "%s %s",
                      mymusic::Paused() ? BindLang(kPaused) : ">>",
                      tracks[size_t(cur)].label.c_str());
        // The status line sits inside the menu's frame at note-row
        // scale; a long track name ran past the frame's right edge
        // on device (section 175). Ellipsize to what the frame
        // holds.
        if (std::strlen(out) > 36) {
            std::strcpy(out + 33, "...");
            out[36] = 0;
        }
    } else {
        static const char* kStart[4] = {"Starting...", "Memulai...", "Iniciando...", "Iniciando..."};
        std::snprintf(out, cap, "%s", BindLang(kStart));
    }
}

// The in-game binding capture (section 271): a mapping row's press
// arms it (PortUiAct bind_capture), the pump polls the devices for
// the first fresh press - the panel capture's semantics, but seeded
// at arm time so the choosing press itself never lands - and a hit
// writes the profile, saves, and rebuilds the list screen. Esc (on
// the keyboard list) or the prompt's own Cancel row disarms without
// writing; the Cancel path runs through the prompt's script, which
// rebuilds the list itself.
bool g_cap_active = false;
int g_cap_kind = 0;
int g_cap_action = -1;
uint32_t g_cap_was = 0;
bool g_cap_trig[2] = {};
bool g_cap_keys[512] = {};
uint32_t g_cap_mouse = 0;

// The capture prompt's title: the action's label in the player's
// language, written into the port_bind_title QB global at arm time
// (section 274). The label used to ride the row handler's Params
// into the prompt script, but a string carried through an event
// Params struct arrives corrupted past its fourth character - the
// global is the proven route the rows' own values take. The labels
// match the generator's ACTIONS table (qb/port_screen.py).
const char* const kActionLabels[4][24] = {
    {"D-Pad Up", "D-Pad Down", "D-Pad Left", "D-Pad Right", "Start", "Back",
     "L3 (stick click)", "R3 (stick click)", "A (ollie)", "B (grind)",
     "X (grab)", "Y (flip)", "Black", "White", "LT", "RT", "Skate left",
     "Skate right", "Skate up", "Skate down", "Camera left", "Camera right",
     "Camera up", "Camera down"},
    {"D-Pad Atas", "D-Pad Bawah", "D-Pad Kiri", "D-Pad Kanan", "Start",
     "Kembali", "L3 (klik stik)", "R3 (klik stik)", "A (ollie)", "B (grind)",
     "X (grab)", "Y (flip)", "Hitam", "Putih", "LT", "RT", "Skate kiri",
     "Skate kanan", "Skate atas", "Skate bawah", "Kamera kiri",
     "Kamera kanan", "Kamera atas", "Kamera bawah"},
    {"D-Pad Arriba", "D-Pad Abajo", "D-Pad Izquierda", "D-Pad Derecha",
     "Start", "Atrás", "L3 (clic stick)", "R3 (clic stick)", "A (ollie)",
     "B (grind)", "X (grab)", "Y (flip)", "Negro", "Blanco", "LT", "RT",
     "Skate izquierda", "Skate derecha", "Skate arriba", "Skate abajo",
     "Cámara izquierda", "Cámara derecha", "Cámara arriba", "Cámara abajo"},
    {"D-Pad Cima", "D-Pad Baixo", "D-Pad Esquerda", "D-Pad Direita", "Start",
     "Voltar", "L3 (clique stick)", "R3 (clique stick)", "A (ollie)",
     "B (grind)", "X (grab)", "Y (flip)", "Preto", "Branco", "LT", "RT",
     "Skate esquerda", "Skate direita", "Skate cima", "Skate baixo",
     "Câmera esquerda", "Câmera direita", "Câmera cima", "Câmera baixo"},
};
char g_bind_title_shown[64] = {};

void SnapshotCapture() {
    g_cap_was = 0;
    g_cap_trig[0] = g_cap_trig[1] = false;
    int count = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&count);
    for (int i = 0; i < count; i++) {
        SDL_Gamepad* pad = SDL_GetGamepadFromID(ids[i]);
        if (!pad) pad = SDL_OpenGamepad(ids[i]);
        if (!pad) continue;
        for (int b = 0; b < 22; b++)
            if (SDL_GetGamepadButton(pad, SDL_GamepadButton(b))) g_cap_was |= 1u << b;
        if (SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16000) g_cap_trig[0] = true;
        if (SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 16000) g_cap_trig[1] = true;
    }
    SDL_free(ids);
    const bool* keys = SDL_GetKeyboardState(nullptr);
    std::memcpy(g_cap_keys, keys, 512);
    g_cap_mouse = SDL_GetMouseState(nullptr, nullptr);
}

void FinishCapture(X86Context& ctx, bool saved) {
    g_cap_active = false;
    if (saved) g_save_dirty.store(true);
    // One closer for every way out of the prompt: port_bind_cancel
    // disarms (already done here), closes the stock dialog the
    // prompt now lives in, and rebuilds the list the prompt came
    // from through the bind_kind probe.
    game::SpawnScriptOnLive(ctx, QbKey("port_bind_cancel"));
}

void CapturePoll(X86Context& ctx) {
    if (!g_cap_active) return;
    controls::Profile& p = controls::Prof();
    if (g_cap_kind == 0) {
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
        const uint32_t fresh = now & ~g_cap_was;
        g_cap_was = now;
        for (int b = 0; b < 22; b++)
            if (fresh & (1u << b)) {
                p.pad[g_cap_action] = int8_t(b);
                LOGI("bridge: bind capture pad action %d -> button %d", g_cap_action, b);
                FinishCapture(ctx, true);
                return;
            }
        for (int t = 0; t < 2; t++)
            if (trig[t] && !g_cap_trig[t]) {
                p.pad[g_cap_action] = int8_t(t ? controls::kPadTrigR : controls::kPadTrigL);
                LOGI("bridge: bind capture pad action %d -> trigger %d", g_cap_action, t);
                FinishCapture(ctx, true);
                return;
            }
        g_cap_trig[0] = trig[0];
        g_cap_trig[1] = trig[1];
    } else {
        const bool* keys = SDL_GetKeyboardState(nullptr);
        if (keys[SDL_SCANCODE_ESCAPE] && !g_cap_keys[SDL_SCANCODE_ESCAPE]) {
            LOGI("bridge: bind capture cancelled (esc)");
            FinishCapture(ctx, false);
            return;
        }
        for (int s = 0; s < 512; s++) {
            if (keys[s] && !g_cap_keys[s] && s != SDL_SCANCODE_ESCAPE) {
                p.key[g_cap_action] = int16_t(s);
                LOGI("bridge: bind capture key action %d -> scancode %d", g_cap_action, s);
                FinishCapture(ctx, true);
                return;
            }
        }
        std::memcpy(g_cap_keys, keys, 512);
        float mx = 0, my = 0;
        const uint32_t mouse = SDL_GetMouseState(&mx, &my);
        const uint32_t fresh = mouse & ~g_cap_mouse;
        g_cap_mouse = mouse;
        if (g_cap_action < 16) {
            for (int b = 1; b <= 5; b++)
                if (fresh & SDL_BUTTON_MASK(uint32_t(b))) {
                    p.mouse[g_cap_action] = int8_t(b);
                    LOGI("bridge: bind capture mouse action %d -> button %d", g_cap_action, b);
                    FinishCapture(ctx, true);
                    return;
                }
        }
    }
}

// Write one dynamic text into its QB global when it changed - the
// buffers are the patch's padded literals, so a write never exceeds
// the string the game itself stored there.
void WriteUiText(uint32_t buf, char* shown, size_t cap, const char* text) {
    if (!buf || std::strcmp(text, shown) == 0) return;
    for (size_t n = 0;; n++) {
        kernel::G<uint8_t>(buf + uint32_t(n)) = uint8_t(text[n]);
        if (!text[n]) break;
    }
    std::snprintf(shown, cap, "%s", text);
}

void AppendText(char* out, size_t cap, const char* s) {
    const size_t used = std::strlen(out);
    if (used + 1 >= cap) return;
    std::snprintf(out + used, cap - used, "%s", s);
}

// One row's text in the panel's shape: the room's name, the mods tag
// in the player's language when the room's mod set differs from ours,
// ONLINE n/8 for an online room.
void ComposeRoomText(const netplay::RoomInfo& r, char* out, size_t cap) {
    std::snprintf(out, cap, "%s", r.name);
    if (r.mod_hash != 0 && r.mod_hash != app::ModsSetHash()) {
        static const char* kTag[4] = {" MODS DIFFER", " MOD BERBEDA",
                                      " MODS DIFERENTES", " MODS DIFERENTES"};
        uint32_t lang = game::Opt().language;
        if (lang > 3) lang = 0;
        AppendText(out, cap, kTag[lang]);
    }
    if (r.kind == 1) {
        // the host's name leads, the count stays (section 382):
        // a room is found by its name, and the count is how a
        // player tells how full it is - " ONLINE" said neither
        char buf[16];
        std::snprintf(buf, sizeof(buf), " %u/8", unsigned(r.members));
        AppendText(out, cap, buf);
    }
}

}  // namespace

// PortSettingIs <name> <int>: the bool-return read. AL = (the setting's
// current value == the int argument). No output-struct write, no nested
// CallGuest - the GetGlobalFlag pattern, so scripts branch on the call
// itself: if PortSettingIs setting = bloom test = 1 ...
void PortSettingIs(X86Context& ctx, uint8_t*) {
    const uint32_t entry_esp = ctx.esp;
    const uint32_t pParams = kernel::G<uint32_t>(ctx.esp + 4);
    const Params p = ReadParams(pParams);
    int32_t value = 0;
    const bool ok = p.has_key && p.has_value && GetSetting(p.key_crc, &value) &&
                    value == p.value;
    LOGI("bridge: PortSettingIs key %08X == %d -> %s esp %08X", p.key_crc,
         p.value, ok ? "yes" : "no", entry_esp);
    FinishCall(ctx, ok);
}

// PortSetSetting <name> <int>: persists the new value through the same
// settings write the panel uses. AL = the name was known.
void PortSetSetting(X86Context& ctx, uint8_t*) {
    const uint32_t entry_esp = ctx.esp;
    const uint32_t pParams = kernel::G<uint32_t>(ctx.esp + 4);
    const Params p = ReadParams(pParams);
    const bool ok = p.has_key && p.has_value && SetSetting(p.key_crc, p.value);
    LOGI("bridge: PortSetSetting key %08X = %d -> %s esp %08X", p.key_crc,
         p.value, ok ? "ok" : "miss", entry_esp);
    FinishCall(ctx, ok);
}

// Runs the settings save PortSetSetting deferred, at most once per
// presented frame. Called from the D3D swap HLE next to
// game::CheatsFrame.
void PortBridgePumpSave() {
    if (g_save_dirty.exchange(false)) app::Save();
}

// The text pump (section 140, reworked in section 159), on the same
// swap hook: it keeps the screens' dynamic texts (room rows, binding
// values, the music and version lines, the player name) in step with
// the host state, rewriting any whose text changed. The buffers are
// the patch's padded literals, so a write never exceeds the string
// the game itself stored there - but WHERE the game stored it is
// looked up fresh on every write, never cached (see ResolveTextBuf).
// The current string buffer of one of the patch's QB globals, looked
// up fresh (section 159). The lookup is the game's own pure symbol
// search; a missing global yields 0 and the write is skipped.
uint32_t ResolveTextBuf(X86Context& ctx, const char* name) {
    const uint32_t sym = kernel::CallGuest(ctx, kLookupSymbol, {QbKey(name)});
    return sym ? kernel::G<uint32_t>(sym + 0x0C) : 0;
}

// The controller-binding watch (sections 159-175). The chain, read
// out of the recompiled text and the compiled body of the faulting
// instruction itself (section 175 - two earlier readings of it were
// wrong, and are corrected here): the binding pass (sub_000C9B70)
// walks the skater manager's list and, for every skater whose gate
// byte (skater + 0x3538) is set, takes its heap index (sub_00092490,
// the field at skater + 0x351C) and a per-skater table value
// (manager + index * 4 + 0x8A8), then calls sub_000A2320 with the
// skater itself and the value. A2320 reads the lazy singleton at
// guest 0x1C46B0 (sub_00029190) and the skater's own handler field
// (skater + 0x33D8), computes the record as singleton + value *
// 0x78, and calls sub_000151B0 with the record + 8 as its this.
// 151B0's first instruction reads [this + 0x34] - the record + 0x3C
// - and the crash is that read: the record pointer itself is the
// poison (fault 0x88EEEF9C means the record was 0x88EEEF60, a value
// in no range a game pointer can live in, produced by a corrupted
// singleton or table value at a menu transition). The guards below
// therefore check every link the pass is about to trust - the
// handler, the singleton, and the computed record - and clear the
// gate byte of any gated skater whose chain does not hold, which is
// the pass's own skip condition. All reads are plain guest reads of
// fields the game itself reads; a computed record is only ever
// dereferenced after it passes the range check, so the watch itself
// can never fault.
bool BindPtrValid(uint32_t p);

void BindWatch() {
    static uint32_t seen[8][7] = {};
    const uint32_t mgr = kernel::G<uint32_t>(0x27D714);
    if (!mgr) return;
    const uint32_t singleton = kernel::G<uint32_t>(0x1C46B0);
    int slot = 0;
    for (uint32_t node = kernel::G<uint32_t>(mgr + 0x88); node && slot < 8;
         node = kernel::G<uint32_t>(node + 0x0C)) {
        if (kernel::G<uint32_t>(node + 0x04) == 0xFFFFFFFFu) break;
        const uint32_t skater = kernel::G<uint32_t>(node + 0x04);
        // The chain watch (section 175): the links the binding pass
        // is about to trust for this skater - its own handler field
        // (skater + 0x33D8, the value A2320 hands to the release),
        // the singleton at 0x1C46B0, and the record the two produce
        // through the skater's table value. (Sections 171-173 checked
        // a component chain - [skater + 0x0C] + 0x33D8 - that A2320
        // never reads; it stayed healthy while the real record
        // pointer was poisoned, which is why those guards stayed
        // silent.) A gated skater with a broken link gets its gate
        // byte cleared, the pass's own precondition, so the release
        // that cannot succeed never runs. An ungated skater is only
        // ever logged: the pass skips it anyway, and its flag is not
        // ours to move.
        if (skater) {
            static uint32_t bad_seen[16][2] = {};
            const uint32_t handler = kernel::G<uint32_t>(skater + 0x33D8);
            const uint32_t idx = kernel::G<uint32_t>(skater + 0x351C);
            const uint32_t value =
                idx < 256 ? kernel::G<uint32_t>(mgr + idx * 4 + 0x8A8) : 0xFFFFFFFFu;
            const uint32_t record = singleton + value * 0x78;
            const bool valid = singleton && BindPtrValid(singleton) && BindPtrValid(handler) &&
                               value < 64 && BindPtrValid(record);
            if (!valid) {
                bool known = false;
                for (auto& p : bad_seen) known = known || (p[0] == skater && p[1] == record);
                if (!known) {
                    for (auto& p : bad_seen)
                        if (!p[0]) {
                            p[0] = skater;
                            p[1] = record;
                            break;
                        }
                    LOGI("bridge: bind watch skater %08X handler %08X idx %u value %08X "
                         "singleton %08X record %08X - chain broken (node %08X gate %d)",
                         skater, handler, idx, value, singleton, record, node,
                         int(kernel::G<uint8_t>(skater + 0x3538)));
                }
                if (kernel::G<uint8_t>(skater + 0x3538)) {
                    LOGI("bridge: bind guard skater %08X gate cleared (record %08X)", skater,
                         record);
                    kernel::G<uint8_t>(skater + 0x3538) = 0;
                }
            }
        }
        if (skater && kernel::G<uint8_t>(skater + 0x3538)) {
            const uint32_t idx = kernel::G<uint32_t>(skater + 0x351C);
            const uint32_t value =
                idx < 256 ? kernel::G<uint32_t>(mgr + idx * 4 + 0x8A8) : 0xFFFFFFFFu;
            const uint32_t record =
                singleton && value < 64 ? singleton + value * 0x78 : 0;
            // The record is only dereferenced once it passes the
            // range check - a poisoned record is the crash itself,
            // and reading through it here would fault the watch.
            // (Section 163's guard cleared this field on a wrong
            // reading of the chain; the field is the game's live
            // list link, and clearing it was never the fix.)
            uint32_t obj = record && BindPtrValid(record) ? kernel::G<uint32_t>(record + 0x3C) : 0;
            const uint32_t handler = kernel::G<uint32_t>(skater + 0x33D8);
            const uint32_t cur[7] = {skater, idx, value, singleton, record, obj, handler};
            bool changed = false;
            for (int i = 0; i < 7; i++) changed |= seen[slot][i] != cur[i];
            if (changed) {
                for (int i = 0; i < 7; i++) seen[slot][i] = cur[i];
                uint32_t o30 = 0, o34 = 0, o38 = 0;
                if (obj >= 0x80000000u && obj < 0x88000000u) {
                    o30 = kernel::G<uint32_t>(obj + 0x30);
                    o34 = kernel::G<uint32_t>(obj + 0x34);
                    o38 = kernel::G<uint32_t>(obj + 0x38);
                }
                LOGI("bridge: bind watch slot %d skater %08X heap_idx %u table %u "
                     "singleton %08X record %08X obj %08X [%08X %08X %08X] handler %08X",
                     slot, skater, idx, value, singleton, record, obj, o30, o34, o38,
                     handler);
            }
        }
        slot++;
    }
    // (The section-171 per-record dumps are gone: the records turned
    // out to be the controller records - one field is a poll counter,
    // so the dumps fired every frame and flooded the log - and the
    // node was never among them.)
}

bool BindPtrValid(uint32_t p) {
    return (p >= 0x08000000u && p < 0x0C000000u) || (p >= 0x80000000u && p < 0x84000000u) ||
           (p >= 0xA0000000u && p < 0xA4000000u) || (p >= 0x00010000u && p < 0x00200000u);
}

// The guard at the pass itself (sections 173/175): a prefix hook on
// sub_000C9B70. The bad state exists only inside the menu-build
// frame that runs the pass, while skaters are being torn down and
// rebuilt around it, so the check has to run in the pass's own
// moment, on the pass's own manager (ecx on entry, whatever it is).
// The walk mirrors the pass's own: the list at manager + 0x88,
// links at +0x0C, the skater at node + 4, the sentinel 0xFFFFFFFF.
// Every link the pass is about to trust is checked the same way the
// per-frame watch checks it - the skater's handler field, the
// singleton, and the record computed from the skater's table value
// (the record is the pointer the release dereferences, section
// 175) - and a gated skater with a broken link gets its gate byte
// cleared before the original body reads it. The section-173 form
// of this guard checked the component chain instead and so never
// fired; this is the chain the recompiled text actually walks.
void BindPassGuard(X86Context& ctx, uint8_t*) {
    const uint32_t mgr = ctx.ecx;
    if (!mgr) return;
    const uint32_t singleton = kernel::G<uint32_t>(0x1C46B0);
    const bool singleton_ok = singleton && BindPtrValid(singleton);
    uint32_t node = kernel::G<uint32_t>(mgr + 0x88);
    int n = 0;
    while (node && n < 64) {
        const uint32_t skater = kernel::G<uint32_t>(node + 4);
        if (skater == 0xFFFFFFFFu) break;
        if (skater && kernel::G<uint8_t>(skater + 0x3538)) {
            const uint32_t handler = kernel::G<uint32_t>(skater + 0x33D8);
            const uint32_t idx = kernel::G<uint32_t>(skater + 0x351C);
            const uint32_t value =
                idx < 256 ? kernel::G<uint32_t>(mgr + idx * 4 + 0x8A8) : 0xFFFFFFFFu;
            const uint32_t record = singleton + value * 0x78;
            if (!singleton_ok || !BindPtrValid(handler) || value >= 64 || !BindPtrValid(record)) {
                LOGI("bridge: bind guard (pass) mgr %08X skater %08X handler %08X idx %u "
                     "value %08X singleton %08X record %08X - gate cleared",
                     mgr, skater, handler, idx, value, singleton, record);
                kernel::G<uint8_t>(skater + 0x3538) = 0;
            }
        }
        n++;
        node = kernel::G<uint32_t>(node + 0x0C);
    }
    LOG_FIRST(6, "bridge: bind pass mgr %08X skaters %d", mgr, n);
}

// The online loading screens (section 310): while a Main Online
// room is running, serve the port's own loading screen for the
// game's System Link screen of the player's role, in the player's
// language; the artwork ships in the app's assets. The serving is
// synced here, on the frame pump, so it follows the room however
// the room was entered or left - and outside a room both files go
// back to the disc untouched, so the stock System Link flow keeps
// the stock screens. A screen that fails to load simply never gets
// served: the game reads its own file instead.
static void SyncOnlineLoadscrn() {
    static int s_state = -1;  // 0 = nothing served, else role and language
    const bool active = linknet::Active();
    const int language = int(game::Opt().language);
    const int state = !active ? 0 : 1 + (linknet::IsHost() ? 0 : 4) + (language & 3);
    if (state == s_state) return;
    s_state = state;
    kernel::SetFileSubstitute("data\\images\\loadscrn_system_link_x.img.xbx", nullptr);
    kernel::SetFileSubstitute("data\\images\\loadscrn_system_x.img.xbx", nullptr);
    if (!active) return;
    char asset[64], disc[64];
    if (!game::PickOnlineLoadscrn(active, linknet::IsHost(), language, asset,
                                  sizeof(asset), disc, sizeof(disc)))
        return;
    size_t size = 0;
    void* data = SDL_LoadFile(asset, &size);
    if (!data || size != 1146912) {
        LOGI("online: loading screen %s is unavailable (%zu bytes); the game's own screen stays",
             asset, size);
        if (data) SDL_free(data);
        return;
    }
    auto bytes = std::make_shared<std::vector<uint8_t>>(
        static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
    SDL_free(data);
    kernel::SetFileSubstitute(disc, std::move(bytes));
    LOGI("online: loading screen served for the room (%s)", asset);
}

// The planted server entry (section 391). Over a server the
// game's own discovery never lists the host's room - the
// browser pump behind it never runs under our screens (section
// 381) - while the advertisement itself crosses fine and the
// link layer keeps the latest one. So while a direct-join drive
// waits and the manager's list is empty, the bridge writes the
// entry itself, byte for byte from a real entry captured on a
// Wi-Fi listing (beta-1.134: vtable 0x00194464, +04 a self
// pointer, the session name inline at +14, the address at +24,
// the session port at +28, the counts at +30/+34, the level and
// game type inline at +40/+60, 0x00020000 at +80, the session
// key at +88, the XnAddr at +A0, 0x0019370C at +C4, -1 at +C8)
// with every live field taken from the decoded advertisement,
// so ChooseServer consumes the host's real data exactly as it
// does on the LAN. The block sits in guest scratch space above
// the image and below the heap that nothing else addresses;
// its vtable word is the low-page pad, so the list clear's
// destructor call is a harmless no-op instead of a real
// teardown on a fabricated object. LAN drives never plant -
// their list fills on its own.
constexpr uint32_t kPlantAddr = 0x1000000;
bool g_planted = false;
uint32_t g_plant_head = 0;  // the list head the plant replaced

int ManagerServerCount() {
    const uint32_t mgr = kernel::G<uint32_t>(0x27D2CC);
    if (!mgr) return 0;
    uint32_t node = kernel::G<uint32_t>(mgr + 0x110);
    int count = 0;
    while (node && count < 16) {
        if (kernel::G<uint32_t>(node + 0x04) == 0xFFFFFFFFu) break;
        count++;
        node = kernel::G<uint32_t>(node + 0x0C);
    }
    return count;
}

void PlantRemove() {
    if (!g_planted) return;
    g_planted = false;
    const uint32_t mgr = kernel::G<uint32_t>(0x27D2CC);
    if (mgr && kernel::G<uint32_t>(mgr + 0x110) == kPlantAddr)
        kernel::G<uint32_t>(mgr + 0x110) = g_plant_head;
}

void PlantEnsure() {
    if (linknet::Lan()) return;
    const uint32_t mgr = kernel::G<uint32_t>(0x27D2CC);
    if (!mgr) return;
    const uint32_t head = kernel::G<uint32_t>(mgr + 0x110);
    if (head != kPlantAddr && ManagerServerCount() > 0)
        return;  // a real entry got there first
    uint8_t raw[293];
    uint32_t age = 0;
    if (!linknet::LastAd(raw, &age) || age > 10000) return;
    // decode: bytes from offset 2 are XORed with byte 0, and the
    // folded checksum is the game's own business on its receive
    // path - the link layer only files advertisements the worker
    // actually received from the room's host (section 368)
    uint8_t ad[293];
    ad[0] = raw[0];
    ad[1] = raw[1];
    for (int i = 2; i < 293; i++) ad[i] = (uint8_t)(raw[i] ^ raw[0]);
    // the description tail: three NUL-terminated strings from
    // +4B - session name, level name, game type
    const uint8_t* tail_end = ad + 293;
    const uint8_t* s_name = ad + 0x4B;
    const uint8_t* s_level = s_name;
    while (s_level < tail_end && *s_level) s_level++;
    if (s_level < tail_end) s_level++;
    const uint8_t* s_type = s_level;
    while (s_type < tail_end && *s_type) s_type++;
    if (s_type < tail_end) s_type++;
    if (s_level > tail_end || s_type > tail_end) return;
    // write the fields; the head swap comes last, so the game
    // never walks a half-written entry
    for (uint32_t off = 0; off < 0xD0; off += 4)
        kernel::G<uint32_t>(kPlantAddr + off) = 0;
    kernel::G<uint32_t>(kPlantAddr + 0x00) = 0x40;  // the pad vtable
    kernel::G<uint32_t>(kPlantAddr + 0x04) = kPlantAddr;
    {
        int n = 0;
        while (n < 15 && s_name[n]) n++;
        for (int i = 0; i < 16; i++)
            kernel::G<uint8_t>(kPlantAddr + 0x14 + i) =
                i < n ? s_name[i] : 0;
    }
    {
        uint32_t addr_word = 0;
        std::memcpy(&addr_word, ad + 0x25, 4);
        kernel::G<uint32_t>(kPlantAddr + 0x24) = addr_word;
    }
    kernel::G<uint32_t>(kPlantAddr + 0x28) = 5150;
    kernel::G<uint32_t>(kPlantAddr + 0x30) = ad[0x49];
    kernel::G<uint32_t>(kPlantAddr + 0x34) = ad[0x4A];
    {
        int n = 0;
        while (n < 31 && s_level[n]) n++;
        for (int i = 0; i < 32; i++)
            kernel::G<uint8_t>(kPlantAddr + 0x40 + i) =
                i < n ? s_level[i] : 0;
    }
    {
        int n = 0;
        while (n < 31 && s_type[n]) n++;
        for (int i = 0; i < 32; i++)
            kernel::G<uint8_t>(kPlantAddr + 0x60 + i) =
                i < n ? s_type[i] : 0;
    }
    kernel::G<uint32_t>(kPlantAddr + 0x80) = 0x00020000;
    for (int i = 0; i < 24; i++)
        kernel::G<uint8_t>(kPlantAddr + 0x88 + i) = ad[0x0D + i];
    for (int i = 0; i < 36; i++)
        kernel::G<uint8_t>(kPlantAddr + 0xA0 + i) = ad[0x25 + i];
    kernel::G<uint32_t>(kPlantAddr + 0xC4) = 0x0019370C;
    kernel::G<uint32_t>(kPlantAddr + 0xC8) = 0xFFFFFFFFu;
    if (head != kPlantAddr) {
        g_plant_head = head;
        kernel::G<uint32_t>(kPlantAddr + 0x0C) = head;
        kernel::G<uint32_t>(kPlantAddr + 0x10) = head;
        kernel::G<uint32_t>(mgr + 0x110) = kPlantAddr;
        g_planted = true;
        LOGI("bridge: planted the server entry from the host's advertisement");
    }
}

// Dev proof machinery (dormant in the release build). The panel
// used to ask through two one-shot flags; the pump performs here, on the guest
// thread. The manager is the object at [0x27D714], the same one
// BindWatch reads; its skater list head is at manager + 0x88 (nodes
// chain at +0x0C, the skater pointer is the node value at +0x04, and
// the terminal node's value is -1). Census logs the listed skaters'
// key fields; Dump writes the listed skater objects to the log so
// the state fields can be mapped by diffing dumps taken at rest and
// after known movements.
constexpr uint32_t kSkaterManagerPtr = 0x27D714;
constexpr uint32_t kSkaterObjectSize = 0x3880;

std::atomic<bool> g_proxy_spawn_req{false};
std::atomic<bool> g_proxy_dump_req{false};

// Release build: the dev request entry points are no-ops. The
// panel carries no buttons for them, and even a stray call must
// never arm the proxy/dump machinery.
void PortProxyRequestSpawn() {}
void PortProxyRequestDump() {}

// Round 2 (section 398): the census comes first. Beta-1.136 proved
// sub_000CA020 is the current-skater profile setter, not an add-a-
// skater primitive - its lookup (sub_000C90D0) returns the skater
// whose gate byte is set, and the key at [skater+0x14] is that
// skater's profile key. So this round only observes: every listed
// skater's key fields, exactly as the game reads them.
void ProxyCensus() {
    const uint32_t mgr = kernel::G<uint32_t>(kSkaterManagerPtr);
    if (!mgr) {
        LOGI("bridge: proxy census - no skater manager yet");
        return;
    }
    int count = 0;
    for (uint32_t node = kernel::G<uint32_t>(mgr + 0x88); node && count < 32;
         node = kernel::G<uint32_t>(node + 0x0C)) {
        const uint32_t skater = kernel::G<uint32_t>(node + 0x04);
        if (skater == 0xFFFFFFFFu || !skater) break;
        LOGI("bridge: proxy census %d skater %08X key14 %08X f1C %08X heap %08X gate %u "
             "handler %08X node %08X nodekey %08X",
             count, skater, kernel::G<uint32_t>(skater + 0x14),
             kernel::G<uint32_t>(skater + 0x1C), kernel::G<uint32_t>(skater + 0x351C),
             unsigned(kernel::G<uint8_t>(skater + 0x3538)),
             kernel::G<uint32_t>(skater + 0x33D8), node, kernel::G<uint32_t>(node + 0x08));
        count++;
    }
    LOGI("bridge: proxy census - %d skater(s) listed, mgr %08X", count, mgr);
}

// The genuine init recipe, captured by the A15B0 spawn-site hook in
// hooks.cpp from the boot-time creation of the local skater.
extern uint32_t g_proxy_init_args[7];
extern uint32_t g_proxy_init_for;

uint32_t ProxyLocalSkater(uint32_t mgr) {
    // Section 457: bounded. This walk used to run until the chain
    // ended; follow mode (section 455) calls it every frame, so a
    // chain that ever links back on itself would spin the pump -
    // and with it the whole guest thread - forever, which is
    // exactly the frozen-steps shape beta-1.162 died with at +47 s.
    // The bound both fixes that failure mode and names it in the
    // log if it ever fires.
    int guard = 0;
    for (uint32_t node = kernel::G<uint32_t>(mgr + 0x88); node;
         node = kernel::G<uint32_t>(node + 0x0C)) {
        if (++guard > 64) {
            static bool s_logged = false;
            if (!s_logged) {
                s_logged = true;
                LOGI("bridge: proxy list walk bound hit in ProxyLocalSkater");
            }
            return 0;
        }
        const uint32_t skater = kernel::G<uint32_t>(node + 0x04);
        if (skater == 0xFFFFFFFFu || !skater) break;
        if (kernel::G<uint8_t>(skater + 0x3538)) return skater;
    }
    return 0;
}

bool ProxyListed(uint32_t mgr, uint32_t want) {
    int guard = 0;
    for (uint32_t node = kernel::G<uint32_t>(mgr + 0x88); node;
         node = kernel::G<uint32_t>(node + 0x0C)) {
        if (++guard > 64) {
            static bool s_logged = false;
            if (!s_logged) {
                s_logged = true;
                LOGI("bridge: proxy list walk bound hit in ProxyListed");
            }
            return false;
        }
        const uint32_t skater = kernel::G<uint32_t>(node + 0x04);
        if (skater == 0xFFFFFFFFu || !skater) break;
        if (skater == want) return true;
    }
    return false;
}

uint32_t g_proxy_proxy = 0;
float g_proxy_park[3] = {0.0f, 0.0f, 0.0f};

// The ped proxy (sections 467-474): a network proxy works best
// as a native actor inside the roster the frame already updates,
// while our skater proxy is hand-assembled outside every roster.
// The THPS4 being with that shape is the pedestrian: a
// node of Class "pedestrian" (0xA0DFAC98) or "ped" (0x061A741E),
// created by the node creator sub_000D7A90 into the world registry,
// built on the skater's own character family (its initializer calls
// the skater state entry sub_000842A0), wearing its model from a
// string member of its node struct. ProxySpawnPed reuses a REAL
// pedestrian node struct from the loaded level: it resolves the
// node array the same way the creator's head does (the member
// 0x192CB8 of the manager's +0x34 struct, via sub_0001EDF0), scans
// for the first pedestrian node the game has not created yet, and
// calls the creator with its index - one door, the game's own.
uint32_t g_proxy_ped = 0;
uint32_t g_proxy_ped_node = 0;
std::atomic<bool> g_proxy_ped_req{false};

// Drive mode state (the globals the hunt block declares sit
// further down; these are needed by ProxyPedDrive below).
bool g_proxy_drive = false;
float g_proxy_drive_cal = 0.025f;
int g_proxy_drive_log = 0;
bool g_proxy_drive_braking = false;

bool ProxyPlayerPos(float out[3]) {
    const uint32_t mgr = kernel::G<uint32_t>(0x27D714);
    if (!mgr) return false;
    const uint32_t head = kernel::G<uint32_t>(mgr + 0x88);
    if (!head) return false;
    const uint32_t skater = kernel::G<uint32_t>(head + 0x04);
    if (!skater || skater == 0xFFFFFFFF) return false;
    out[0] = kernel::G<float>(skater + 0x40);
    out[1] = kernel::G<float>(skater + 0x44);
    out[2] = kernel::G<float>(skater + 0x48);
    return true;
}

// Re-aim the adopted ped's path component at the player.
// Runs every frame while drive mode is on; starts a fresh
// segment whenever the current one finished or the player
// drifted away from its target, and brakes (target = the
// ped's own spot) once the ped is close.
void ProxyPedDrive() {
    if (!g_proxy_ped) return;
    const uint32_t ped = g_proxy_ped;
    const uint32_t comp = kernel::G<uint32_t>(ped + 0x610);
    if (!comp) {
        if ((g_proxy_drive_log++ & 0x3F) == 0)
            LOGI("bridge: proxy drive - no path component yet");
        return;
    }
    float P[3], C[3];
    // Target: the peer's pose while a portnet session is
    // linked, the local player otherwise (the 1.177 proof).
    {
        static bool s_remote = false;
        float rf = 0.0f;
        int age = 0;
        const bool remote = portnet::Linked() &&
                            portnet::RemotePose(P, rf, age);
        if (remote != s_remote) {
            s_remote = remote;
            LOGI("bridge: proxy drive - target is now %s",
                 remote ? "the remote player" : "the local player");
            logx::Flush();
        }
        if (!remote && !ProxyPlayerPos(P)) return;
    }
    C[0] = kernel::G<float>(ped + 0x40);
    C[1] = kernel::G<float>(ped + 0x44);
    C[2] = kernel::G<float>(ped + 0x48);
    const float dx = P[0] - C[0], dz = P[2] - C[2];
    const float dist = __builtin_sqrtf(dx * dx + dz * dz);
    const uint32_t state = kernel::G<uint32_t>(comp + 0xD8);
    const float tx = kernel::G<float>(comp + 0x70);
    const float tz = kernel::G<float>(comp + 0x78);
    const float tdx = P[0] - tx, tdz = P[2] - tz;
    const float tdrift = __builtin_sqrtf(tdx * tdx + tdz * tdz);
    bool start = false;
    if (dist > 80.0f) {
        g_proxy_drive_braking = false;
        if (state == 4 || tdrift > 30.0f) start = true;
    } else if (dist < 45.0f && !g_proxy_drive_braking) {
        g_proxy_drive_braking = true;
        start = true;
    }
    if (start) {
        const float gx = g_proxy_drive_braking ? C[0] : P[0];
        const float gz = g_proxy_drive_braking ? C[2] : P[2];
        const float seg = g_proxy_drive_braking ? 1.0f : dist;
        kernel::G<float>(comp + 0x60) = C[0];
        kernel::G<float>(comp + 0x64) = C[1];
        kernel::G<float>(comp + 0x68) = C[2];
        kernel::G<float>(comp + 0x6C) = 1.0f;
        kernel::G<float>(comp + 0x70) = gx;
        kernel::G<float>(comp + 0x74) = C[1];
        kernel::G<float>(comp + 0x78) = gz;
        kernel::G<float>(comp + 0x7C) = 1.0f;
        kernel::G<float>(comp + 0xA0) = 0.0f;
        float dur = seg * g_proxy_drive_cal;
        if (dur < 0.25f) dur = 0.25f;
        kernel::G<float>(comp + 0x9C) = dur;
        kernel::G<uint32_t>(comp + 0xD8) = 1;
        kernel::G<uint32_t>(ped + 0x2B4) =
            kernel::G<uint32_t>(ped + 0x2B4) | 0x10;
        LOGI("bridge: proxy drive - segment to %.0f %.0f (dist %.0f "
             "dur %.2f)", gx, gz, dist, dur);
        logx::Flush();
    }
    if ((g_proxy_drive_log++ % 60) == 0)
        LOGI("bridge: proxy drive - ped %.0f %.0f dist %.0f state "
             "%u t %.2f/%.2f", C[0], C[2], dist, state,
             kernel::G<float>(comp + 0xA0),
             kernel::G<float>(comp + 0x9C));
}

// Dump-diff state for the adopted ped: two snapshots of the
// object (0x76C bytes) and its skeleton (0x120 bytes), ~6 s
// apart, taken by the pump while the ped walks.
uint32_t g_proxy_snap_obj[0x76C / 4];
uint32_t g_proxy_snap_skel[0x120 / 4];
uint32_t g_proxy_snap_skel_addr = 0;
int g_proxy_snap_stage = 0;  // 0 idle, 1 first taken, 2 diffed
int g_proxy_snap_wait = 0;

void ProxyPedSnapshot() {
    if (!g_proxy_ped) return;
    for (uint32_t i = 0; i < 0x76C / 4; i++)
        g_proxy_snap_obj[i] = kernel::G<uint32_t>(g_proxy_ped + i * 4);
    g_proxy_snap_skel_addr = kernel::G<uint32_t>(g_proxy_ped + 0x608);
    if (g_proxy_snap_skel_addr) {
        for (uint32_t i = 0; i < 0x120 / 4; i++)
            g_proxy_snap_skel[i] =
                kernel::G<uint32_t>(g_proxy_snap_skel_addr + i * 4);
    }
    g_proxy_snap_stage = 1;
    g_proxy_snap_wait = 0;
}

void ProxyPedDiff() {
    if (!g_proxy_ped) return;
    LOGI("bridge: proxy ped diff - object changes:");
    for (uint32_t i = 0; i < 0x76C / 4; i++) {
        const uint32_t now = kernel::G<uint32_t>(g_proxy_ped + i * 4);
        if (now != g_proxy_snap_obj[i]) {
            const float fold =
                reinterpret_cast<const float&>(g_proxy_snap_obj[i]);
            const float fnew = reinterpret_cast<const float&>(now);
            LOGI("bridge: proxy ped diff obj +%03X %08X -> %08X "
                 "(%.2f -> %.2f)", i * 4, g_proxy_snap_obj[i], now,
                 fold, fnew);
        }
    }
    const uint32_t sk = kernel::G<uint32_t>(g_proxy_ped + 0x608);
    if (sk && sk == g_proxy_snap_skel_addr) {
        LOGI("bridge: proxy ped diff - skeleton changes:");
        for (uint32_t i = 0; i < 0x120 / 4; i++) {
            const uint32_t now = kernel::G<uint32_t>(sk + i * 4);
            if (now != g_proxy_snap_skel[i]) {
                LOGI("bridge: proxy ped diff skel +%03X %08X -> %08X",
                     i * 4, g_proxy_snap_skel[i], now);
            }
        }
    }
    logx::Flush();
    g_proxy_snap_stage = 2;
}

// The character census (beta-1.169 follow-up): neither the name
// managers nor the node records lead to live ped objects, so find
// them empirically by their head vtable. The first attempt used
// 0x00194E80 - that is the stamp of a sub-object sub_00083AF0
// builds at +0x2C, and it matched nothing. The skater dumps pin
// the character family's head vtable at 0x00196120 (the local
// skater and the unlisted proxy both carry it), and the ped
// initializer runs the skater state entry, so peds should carry
// it too. Scan guest RAM for that vtable, in slices across pump
// frames, driven from PortNetPump.
bool g_proxy_scan_active = false;
uint32_t g_proxy_scan_cursor = 0;
uint32_t g_proxy_scan_hits[64];
uint32_t g_proxy_scan_nhits = 0;
int g_proxy_scan_mode = 1;  // 1: character census, 2: ped script hunt,
                         // 3: walker hunt (two passes, adopt a mover)

// Walker hunt state: pass A records every ped character and its
// position; after a wait, pass B rescans and the ped whose
// position changed most is adopted - a guaranteed walking
// subject for the dump-diff (the 1.175 subject stood still).
uint32_t g_proxy_hunt_a[64];
float g_proxy_hunt_apos[64][3];
uint32_t g_proxy_hunt_na = 0;
int g_proxy_hunt_stage = 0;  // 0 idle, 1 pass A, 2 waiting, 3 pass B
int g_proxy_hunt_wait = 0;

void ProxyScanStep() {
    const uint32_t kBegin = 0x80000000, kEnd = 0x84000000;
    const uint32_t kSlice = 0x400000;  // 4 MB per frame
    uint32_t end = g_proxy_scan_cursor + kSlice;
    if (end > kEnd) end = kEnd;
    if (g_proxy_scan_mode == 1) {
        for (uint32_t a = g_proxy_scan_cursor; a < end; a += 4) {
            if (kernel::G<uint32_t>(a) == 0x00196120 &&
                g_proxy_scan_nhits < 64)
                g_proxy_scan_hits[g_proxy_scan_nhits++] = a;
        }
    } else {
        // The ped hunt: sub_0008DA80 spawns the ped's script
        // object (0x20 bytes, vtable 0x193204) and stores it at
        // [character+0x768], with [script+0x1C] pointing back at
        // the character. That pair is a self-validating signature
        // wherever the character registered - and the slot turned
        // out to be an input the initializer reads, not the
        // storage (the character registers with the manager
        // component at manager+0x3C via its vtable).
        for (uint32_t a = g_proxy_scan_cursor; a < end; a += 4) {
            if (kernel::G<uint32_t>(a) != 0x00193204) continue;
            const uint32_t obj = kernel::G<uint32_t>(a + 0x1C);
            if (obj < 0x10000 || (obj & 0x3)) continue;
            if (kernel::G<uint32_t>(obj + 0x768) != a) continue;
            if (g_proxy_scan_mode == 3 && g_proxy_hunt_stage == 1) {
                if (g_proxy_hunt_na < 64) {
                    const uint32_t n = g_proxy_hunt_na++;
                    g_proxy_hunt_a[n] = obj;
                    g_proxy_hunt_apos[n][0] =
                        kernel::G<float>(obj + 0x40);
                    g_proxy_hunt_apos[n][1] =
                        kernel::G<float>(obj + 0x44);
                    g_proxy_hunt_apos[n][2] =
                        kernel::G<float>(obj + 0x48);
                }
            } else if (g_proxy_scan_nhits < 64) {
                g_proxy_scan_hits[g_proxy_scan_nhits++] = obj;
            }
        }
    }
    g_proxy_scan_cursor = end;
    if (end < kEnd) return;
    g_proxy_scan_active = false;
    if (g_proxy_scan_mode == 3) {
        if (g_proxy_hunt_stage == 1) {
            g_proxy_hunt_stage = 2;
            g_proxy_hunt_wait = 0;
            LOGI("bridge: proxy hunt - pass A found %u peds, waiting "
                 "for pass B", g_proxy_hunt_na);
            logx::Flush();
            return;
        }
        if (g_proxy_hunt_stage == 3) {
            g_proxy_hunt_stage = 0;
            uint32_t walker = 0;
            float walker_d = 0.0f;
            for (uint32_t i = 0; i < g_proxy_scan_nhits; i++) {
                const uint32_t o = g_proxy_scan_hits[i];
                for (uint32_t j = 0; j < g_proxy_hunt_na; j++) {
                    if (g_proxy_hunt_a[j] != o) continue;
                    const float dx =
                        kernel::G<float>(o + 0x40) - g_proxy_hunt_apos[j][0];
                    const float dy =
                        kernel::G<float>(o + 0x44) - g_proxy_hunt_apos[j][1];
                    const float dz =
                        kernel::G<float>(o + 0x48) - g_proxy_hunt_apos[j][2];
                    const float d = __builtin_sqrtf(
                        dx * dx + dy * dy + dz * dz);
                    LOGI("bridge: proxy hunt ped %08X moved %.1f", o, d);
                    if (d > walker_d) { walker_d = d; walker = o; }
                }
            }
            if (walker && !g_proxy_ped) {
                g_proxy_ped = walker;
                LOGI("bridge: proxy hunt - adopted walker %08X (moved "
                     "%.1f in the window)", walker, walker_d);
                ProxyPedSnapshot();
                // Calibrate the drive duration from the ped's
                // own live segment, then take the wheel.
                const uint32_t comp =
                    kernel::G<uint32_t>(walker + 0x610);
                g_proxy_drive_cal = 0.025f;
                if (comp) {
                    const float sx = kernel::G<float>(comp + 0x60);
                    const float sy = kernel::G<float>(comp + 0x64);
                    const float sz = kernel::G<float>(comp + 0x68);
                    const float ex = kernel::G<float>(comp + 0x70);
                    const float ey = kernel::G<float>(comp + 0x74);
                    const float ez = kernel::G<float>(comp + 0x78);
                    const float ddx = ex - sx, ddy = ey - sy,
                                ddz = ez - sz;
                    const float seglen = __builtin_sqrtf(
                        ddx * ddx + ddy * ddy + ddz * ddz);
                    const float dur = kernel::G<float>(comp + 0x9C);
                    if (seglen > 1.0f && dur > 0.0f)
                        g_proxy_drive_cal = dur / seglen;
                    LOGI("bridge: proxy drive - comp %08X seglen %.1f "
                         "dur %.2f speed90 %.2f cal %.4f state %u",
                         comp, seglen, dur,
                         kernel::G<float>(comp + 0x90),
                         g_proxy_drive_cal,
                         kernel::G<uint32_t>(comp + 0xD8));
                } else {
                    LOGI("bridge: proxy drive - walker has no path "
                         "component");
                }
                g_proxy_drive = comp != 0;
                logx::Flush();
            } else {
                LOGI("bridge: proxy hunt - no ped moved in the window");
            }
            logx::Flush();
            return;
        }
    }
    if (g_proxy_scan_mode == 1) {
        LOGI("bridge: proxy scan - %u character objects (vtable 196120)",
             g_proxy_scan_nhits);
        for (uint32_t i = 0; i < g_proxy_scan_nhits; i++) {
            const uint32_t o = g_proxy_scan_hits[i];
            LOGI("bridge: proxy scan obj %08X pos %.1f %.1f %.1f skel "
                 "%08X key %08X", o,
                 kernel::G<float>(o + 0x40), kernel::G<float>(o + 0x44),
                 kernel::G<float>(o + 0x48),
                 kernel::G<uint32_t>(o + 0x608),
                 kernel::G<uint32_t>(o + 0x14));
        }
    } else {
        // The ped's position lives at +0x40 (mirrored at +0x50):
        // the 1.173 dump showed (x, y, z, 1.0) rows there while
        // +0x30 was pointers. Adopt the ped nearest the player,
        // and if it is far away, place it beside the player once -
        // a single placement write, the same thing the game's own
        // creation does at birth; its script then walks it.
        const uint32_t mgr = kernel::G<uint32_t>(0x27D714);
        const uint32_t head = mgr ? kernel::G<uint32_t>(mgr + 0x88) : 0;
        const uint32_t local = head ? kernel::G<uint32_t>(head + 0x04) : 0;
        float lx = 0, ly = 0, lz = 0;
        if (local) {
            lx = kernel::G<float>(local + 0x40);
            ly = kernel::G<float>(local + 0x44);
            lz = kernel::G<float>(local + 0x48);
        }
        LOGI("bridge: proxy scan - %u ped characters (script signature)",
             g_proxy_scan_nhits);
        uint32_t nearest = 0;
        float nearest_d2 = 0.0f;
        for (uint32_t i = 0; i < g_proxy_scan_nhits; i++) {
            const uint32_t o = g_proxy_scan_hits[i];
            const float px = kernel::G<float>(o + 0x40);
            const float py = kernel::G<float>(o + 0x44);
            const float pz = kernel::G<float>(o + 0x48);
            const float dx = px - lx, dy = py - ly, dz = pz - lz;
            const float d2 = dx * dx + dy * dy + dz * dz;
            LOGI("bridge: proxy scan ped %08X skel %08X pos %.1f %.1f "
                 "%.1f dist %.0f", o, kernel::G<uint32_t>(o + 0x608),
                 px, py, pz, __builtin_sqrtf(d2));
            if (!nearest || d2 < nearest_d2) {
                nearest = o;
                nearest_d2 = d2;
            }
        }
        if (nearest && !g_proxy_ped) {
            g_proxy_ped = nearest;
            // Dump-diff measurement (the lab could not separate
            // the live transform from the placement records by
            // statics alone): snapshot the whole 0x76C object and
            // its skeleton now; the pump snapshots again ~6 s
            // later, while the ped walks its path, and logs every
            // dword that changed. No writes this round.
            ProxyPedSnapshot();
            for (uint32_t off = 0; off < 0x80; off += 0x10) {
                LOGI("bridge: proxy ped obj +%03X %08X %08X %08X %08X",
                     off, kernel::G<uint32_t>(nearest + off),
                     kernel::G<uint32_t>(nearest + off + 4),
                     kernel::G<uint32_t>(nearest + off + 8),
                     kernel::G<uint32_t>(nearest + off + 0xC));
            }
        }
    }
    logx::Flush();
}

void PortProxyRequestPed() {}

std::atomic<int> g_proxy_net_req{-1};
void PortProxyNetRequest(int) {}

void ProxySpawnPed(X86Context& ctx) {
    auto step = [](const char* what, uint32_t a, uint32_t b) {
        LOGI("bridge: proxy ped step %s %08X %08X", what, a, b);
        logx::Flush();
    };
    if (g_proxy_ped) {
        LOGI("bridge: proxy ped - ped %08X already spawned (node %u)",
             g_proxy_ped, g_proxy_ped_node);
        return;
    }
    const uint32_t mgr = kernel::G<uint32_t>(kSkaterManagerPtr);
    if (!mgr) {
        LOGI("bridge: proxy ped - no skater manager yet");
        return;
    }
    auto call = [&](uint32_t fn, uint32_t ecx, std::initializer_list<uint32_t> args) {
        ctx.ecx = ecx;
        return kernel::CallGuest(ctx, fn, args);
    };
    const uint32_t mgr34 = kernel::G<uint32_t>(mgr + 0x34);
    const uint32_t arr = call(0x1EDF0, 0, {0x192CB8, 0, mgr34});
    // The array object is {elements, ?, count} - sub_0008BF90 reads
    // its loop bound from [array+0x08]. The first build's check
    // mistook that count for a type flag and rejected a good array
    // (device log, beta-1.164: array 82002438 turned away).
    const uint32_t count = arr ? kernel::G<uint32_t>(arr + 0x08) : 0;
    step("node array", arr, count);
    if (!arr || !kernel::G<uint32_t>(arr) || count == 0 || count > 20000) {
        LOGI("bridge: proxy ped - node array implausible (%08X)", arr);
        logx::Flush();
        return;
    }
    const uint32_t elems = kernel::G<uint32_t>(arr);
    // Scratch for the member getter's output item (the class
    // checksum lands in its first dword, as the creator reads it).
    const uint32_t scratch = call(0x11030, 0, {64});
    step("scratch", scratch, elems);
    if (!scratch || scratch < 0x10000 || (scratch & 0xF)) {
        LOGI("bridge: proxy ped - scratch allocation failed (%08X)", scratch);
        logx::Flush();
        return;
    }
    // The beta-1.165 run proved the class scan (exactly 122
    // pedestrian nodes in College) and disproved the +0x394 slot:
    // every pedestrian carries a parse-time record pointer there,
    // not the created object. Created objects are found the
    // framework's way - by NAME, through sub_00056750, which walks
    // the object managers. So: pick the pedestrian nearest the
    // player (its struct's Position member against the local
    // skater's), look its object up by name, create it through the
    // node creator only if the lookup comes back empty, then look
    // it up again.
    const uint32_t local = ProxyLocalSkater(mgr);
    if (!local) {
        LOGI("bridge: proxy ped - no local skater yet");
        return;
    }
    const float lx = kernel::G<float>(local + 0x40);
    const float ly = kernel::G<float>(local + 0x44);
    const float lz = kernel::G<float>(local + 0x48);
    uint32_t best = 0, best_idx = 0, best_name = 0;
    float best_d2 = 0.0f;
    uint32_t peds = 0;
    // By-name census (beta-1.167 follow-up): the diagnostic showed
    // the creator's gate CLEAR (member present, mode 1, not a net
    // session) and its tail run, yet the object landed in neither
    // the name managers nor the +0x38 registry. Before blaming the
    // creation, check the registry assumption itself: how many of
    // the level's pedestrians - including ones the game spawned on
    // its own - resolve by name at all?
    uint32_t resolved = 0, first_obj = 0, first_name = 0;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t strct = kernel::G<uint32_t>(elems + i * 4);
        if (!strct || strct < 0x10000 || (strct & 0x3)) break;
        call(0x1CF80, strct, {0x12B4E660, scratch, 0});
        const uint32_t cls = kernel::G<uint32_t>(scratch);
        if (cls != 0xA0DFAC98 && cls != 0x061A741E) continue;
        peds++;
        {
            call(0x1CF80, strct, {0xA1DC81F9, scratch, 0});
            const uint32_t nm = kernel::G<uint32_t>(scratch);
            const uint32_t o = call(0x56750, 0, {nm});
            if (o) {
                resolved++;
                if (!first_obj) { first_obj = o; first_name = nm; }
            }
        }
        call(0x1CF80, strct, {0xB9D31B0A, scratch, 0});
        const float px = kernel::G<float>(scratch);
        const float py = kernel::G<float>(scratch + 4);
        const float pz = kernel::G<float>(scratch + 8);
        const float dx = px - lx, dy = py - ly, dz = pz - lz;
        const float d2 = dx * dx + dy * dy + dz * dz;
        if (!best || d2 < best_d2) {
            call(0x1CF80, strct, {0xA1DC81F9, scratch, 0});
            best = strct;
            best_idx = i;
            best_name = kernel::G<uint32_t>(scratch);
            best_d2 = d2;
        }
    }
    step("nearest pedestrian", best_idx, best_name);
    LOGI("bridge: proxy ped - %u pedestrians, nearest at %.0f units",
         peds, __builtin_sqrtf(best_d2));
    LOGI("bridge: proxy ped - by-name census: %u of %u resolve, first %08X "
         "at %08X", resolved, peds, first_name, first_obj);
    if (first_obj) {
        LOGI("bridge: proxy ped - live ped skeleton %08X",
             kernel::G<uint32_t>(first_obj + 0x608));
        for (uint32_t off = 0; off < 0x80; off += 0x10) {
            LOGI("bridge: proxy ped live +%03X %08X %08X %08X %08X", off,
                 kernel::G<uint32_t>(first_obj + off),
                 kernel::G<uint32_t>(first_obj + off + 4),
                 kernel::G<uint32_t>(first_obj + off + 8),
                 kernel::G<uint32_t>(first_obj + off + 0xC));
        }
        logx::Flush();
    }
    if (!best) {
        logx::Flush();
        return;
    }
    // The slot (the lab trace that closed the hunt): sub_0008DC40
    // resolves a per-node slot with sub_000E0790(index) - an
    // element of the level struct's member-0xC472ECC5 array -
    // allocates the 0x76C-byte character, and sub_0008DA80 links
    // it into the slot through the slot's own vtable, then spawns
    // the ped's script object (vtable 0x193204) and stores it at
    // [obj+0x768]. So the created character is reachable from the
    // slot: scan the slot's fields for a pointer whose +0x768
    // holds that script object. Create through the game's own
    // door (sub_000D7A90) first if the slot is still empty.
    const uint32_t slot = call(0xE0790, 0, {best_idx});
    step("slot", slot, best_idx);
    auto find_obj = [&]() -> uint32_t {
        if (!slot || slot < 0x10000) return 0;
        for (uint32_t off = 0; off < 0x40; off += 4) {
            const uint32_t p = kernel::G<uint32_t>(slot + off);
            if (p < 0x10000 || (p & 0x3)) continue;
            const uint32_t script = kernel::G<uint32_t>(p + 0x768);
            if (script >= 0x10000 && !(script & 0x3) &&
                kernel::G<uint32_t>(script) == 0x00193204)
                return p;
        }
        return 0;
    };
    uint32_t obj = find_obj();
    step("obj in slot before", obj, 0);
    if (!obj) {
        call(0xD7A90, 0, {best_idx});
        obj = find_obj();
        step("obj in slot after create", obj, 0);
    }
    if (slot && slot >= 0x10000) {
        for (uint32_t off = 0; off < 0x40; off += 0x10) {
            LOGI("bridge: proxy ped slot +%02X %08X %08X %08X %08X", off,
                 kernel::G<uint32_t>(slot + off),
                 kernel::G<uint32_t>(slot + off + 4),
                 kernel::G<uint32_t>(slot + off + 8),
                 kernel::G<uint32_t>(slot + off + 0xC));
        }
    }
    if (!obj) {
        LOGI("bridge: proxy ped - no character in slot for node %u",
             best_idx);
        logx::Flush();
        return;
    }
    g_proxy_ped = obj;
    g_proxy_ped_node = best_idx;
    LOGI("bridge: proxy ped - object %08X skeleton %08X", obj,
         kernel::G<uint32_t>(obj + 0x608));
    for (uint32_t off = 0; off < 0x80; off += 0x10) {
        LOGI("bridge: proxy ped obj +%03X %08X %08X %08X %08X", off,
             kernel::G<uint32_t>(obj + off),
             kernel::G<uint32_t>(obj + off + 4),
             kernel::G<uint32_t>(obj + off + 8),
             kernel::G<uint32_t>(obj + off + 0xC));
    }
    logx::Flush();
}

// Round 4 (section 402): run CA020's creation branch directly - the
// setter itself cannot add a skater (section 398), but its branch
// can, replayed step for step with the genuine arguments the boot
// call used (section 400): slot for the profile, core registration,
// the 0x3880 block, init, post-init, the creation script event while
// the gate byte is clear, the list node, the insert, the binding
// pass. The tail of the branch (the C87F0/A53C0/E0BE0 chain) wires
// the CURRENT skater and is left out on purpose - the proxy must
// not become current. The proxy is then parked beside the local
// skater (position at +0x40, section 400) so the proof is visible.
void ProxySpawnProxy(X86Context& ctx) {
    // Round 5 (section 405): every step logs and flushes. Beta-1.139
    // died about a second after the press with no proxy line in the log
    // at all - the tail of the log buffer died with the process - so
    // this round leaves a flushed marker after each guest call and
    // the last marker names the step that poisons the game.
    auto step = [](const char* what, uint32_t a, uint32_t b) {
        LOGI("bridge: proxy spawn step %s %08X %08X", what, a, b);
        logx::Flush();
    };
    const uint32_t mgr = kernel::G<uint32_t>(kSkaterManagerPtr);
    const uint32_t local = mgr ? ProxyLocalSkater(mgr) : 0;
    step("begin mgr/local", mgr, local);
    if (!mgr || !local) {
        LOGI("bridge: proxy spawn - no local skater yet");
        return;
    }
    if (g_proxy_proxy) {
        LOGI("bridge: proxy spawn - proxy %08X already spawned", g_proxy_proxy);
        return;
    }
    if (g_proxy_init_for != local) {
        LOGI("bridge: proxy spawn - no captured init recipe for skater %08X", local);
        return;
    }
    auto call = [&](uint32_t fn, uint32_t ecx, std::initializer_list<uint32_t> args) {
        ctx.ecx = ecx;
        return kernel::CallGuest(ctx, fn, args);
    };
    const uint32_t prof = g_proxy_init_args[0];
    const uint32_t slot = call(0xC8E00, mgr, {prof});
    step("slot", slot, prof);
    // Section 409: NO registration call. Reading F7B50's body showed
    // it appends its argument to the core object's array and points
    // [core+0x84] at the new entry - and F7A90 (the allocator's inner
    // call) dispatches through [[core+0x84]] as the CURRENT heap.
    // Beta-1.140 appended 1 and beta-1.141 appended 0; both times the
    // current-heap pointer was clobbered and the allocator returned
    // garbage or nothing. In a level the current heap is already the
    // right one, so the allocator (which loads the core object
    // itself) is called directly, and the per-slot table value at
    // [core + slot*4 + 0x134] is only READ for A15B0's arg2.
    const uint32_t core = kernel::G<uint32_t>(0x2D09E4);
    const uint32_t table = core ? kernel::G<uint32_t>(core + slot * 4 + 0x134) : 0;
    step("core/table", core, table);
    const uint32_t block = call(0x11030, 0, {kSkaterObjectSize});
    step("alloc block", block, 0);
    if (!block || block < 0x10000 || (block & 0xF)) {
        LOGI("bridge: proxy spawn - allocation failed or implausible (%08X)", block);
        logx::Flush();
        return;
    }
    const uint32_t flag = call(0xBAE60, mgr + 0xA8, {});
    step("flag", flag, 0);
    call(0xA15B0, block,
         {prof, table, mgr + 0x3C, g_proxy_init_args[3], g_proxy_init_args[4], slot, flag});
    step("init done", block, kernel::G<uint32_t>(block + 0x14));
    call(0xB1C70, block, {});
    step("post-init done", block, 0);
    // Section 451: the creation event is REMOVED again - as a
    // controlled experiment this time, not a theory. Section 441
    // restored it because the no-event builds died on the
    // 0x340020 guard-page crash and the one event build (1.150)
    // did not; section 450 has since shown that crash family was
    // the node-create flood's heap churn, and the flood is now
    // vetoed dead (beta-1.160: node 3312 created exactly once).
    // What remains in the event builds is the stall: the script
    // engine freezes ~20 s after the spawn, steps halted, waiting.
    // The event is what starts the proxy's stock skater script;
    // if this build survives, the stall is that script waiting on
    // a state an unlisted skater never reaches, and the module
    // drives its proxies without the stock script - which was the
    // design all along. If it still stalls, the event is
    // exonerated for good and the hunt moves to the wait itself.
    step("creation event skipped (s451)", block, 0);
    // Section 427: THE UNLISTED PROXY. Fourteen rounds of evidence
    // now point one way: every failure mode (the 40 s stall, the
    // allocator trap, the delayed T-pose that takes the player's own
    // skater down ~19 s after a clean spawn in beta-1.149's video)
    // tracks the proxy's presence IN the manager's roster, whose
    // systems iterate it expecting a session record it does not
    // have. The proxy never needed the roster, so: no node, no
    // insert, no tail. The bridge keeps the pointer, force-creates the lazy
    // component, parks the proxy beside the local skater, and the
    // dump prints it as skater 7. If an unlisted skater renders,
    // phase 1 is done in the shape the module was designed for.
    kernel::G<uint32_t>(block + 0x14) = 1;
    call(0x821D0, block, {2});
    step("component ensure", kernel::G<uint32_t>(block + 0x614),
         kernel::G<uint32_t>(block + 0x64));
    // Section 439: NO state clone. The clone is convicted by a
    // direct A/B across the device logs: beta-1.150 (unlisted, no
    // clone) kept the scene drawing at full census until its
    // separate stall, while every clone build (1.152, 1.154,
    // 1.155) collapses the draw census to a frozen 5,100 within
    // seconds of the spawn, and the 0x340020 crash exists only in
    // clone-era logs. Filling the proxy's animation tables by
    // transplant wakes a system that kills the scene. The proxy
    // keeps the state its own init gives it (its array was already
    // filling on its own in beta-1.151); its pose will be driven
    // through the component's own playback, not by transplant.
    step("no clone", kernel::G<uint32_t>(block + 0x64),
         kernel::G<uint32_t>(block + 0xAE8));
    kernel::G<uint8_t>(block + 0x3538) = 0;
    kernel::G<float>(block + 0x40) = kernel::G<float>(local + 0x40) + 300.0f;
    // Section 446: back at the surface for the flood-veto test -
    // beta-1.158 parked the proxy 1500 units below the level and
    // the flood ran anyway (section 445), so proximity is not the
    // mechanism; the proxy stands beside the player again, where
    // the veto test can also show it.
    kernel::G<float>(block + 0x44) = kernel::G<float>(local + 0x44);
    kernel::G<float>(block + 0x48) = kernel::G<float>(local + 0x48);
    // Section 433: beta-1.152's dump found the proxy at (0,0,0)
    // 2.3 s after the spawn - something in the game zeroes or
    // restarts the unlisted object. The pump now re-pins the park
    // position (and the gate byte) every frame, which is also the
    // exact shape the real module takes: a snapshot write per tick.
    g_proxy_park[0] = kernel::G<float>(block + 0x40);
    g_proxy_park[1] = kernel::G<float>(block + 0x44);
    g_proxy_park[2] = kernel::G<float>(block + 0x48);
    g_proxy_proxy = block;
    LOGI("bridge: proxy spawn - unlisted proxy %08X slot %u gate %u key %08X",
         block, slot, unsigned(kernel::G<uint8_t>(block + 0x3538)),
         kernel::G<uint32_t>(block + 0x14));
    logx::Flush();
    ProxyCensus();
    return;
    // Section 411: the manager's list is a keyed map and 2FF40
    // refuses a duplicate key (returns 0). The key is the skater's
    // profile index at +0x14 - the local skater already holds 0, so
    // beta-1.142's insert was refused and the proxy never listed.
    // The proxy keeps the local profile's appearance (that is what
    // A15B0 loaded) but takes the free key 1 for the list.
    kernel::G<uint32_t>(block + 0x14) = 1;
    const uint32_t node = call(0x93680, block, {});
    step("node", node, 0);
    if (node) {
        kernel::G<uint32_t>(node + 0x08) = kernel::G<uint32_t>(block + 0x14);
        call(0x2FF40, mgr + 0x7C, {node});
    }
    step("inserted", node, unsigned(ProxyListed(mgr, block)));
    // Section 414: CA020's tail, which the replay skipped. C87F0 and
    // A53C0 both open with the session singleton - they are the
    // session-record wiring, and beta-1.143's BindWatch line showed
    // the cost of skipping them: the proxy's record-table value at
    // manager+0x8A8+idx*4 stayed FFFFFFFF, its animation tables
    // stayed empty, and no model ever rendered. CA020 gates the tail
    // on BAE60, but that gate tracks its front-end caller (creation
    // only ever happens there); a mid-level creation needs the tail
    // regardless. Chaining mirrors the generated code: the record
    // lookup by the skater's key, the apply call when it hits, the
    // 0x198F90 event, the lookup again. E0BE0 (restart placement)
    // is still left out - its stack-struct contract is unread.
    const uint32_t key = kernel::G<uint32_t>(block + 0x14);
    // Section 420: the active-heap pointer [core+0x84] is watched
    // across the tail and restored at the end. Evidence: in 1.144
    // (tail + the F7B80 pop) the player's skater T-posed only
    // briefly; in 1.146 (tail, no pop) the player AND every ped
    // T-posed for good; in 1.145 the pop restored a stale entry and
    // the allocator trapped. One model fits all three: something in
    // the tail switches the active heap, and animation allocations
    // afterwards land in the wrong one. A bridge-side save/restore
    // is deterministic where the game's own pop is history-bound.
    const uint32_t core_obj = kernel::G<uint32_t>(0x2D09E4);
    const uint32_t heap_before = core_obj ? kernel::G<uint32_t>(core_obj + 0x84) : 0;
    step("heap before tail", heap_before, core_obj);
    const uint32_t rec = call(0xC87F0, mgr, {key});
    step("record lookup", rec,
         core_obj ? kernel::G<uint32_t>(core_obj + 0x84) : 0);
    if (rec != 0xFFFFFFFFu) {
        call(0xA53C0, block, {rec});
        step("record apply done", block,
             core_obj ? kernel::G<uint32_t>(core_obj + 0x84) : 0);
    }
    // Section 425: the 0x198F90 event is OUT for this round. It is
    // the one tail step every T-pose build shares and the no-tail
    // build lacks, and in CA020 it runs with ecx = the skater, not
    // the manager. The bisect reads three things at once: whether
    // the player's T-pose goes with it, whether the game still
    // places the proxy (placement may be the event's doing), and
    // whether the record/component steps stand on their own.
    step("event 198F90 skipped", 0,
         core_obj ? kernel::G<uint32_t>(core_obj + 0x84) : 0);
    const uint32_t rec2 = call(0xC87F0, mgr, {key});
    step("record lookup 2", rec2,
         core_obj ? kernel::G<uint32_t>(core_obj + 0x84) : 0);
    if (core_obj && heap_before) {
        const uint32_t heap_now = kernel::G<uint32_t>(core_obj + 0x84);
        if (heap_now != heap_before) {
            kernel::G<uint32_t>(core_obj + 0x84) = heap_before;
            step("heap restored", heap_before, heap_now);
        }
    }
    call(0xC9B70, mgr, {});
    step("bind pass done", 0, 0);
    // CA020 runs one more branch for key 1 exactly (the second
    // skater): a global query, then an activation call carrying the
    // 1.0f the E0BE0 struct held. Mirrored with the same constant.
    if (key == 1) {
        const uint32_t q = call(0xD9D80, 0, {0, 0});
        step("key1 query", q, 0);
        if (q & 0xFF) {
            call(0x97B30, block, {0x3F800000});
            step("key1 activate done", block, 0);
        }
    }
    // Section 423: drive the proxy the way the design always
    // intended - ourselves. The +0x614 component is lazy (sub_000821D0 creates
    // it on first need, type 2 from the skater state machine's own
    // call sites); the proxy's machine never runs, so the need never
    // fires. Fire it from here and let the dump judge the result.
    call(0x821D0, block, {2});
    step("component ensure", kernel::G<uint32_t>(block + 0x614),
         kernel::G<uint32_t>(block + 0x64));
    // Section 418: no F7B80 here. Round 10 added it as symmetry with
    // CA020's ending, but CA020's F7B80 pairs with its own F7B50 heap
    // push - and the replay deliberately never pushes (section 409).
    // An unpaired pop restores a stale heap entry into [core+0x84],
    // and the allocator dispatcher at F7A90 then calls through it:
    // beta-1.145 trapped exactly there (indirect call to 80000000,
    // return 000F7AB2) 50 ms after the spawn, with garbage list
    // nodes beside the proxy. The 1.143 sessions, which had no tail
    // at all, never showed the F7AB2 site.
    // Section 411: A15B0 leaves the gate byte set on the new skater
    // (beta-1.142's proxy read gate 1). Two gate-set skaters would
    // fight over the local binding - the proxy is not local, so its
    // gate is cleared last, after every step that might set it.
    kernel::G<uint8_t>(block + 0x3538) = 0;
    kernel::G<float>(block + 0x40) = kernel::G<float>(local + 0x40) + 300.0f;
    kernel::G<float>(block + 0x44) = kernel::G<float>(local + 0x44);
    kernel::G<float>(block + 0x48) = kernel::G<float>(local + 0x48);
    g_proxy_proxy = block;
    LOGI("bridge: proxy spawn - proxy %08X slot %u node %08X gate %u key %08X listed %d",
         block, slot, node, unsigned(kernel::G<uint8_t>(block + 0x3538)),
         kernel::G<uint32_t>(block + 0x14), int(ProxyListed(mgr, block)));
    logx::Flush();
    ProxyCensus();
}

void ProxyDumpSkaters() {
    const uint32_t mgr = kernel::G<uint32_t>(kSkaterManagerPtr);
    if (!mgr) {
        LOGI("bridge: proxy dump - no skater manager yet");
        return;
    }
    int count = 0;
    for (uint32_t node = kernel::G<uint32_t>(mgr + 0x88); node && count < 32;
         node = kernel::G<uint32_t>(node + 0x0C)) {
        const uint32_t skater = kernel::G<uint32_t>(node + 0x04);
        if (skater == 0xFFFFFFFFu || !skater) break;
        const uint32_t key = kernel::G<uint32_t>(skater + 0x14);
        const unsigned gate = kernel::G<uint8_t>(skater + 0x3538);
        LOGI("bridge: proxy dump - skater %d key %08X gate %u at %08X begin", count, key,
             gate, skater);
        char line[320];
        for (uint32_t off = 0; off < kSkaterObjectSize; off += 64) {
            int n = std::snprintf(line, sizeof(line), "proxy %d +%04X:", count, off);
            for (uint32_t w = 0; w < 16; w++)
                n += std::snprintf(line + n, sizeof(line) - size_t(n), " %08X",
                                   kernel::G<uint32_t>(skater + off + w * 4));
            LOGI("bridge: %s", line);
        }
        LOGI("bridge: proxy dump - skater %d end", count);
        count++;
    }
    if (!count) LOGI("bridge: proxy dump - no skaters listed, mgr %08X", mgr);
    // Section 427: the unlisted proxy is not in the loop above; dump
    // it as skater 7 so the same diff tooling reads it.
    if (g_proxy_proxy && !ProxyListed(mgr, g_proxy_proxy)) {
        const uint32_t skater = g_proxy_proxy;
        LOGI("bridge: proxy dump - skater 7 key %08X gate %u at %08X begin",
             kernel::G<uint32_t>(skater + 0x14),
             unsigned(kernel::G<uint8_t>(skater + 0x3538)), skater);
        char line[320];
        for (uint32_t off = 0; off < kSkaterObjectSize; off += 64) {
            int n = std::snprintf(line, sizeof(line), "proxy 7 +%04X:", off);
            for (uint32_t w = 0; w < 16; w++)
                n += std::snprintf(line + n, sizeof(line) - size_t(n), " %08X",
                                   kernel::G<uint32_t>(skater + off + w * 4));
            LOGI("bridge: %s", line);
        }
        LOGI("bridge: proxy dump - skater 7 end");
    }
    // Section 416: the session side of the same picture. The record
    // table at manager+0x8A8 (eight slots), the per-skater floats at
    // manager+0x518, the first four session records (record i lives
    // at singleton + i*0x78, the formula BindWatch uses), and the
    // local skater's +0x614 component object - the one the proxy
    // never grows. One dump now answers where the proxy's record
    // should live and what the missing component is.
    {
        char line[320];
        int n = std::snprintf(line, sizeof(line), "pbrectab mgr %08X:", mgr);
        for (uint32_t i = 0; i < 8; i++)
            n += std::snprintf(line + n, sizeof(line) - size_t(n), " %08X",
                               kernel::G<uint32_t>(mgr + 0x8A8 + i * 4));
        LOGI("bridge: %s", line);
        n = std::snprintf(line, sizeof(line), "pbf518 mgr %08X:", mgr);
        for (uint32_t i = 0; i < 8; i++)
            n += std::snprintf(line + n, sizeof(line) - size_t(n), " %08X",
                               kernel::G<uint32_t>(mgr + 0x518 + i * 4));
        LOGI("bridge: %s", line);
        const uint32_t singleton = kernel::G<uint32_t>(0x27D2CC);
        LOGI("bridge: proxy dump - session singleton %08X", singleton);
        if (singleton) {
            for (uint32_t r = 0; r < 4; r++) {
                const uint32_t rec = singleton + r * 0x78;
                for (uint32_t off = 0; off < 0x78; off += 64) {
                    n = std::snprintf(line, sizeof(line), "pbrec %u +%02X:", r, off);
                    for (uint32_t w = 0; w < 16 && off + w * 4 < 0x78; w++)
                        n += std::snprintf(line + n, sizeof(line) - size_t(n),
                                           " %08X",
                                           kernel::G<uint32_t>(rec + off + w * 4));
                    LOGI("bridge: %s", line);
                }
            }
        }
        uint32_t local = 0;
        for (uint32_t node = kernel::G<uint32_t>(mgr + 0x88); node;
             node = kernel::G<uint32_t>(node + 0x0C)) {
            const uint32_t skater = kernel::G<uint32_t>(node + 0x04);
            if (skater == 0xFFFFFFFFu || !skater) break;
            if (kernel::G<uint8_t>(skater + 0x3538)) {
                local = skater;
                break;
            }
        }
        const uint32_t comp = local ? kernel::G<uint32_t>(local + 0x614) : 0;
        LOGI("bridge: proxy dump - local +0x614 component %08X", comp);
        if (comp) {
            for (uint32_t off = 0; off < 0x80; off += 64) {
                n = std::snprintf(line, sizeof(line), "pbcomp +%02X:", off);
                for (uint32_t w = 0; w < 16; w++)
                    n += std::snprintf(line + n, sizeof(line) - size_t(n), " %08X",
                                       kernel::G<uint32_t>(comp + off + w * 4));
                LOGI("bridge: %s", line);
            }
        }
    }
}

void PortNetPump(X86Context& ctx) {
    // Section 433: hold the unlisted proxy at its park position.
    // Section 437: the +0x2710 transform mirror is pinned too -
    // beta-1.154's dump showed it stuck at (0,0,0) (identity
    // rotation, stale translation) while +0x40 read the park spot:
    // the per-frame skater update that maintains the mirror never
    // runs for an unlisted object, and the scene reads the mirror.
    if (g_proxy_proxy) {
        // Section 455: follow mode. The frozen park went stale the
        // moment the player moved (beta-1.161's proxy ended up
        // pinned in the air above a roof, never seen), so the pin
        // target is recomputed from the local skater every frame:
        // the proxy stands 300 units to the player's side, on the
        // player's own floor height. This is also the shape the
        // real module takes - a driven position per tick - with
        // the snapshot source swapped for the network later.
        float tx = g_proxy_park[0], ty = g_proxy_park[1], tz = g_proxy_park[2];
        const uint32_t fmgr = kernel::G<uint32_t>(kSkaterManagerPtr);
        const uint32_t flocal = fmgr ? ProxyLocalSkater(fmgr) : 0;
        if (flocal) {
            tx = kernel::G<float>(flocal + 0x40) + 300.0f;
            ty = kernel::G<float>(flocal + 0x44);
            tz = kernel::G<float>(flocal + 0x48);
        }
        kernel::G<float>(g_proxy_proxy + 0x40) = tx;
        kernel::G<float>(g_proxy_proxy + 0x44) = ty;
        kernel::G<float>(g_proxy_proxy + 0x48) = tz;
        kernel::G<float>(g_proxy_proxy + 0x2710) = tx;
        kernel::G<float>(g_proxy_proxy + 0x2714) = ty;
        kernel::G<float>(g_proxy_proxy + 0x2718) = tz;
        kernel::G<uint8_t>(g_proxy_proxy + 0x3538) = 0;
        // Once a second, count the proxy's animation nodes in an
        // active state (the +0xAE8 tree's per-node state fields,
        // zero on the proxy in every dump so far while the local
        // skater's read 1/2): the pose hunt's vital sign.
        static int s_pb_tick = 0;
        if (++s_pb_tick >= 60) {
            s_pb_tick = 0;
            int active = 0;
            for (uint32_t k = 0; k < 16; k++) {
                const uint32_t node = g_proxy_proxy + 0xAE8 + k * 0xC0;
                if (kernel::G<uint32_t>(node + 0x1C) ||
                    kernel::G<uint32_t>(node + 0x64))
                    active++;
            }
            LOGI("bridge: proxy follow - proxy nodes active %d/16", active);
        }
    }
    BindWatch();
    if (g_proxy_spawn_req.exchange(false)) ProxySpawnProxy(ctx);
    {
        const int net_req = g_proxy_net_req.exchange(-1);
        if (net_req == 1 || net_req == 2) {
            if (net_req == 1) portnet::StartHost();
            else portnet::StartJoin();
            // A session adopts its proxy automatically: run
            // the same walker hunt the ped button starts.
            ProxySpawnPed(ctx);
            if (!g_proxy_scan_active && g_proxy_hunt_stage == 0) {
                g_proxy_scan_active = true;
                g_proxy_scan_mode = 3;
                g_proxy_hunt_stage = 1;
                g_proxy_hunt_na = 0;
                g_proxy_scan_cursor = 0x80000000;
                g_proxy_scan_nhits = 0;
            }
        } else if (net_req == 0) {
            portnet::Stop();
        }
        if (portnet::Active()) {
            float lp[3];
            if (ProxyPlayerPos(lp)) {
                const uint32_t mgr = kernel::G<uint32_t>(0x27D714);
                const uint32_t head =
                    mgr ? kernel::G<uint32_t>(mgr + 0x88) : 0;
                const uint32_t skater =
                    head ? kernel::G<uint32_t>(head + 0x04) : 0;
                float facing = 0.0f;
                if (skater && skater != 0xFFFFFFFF)
                    facing = __builtin_atan2f(
                        kernel::G<float>(skater + 0x2730),
                        kernel::G<float>(skater + 0x2738));
                portnet::SetLocalPose(lp, facing);
            }
        }
    }
    if (g_proxy_ped_req.exchange(false)) {
        ProxySpawnPed(ctx);
        if (!g_proxy_scan_active && g_proxy_hunt_stage == 0) {
            g_proxy_scan_active = true;
            g_proxy_scan_mode = 3;
            g_proxy_hunt_stage = 1;
            g_proxy_hunt_na = 0;
            g_proxy_scan_cursor = 0x80000000;
            g_proxy_scan_nhits = 0;
        }
    }
    if (g_proxy_hunt_stage == 2 && ++g_proxy_hunt_wait >= 300) {
        g_proxy_hunt_stage = 3;
        g_proxy_scan_active = true;
        g_proxy_scan_cursor = 0x80000000;
        g_proxy_scan_nhits = 0;
    }
    if (g_proxy_scan_active) ProxyScanStep();
    if (g_proxy_ped) {
        // The ped's vital sign, once a second: its position at
        // +0x40. A live ped walks its path, so the numbers move.
        static int s_ped_tick = 0;
        if (++s_ped_tick >= 60) {
            s_ped_tick = 0;
            LOGI("bridge: proxy ped - pos %.1f %.1f %.1f",
                 kernel::G<float>(g_proxy_ped + 0x40),
                 kernel::G<float>(g_proxy_ped + 0x44),
                 kernel::G<float>(g_proxy_ped + 0x48));
        }
        if (g_proxy_snap_stage == 1 && ++g_proxy_snap_wait >= 360)
            ProxyPedDiff();
        if (g_proxy_drive) ProxyPedDrive();
    }
    if (g_proxy_dump_req.exchange(false)) ProxyDumpSkaters();
    SyncOnlineLoadscrn();
    // The Port Settings screens' dynamic texts (section 145).
    if (g_bind_screen == 0 || g_bind_screen == 1) {
        const int rows = g_bind_screen == 0 ? controls::kActionCount
                                            : controls::kStickDown + 1;
        for (int i = 0; i < 24; i++) {
            char text[48] = "";
            if (i < rows) ComposeBindText(g_bind_screen, i, text, sizeof(text));
            // The first rows are logged on change: the mapping
            // screens' values were wrong on device once with no
            // host-side trace of what was composed (section 151).
            if (i < 2 && std::strcmp(text, g_bind_text_shown[i]) != 0)
                LOGI("bridge: bind kind %d row %d pad %d key %d -> '%s'",
                     g_bind_screen, i, int(controls::Prof().pad[i]),
                     int(controls::Prof().key[i]), text);
            char nm[24];
            std::snprintf(nm, sizeof(nm), "port_bind_text_%d", i);
            WriteUiText(ResolveTextBuf(ctx, nm), g_bind_text_shown[i],
                        sizeof(g_bind_text_shown[i]), text);
        }
    }
    // The mapping screens carry their own refresher (a SpawnScript
    // from inside the screen build), but that chain has several
    // guest-side links and the values reached the rows unreliably
    // (section 269): the pump drives the same refresh scripts
    // itself, a few frames after a mapping screen opens and again
    // half a second later, through the live-object spawn the
    // keyboard and the room join already use. The pushes are
    // idempotent, so the screen's own spawn staying alive costs
    // nothing.
    {
        static int s_bind_seen = 2;
        static int s_bind_age = 0;
        if (g_bind_screen != s_bind_seen) {
            s_bind_seen = g_bind_screen;
            s_bind_age = 0;
        }
        if ((s_bind_seen == 0 || s_bind_seen == 1) &&
            (++s_bind_age == 3 || s_bind_age == 33))
            game::SpawnScriptOnLive(ctx, QbKey(s_bind_seen == 0
                                                   ? "port_bind_refresh_pad"
                                                   : "port_bind_refresh_key"));
    }
    CapturePoll(ctx);
    char mtext[64];
    ComposeMusicText(mtext, sizeof(mtext));
    WriteUiText(ResolveTextBuf(ctx, "port_music_text"), g_music_text_shown,
                sizeof(g_music_text_shown), mtext);
    WriteUiText(ResolveTextBuf(ctx, "port_version_text"), g_version_text_shown,
                sizeof(g_version_text_shown), "THPS4 " BUILD_VERSION);
    // The current player name, mirrored fresh from the game's own
    // current_skater_name global: a room takes its host's player name
    // (no typing screen), and a script passing the global to
    // PortNetAct delivers a name reference, not the string - so the
    // handler reads the name from this mirror instead.
    if (const uint32_t name_buf = ResolveTextBuf(ctx, "current_skater_name")) {
        size_t n = 0;
        while (n + 1 < sizeof(g_player_name)) {
            const char c = char(kernel::G<uint8_t>(name_buf + uint32_t(n)));
            if (!c) break;
            g_player_name[n++] = c;
        }
        g_player_name[n] = 0;
    }
    const std::vector<netplay::RoomInfo> rooms =
        HostingOwnRoom() ? std::vector<netplay::RoomInfo>{} : netplay::Rooms();
    // The room-name keyboard's seed (section 382): the name the
    // host last gave a room, or his skater name while he has never
    // named one - mirrored into its padded global like the room
    // rows, only when it changes.
    {
        char seed[40];
        const std::string& saved = app::Get().room_name;
        std::snprintf(seed, sizeof(seed), "%s",
                      saved.empty() ? g_player_name : saved.c_str());
        if (std::strcmp(seed, g_room_seed_shown) != 0) {
            if (const uint32_t buf = ResolveTextBuf(ctx, "port_room_name_seed")) {
                for (size_t n = 0;; n++) {
                    kernel::G<uint8_t>(buf + uint32_t(n)) = uint8_t(seed[n]);
                    if (!seed[n]) break;
                }
                // The keyboard seeds its edit field from the
                // string's stored length, not its NUL - and the
                // authored literal is 32 spaces, so a text-only
                // mirror left the field full of spaces the player
                // had to delete first (Connor, beta-1.131). The
                // length word sits right before the text, in the
                // file's own layout. Write it only while it reads
                // as a length this buffer can hold (the authored
                // 33, or a shorter one of our own earlier writes);
                // anything else means a different layout, and the
                // word is left alone. The first read is logged so
                // a device round can confirm the layout.
                const uint32_t stored = kernel::G<uint32_t>(buf - 4);
                static bool seed_len_logged = false;
                if (!seed_len_logged) {
                    seed_len_logged = true;
                    LOGI("bridge: room name seed length word reads %u", stored);
                    // the word before the text is the previous
                    // pool string's tail, not a length (beta-1.132
                    // read back 0x00202020 - spaces and a NUL), so
                    // the length the keyboard copies by lives in
                    // the string's symbol instead: dump the symbol
                    // once, and the cell that reads as a length
                    // names itself (section 386)
                    const uint32_t sym = kernel::CallGuest(
                        ctx, kLookupSymbol, {QbKey("port_room_name_seed")});
                    if (sym) {
                        LOGI("bridge: room name seed symbol %08X: "
                             "%08X %08X %08X %08X %08X %08X %08X %08X %08X",
                             sym,
                             kernel::G<uint32_t>(sym + 0x00),
                             kernel::G<uint32_t>(sym + 0x04),
                             kernel::G<uint32_t>(sym + 0x08),
                             kernel::G<uint32_t>(sym + 0x0C),
                             kernel::G<uint32_t>(sym + 0x10),
                             kernel::G<uint32_t>(sym + 0x14),
                             kernel::G<uint32_t>(sym + 0x18),
                             kernel::G<uint32_t>(sym + 0x1C),
                             kernel::G<uint32_t>(sym + 0x20));
                    }
                    // no cell in the symbol reads as a length
                    // either (beta-1.133: nine pointer/CRC-shaped
                    // words), so the length lives around the text
                    // itself: dump the pool neighbourhood once,
                    // sixteen bytes before the text and forty
                    // eight after, and a 33 (0x21) at a fixed
                    // offset names the cell (section 389)
                    {
                        char hex[200];
                        int w = 0;
                        for (int off = -16; off < 48; off++)
                            w += std::snprintf(hex + w, sizeof hex - w,
                                               "%02X ",
                                               kernel::G<uint8_t>(buf + off));
                        LOGI("bridge: room name seed pool %08X: %s", buf, hex);
                    }
                }
                if (stored >= 1 && stored <= 33)
                    kernel::G<uint32_t>(buf - 4) =
                        uint32_t(std::strlen(seed)) + 1;
                std::strcpy(g_room_seed_shown, seed);
            }
        }
    }
    for (int i = 0; i < 8; i++) {
        char text[40] = "";
        if (i < int(rooms.size())) ComposeRoomText(rooms[size_t(i)], text, sizeof(text));
        if (std::strcmp(text, g_room_text_shown[i]) == 0) continue;
        char nm[24];
        std::snprintf(nm, sizeof(nm), "port_room_text_%d", i);
        const uint32_t buf = ResolveTextBuf(ctx, nm);
        if (!buf) continue;
        for (size_t n = 0;; n++) {
            kernel::G<uint8_t>(buf + uint32_t(n)) = uint8_t(text[n]);
            if (!text[n]) break;
        }
        std::strcpy(g_room_text_shown[i], text);
    }
    // A room row was pressed (section 251): the join lands
    // asynchronously - a link slot a round trip later, a 2P
    // pairing when the host's registration meets ours - and the
    // moment it lands, fire the room screen's own Start script,
    // so the one press carries the player through character
    // select into the game. A rejection, a session torn down
    // first, or a long silence drops the carry.
    if (g_join_enter) {
        bool fire = false, drop = false;
        if (linknet::Rejected())
            drop = true;
        else if (linknet::Active() && linknet::Slot() != 0)
            fire = true;
        else if (!linknet::Active() && netplay::GetRole() != netplay::Role::None &&
                 (netplay::RelayPaired() || netplay::Linked()))
            fire = true;
        else if (!linknet::Active() && netplay::GetRole() == netplay::Role::None)
            drop = true;
        if (!fire && !drop && ++g_join_enter_frames > 3600) drop = true;
        if (drop) {
            g_join_enter = false;
            g_join_enter_frames = 0;
        } else if (fire) {
            g_join_enter = false;
            g_join_enter_frames = 0;
            g_room_shown_state = -1;  // the Start leaves this screen;
            g_room_shown_conn = -1;   // the rebuild watch starts over
            g_room_shown_struct = 0;
            g_room_shown_rejected = false;
            if (game::SpawnScriptOnLive(ctx, QbKey("port_room_start")))
                LOGI("bridge: the join landed - carrying the player into the game");
        }
    }
    // The direct join drive (sections 321/325): the skater
    // select's Done act started it, and from here the pump minds
    // the enumeration while the list's own update script walks
    // the join's steps - the describe and the row press are
    // element event scripts, and beta-1.106 proved they die when
    // spawned on a foreign script object; inside
    // update_lobby_server_list they run in their native context,
    // gated by the link_drive probe. The pump refreshes the
    // search, watches the link layer's counters, stands the
    // connecting dialog back up if anything closed it, and
    // closes it once the connect is out. The engine's front end
    // takes it from ChooseServer, as it did through the browser.
    if (g_direct_close_pending) {
        // the skater select came back mid-drive (section 351):
        // the connecting dialog goes with the drive
        g_direct_close_pending = false;
        if (menutouch::ElementExists(QbKey("dialog_box_anchor")))
            game::SpawnScriptOnLive(ctx, QbKey("dialog_box_exit"));
    }
    if (g_direct_stage == 0) PlantRemove();
    if (g_direct_stage != 0) {
        if (linknet::SessionConnects() != g_direct_connects) {
            g_direct_stage = 0;
            g_drive_step = 0;
            g_drive_press_served = false;
            menutouch::DisarmAutoJoin();
            game::SpawnScriptOnLive(ctx, QbKey("dialog_box_exit"));
            LOGI("bridge: the direct join is issued - the game has it");
        } else if (g_direct_stage == 1) {
            // round zero keeps the act's snapshot (taken before
            // the games menu's own first refresh); a retry round
            // snapshots fresh, before its refresh goes out
            if (g_direct_retries > 0) g_direct_ads = linknet::AdsDelivered();
            if (game::SpawnScriptOnLive(ctx, QbKey("refresh_chosen")))
                LOGI("bridge: direct join - refreshing the server search");
            g_direct_stage = 2;
            g_direct_frames = 0;
        } else if (g_direct_stage == 2 || g_direct_stage == 3) {
            // a press handed out long ago with no connect since
            // was eaten by the game's own gate - arm it again
            if (g_drive_press_served &&
                SDL_GetTicks() - g_drive_press_at > 4000) {
                g_drive_press_served = false;
                LOGI("bridge: the row press did not take - arming it again");
            }
            // the drive lives in the games menu's transit: if
            // that menu is gone for good, the player left the
            // transit by hand - end the drive quietly instead of
            // haunting later screens with the dialog (the stacked
            // menus of the beta-1.108 session)
            if (!menutouch::ElementExists(QbKey("actions_menu_anchor"))) {
                if (++g_direct_noanchor > 120) {
                    g_direct_stage = 0;
                    g_drive_step = 0;
                    g_drive_press_served = false;
                    menutouch::DisarmAutoJoin();
                    // the dialog goes with the drive (section
                    // 335): a player who backed out to the skater
                    // select was left with it standing over the
                    // menu - the stacked menus of beta-1.111
                    if (menutouch::ElementExists(QbKey("dialog_box_anchor")))
                        game::SpawnScriptOnLive(ctx, QbKey("dialog_box_exit"));
                    LOGI("bridge: the direct join drive ends - the player left the transit");
                }
            } else {
                g_direct_noanchor = 0;
                // the connecting dialog stands in front of the
                // games menu for the whole walk; if anything
                // closes it, stand it back up - every time, on a
                // short cooldown so a closer in the game's own
                // hand-over is never fought frame by frame
                if (g_direct_dialog_cool > 0) g_direct_dialog_cool--;
                if (g_direct_dialog_cool == 0 &&
                    !menutouch::ElementExists(QbKey("dialog_box_anchor"))) {
                    g_direct_dialog_cool = 120;
                    game::SpawnScriptOnLive(ctx, QbKey("port_direct_dialog"));
                }
            }
            // The gate watch (sections 348/350): over the relay
            // the host's ads reach the game's sockets every
            // cycle - the recv lines prove it - yet join_chosen's
            // own FoundServers check never passes and no connect
            // is ever issued, while on the LAN the same walk
            // connects in seconds. Beta-1.118's watch showed the
            // symbol and its +08/+0C cells frozen for a hundred
            // seconds of driving - but for a native global the
            // +0C cell is a pointer to the flag's storage, not
            // the flag, so the value itself was never read. The
            // watch now reads the whole entry plus the word the
            // pointer names, and the full watch (below, outside
            // the drive) logs every change in any flow, the
            // stock browser included.
            if (g_direct_stage == 2 &&
                linknet::AdsDelivered() != g_direct_ads) {
                // the host answered: the list's own update walks
                // the describe and the press from here
                g_direct_stage = 3;
                g_direct_frames = 0;
                LOGI("bridge: direct join - the host answered, the list carries it");
            } else if (++g_direct_frames > (g_direct_stage == 2 ? 600 : 1800)) {
                if (++g_direct_retries > 2) {
                    // three silent rounds: the host is not
                    // answering - end the drive, close our dialog
                    // and put the player back on the room screen,
                    // still in the room (section 323)
                    g_direct_stage = 0;
                    g_drive_step = 0;
                    g_drive_press_served = false;
                    menutouch::DisarmAutoJoin();
                    game::SpawnScriptOnLive(ctx, QbKey("dialog_box_exit"));
                    game::SpawnScriptOnLive(ctx, QbKey("port_build_room_menu"));
                    LOGI("bridge: the direct join gave up - no answer from the host");
                } else {
                    g_drive_step = 0;
                    g_drive_press_served = false;
                    g_direct_stage = 1;
                }
            }
            // over a server the list only fills from the plant
            // (section 391); on the LAN this never runs
            PlantEnsure();
        }
    }
    // The lobby watch (sections 350/353): the FoundServers
    // symbol watch of beta-1.118/1.119 read the right symbol
    // (its +04 word is the name CRC itself) and still never saw
    // a change - not even during a LAN join that connected, so
    // the gate's backing is not that symbol's value cell. The
    // manager's own truth is its server list: NumServersInLobby
    // (sub_00079270, read in the recompiled text) counts the
    // linked list at [manager + 0x110], manager = [0x27D2CC].
    // Once a second, in every flow, walk that list (bounded;
    // every guest read lands safely since section 342) and log
    // whenever the count changes. A stock System Link join in
    // the same session is the control: if the count rises
    // there and never over the relay, the manager itself never
    // enqueues the relay's ads, and the hunt moves inside its
    // ad processing; if it rises in both, the gate is in the
    // join scripts' resolution and the press is the problem.
    {
        static int s_gate_watch = 0;
        static uint32_t s_gate_mgr = 0xFFFFFFFFu;
        static int s_gate_count = -1;
        static uint32_t s_gate_fields[4] = {0xFFFFFFFFu, 0xFFFFFFFFu,
                                            0xFFFFFFFFu, 0xFFFFFFFFu};
        static uint32_t s_gate_addr[8] = {0xFFFFFFFFu, 0xFFFFFFFFu,
                                          0xFFFFFFFFu, 0xFFFFFFFFu,
                                          0xFFFFFFFFu, 0xFFFFFFFFu,
                                          0xFFFFFFFFu, 0xFFFFFFFFu};
        if (++s_gate_watch >= 60) {
            s_gate_watch = 0;
            const uint32_t mgr = kernel::G<uint32_t>(0x27D2CC);
            int count = 0;
            uint32_t fields[4] = {0, 0, 0, 0};
            uint32_t addr[8] = {0, 0, 0, 0, 0, 0, 0, 0};
            uint32_t first_addr = 0;
            if (mgr) {
                uint32_t node = kernel::G<uint32_t>(mgr + 0x110);
                uint32_t first = 0;
                while (node && count < 16) {
                    if (kernel::G<uint32_t>(node + 0x04) == 0xFFFFFFFFu)
                        break;
                    if (!first) { first = node; first_addr = node; }
                    count++;
                    node = kernel::G<uint32_t>(node + 0x0C);
                }
                // The capacity words. Beta-1.121 read them
                // live: +30 = 1 player, +34 = 8 max, identical
                // in both transports, and a LAN join connected
                // with those values up - ChooseServer's check
                // passes (its jump on "below" goes to the join
                // path; the refused dialog is the fall-through
                // at full). The refusal theory is dead. What
                // remains inside ChooseServer is its address
                // validation: it hands the entry's +88 and +90
                // fields to a bundled net-library function
                // (sub_0016193C) and aborts the join silently
                // when that returns an error. Dump the entry's
                // address block (+80..+AC) alongside, so a LAN
                // entry and a relay entry can be compared byte
                // for byte: different bytes point at how the
                // entry was built; identical bytes point at
                // the library's own peer state.
                if (first) {
                    fields[0] = kernel::G<uint32_t>(first + 0x30);
                    fields[1] = kernel::G<uint32_t>(first + 0x34);
                    fields[2] = kernel::G<uint32_t>(first + 0x38);
                    fields[3] = kernel::G<uint32_t>(first + 0x3C);
                }
                // Entry capture (section 383): the planted entry
                // that ends the relay hunt is built from a real
                // entry's bytes, and no real entry exists on this
                // side of the screen - so the first time any list
                // in this process carries a server (a Wi-Fi drive,
                // the stock browser - the transport does not
                // matter, the object is the same), dump the list
                // node and the entry object behind its +04 word
                // in full. One capture settles the layout the
                // consumers only imply: whether +04 points at the
                // node itself, and every field the readers never
                // touch. Once per process.
                static bool s_gate_captured = false;
                if (count >= 1 && first && !s_gate_captured) {
                    const uint32_t info = kernel::G<uint32_t>(first + 0x04);
                    // the guest's own addresses live at 0x80000000
                    // and up (the manager itself is 0x82363F30) -
                    // the first capture build rejected every one of
                    // them with a low-address range check and the
                    // beta-1.132 listings passed it by in silence.
                    // Any word but the empty and terminal markers
                    // is a candidate; since section 342 every guest
                    // read lands safely anyway.
                    if (info && info != 0xFFFFFFFFu) {
                        s_gate_captured = true;
                        LOGI("bridge: entry capture node %08X info %08X "
                             "vtable %08X next %08X",
                             first, info, kernel::G<uint32_t>(first),
                             kernel::G<uint32_t>(first + 0x0C));
                        int dump_idx = 0;
                        for (uint32_t base : {first, info}) {
                            // by index, not by address: on a real
                            // entry info IS the node (the +04 word
                            // is a self pointer, captured in
                            // beta-1.133), and the address compare
                            // gave both dumps the short span
                            const uint32_t span = dump_idx++ == 0 ? 0x20u : 0xD0u;
                            for (uint32_t off = 0; off < span; off += 16) {
                                char hex[64];
                                int w = 0;
                                for (int i = 0; i < 16; i++)
                                    w += std::snprintf(
                                        hex + w, sizeof(hex) - w, "%02X ",
                                        kernel::G<uint8_t>(base + off + i));
                                LOGI("bridge: entry capture %08X +%02X: %s",
                                     base, off, hex);
                            }
                        }
                    }
                }
            }
            if (first_addr) {
                for (int i = 0; i < 8; i++)
                    addr[i] = kernel::G<uint32_t>(first_addr + 0x80 +
                                                  i * 4);
            }
            if (mgr != s_gate_mgr || count != s_gate_count ||
                std::memcmp(fields, s_gate_fields, sizeof(fields)) != 0 ||
                std::memcmp(addr, s_gate_addr, sizeof(addr)) != 0) {
                s_gate_mgr = mgr;
                s_gate_count = count;
                std::memcpy(s_gate_fields, fields, sizeof(fields));
                std::memcpy(s_gate_addr, addr, sizeof(addr));
                LOGI("bridge: gate watch - manager %08X servers %d "
                     "entry %08X %08X %08X %08X addr %08X %08X %08X "
                     "%08X %08X %08X %08X %08X",
                     mgr, count, fields[0], fields[1], fields[2],
                     fields[3], addr[0], addr[1], addr[2], addr[3],
                     addr[4], addr[5], addr[6], addr[7]);
            }
        }
    }
    // The room screen is built once from snapshots, so a state
    // that lands after the build - the first query round, a
    // pairing - never showed: the status kept its build-time
    // line and a waiting 2P host's Start row never appeared.
    // When the displayed state changes and stays changed, and
    // the room screen itself is still up, bring it up to date.
    // Once the player has moved on, the screen's menu element
    // is gone and nothing may call him back (section 251).
    // Section 385: a full rebuild for every change blanked the
    // screen for a second at a time - Connor's beta-1.131
    // session rebuilt nineteen times, three of them inside four
    // seconds around a Start press - so the watch now splits
    // what changed. The structure signature covers everything
    // that decides which rows the screen carries and what they
    // say: the row gates' own inputs (the same expressions the
    // probes and the frame_mids count use) and the room rows'
    // texts. Only a structure change rebuilds. A change in the
    // status inputs alone - the state, the connection, the
    // rejection flag - rewrites the status line in place
    // through port_room_status_refresh, and the menu never
    // leaves the screen.
    if (menutouch::ElementExists(QbKey("port_online_menu"))) {
        const int st = netplay::UiState();
        const int conn = netplay::ConnectionState();
        const bool rej = linknet::Rejected();
        uint32_t sig = 2166136261u;
        auto mix = [&sig](uint32_t v) { sig = (sig ^ v) * 16777619u; };
        const bool idle = (st == 0 || st == 6) && !linknet::Active();
        mix(idle ? 1 : 0);
        mix(uint32_t(g_online_mode));
        mix(uint32_t(ListedRoomCount()));
        mix(RoomCanStart() ? 1 : 0);
        mix(netplay::BlockReason()[0] != 0 ? 1 : 0);
        mix((linknet::Active() && linknet::Slot() > 1 &&
             netplay::JoinedRoomHash() != 0 &&
             netplay::JoinedRoomHash() != app::ModsSetHash()) ? 1 : 0);
        mix(st != 0 ? 1 : 0);
        for (int i = 0; i < 8; i++)
            for (const char* p = g_room_text_shown[i]; *p; p++)
                mix(uint8_t(*p));
        if (g_room_shown_state < 0) {
            g_room_shown_state = st;
            g_room_shown_conn = conn;
            g_room_shown_rejected = rej;
            g_room_shown_struct = sig;
            g_room_candidate_frames = 0;
        } else if (sig != g_room_shown_struct) {
            if (++g_room_candidate_frames >= 10) {
                g_room_shown_state = st;
                g_room_shown_conn = conn;
                g_room_shown_rejected = rej;
                g_room_shown_struct = sig;
                g_room_candidate_frames = 0;
                if (game::SpawnScriptOnLive(ctx, QbKey("port_build_room_menu")))
                    LOGI("bridge: room screen structure changed - rebuilt in place");
            }
        } else if (st != g_room_shown_state || conn != g_room_shown_conn ||
                   rej != g_room_shown_rejected) {
            if (++g_room_candidate_frames >= 10) {
                g_room_shown_state = st;
                g_room_shown_conn = conn;
                g_room_shown_rejected = rej;
                g_room_candidate_frames = 0;
                game::SpawnScriptOnLive(ctx, QbKey("port_room_status_refresh"));
            }
        } else {
            g_room_candidate_frames = 0;
        }
    } else {
        g_room_shown_state = -1;
        g_room_shown_conn = -1;
        g_room_shown_struct = 0;
        g_room_shown_rejected = false;
        g_room_candidate_frames = 0;
    }
}

// PortOpenUrl <key>: the author's links, the same three the panel's About
// page opens. The script passes a link key (github / sociabuzz / saweria)
// as a name reference; anything else is refused.
void PortOpenUrl(X86Context& ctx, uint8_t*) {
    const uint32_t entry_esp = ctx.esp;
    const uint32_t pParams = kernel::G<uint32_t>(ctx.esp + 4);
    const Params p = ReadParams(pParams);
    const char* url = nullptr;
    if (p.has_key) {
        if (p.key_crc == QbKey("github")) url = "https://github.com/UnknuwProjects";
        else if (p.key_crc == QbKey("sociabuzz")) url = "https://sociabuzz.com/unknuw/tribe";
        else if (p.key_crc == QbKey("saweria")) url = "https://saweria.co/Unknuw";
        else if (p.key_crc == QbKey("updates")) url = "https://github.com/UnknuwProjects/THPS4-Port-Android/releases";
    }
    const bool ok = url && SDL_OpenURL(url);
    LOGI("bridge: PortOpenUrl key %08X -> %s esp %08X", p.key_crc, ok ? url : "refused", entry_esp);
    FinishCall(ctx, ok);
}

// PortNetAct act = <action> [value = <int>] [name = <string>]: the room
// screens' verbs (section 140). Every action is a kick - it starts or
// stops the server work and returns; the waiting happens on netplay's
// own threads, and the screens read the outcome through PortNetIs.
// The name, when the script passes one, is the room name to open with:
// the game's own profile name global, so a room carries its host's
// player name with no typing screen.
void PortNetAct(X86Context& ctx, uint8_t*) {
    const uint32_t entry_esp = ctx.esp;
    const uint32_t pParams = kernel::G<uint32_t>(ctx.esp + 4);
    const NetParams p = ReadNetParams(pParams);
    bool ok = true;
    const char* room_name = p.name[0] ? p.name : g_player_name[0] ? g_player_name : "PLAYER";
    if (p.act_crc == QbKey("refresh")) {
        // LAN mode asks this Wi-Fi only (section 380): an empty
        // server list leaves the round to the LAN listener, and no
        // server is contacted at all
        netplay::QueryRooms(netplay::LanMode() ? "" : netplay::RelayQueryList().c_str());
    } else if (p.act_crc == QbKey("set_transport")) {
        // the mode screen's pick (section 380): value 1 = this
        // Wi-Fi, 0 = the servers. The pick is a setting, so it is
        // marked for the pump's save like any other.
        if (p.has_value) {
            netplay::SetLanMode(p.value == 1);
            g_save_dirty.store(true);
        }
    } else if (p.act_crc == QbKey("door")) {
        // entering Main Online starts clean (section 228): a room
        // session abandoned through any other screen must not
        // leak its arm or its link session into what follows
        netplay::Stop();
        linknet::Leave();
        netplay::ClearJoinedRoom();
        modshare::Cancel();
        menutouch::DisarmAutoJoin();
        g_auto_role_armed = false;
        g_join_enter = false;
        g_direct_stage = 0;
        if (p.has_value) g_online_mode = p.value;
    } else if (p.act_crc == QbKey("create_2p")) {
        // already set up (hosting, paired, live, or in a link room):
        // a second press must not re-register a fresh room - one
        // session on the device created nine link rooms this way
        const int st = netplay::UiState();
        if (st == 1 || st == 3 || st == 4 || linknet::Active())
            ok = true;
        else
            ok = netplay::LanMode() ? netplay::StartHostRoomLan(room_name)
                                    : netplay::StartHostRoomAuto(room_name);
        // the name a room actually opens with is the seed the
        // naming keyboard offers next time (section 382)
        if (ok) {
            app::Get().room_name = room_name;
            g_save_dirty.store(true);
        }
    } else if (p.act_crc == QbKey("create_link")) {
        const int st = netplay::UiState();
        if (linknet::Active() || (st != 0 && st != 6))
            ok = true;
        else
            ok = netplay::LanMode() ? linknet::HostRoomLan(room_name, app::ModsSetHash())
                                    : linknet::HostRoom(netplay::ServerList().c_str(), room_name,
                                                        app::ModsSetHash());
        if (ok) {
            app::Get().room_name = room_name;
            g_save_dirty.store(true);
        }
    } else if (p.act_crc == QbKey("join")) {
        ok = p.has_value && netplay::JoinListedRoom(p.value);
        if (ok) {
            // one press on a room row is the whole journey
            // (section 251): the pump fires Start when the join
            // lands. A press on the room he is already in counts
            // too - it used to look like nothing happened at all.
            // A fresh press is a fresh journey: any direct-join
            // drive left over from the last one ends here.
            g_join_enter = true;
            g_join_enter_frames = 0;
            g_direct_stage = 0;
        }
    } else if (p.act_crc == QbKey("leave")) {
        netplay::Stop();
        linknet::Leave();
        netplay::ClearJoinedRoom();
        modshare::Cancel();
        menutouch::DisarmAutoJoin();
        g_auto_role_armed = false;
        g_join_enter = false;
        g_direct_stage = 0;
    } else if (p.act_crc == QbKey("arm_role")) {
        // the room screen's Start was pressed: the net games menu
        // takes its role automatically for the whole room session -
        // see the link_splice probes in PortNetIs
        g_auto_role_armed = true;
    } else if (p.act_crc == QbKey("arm_join")) {
        // a link-room guest pressed Start: the skater select's
        // Done hands him to the direct join drive (section 321)
        menutouch::ArmAutoJoin();
    } else if (p.act_crc == QbKey("direct_join")) {
        // the skater select's Done handed an armed guest to the
        // direct drive (section 321): the pump minds the
        // enumeration from here while the list's own update walks
        // the describe and the row press behind the connecting
        // dialog (section 325). The arm stays up for the whole
        // walk - the link_drive probe reads it - and the ad
        // snapshot is taken now, before the games menu the
        // script is about to build runs its own first refresh
        g_direct_stage = 1;
        g_direct_frames = 0;
        g_direct_retries = 0;
        g_drive_step = 0;
        g_drive_press_served = false;
        g_direct_dialog_cool = 0;
        g_direct_noanchor = 0;
        g_direct_ads = linknet::AdsDelivered();
        g_direct_connects = linknet::SessionConnects();
        LOGI("bridge: the direct join drive starts");
    } else if (p.act_crc == QbKey("direct_cancel")) {
        // the player backed out of the connecting dialog: only
        // the drive stops - he stays in the room, and the script
        // rebuilds the room screen behind the dialog (section 323)
        g_direct_stage = 0;
        menutouch::DisarmAutoJoin();
        LOGI("bridge: the direct join was cancelled");
    } else if (p.act_crc == QbKey("ss_menu_up")) {
        // the skater select was just built (a splice at the tail
        // of create_ss_menu fires this on every build). During a
        // drive that means the player backed out of the transit
        // by the front end's own road - the B that lands on the
        // games menu, not on our dialog - and is standing at the
        // skater select again: the drive is over, and the pump
        // closes the dialog that would otherwise be re-stood
        // over the menu (section 351; the pump's own abandon
        // check reads the element registry, whose stale entries
        // let this state slip past it). Outside a drive the act
        // is a no-op: the skater select builds constantly.
        if (g_direct_stage != 0) {
            g_direct_stage = 0;
            g_drive_step = 0;
            g_drive_press_served = false;
            // the arm is NOT dropped: the player is still in
            // the room (section 187 - the arm holds for the
            // whole room session), he only backed out of the
            // transit. Dropping it here (the first cut of this
            // fix) sent his next Ready through the stock branch
            // of the handoff - the stock actions menu instead
            // of a fresh drive (Connor's beta-1.119 session).
            // The arm's lifetime stays with the room boundaries:
            // the door, Leave, the main menu.
            g_direct_close_pending = true;
            LOGI("bridge: the direct join drive ends - the skater "
                 "select is back");
        }
    } else if (p.act_crc == QbKey("arm")) {
        netplay::Arm();
    } else if (p.act_crc == QbKey("download_mods")) {
        if (linknet::Active() && linknet::Slot() > 1)
            modshare::StartClientLink();
        else
            modshare::StartClient2P();
    } else {
        ok = false;
    }
    LOGI("bridge: PortNetAct %08X value %d name %s -> %s esp %08X", p.act_crc,
         p.value, p.has_name ? p.name : "-", ok ? "ok" : "miss", entry_esp);
    FinishCall(ctx, ok);
}

// PortNetIs probe = <name> test = <int>: the room screens' bool read
// (section 140), the PortSettingIs shape - AL carries the answer, so
// scripts branch on the call itself. The probes: querying (a room
// query is still out), room_exists (test = list index), state (test =
// netplay::UiState code), in_link, link_mods_differ (the link room we
// joined runs a different mod set), paired, live, held (the session
// is held at the start barrier - the two phones' game data differs),
// downloading, download_done, link_rejected (the room was full or
// already gone). Section 144 added the row gates the screens are
// built with - mode (test = the door that opened the screen),
// can_create, can_create_link, can_start, can_download,
// can_leave - because every condition lives here, never in a script
// comparison against a global.
void PortNetIs(X86Context& ctx, uint8_t*) {
    const uint32_t entry_esp = ctx.esp;
    const uint32_t pParams = kernel::G<uint32_t>(ctx.esp + 4);
    const Params p = ReadParams(pParams);
    bool ok = false;
    if (p.has_key) {
        if (p.key_crc == QbKey("querying")) {
            ok = netplay::RoomsQuerying();
        } else if (p.key_crc == QbKey("room_exists")) {
            ok = p.has_value && p.value >= 0 &&
                 p.value < ListedRoomCount();
        } else if (p.key_crc == QbKey("state")) {
            ok = p.has_value && netplay::UiState() == p.value;
        } else if (p.key_crc == QbKey("mode")) {
            ok = p.has_value && g_online_mode == p.value;
        } else if (p.key_crc == QbKey("can_create")) {
            const int st = netplay::UiState();
            ok = (st == 0 || st == 6) && !linknet::Active();
        } else if (p.key_crc == QbKey("can_create_link")) {
            const int st = netplay::UiState();
            ok = (st == 0 || st == 6) && !linknet::Active() && g_online_mode == 2;
        } else if (p.key_crc == QbKey("can_start")) {
            ok = RoomCanStart();
        } else if (p.key_crc == QbKey("conn")) {
            // the idle status line's connection states (section
            // 251): what the last room query heard - contacting,
            // the server, the Wi-Fi, or nothing at all
            ok = p.has_value && netplay::ConnectionState() == p.value;
        } else if (p.key_crc == QbKey("lan_mode")) {
            // the transport choice (section 380): test 1 = this
            // Wi-Fi, test 0 = the servers
            ok = p.has_value && netplay::LanMode() == (p.value == 1);
        } else if (p.key_crc == QbKey("lan_conn")) {
            // the idle status line in LAN mode (section 380): the
            // plain conn wordings talk about a server LAN mode
            // never contacts, so the looking and found-nothing
            // states get LAN wordings under this probe instead
            ok = p.has_value && netplay::LanMode() &&
                 netplay::ConnectionState() == p.value;
        } else if (p.key_crc == QbKey("can_download")) {
            ok = netplay::BlockReason()[0] != 0 ||
                 (linknet::Active() && linknet::Slot() > 1 &&
                  netplay::JoinedRoomHash() != 0 &&
                  netplay::JoinedRoomHash() != app::ModsSetHash());
        } else if (p.key_crc == QbKey("can_leave")) {
            ok = netplay::UiState() != 0;
        } else if (p.key_crc == QbKey("frame_mids")) {
            // the room screen's frame height (section 162): the
            // screen draws its background box with exactly this many
            // mid strips. Counted from the rows the current state
            // shows - the same conditions the rows gate on - at the
            // rows' real pitch (25 units: the scale-0.8 rows stack
            // wider than the settings screens' 18), plus the title,
            // the status line and margins. Section 160's two fixed
            // heights under-measured the pitch, and the last rows
            // spilled past the box's bottom edge on device.
            const int st = netplay::UiState();
            const bool idle = (st == 0 || st == 6) && !linknet::Active();
            int rows = 2;  // refresh + done
            rows += ListedRoomCount();
            if (idle) rows += 1;               // create 2P
            if (idle && g_online_mode == 2) rows += 1;  // create online

            if (RoomCanStart())
                rows += 1;  // start
            if (netplay::BlockReason()[0] != 0 ||
                (linknet::Active() && linknet::Slot() > 1 &&
                 netplay::JoinedRoomHash() != 0 &&
                 netplay::JoinedRoomHash() != app::ModsSetHash()))
                rows += 1;  // download mods
            if (st != 0) rows += 1;  // leave
            int mids = (78 + rows * 25 - 55) / 18 + 1;
            if (mids < 7) mids = 7;
            if (mids > 18) mids = 18;
            ok = p.has_value && mids == p.value;
        } else if (p.key_crc == QbKey("start_2p")) {
            // the Start row's 2P branch: the 2 Pemain door always
            // continues into character select; from Main Online only
            // a paired 2P session does (a link room goes to System
            // Link instead)
            ok = g_online_mode == 1 || netplay::RelayPaired() || netplay::Linked();
        } else if (p.key_crc == QbKey("start_link")) {
            // the slot too (section 154): the game's own net address
            // is the virtual one the server assigns, so starting before
            // the assignment lands would bake the LAN address into
            // the session. A dead server simply never shows Start.
            ok = linknet::Active() && linknet::Slot() != 0 && !netplay::RelayPaired() &&
                 !netplay::Linked();
        } else if (p.key_crc == QbKey("in_link")) {
            ok = linknet::Active();
        } else if (p.key_crc == QbKey("link_mods_differ")) {
            ok = linknet::Active() && linknet::Slot() > 1 &&
                 netplay::JoinedRoomHash() != 0 &&
                 netplay::JoinedRoomHash() != app::ModsSetHash();
        } else if (p.key_crc == QbKey("paired")) {
            ok = netplay::RelayPaired() || netplay::Linked();
        } else if (p.key_crc == QbKey("live")) {
            ok = netplay::Live();
        } else if (p.key_crc == QbKey("held")) {
            ok = netplay::BlockReason()[0] != 0;
        } else if (p.key_crc == QbKey("downloading")) {
            const modshare::State st = modshare::GetState();
            ok = st == modshare::State::Asking || st == modshare::State::Downloading;
        } else if (p.key_crc == QbKey("download_done")) {
            ok = modshare::GetState() == modshare::State::Done;
        } else if (p.key_crc == QbKey("link_rejected")) {
            ok = linknet::Rejected();
        } else if (p.key_crc == QbKey("link_auto_host")) {
            // the net.qb auto-role patch (section 150): a link room's
            // host created the room on the room screen, so the stock
            // games menu goes straight to the host options instead of
            // asking "host or join?" a second time. The role is the
            // one recorded when the room was made, NOT the server slot:
            // the slot lands a round trip later, and a fast player
            // reaches the games menu before it does - keyed on the
            // slot, both probes read false and the stock action menu
            // appeared after all (section 154, Connor's beta-1.20
            // session). The slot condition below gates only the
            // room screen's Start branches (the sole users of
            // these two probes): Start may not fire before the
            // assignment lands (section 230) - the splice probes
            // further down stay slot-free for the reason above.
            ok = linknet::Active() && linknet::IsHost() && linknet::Slot() != 0;
        } else if (p.key_crc == QbKey("link_auto_join")) {
            ok = linknet::Active() && !linknet::IsHost() && linknet::Slot() != 0;
        } else if (p.key_crc == QbKey("link_direct")) {
            // the direct join's gate (section 321): an armed guest
            // of a live room - the skater select's Done hands him
            // to the drive instead of the stock server browser
            ok = menutouch::AutoJoinArmed() && linknet::Active() &&
                 !linknet::IsHost() && linknet::Slot() != 0;
        } else if (p.key_crc == QbKey("link_drive")) {
            // the list splice's steps (sections 325/329),
            // evaluated by update_lobby_server_list in its own
            // context. Neither answer is consumed: beta-1.108
            // spent its one shot on a join_chosen whose own
            // FoundServers check was still false - the game's
            // flag lags its socket, the section 320 race - and
            // the press then ran with nothing described. Test 1
            // now answers on every update once the host's
            // advertisement has been delivered, so the focus
            // switch repeats until its own gate passes; test 2
            // answers a beat after the first switch, and the
            // splice's own FoundServers check guards the press.
            // The pump ends the drive on the connect - that, not
            // a latch of ours, is the one-shot.
            if (!menutouch::AutoJoinArmed() || !linknet::Active() ||
                linknet::IsHost() || linknet::Slot() == 0) {
                ok = false;
            } else if (p.has_value && p.value == 1) {
                ok = linknet::AdsDelivered() != g_direct_ads;
                if (ok) {
                    // an update that runs the switch can also
                    // run the press - the splice asks test 2
                    // right after test 1 in the same update, in
                    // the section 305 order (morph, then press).
                    // So a press eaten by the gate on an earlier
                    // update is unlatched here (section 344):
                    // beta-1.115's second journey served its
                    // press while the flag was still false, and
                    // by the next update the morph had passed
                    // its gate and stopped the enumeration - no
                    // more updates, the latched press never
                    // served again, and the player pressed by
                    // hand. Unlatching on the switch serve makes
                    // the press retry in the morph's own update,
                    // the one place its gate is known to pass.
                    g_drive_press_served = false;
                    if (g_drive_step == 0) {
                        g_drive_step = 1;
                        g_drive_step_at = SDL_GetTicks();
                        LOGI("bridge: direct join - the list runs the focus switch");
                    }
                }
            } else if (p.has_value && p.value == 2) {
                // the press is destructive - it tears the menu
                // down - so unlike the switch it is served once
                // per arming (section 332: beta-1.109's third
                // drive pressed twice, and the second press's
                // teardown walked a dying element tree into a
                // segfault). If the serve did not take, the pump
                // arms it again after a wait. The splice's
                // FoundServers wrapper is gone (section 391: it
                // never passes in this flow, on any transport);
                // the verification lives here instead - the
                // manager's list must verifiably hold an entry,
                // read the same way the gate watch reads it.
                // And there is no beat after the switch
                // (section 393): beta-1.135's relay drives showed
                // the list's update script runs only about once
                // per enumeration round in this flow - the press
                // was asked 14 ms after the switch (the old
                // 400 ms beat refused), and the next update came
                // ~28 s later, at the drive's own stage boundary.
                // The press must serve in the switch's own
                // update, the section 305 order (morph, then
                // press in the same run); the count check above
                // is what keeps it honest - no entry, no press.
                ok = g_drive_step >= 1 && !g_drive_press_served &&
                     ManagerServerCount() >= 1;
                if (ok) {
                    g_drive_press_served = true;
                    g_drive_press_at = SDL_GetTicks();
                    if (g_drive_step == 1) {
                        g_drive_step = 2;
                        LOGI("bridge: direct join - the list runs the row press");
                    }
                }
            }
        } else if (p.key_crc == QbKey("link_splice_host")) {
            // the auto-role splice's own probes. Section 157 made
            // the arm one-shot: backing out of the server options
            // rebuilt the games menu, the splice fired host_chosen
            // again, and the player was thrown straight back - the
            // options screen could not be left. Section 185 rerouted
            // that back path to the skater menu, so the trap is gone
            // and the arm now stands for the whole room session
            // (section 187, Connor: once was not enough - back out
            // to the skater menu, press Ready again, and the actions
            // menu came back). The arm is set by the room screen's
            // Start and cleared by Leave.
            ok = g_auto_role_armed && linknet::Active() && linknet::IsHost();
        } else if (p.key_crc == QbKey("link_splice_join")) {
            ok = g_auto_role_armed && linknet::Active() && !linknet::IsHost();
        } else if (p.key_crc == QbKey("link_room_flow")) {
            // the room-flow splices (section 185): while a server link
            // room session is live, the skater menu titles itself
            // MAIN ONLINE instead of LINK PLAY, and backing out of
            // the host options returns to the skater menu instead of
            // the actions menu the splice skipped on the way in.
            // Stock System Link never starts linknet, so both
            // splices stay inert there.
            ok = linknet::Active();
        } else if (p.key_crc == QbKey("link_auto_none")) {
            // retired with the slot race (section 154): with the role
            // known from the moment the room is made, every active
            // room is host or guest, so the room start's stock
            // fallback branch never fires
            ok = false;
        }
    }
    LOGI("bridge: PortNetIs key %08X test %d -> %s esp %08X", p.key_crc,
         p.value, ok ? "yes" : "no", entry_esp);
    FinishCall(ctx, ok);
}

// PortUiAct act = <action> [value = <int>]: the Port Settings screens'
// one-tap verbs (section 145), the PortNetAct shape. Every action is
// a kick or a plain host-side write - nothing here runs guest code or
// file I/O inside the handler (the save rides the dirty flag).
void PortUiAct(X86Context& ctx, uint8_t*) {
    const uint32_t entry_esp = ctx.esp;
    const uint32_t pParams = kernel::G<uint32_t>(ctx.esp + 4);
    const NetParams p = ReadNetParams(pParams);
    bool ok = true;
    if (p.act_crc == QbKey("settings_door")) {
        if (p.has_value) g_port_door_fe = p.value;
    } else if (p.act_crc == QbKey("main_menu")) {
        // create_main_menu carries this call since section 156: My Music
        // stays silent from the app's start until the main menu is up
        mymusic::OpenGate();
        // reaching the main menu ends any room session (section
        // 230): the post-Start flow lives in stock menus, and a
        // player who backs all the way out here has left it -
        // without this, the arm and the link session outlived
        // the flow and the room stayed listed on the server
        netplay::Stop();
        linknet::Leave();
        netplay::ClearJoinedRoom();
        modshare::Cancel();
        menutouch::DisarmAutoJoin();
        g_auto_role_armed = false;
        g_direct_stage = 0;
    } else if (p.act_crc == QbKey("bind_screen")) {
        if (p.has_value) g_bind_screen = p.value;
        for (int i = 0; i < 24; i++) g_bind_text_shown[i][0] = 0;  // force a rewrite
    } else if (p.act_crc == QbKey("bind_capture")) {
        // a mapping row was pressed (section 271): arm the capture
        // poll for that action. The list on screen says the kind;
        // the snapshot is taken now, inside the choosing press
        // itself, so that press can never be the one captured.
        if (p.has_value && (g_bind_screen == 0 || g_bind_screen == 1)) {
            const int rows = g_bind_screen == 0 ? 16 : controls::kStickDown + 1;
            if (p.value >= 0 && p.value < rows) {
                g_cap_kind = g_bind_screen;
                g_cap_action = p.value;
                g_cap_active = true;
                SnapshotCapture();
                const int lang = game::Opt().language;
                const char* label =
                    kActionLabels[lang < 0 || lang > 3 ? 0 : lang][g_cap_action];
                const uint32_t tbuf = ResolveTextBuf(ctx, "port_bind_title");
                WriteUiText(tbuf, g_bind_title_shown,
                            sizeof(g_bind_title_shown), label);
                LOGI("bridge: bind title '%s' written (buf %08X)", label, tbuf);
                LOGI("bridge: bind capture armed kind %d action %d", g_cap_kind,
                     g_cap_action);
            }
        }
    } else if (p.act_crc == QbKey("bind_cancel")) {
        g_cap_active = false;
    } else if (p.act_crc == QbKey("music_prev")) {
        mymusic::Prev();
    } else if (p.act_crc == QbKey("music_pause")) {
        mymusic::SetPaused(!mymusic::Paused());
    } else if (p.act_crc == QbKey("music_next")) {
        mymusic::Next();
    } else if (p.act_crc == QbKey("cheats_all")) {
        cheats::SetAll(p.has_value && p.value != 0);
        g_save_dirty.store(true);
    } else if (p.act_crc == QbKey("extra")) {
        if (p.has_value) cheats::QueueExtra(p.value);
    } else if (p.act_crc == QbKey("layout_reset")) {
        const controls::Profile d = controls::DefaultProfile();
        std::memcpy(controls::Prof().spot, d.spot, sizeof(d.spot));
        g_save_dirty.store(true);
    } else if (p.act_crc == QbKey("layout_edit")) {
        // open the panel's on-screen layout editor from the game's
        // own Touch screen (section 152): it lives on the game
        // screen over this menu, and its Done button returns here.
        // The touch state is cleared on the way in so no held or
        // stranded button survives into the editor, and an act that
        // lands within half a second of the editor closing is the
        // echo of that same button landing on this screen's focused
        // row - not a fresh tap (section 187: thps4_42 looped
        // open/close ten times in two seconds that way)
        static bool s_editor_open = false;
        static uint64_t s_closed_at = 0;
        if (s_editor_open && !controls::LayoutEdit()) {
            s_editor_open = false;
            s_closed_at = SDL_GetTicks();
        }
        if (controls::LayoutEdit()) {
            // already open; a repeated act changes nothing
        } else if (s_closed_at && SDL_GetTicks() - s_closed_at < 500) {
            LOGI("bridge: layout editor re-open ignored (echo)");
        } else {
            touch::ResetTouchState();
            controls::LayoutEdit() = true;
            s_editor_open = true;
            LOGI("bridge: layout editor opened");
        }
    } else if (p.act_crc == QbKey("lowend_preset")) {
        // the low-end recipe (section 222), the same one the
        // panel's preset button applies
        game::ApplyLowEndPreset();
        g_save_dirty.store(true);
    } else if (p.act_crc == QbKey("controls_reset")) {
        controls::Prof() = controls::DefaultProfile();
        game::Options& o = game::Opt();
        const controls::Profile& pr = controls::Prof();
        o.pad_sens = pr.pad_sens;
        o.touch_cam_sens = pr.touch_cam_sens;
        o.dynamic_stick = pr.dynamic_stick;
        o.invert_stick_y = pr.invert_stick_y;
        o.invert_camera_x = pr.invert_camera_x;
        o.invert_camera_y = pr.invert_camera_y;
        g_save_dirty.store(true);
    } else if (p.act_crc == QbKey("code_copy")) {
        // the feel settings ride in the code: sync them first, the
        // same order the panel's copy button uses
        game::Options& o = game::Opt();
        controls::Profile& pr = controls::Prof();
        pr.pad_sens = uint16_t(o.pad_sens);
        pr.touch_cam_sens = uint16_t(o.touch_cam_sens);
        pr.dynamic_stick = o.dynamic_stick;
        pr.invert_stick_y = o.invert_stick_y;
        pr.invert_camera_x = o.invert_camera_x;
        pr.invert_camera_y = o.invert_camera_y;
        SDL_SetClipboardText(controls::ToCode(pr).c_str());
    } else {
        ok = false;
    }
    LOGI("bridge: PortUiAct %08X value %d -> %s esp %08X", p.act_crc,
         p.value, ok ? "ok" : "miss", entry_esp);
    FinishCall(ctx, ok);
}

// PortUiIs probe = <name> test = <int>: the category screens' bool
// read (section 145), the PortSettingIs shape - the probe's value is
// compared against the call's test, so a script can branch on either
// outcome with two calls. The probes: settings_fe (the front-end
// door is open), music_mine (My Music is the source), music_paused,
// cheats_ready (the cheat flags are resolved). Section 148: the
// first build returned the raw bool and ignored test, so a test = 1
// branch and its test = 0 twin fired together (the cheats screen
// showed its waiting note over the rows) or neither did (Back from
// a category screen dead-ended on the index dispatcher).
void PortUiIs(X86Context& ctx, uint8_t*) {
    const uint32_t entry_esp = ctx.esp;
    const uint32_t pParams = kernel::G<uint32_t>(ctx.esp + 4);
    const Params p = ReadParams(pParams);
    bool ok = false;
    if (p.has_key && p.has_value) {
        int value = 0;
        bool known = true;
        if (p.key_crc == QbKey("settings_fe")) {
            value = g_port_door_fe;
        } else if (p.key_crc == QbKey("music_mine")) {
            value = game::Opt().music_source == mymusic::kSourceMine ? 1 : 0;
        } else if (p.key_crc == QbKey("music_paused")) {
            value = mymusic::Paused() ? 1 : 0;
        } else if (p.key_crc == QbKey("cheats_ready")) {
            value = cheats::Ready() ? 1 : 0;
        } else if (p.key_crc == QbKey("bind_kind")) {
            // which mapping list is on screen (section 271): the
            // capture prompt's cancel script branches on it to
            // rebuild the list it came from
            value = g_bind_screen;
        } else if (p.key_crc == QbKey("extra_state_0") ||
                   p.key_crc == QbKey("extra_state_1") ||
                   p.key_crc == QbKey("extra_state_2") ||
                   p.key_crc == QbKey("extra_state_3") ||
                   p.key_crc == QbKey("extra_state_4")) {
            // the cheat screen's one-shot rows show their state like
            // every other row (section 177): one probe per extra,
            // 1 while its effect is in place
            value = 0;
            for (int i = 0; i < 5; i++) {
                char nm[16];
                std::snprintf(nm, sizeof(nm), "extra_state_%d", i);
                if (p.key_crc == QbKey(nm)) {
                    value = cheats::ExtraDone(i) ? 1 : 0;
                    break;
                }
            }
        } else {
            known = false;
        }
        ok = known && value == p.value;
    }
    LOGI("bridge: PortUiIs key %08X test %d -> %s esp %08X", p.key_crc,
         p.value, ok ? "yes" : "no", entry_esp);
    FinishCall(ctx, ok);
}

// The registration hook (config/game.toml, prefix on sub_00017980): runs
// inside the engine's script-system init, after the CFunc table has been
// registered and the symbol table exists. Idempotent by construction -
// get-or-create plus a payload check - so a script-system reset that
// re-runs the registrar re-registers cleanly against the fresh table.
void PortBridgeRegister(X86Context& ctx, uint8_t*) {
    struct Builtin {
        const char* name;
        X86Func* fn;
    };
    const Builtin kBuiltins[] = {
        {"PortSettingIs", &PortSettingIs},
        {"PortSetSetting", &PortSetSetting},
        {"PortOpenUrl", &PortOpenUrl},
        {"PortNetAct", &PortNetAct},
        {"PortNetIs", &PortNetIs},
        {"PortUiAct", &PortUiAct},
        {"PortUiIs", &PortUiIs},
    };
    // A script-system reset re-runs this registrar against a fresh
    // symbol table, so the room-row buffers PortNetPump cached belong
    // to the old table - drop them and let it resolve again.
    for (int i = 0; i < 8; i++) g_room_text_shown[i][0] = 0;
    g_player_name[0] = 0;
    for (int i = 0; i < 24; i++) g_bind_text_shown[i][0] = 0;
    g_music_text_shown[0] = 0;
    g_version_text_shown[0] = 0;
    for (const Builtin& b : kBuiltins) {
        const uint32_t crc = QbKey(b.name);
        const uint32_t sym = kernel::CallGuest(ctx, kGetOrCreateSymbol, {crc});
        if (!sym) {
            LOGE("bridge: no symbol for %s (crc %08X)", b.name, crc);
            continue;
        }
        const uint32_t thunk = dispatch::HostThunk(b.fn);
        if (kernel::G<uint8_t>(sym + 1) == 0x08 && kernel::G<uint32_t>(sym + 0x0C) == thunk)
            continue;  // already registered with this handler
        kernel::G<uint8_t>(sym + 1) = 0x08;         // type: CFunc
        kernel::G<uint32_t>(sym + 0x0C) = thunk;    // payload: the host thunk VA
        LOGI("bridge: %s crc %08X symbol %08X handler %08X", b.name, crc, sym, thunk);
    }
}
