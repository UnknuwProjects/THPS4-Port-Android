// Controllers through SDL: Xbox, PlayStation and Switch pads read into the console controller's
// report, with the on-screen touch controls and a keyboard and mouse as fellow sources.
// Which source plays on which port is the player's call (the panel's Controls page):
// the first gamepad takes the port pad_player names, further pads take the next free
// ports, the keyboard and mouse take kb_player's port, and the touch controls take
// the first port nobody claimed - so on one phone, a gamepad set to player 2 leaves
// player 1 to the touch controls, and two players share the one screen.
//
// A fork of the SDK's runtime/core/input.cpp (the CMake leaves the SDK's copy out). Two changes:
// hot-plug notices arrive from the main thread (input::OnPadEvent) instead of the game thread
// draining SDL's event queue - the drain ate the touches and keys the main thread routes to the
// UI and the touch overlay - and Poll merges the other sources a player can have.
//
// Keyboard and mouse (Bluetooth or USB alike), with the port's original map as the
// default: WASD skate, the arrows are the D-pad, IJKL and the mouse steer the camera,
// Space ollies, F grinds, R grabs, T flips, Q and E are the white and black shoulder
// buttons, Shift and Ctrl the triggers, Enter starts, Backspace goes back, and the
// mouse buttons ollie and grind too. Every one of those bindings - and every gamepad
// button - is the player's to remap in the panel (common/controls.h); Poll and
// MergeKeyboardMouse read the profile, never a fixed table.
#include "core/input.h"

#include <cstring>

#include "netplay.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <mutex>

#include <SDL3/SDL.h>

#include "app/app.h"
#include "common/controls.h"
#include "common/options.h"
#include "common/text_input.h"
#include "core/log.h"
#include "host.h"

