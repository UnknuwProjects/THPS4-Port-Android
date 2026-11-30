// ImGui's input on Android: SDL's touches, mouse and keys into ImGui's IO (main thread, under
// app::UiLock), and the first controller for the UI's navigation, read per frame on the render
// thread. The settings panel it navigates is
// the settings milestone - for now the frame it feeds draws the touch controls.
#include <SDL3/SDL.h>

#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdlib>

#include <imgui.h>

#include "common/controls.h"
#include "common/options.h"
#include "common/text_input.h"
#include "core/log.h"
#include "host.h"

namespace ui {

namespace {

ImGuiKey KeyOf(SDL_Scancode s) {
    switch (s) {
        case SDL_SCANCODE_TAB: return ImGuiKey_Tab;
        case SDL_SCANCODE_LEFT: return ImGuiKey_LeftArrow;
        case SDL_SCANCODE_RIGHT: return ImGuiKey_RightArrow;
        case SDL_SCANCODE_UP: return ImGuiKey_UpArrow;
        case SDL_SCANCODE_DOWN: return ImGuiKey_DownArrow;
        case SDL_SCANCODE_PAGEUP: return ImGuiKey_PageUp;
        case SDL_SCANCODE_PAGEDOWN: return ImGuiKey_PageDown;
        case SDL_SCANCODE_HOME: return ImGuiKey_Home;
        case SDL_SCANCODE_END: return ImGuiKey_End;
        case SDL_SCANCODE_DELETE: return ImGuiKey_Delete;
        case SDL_SCANCODE_BACKSPACE: return ImGuiKey_Backspace;
        case SDL_SCANCODE_SPACE: return ImGuiKey_Space;
        case SDL_SCANCODE_RETURN: return ImGuiKey_Enter;
        case SDL_SCANCODE_KP_ENTER: return ImGuiKey_KeypadEnter;
        case SDL_SCANCODE_ESCAPE: return ImGuiKey_Escape;
        case SDL_SCANCODE_LCTRL: return ImGuiKey_LeftCtrl;
        case SDL_SCANCODE_RCTRL: return ImGuiKey_RightCtrl;
        case SDL_SCANCODE_LSHIFT: return ImGuiKey_LeftShift;
        case SDL_SCANCODE_RSHIFT: return ImGuiKey_RightShift;
        case SDL_SCANCODE_LALT: return ImGuiKey_LeftAlt;
        case SDL_SCANCODE_RALT: return ImGuiKey_RightAlt;
        default: return ImGuiKey_None;
    }
}

int MouseButton(uint8_t b) {
    switch (b) {
        case SDL_BUTTON_LEFT: return 0;
        case SDL_BUTTON_RIGHT: return 1;
        case SDL_BUTTON_MIDDLE: return 2;
        default: return -1;
    }
}

SDL_FingerID g_finger = 0;  // the touch that is ImGui's mouse
bool g_fingered = false;

int g_last_device = 0;  // 0 touch, 1 gamepad, 2 keyboard/mouse

}  // namespace

int LastDevice() { return g_last_device; }

// the renderer's sprite registry (native/vulkan.cpp) plugs in here
static uint64_t (*g_image_lookup)(const char*) = nullptr;
void SetImageLookup(uint64_t (*fn)(const char*)) { g_image_lookup = fn; }
uint64_t UiImage(const char* name) { return g_image_lookup ? g_image_lookup(name) : 0; }

void OnEvent(const SDL_Event& e) {
    if (!ImGui::GetCurrentContext()) return;
    ImGuiIO& io = ImGui::GetIO();
    int w, h;
    host::WindowPixels(w, h);
    if (e.type == SDL_EVENT_FINGER_DOWN || e.type == SDL_EVENT_FINGER_MOTION)
        g_last_device = 0;
    else if (e.type == SDL_EVENT_MOUSE_MOTION || e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_KEY_DOWN)
        g_last_device = 2;
    switch (e.type) {
        case SDL_EVENT_FINGER_DOWN:
            if (g_fingered) break;
            g_finger = e.tfinger.fingerID;
            g_fingered = true;
            io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
            io.AddMousePosEvent(e.tfinger.x * float(w), e.tfinger.y * float(h));
            io.AddMouseButtonEvent(0, true);
            break;
        case SDL_EVENT_FINGER_MOTION:
            if (!g_fingered || e.tfinger.fingerID != g_finger) break;
            io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
            io.AddMousePosEvent(e.tfinger.x * float(w), e.tfinger.y * float(h));
            break;
        case SDL_EVENT_FINGER_UP:
        case SDL_EVENT_FINGER_CANCELED:
            if (!g_fingered || e.tfinger.fingerID != g_finger) break;
            g_fingered = false;
            io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
            io.AddMouseButtonEvent(0, false);
            // a lifted finger hovers nothing
            io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
            break;
        case SDL_EVENT_MOUSE_MOTION:
            if (e.motion.which == SDL_TOUCH_MOUSEID) break;
            io.AddMouseSourceEvent(ImGuiMouseSource_Mouse);
            io.AddMousePosEvent(e.motion.x, e.motion.y);
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
            if (e.button.which == SDL_TOUCH_MOUSEID) break;
            if (int b = MouseButton(e.button.button); b >= 0) {
                io.AddMouseSourceEvent(ImGuiMouseSource_Mouse);
                io.AddMouseButtonEvent(b, e.button.down);
            }
            break;
        case SDL_EVENT_MOUSE_WHEEL:
            io.AddMouseWheelEvent(e.wheel.x, e.wheel.y);
            break;
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_KEY_UP:
            io.AddKeyEvent(ImGuiMod_Ctrl, (e.key.mod & SDL_KMOD_CTRL) != 0);
            io.AddKeyEvent(ImGuiMod_Shift, (e.key.mod & SDL_KMOD_SHIFT) != 0);
            io.AddKeyEvent(ImGuiMod_Alt, (e.key.mod & SDL_KMOD_ALT) != 0);
            if (ImGuiKey k = KeyOf(e.key.scancode); k != ImGuiKey_None) io.AddKeyEvent(k, e.key.down);
            break;
        case SDL_EVENT_TEXT_INPUT:
            io.AddInputCharactersUTF8(e.text.text);
            break;
        default:
            break;
    }
}

void NewFrame(float width, float height) {
    ImGuiIO& io = ImGui::GetIO();
    using clock = std::chrono::steady_clock;
    static clock::time_point last = clock::now();
    auto now = clock::now();
    float dt = std::chrono::duration<float>(now - last).count();
    last = now;
    io.DeltaTime = dt > 0 ? dt : 1.0f / 60;
    io.DisplaySize = ImVec2(width, height);
    io.DisplayFramebufferScale = ImVec2(1, 1);

    // the phone's keyboard follows ImGui's text fields (the share code's field,
    // above all): without this, tapping a field focuses it and nothing appears.
    // The game's own text-entry screens hold it open the same way (section
    // 247): what is typed there is routed to the game, not to ImGui.
    static bool text_wanted = false;
    const bool want_text = io.WantTextInput || game::text::Active();
    if (want_text != text_wanted) {
        text_wanted = want_text;
        if (SDL_Window* win = host::Window()) {
            if (text_wanted)
                SDL_StartTextInput(win);
            else
                SDL_StopTextInput(win);
        }
    }

    // the mouse is the keyboard player's camera - its right stick (section
    // 121): while the game has the screen, the pointer is captured, so
    // turning never runs out of screen edge; the panel and the layout
    // editor get the pointer back
    static bool relative = false;
    const bool want_relative = !game::Opt().panel_open && !controls::LayoutEdit();
    if (want_relative != relative) {
        relative = want_relative;
        if (SDL_Window* win = host::Window()) SDL_SetWindowRelativeMouseMode(win, relative);
    }

    // every connected controller steps through the UI: the states are merged
    // across all pads first, because the pad the player holds is not necessarily
    // the first one SDL lists (a virtual or earlier pad can sit at index 0 and
    // starve the feed - the panel then opens from the gamepad but ignores it),
    // and a pad SDL has not opened yet is opened here on the spot.
    io.BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
    int count = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&count);
    struct Map {
        ImGuiKey key;
        SDL_GamepadButton button;
    };
    // WEST (Square) is deliberately NOT fed: to ImGui it is the "menu" key, and pressing
    // it starts ImGui's window switching, whose window list is a centred black box over
    // the game (with only the gear's window to list, an empty one) and whose target
    // highlight is a pale frame around the gear - the section-36 build's mystery box
    // and white line. The panel has no menu layer for that key to serve.
    constexpr Map kMap[] = {
        {ImGuiKey_GamepadStart, SDL_GAMEPAD_BUTTON_START},       {ImGuiKey_GamepadBack, SDL_GAMEPAD_BUTTON_BACK},
        {ImGuiKey_GamepadFaceDown, SDL_GAMEPAD_BUTTON_SOUTH},    {ImGuiKey_GamepadFaceRight, SDL_GAMEPAD_BUTTON_EAST},
        {ImGuiKey_GamepadFaceUp, SDL_GAMEPAD_BUTTON_NORTH},
        {ImGuiKey_GamepadDpadLeft, SDL_GAMEPAD_BUTTON_DPAD_LEFT}, {ImGuiKey_GamepadDpadRight, SDL_GAMEPAD_BUTTON_DPAD_RIGHT},
        {ImGuiKey_GamepadDpadUp, SDL_GAMEPAD_BUTTON_DPAD_UP},    {ImGuiKey_GamepadDpadDown, SDL_GAMEPAD_BUTTON_DPAD_DOWN},
        {ImGuiKey_GamepadL1, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER},  {ImGuiKey_GamepadR1, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER},
    };
    // the pad's keys belong to ImGui only while the settings panel is up; in game they
    // are the game's alone, and ImGui's navigation machinery stays out of the way. On
    // the panel's close, anything still held is released first so no key sticks down.
    // The feed also stands down while a binding capture is listening (the Controls
    // page polls the devices itself): the press being captured must not also drive
    // the panel.
    static bool fed = false;
    if (!game::Opt().panel_open || controls::CaptureAction() >= 0) {
        if (fed) {
            for (const Map& m : kMap) io.AddKeyEvent(m.key, false);
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickLeft, false, 0);
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickRight, false, 0);
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickUp, false, 0);
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickDown, false, 0);
            fed = false;
        }
        return;
    }
    fed = true;
    bool down[std::size(kMap)] = {};
    float axes[2] = {0, 0};  // left stick x, y - the strongest deflection wins
    bool any = false;
    for (int i = 0; i < count; i++) {
        SDL_Gamepad* pad = SDL_GetGamepadFromID(ids[i]);
        if (!pad) pad = SDL_OpenGamepad(ids[i]);
        if (!pad) continue;
        any = true;
        for (size_t m = 0; m < std::size(kMap); m++)
            down[m] = down[m] || SDL_GetGamepadButton(pad, kMap[m].button);
        for (int a = 0; a < 2; a++) {
            float v = SDL_GetGamepadAxis(pad, a == 0 ? SDL_GAMEPAD_AXIS_LEFTX : SDL_GAMEPAD_AXIS_LEFTY) / 32767.0f;
            if (std::abs(v) > std::abs(axes[a])) axes[a] = v;
        }
    }
    SDL_free(ids);
    if (!any) return;  // no pad right now; the keys fed last frame stand until the close
                       // of the panel releases them (a boot-time "no gamepad" line here
                       // only ever fired before the player's pad was enumerated)
    LOG_FIRST(2, "ui: gamepad navigation feed live (%d pad(s) listed)", count);
    for (size_t m = 0; m < std::size(kMap); m++)
        if (down[m]) g_last_device = 1;
    if (std::abs(axes[0]) > 0.4f || std::abs(axes[1]) > 0.4f) g_last_device = 1;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    for (size_t m = 0; m < std::size(kMap); m++) io.AddKeyEvent(kMap[m].key, down[m]);
    auto stick = [&](ImGuiKey neg, ImGuiKey pos, float v) {
        io.AddKeyAnalogEvent(neg, v < -0.3f, v < -0.3f ? -v : 0);
        io.AddKeyAnalogEvent(pos, v > 0.3f, v > 0.3f ? v : 0);
    };
    stick(ImGuiKey_GamepadLStickLeft, ImGuiKey_GamepadLStickRight, axes[0]);
    stick(ImGuiKey_GamepadLStickUp, ImGuiKey_GamepadLStickDown, axes[1]);
}

}  // namespace ui