namespace input {

namespace {

// a controller takes the lowest free port when it is plugged in and keeps it until it is unplugged
std::mutex g_lock;
bool g_sdl = false;
SDL_Gamepad* g_pads[4] = {};
bool g_kb_seen = false;       // a keyboard or mouse has produced input: its port counts as connected
uint64_t g_external_last = 0;  // when a gamepad, keyboard or mouse last produced input (the touch
                               // controls hide for whichever device was used most recently)

void AddPad(SDL_JoystickID id) {
    for (SDL_Gamepad* pad : g_pads)
        if (pad && SDL_GetGamepadID(pad) == id) return;
    SDL_Gamepad** slot = std::find(std::begin(g_pads), std::end(g_pads), nullptr);
    if (slot == std::end(g_pads)) return;
    *slot = SDL_OpenGamepad(id);
    const char* name = *slot ? SDL_GetGamepadName(*slot) : SDL_GetError();
    LOGI("input: controller %d %s: %s", int(slot - g_pads) + 1, *slot ? "plugged in" : "failed to open", name ? name : "");
}

void RemovePad(SDL_JoystickID id) {
    for (int i = 0; i < 4; i++) {
        if (!g_pads[i] || SDL_GetGamepadID(g_pads[i]) != id) continue;
        SDL_CloseGamepad(g_pads[i]);
        g_pads[i] = nullptr;
        LOGI("input: controller %d unplugged", i + 1);
    }
}

int16_t Axis(float v) { return int16_t(std::clamp(v, -1.0f, 1.0f) * 32767.0f); }

// the player assignment, recomputed per poll from what is plugged in: slots are
// the pads in connection order, ports are the console's four controller ports
struct Assignment {
    int slot_for_port[4] = {-1, -1, -1, -1};
    int kb_port = 0;     // the keyboard and mouse's port
    int touch_port = 0;  // the touch controls' port
    int first_slot = -1; // the first plugged-in pad's slot (it owns L3+R3)
};

Assignment ComputeAssignment() {
    Assignment a;
    a.kb_port = std::clamp(int(game::Opt().kb_player), 1, 2) - 1;
    // the first pad claims pad_player's port; the rest follow in ascending order
    int claim = std::clamp(int(game::Opt().pad_player), 1, 2) - 1;
    int order[4];
    int n = 0;
    order[n++] = claim;
    for (int p = 0; p < 4; p++)
        if (p != claim) order[n++] = p;
    int next = 0;
    for (int slot = 0; slot < 4; slot++) {
        if (!g_pads[slot]) continue;
        if (a.first_slot < 0) a.first_slot = slot;
        a.slot_for_port[order[next++]] = slot;
    }
    // the touch controls take the first port no pad took and the keyboard does
    // not own - a keyboard only claims once it has actually been used, so an
    // untouched one never pushes touch off player 1
    a.touch_port = 0;
    for (int port = 0; port < 4; port++) {
        if (a.slot_for_port[port] >= 0) continue;
        if (g_kb_seen && port == a.kb_port) continue;
        a.touch_port = port;
        break;
    }
    return a;
}

// a stick source takes the axis when it pushes harder than what is already there
void MergeAxis(int16_t& axis, float v) {
    if (int16_t candidate = Axis(v); std::abs(int(candidate)) > std::abs(int(axis))) axis = candidate;
}

// the keyboard and mouse onto their assigned port's pad, through the player's bindings
void MergeKeyboardMouse(Pad& p) {
    // while the game's text-entry screen is up (section 247), the keyboard is
    // typing text for the game - its keys must not also land on the pad
    if (game::text::Active()) return;
    const bool* keys = SDL_GetKeyboardState(nullptr);
    const controls::Profile& prof = controls::Prof();
    auto down = [&](int16_t s) { return s >= 0 && s < 512 && keys[s]; };
    bool any = false;
    // the mouse steers the camera: relative motion reads and clears, so one poll is
    // one frame of it; the same call carries the buttons the bindings read
    float mx = 0, my = 0;
    uint32_t mbuttons = SDL_GetRelativeMouseState(&mx, &my);
    auto mouse_down = [&](int8_t b) { return b >= 1 && (mbuttons & SDL_BUTTON_MASK(uint32_t(b))) != 0; };
    // Pad::buttons bits and Pad::analog slots, both through the profile
    for (int a = 0; a < 8; a++)
        if (down(prof.key[a]) || mouse_down(prof.mouse[a])) {
            p.buttons |= uint16_t(1 << a);
            any = true;
        }
    for (int a = 8; a < 16; a++)
        if (down(prof.key[a]) || mouse_down(prof.mouse[a])) {
            p.analog[a - 8] = 0xFF;
            any = true;
        }
    float lx = (down(prof.key[controls::kStickRight]) ? 1.0f : 0.0f) -
               (down(prof.key[controls::kStickLeft]) ? 1.0f : 0.0f);
    float ly = (down(prof.key[controls::kStickDown]) ? 1.0f : 0.0f) -
               (down(prof.key[controls::kStickUp]) ? 1.0f : 0.0f);
    if (lx || ly) {
        any = true;
        float len = std::sqrt(lx * lx + ly * ly);
        MergeAxis(p.lx, lx / len);
        MergeAxis(p.ly, (game::Opt().invert_stick_y ? ly : -ly) / len);  // the pad's y is up
    }
    // the right stick is the mouse alone (section 121): keyboard camera
    // keys used to merge in here too, but a held key pins the axis at full
    // deflection and the mouse cannot modulate it - WASD moves, the mouse
    // looks, as in every PC game. The kCam* profile slots remain in the
    // share-code format, unused.
    if (mx || my) {
        any = true;
        const float sens = float(game::Opt().mouse_sens) / 100.0f;
        MergeAxis(p.rx, (game::Opt().invert_camera_x ? -mx : mx) * sens / 40.0f);
        MergeAxis(p.ry, (game::Opt().invert_camera_y ? -my : my) * sens / 40.0f);
    }
    if (any) {
        g_kb_seen = true;
        g_external_last = SDL_GetTicks();
        p.connected = true;
    }
}

}  // namespace

void Init() {
    // WGI reads the triggers apart and HIDAPI takes PlayStation and Switch pads. Reads come from the guest's threads,
    // so SDL's own thread takes the device notices.
    SDL_SetHint(SDL_HINT_JOYSTICK_THREAD, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_WGI, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_RAWINPUT, "0");
    SDL_SetHint(SDL_HINT_XINPUT_ENABLED, "0");
    SDL_SetHint(SDL_HINT_JOYSTICK_DIRECTINPUT, "0");
    if (!SDL_Init(SDL_INIT_GAMEPAD)) {
        LOGE("input: SDL failed to start, no controllers: %s", SDL_GetError());
        return;
    }
    int v = SDL_GetVersion();
    LOGI("input: SDL %d.%d.%d", SDL_VERSIONNUM_MAJOR(v), SDL_VERSIONNUM_MINOR(v), SDL_VERSIONNUM_MICRO(v));
    std::lock_guard lock(g_lock);
    g_sdl = true;
    int count = 0;
    if (SDL_JoystickID* ids = SDL_GetGamepads(&count)) {
        for (int i = 0; i < count; i++) AddPad(ids[i]);
        SDL_free(ids);
    }
}

uint64_t LastExternalActivity() { return g_external_last; }

// the main thread's event dispatch: a controller plugged in or out
void OnPadEvent(const SDL_Event& e) {
    if (!g_sdl) return;
    std::lock_guard lock(g_lock);
    if (e.type == SDL_EVENT_GAMEPAD_ADDED) AddPad(e.gdevice.which);
    else if (e.type == SDL_EVENT_GAMEPAD_REMOVED) RemovePad(e.gdevice.which);
}

Pad RealPoll(int port);

namespace {
netplay::WirePad ToWire(const Pad& p) {
    netplay::WirePad w;
    w.buttons = p.buttons;
    std::memcpy(w.analog, p.analog, sizeof(w.analog));
    w.lx = p.lx;
    w.ly = p.ly;
    w.rx = p.rx;
    w.ry = p.ry;
    return w;
}
Pad FromWire(const netplay::WirePad& w) {
    Pad p;
    p.connected = true;
    p.buttons = w.buttons;
    std::memcpy(p.analog, w.analog, sizeof(p.analog));
    p.lx = w.lx;
    p.ly = w.ly;
    p.rx = w.rx;
    p.ry = w.ry;
    return p;
}
}  // namespace

// 2P Online (sections 93-94): while a session is live, ports 0 and 1
// serve the lockstep pair latched at the frame boundary instead of
// the live devices. The real poll still runs for port 0, so the local
// player's freshest input can be stamped and sent to the other phone
// (on the guest's phone the human plays player 2, but their devices
// are this phone's port 0 - the stamp is what crosses the network).
Pad Poll(int port) {
    if (netplay::Live() && (port == 0 || port == 1)) {
        if (port == 0) netplay::NoteLiveLocal(ToWire(RealPoll(0)));
        netplay::WirePad w;
        if (netplay::ServeLatched(port, &w)) return FromWire(w);
        Pad p;
        p.connected = true;  // runway frames: present, neutral
        return p;
    }
    if (netplay::GetRole() != netplay::Role::None) netplay::Tick();
    return RealPoll(port);
}

Pad RealPoll(int port) {
    Pad p;
    Assignment asg;
    {
        std::lock_guard lock(g_lock);
        asg = ComputeAssignment();
        int slot = port >= 0 && port < 4 ? asg.slot_for_port[port] : -1;
        if (SDL_Gamepad* pad = slot >= 0 ? g_pads[slot] : nullptr) {
            p.connected = true;
            const controls::Profile& prof = controls::Prof();
            auto axis = [&](SDL_GamepadAxis a) { return int(SDL_GetGamepadAxis(pad, a)); };
            auto src_down = [&](int s) {
                if (s == controls::kPadTrigL) return axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 8000;
                if (s == controls::kPadTrigR) return axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 8000;
                return s >= 0 && s <= 21 && SDL_GetGamepadButton(pad, SDL_GamepadButton(s));
            };
            // every button and trigger reaches the game through the player's bindings
            for (int a = 0; a < 8; a++)
                if (src_down(prof.pad[a])) p.buttons |= uint16_t(1 << a);
            for (int a = 8; a < 16; a++) {
                int s = prof.pad[a];
                if (s == controls::kPadTrigL)
                    p.analog[a - 8] = uint8_t(std::max(axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER), 0) >> 7);
                else if (s == controls::kPadTrigR)
                    p.analog[a - 8] = uint8_t(std::max(axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER), 0) >> 7);
                else if (src_down(s))
                    p.analog[a - 8] = 0xFF;
            }
            // SDL's sticks have y down
            // not plain negation: -32768 has no positive
            p.lx = int16_t(axis(SDL_GAMEPAD_AXIS_LEFTX));
            p.ly = int16_t(-1 - axis(SDL_GAMEPAD_AXIS_LEFTY));
            p.rx = int16_t(axis(SDL_GAMEPAD_AXIS_RIGHTX));
            p.ry = int16_t(-1 - axis(SDL_GAMEPAD_AXIS_RIGHTY));
            // a pad in hand is the player's current device: the touch controls step aside
            bool used = p.buttons != 0;
            for (uint8_t a : p.analog) used |= a != 0;
            used |= std::abs(int(p.lx)) > 8000 || std::abs(int(p.ly)) > 8000 || std::abs(int(p.rx)) > 8000 ||
                    std::abs(int(p.ry)) > 8000;
            if (used) g_external_last = SDL_GetTicks();
            // L3+R3 together flips the settings panel, from the pad's own state so it
            // works with the panel up or down - through the bindings, so the pair is
            // whatever the player put on the two stick clicks. The first pad owns it,
            // on whichever port the assignment gave it
            if (slot == asg.first_slot) {
                bool both = src_down(prof.pad[controls::kL3]) && src_down(prof.pad[controls::kR3]);
                static bool was_both = false;
                if (both && !was_both) game::Opt().panel_toggle = true;
                was_both = both;
            }
            // the panel's sensitivity covers both sticks, and its camera inverts cover
            // the camera stick - so every camera source obeys the same two switches
            auto scale = [](int16_t v, int percent) {
                return int16_t(std::clamp(int(v) * percent / 100, -32767, 32767));
            };
            auto neg = [](int16_t v) { return int16_t(std::clamp(-int(v), -32767, 32767)); };
            if (int sens = int(game::Opt().pad_sens); sens != 100) {
                p.lx = scale(p.lx, sens);
                p.ly = scale(p.ly, sens);
                p.rx = scale(p.rx, sens);
                p.ry = scale(p.ry, sens);
            }
            if (game::Opt().invert_camera_x) p.rx = neg(p.rx);
            if (game::Opt().invert_camera_y) p.ry = neg(p.ry);
        }
    }
    // while the settings panel is up the game gets no input at all: every press belongs
    // to the panel's own navigation (fed separately, from the same controller). The pad
    // still reports CONNECTED, though - a silent pad that claims to be gone makes the
    // game raise its "please reconnect the controller" dialog (port 0's controller is
    // the touch overlay, which never leaves). The layout editor stands under the same
    // rule: it opens over live gameplay, and its first build without this branch
    // dropped port 0's connected flag (touch::Apply returns early while editing), so
    // the game raised the dialog over the editor (section 173).
    if (game::Opt().panel_open || controls::LayoutEdit()) {
        Pad idle;
        idle.connected = port == asg.touch_port || p.connected ||
                         (port == 1 && asg.touch_port == 0);  // the virtual second pad below
        if (app::kGame.pad) app::kGame.pad(port, idle);
        return idle;
    }
    // the other sources ride on their own assigned ports: the touch controls on
    // theirs, then the keyboard and mouse on theirs
    if (port == asg.touch_port) touch::Apply(port, p);
    if (port == asg.kb_port) {
        MergeKeyboardMouse(p);
        if (g_kb_seen) p.connected = true;  // a keyboard in use is this port's controller
    }
    // the phone counts as two controllers for the game's pad checks: when the
    // touch controls are player 1, player 2's port also reports a connected,
    // idle pad - otherwise the game greys out its 2 Player menu until a second
    // physical pad appears (the stock one-controller behaviour). Any real pad
    // or the keyboard takes the port over through the assignment above, the
    // moment it is used; until then the second skater simply idles, exactly
    // like a plugged-in pad nobody is holding
    if (port == 1 && asg.touch_port == 0 && !p.connected) p.connected = true;
    if (app::kGame.pad) app::kGame.pad(port, p);
    return p;
}

// the motors run until set again: the port's rumble goes to whichever pad the
// assignment put on it
void Rumble(int port, uint16_t left, uint16_t right) {
    if (app::kGame.rumble) app::kGame.rumble(port, left, right);
    std::lock_guard lock(g_lock);
    if (port < 0 || port >= 4) return;
    int slot = ComputeAssignment().slot_for_port[port];
    if (slot >= 0 && g_pads[slot]) SDL_RumbleGamepad(g_pads[slot], left, right, 0);
}

}  // namespace input
