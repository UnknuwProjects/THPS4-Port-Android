// The on-screen controls: a stick in a bounded patch of the lower left (where a left thumb
// lives, like other mobile games) whose base lands where the thumb lands (or stays fixed
// at its home - the panel's Controls section chooses), a D-pad above it,
// the Xbox face diamond on the right (in its colours), the shoulders and triggers along the
// top, and Start and Back at the bottom centre. There is no right stick: a drag on the right
// of the screen steers the camera, as in the other recomp ports. The controls are drawn as
// skateboard wheels - dark grip-tape discs with hazard-yellow rims, the game's own colours -
// and they belong to whichever device the player used last: a gamepad button, a key or the
// mouse hides them the moment it is pressed, a finger on the glass brings them back. SDL
// finger events arrive on the main thread (touch::OnEvent), the state is merged into port 0's
// pad on the game thread (touch::Apply), and the controls are drawn with ImGui's foreground
// draw list inside the renderer's UI pass (touch::Draw). While a game menu is up, only the
// controls a menu needs are shown and live - the D-pad, A, B, Start and Back (section 148);
// the signal is the menu-touch registry, which knows a menu by its tappable items. Where each control sits and how
// big it is comes from the player's control profile (common/controls.h): the panel's
// layout editor (below) drags them around and pinches them to size, and the profile's
// share code carries the layout to other players.
#include <SDL3/SDL.h>
#include <imgui.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "app/app.h"
#include "common/controls.h"
#include "common/menutouch.h"
#include "common/options.h"
#include "core/input.h"
#include "core/log.h"
#include "host.h"
#include "kernel/kernel.h"
#include "netplay.h"

namespace touch {

// a summary string in the player's language (0 EN, 1 ID, 2 ES, 3 PT-BR)
static const char* Lang4(const char* en, const char* id, const char* es, const char* pt) {
    switch (game::Opt().language) {
        case 1: return id;
        case 2: return es;
        case 3: return pt;
        default: return en;
    }
}

namespace {

// one drawn, touchable control: kind 0 presses a bit of Pad::buttons, kind 1 a Pad::analog slot
struct Control {
    float x, y, r;  // centre and radius in pixels, from LayoutNow()
    int kind, index;
    const char* label;
    ImU32 tint;     // the face buttons keep their Xbox colours; 0 is plain glass
    float alpha = 1;  // the control's own opacity, from its spot (section 120)
};

struct Layout {
    float w = 0, h = 0, u = 0;  // the screen, and its short side: every size keys off it
    float stick_x = 0, stick_y = 0, stick_r = 0;  // the stick's home and its travel
    float stick_alpha = 1;                        // the stick's own opacity (section 120)
    std::array<Control, 14> controls{};
    int count = 0;
};

Layout LayoutNow(float w, float h) {
    Layout l;
    l.w = w;
    l.h = h;
    l.u = std::min(w, h);
    const controls::Profile& prof = controls::Prof();
    l.stick_x = prof.spot[0].x * w;
    l.stick_y = prof.spot[0].y * h;
    l.stick_r = 0.105f * l.u * prof.spot[0].s;
    l.stick_alpha = std::clamp(prof.spot[0].o, 0.1f, 1.0f);
    // what each control is, in the profile's order; where it sits and how big it is
    // is the player's (the spots in common/controls.h, edited by the layout editor)
    struct Desc {
        int kind, index;
        const char* label;
        ImU32 tint;
        float r;  // the usual radius, a fraction of the screen's short side
    };
    static const Desc kDesc[14] = {
        {0, 0, "", 0, 0.042f},  // the D-pad (Pad::buttons bits 0..3)
        {0, 1, "", 0, 0.042f},
        {0, 2, "", 0, 0.042f},
        {0, 3, "", 0, 0.042f},
        {1, 0, "A", IM_COL32(80, 200, 120, 255), 0.050f},  // the face diamond (Pad::analog 0..3)
        {1, 1, "B", IM_COL32(230, 90, 80, 255), 0.050f},
        {1, 2, "X", IM_COL32(90, 140, 240, 255), 0.050f},
        {1, 3, "Y", IM_COL32(240, 200, 70, 255), 0.050f},
        {1, 6, "LT", 0, 0.036f},  // the shoulders along the top (analog 6/7 the
        {1, 5, "WHITE", 0, 0.036f},  // triggers, 5 white, 4 black)
        {1, 4, "BLACK", 0, 0.036f},
        {1, 7, "RT", 0, 0.036f},
        {0, 5, "BACK", 0, 0.034f},  // bottom centre (buttons bits 5 and 4)
        {0, 4, "START", 0, 0.034f},
    };
    for (int i = 0; i < 14; i++) {
        const controls::Spot& s = prof.spot[i + 1];
        const Desc& d = kDesc[i];
        l.controls[l.count++] = {s.x * w, s.y * h, d.r * l.u * s.s, d.kind, d.index, d.label, d.tint,
                                 std::clamp(s.o, 0.1f, 1.0f)};
    }
    return l;
}

// the merged state the game thread reads
std::mutex g_lock;
uint16_t g_buttons = 0;
uint8_t g_analog[8] = {};
float g_stick_x = 0, g_stick_y = 0;  // -1..1, y up

uint64_t g_last_touch = 0;  // when a finger last touched (the controls hide for other devices)

// the camera drag: a finger moving on the right of the screen, and the travel the game has
// not read yet
bool g_cam_down = false;
SDL_FingerID g_cam_finger = 0;
float g_cam_x = 0, g_cam_y = 0;
float g_cam_dx = 0, g_cam_dy = 0;  // under g_lock

int HitControl(const Layout& l, float x, float y);  // defined below

// Section 148's context-aware set (only the controls a menu needs
// while a menu is up) is gone again (section 154, Connor's call on
// beta-1.20): the full touch set stays on at all times, in menus and
// in the game alike, like it was before. The menutouch registry and
// tap-to-choose are untouched by this - they never depended on the
// overlay's set.

// the layout editor's state (main thread): the element being dragged (0 the stick,
// 1..14 the controls), the fingers on it, and the pinch's starting distance and size
int g_edit_elem = -1;
int g_edit_sel = -1;  // the element the opacity buttons act on: the last one tapped
                      // or dragged, kept after the finger lifts (section 120)
SDL_FingerID g_edit_f1 = 0, g_edit_f2 = 0;
float g_edit_ox = 0, g_edit_oy = 0;  // finger 1's offset from the element's centre
float g_edit_x1 = 0, g_edit_y1 = 0, g_edit_x2 = 0, g_edit_y2 = 0;  // the fingers' places
float g_edit_dist = 0, g_edit_size = 1;                            // the pinch as it started

// the editor's controls live on one small floating bar (section 185,
// Connor: the old full-width bar across the top ate the screen and
// looked rough). The bar is a compact pill - grip, the selected
// element's name and opacity, the - / + buttons, and Done at the
// right end - and it can itself be dragged anywhere by its grip or
// its empty space, so it never has to cover the control being moved.
// Its place is kept for the session, not saved. Draw paints exactly
// these rects.
float g_pill_x = 0.27f, g_pill_y = 0.015f;  // the bar's top-left, of the screen
const float kPillW = 0.46f, kPillH = 0.088f;
SDL_FingerID g_pill_finger = 0;
float g_pill_ox = 0, g_pill_oy = 0;  // the dragging finger's offset from the corner

bool InPill(float w, float h, float x, float y) {
    return x >= g_pill_x * w && x <= (g_pill_x + kPillW) * w && y >= g_pill_y * h &&
           y <= (g_pill_y + kPillH) * h;
}
bool InDone(float w, float h, float x, float y) {
    return InPill(w, h, x, y) && x >= (g_pill_x + 0.79f * kPillW) * w;
}
// the bar's opacity buttons (Draw paints the same rects): minus steps
// the selected element's own opacity down, plus steps it up
bool InOpacityMinus(float w, float h, float x, float y) {
    return InPill(w, h, x, y) && x >= (g_pill_x + 0.50f * kPillW) * w &&
           x <= (g_pill_x + 0.625f * kPillW) * w;
}
bool InOpacityPlus(float w, float h, float x, float y) {
    return InPill(w, h, x, y) && x >= (g_pill_x + 0.645f * kPillW) * w &&
           x <= (g_pill_x + 0.77f * kPillW) * w;
}

// leaving the editor, whichever way out was taken: keep the layout
void CloseEditor(const char* how) {
    controls::LayoutEdit() = false;
    g_edit_elem = -1;
    g_edit_sel = -1;
    g_pill_finger = 0;
    touch::ResetTouchState();
    app::Save();  // the layout persists with the rest of the settings
    LOGI("touch: layout editor closed (%s)", how);
}

// one editor touch: drag an element to move it, pinch it with two fingers to size it,
// tap Done to keep the layout and go back to the game
bool EditEvent(const SDL_Event& e, float w, float h) {
    Layout l = LayoutNow(w, h);
    float x = e.tfinger.x * w, y = e.tfinger.y * h;
    SDL_FingerID id = e.tfinger.fingerID;
    controls::Profile& prof = controls::Prof();
    switch (e.type) {
        case SDL_EVENT_FINGER_DOWN: {
            // the first editor taps of a session land in the log with
            // their verdict (section 179): when a player reports the
            // editor stuck, the log shows what their taps actually hit
            static int s_tap_log = 0;
            if (s_tap_log < 24) {
                s_tap_log++;
                LOGI("touch: editor tap (%.0f, %.0f) of (%.0f, %.0f) done %d", x, y, w, h,
                     InDone(w, h, x, y) ? 1 : 0);
            }
            if (g_edit_sel >= 0 && (InOpacityMinus(w, h, x, y) || InOpacityPlus(w, h, x, y))) {
                controls::Spot& s = prof.spot[g_edit_sel];
                s.o = std::clamp(s.o + (InOpacityPlus(w, h, x, y) ? 0.05f : -0.05f), 0.1f, 1.0f);
                return true;
            }
            if (InDone(w, h, x, y)) {
                CloseEditor("done button");
                return true;
            }
            if (InPill(w, h, x, y)) {
                // a touch on the bar's grip or empty space drags the
                // bar itself out of the way (section 185)
                g_pill_finger = id;
                g_pill_ox = g_pill_x - x / w;
                g_pill_oy = g_pill_y - y / h;
                return true;
            }
            if (g_edit_elem >= 0 && id != g_edit_f1 && !g_edit_f2) {
                g_edit_f2 = id;
                g_edit_x2 = x;
                g_edit_y2 = y;
                g_edit_dist = std::sqrt((g_edit_x1 - x) * (g_edit_x1 - x) + (g_edit_y1 - y) * (g_edit_y1 - y));
                g_edit_size = prof.spot[g_edit_elem].s;
                return true;
            }
            int elem = -1;
            float ex = 0, ey = 0;
            float sdx = x - l.stick_x, sdy = y - l.stick_y;
            if (sdx * sdx + sdy * sdy <= (l.stick_r * 1.3f) * (l.stick_r * 1.3f)) {
                elem = 0;
                ex = l.stick_x;
                ey = l.stick_y;
            } else if (int c = HitControl(l, x, y); c >= 0) {
                elem = c + 1;
                ex = l.controls[c].x;
                ey = l.controls[c].y;
            }
            if (elem >= 0) {
                g_edit_elem = elem;
                g_edit_sel = elem;  // tapping an element also selects it (opacity)
                g_edit_f1 = id;
                g_edit_f2 = 0;
                g_edit_ox = ex - x;
                g_edit_oy = ey - y;
                g_edit_x1 = x;
                g_edit_y1 = y;
            }
            return true;  // the editor takes every touch while it is up
        }
        case SDL_EVENT_FINGER_MOTION: {
            if (id == g_pill_finger) {
                g_pill_x = std::clamp(x / w + g_pill_ox, 0.0f, 1.0f - kPillW);
                g_pill_y = std::clamp(y / h + g_pill_oy, 0.0f, 0.92f - kPillH);
                return true;
            }
            if (g_edit_elem < 0) return true;
            if (id == g_edit_f1) {
                g_edit_x1 = x;
                g_edit_y1 = y;
            } else if (id == g_edit_f2) {
                g_edit_x2 = x;
                g_edit_y2 = y;
            } else
                return true;
            controls::Spot& s = prof.spot[g_edit_elem];
            if (g_edit_f2) {
                float d = std::sqrt((g_edit_x1 - g_edit_x2) * (g_edit_x1 - g_edit_x2) +
                                    (g_edit_y1 - g_edit_y2) * (g_edit_y1 - g_edit_y2));
                if (g_edit_dist > 1) s.s = std::clamp(g_edit_size * d / g_edit_dist, 0.4f, 2.5f);
            } else {
                s.x = std::clamp((x + g_edit_ox) / w, 0.02f, 0.98f);
                s.y = std::clamp((y + g_edit_oy) / h, 0.02f, 0.98f);
            }
            return true;
        }
        default: {  // up or canceled
            if (id == g_pill_finger) g_pill_finger = 0;
            if (id == g_edit_f2)
                g_edit_f2 = 0;
            else if (id == g_edit_f1) {
                g_edit_elem = -1;
                g_edit_f2 = 0;
            }
            return true;
        }
    }
}

// the fingers, main thread only: the stick's, and one per control they hold
bool g_stick_down = false;
SDL_FingerID g_stick_finger = 0;
float g_origin_x = 0, g_origin_y = 0, g_knob_x = 0, g_knob_y = 0;  // pixels
struct Finger {
    bool used = false;
    SDL_FingerID id = 0;
    int control = -1;
};
std::array<Finger, 8> g_fingers{};

// menu-touch tap candidates (section 82): a finger that landed on no
// control may still be a tap on a menu item - quick, and barely moved.
// The stick and camera claims below are harmless for a tap (a zero-length
// drag moves nothing), so tracking runs alongside them; the verdict is
// made at finger-up and reported to menutouch::TapAt, which hit-tests it
// against the game's menu items (and is itself inert unless its option
// is on).
struct TapCand {
    bool active = false;
    SDL_FingerID id = 0;
    float x = 0, y = 0;  // where the finger landed, normalized
    float dev = 0;       // the farthest it has wandered, normalized
    uint64_t down = 0;   // SDL_GetTicks at the landing
};
std::array<TapCand, 8> g_taps{};

void TapDown(SDL_FingerID id, float nx, float ny) {
    for (TapCand& t : g_taps)
        if (!t.active) {
            t = {true, id, nx, ny, 0, SDL_GetTicks()};
            return;
        }
}

void TapMotion(SDL_FingerID id, float nx, float ny) {
    for (TapCand& t : g_taps)
        if (t.active && t.id == id) {
            t.dev = std::max(t.dev, std::max(std::abs(nx - t.x), std::abs(ny - t.y)));
            return;
        }
}

void TapUp(SDL_FingerID id, bool fire) {
    for (TapCand& t : g_taps)
        if (t.active && t.id == id) {
            if (fire && SDL_GetTicks() - t.down <= 350 && t.dev <= 0.03f)
                menutouch::TapAt(t.x, t.y);
            t.active = false;
            return;
        }
}

int HitControl(const Layout& l, float x, float y) {
    for (int i = 0; i < l.count; i++) {
        const Control& c = l.controls[i];
        // a little forgiving, and never smaller than a fingertip whatever the
        // layout's scales say
        float dx = x - c.x, dy = y - c.y, r = std::max(c.r, 0.030f * l.u) * 1.2f;
        if (dx * dx + dy * dy <= r * r) return i;
    }
    return -1;
}

// recompute the merged state from the fingers as they stand
void Rebuild(const Layout& l) {
    uint16_t buttons = 0;
    uint8_t analog[8] = {};
    for (const Finger& f : g_fingers) {
        if (!f.used || f.control < 0) continue;
        const Control& c = l.controls[f.control];
        if (c.kind == 0) buttons |= uint16_t(1 << c.index);
        else analog[c.index] = 0xFF;
    }
    float sx = 0, sy = 0;
    if (g_stick_down) {
        sx = (g_knob_x - g_origin_x) / l.stick_r;
        sy = (g_origin_y - g_knob_y) / l.stick_r;  // up is positive
        float m = std::sqrt(sx * sx + sy * sy);
        if (m > 1) {
            sx /= m;
            sy /= m;
        } else {
            sx = std::clamp(sx, -1.0f, 1.0f);
            sy = std::clamp(sy, -1.0f, 1.0f);
        }
    }
    std::lock_guard lock(g_lock);
    g_buttons = buttons;
    std::memcpy(g_analog, analog, sizeof(analog));
    g_stick_x = sx;
    g_stick_y = sy;
}

}  // namespace

// forget every finger the controls think is down (section 187): a
// button whose finger went down before the layout editor opened
// keeps reporting as held while the editor is up - Apply is muted
// then - and the moment the editor closes it lands as a fresh press
// on the menu underneath, which for the Touch screen's focused row
// meant the editor reopened the instant Done closed it (thps4_42
// looped ten times in two seconds). Clearing the tables on both
// transitions means a finger already on the glass has to lift and
// land again before it counts.
void ResetTouchState() {
    for (Finger& f : g_fingers) f.used = false;
    for (TapCand& t : g_taps) t.active = false;
    g_stick_down = false;
    g_stick_finger = 0;
}

bool OnEvent(const SDL_Event& e) {
    // the layout editor's second way out (section 179) is a key, and
    // keys must be checked before the finger-only gate below: the
    // gate used to swallow them first, which left the Back exit
    // dead code (section 187)
    if (e.type == SDL_EVENT_KEY_DOWN && controls::LayoutEdit() &&
        (e.key.key == SDLK_AC_BACK || e.key.key == SDLK_ESCAPE)) {
        CloseEditor("back button");
        return true;
    }
    if (e.type != SDL_EVENT_FINGER_DOWN && e.type != SDL_EVENT_FINGER_MOTION && e.type != SDL_EVENT_FINGER_UP &&
        e.type != SDL_EVENT_FINGER_CANCELED)
        return false;
    g_last_touch = SDL_GetTicks();  // a finger on the glass brings the controls back, taken or not
    // the settings panel has the screen - but it is an ImGui window, fed by the UI's own
    // event pass, so a touch here must NOT be consumed: claiming it starved the panel
    // of every tap (the section-32 build's dead panel). The game side is already safe:
    // Apply reports nothing and Draw draws nothing while the panel is up.
    if (game::Opt().panel_open) return false;
    int w = 0, h = 0;
    host::WindowPixels(w, h);
    if (!w || !h) return false;
    // the layout editor stands in front of the game: every touch is
    // its (its Back-key exit is handled above the finger gate)
    if (controls::LayoutEdit()) {
        return EditEvent(e, float(w), float(h));
    }
    Layout l = LayoutNow(float(w), float(h));
    float x = e.tfinger.x * float(w), y = e.tfinger.y * float(h);
    SDL_FingerID id = e.tfinger.fingerID;
    switch (e.type) {
        case SDL_EVENT_FINGER_DOWN: {
            if (HitControl(l, x, y) < 0) TapDown(id, e.tfinger.x, e.tfinger.y);
            if (int c = HitControl(l, x, y); c >= 0) {
                for (Finger& f : g_fingers)
                    if (!f.used) {
                        f = {true, id, c};
                        break;
                    }
                Rebuild(l);
                return true;
            }
            // the stick takes any other touch inside its patch - a generous region
            // around its home, wherever the player has put it - and no other. Dynamic
            // (the panel's default): its base lands where the thumb lands and stays
            // there for the whole touch. Fixed: the base is pinned to its home and
            // only the knob travels. The D-pad's own ground is excluded from the
            // patch (section 159's audit): the patch reaches up toward the pad,
            // and a press that missed a D-pad circle by a few pixels used to be
            // claimed as a stick touch instead - in a menu the stick does
            // nothing, so the navigation press was simply lost.
            bool on_dpad_ground = false;
            {
                const controls::Profile& prof = controls::Prof();
                float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
                for (int i = 1; i <= 4; i++) {
                    x0 = std::min(x0, prof.spot[i].x * float(w));
                    x1 = std::max(x1, prof.spot[i].x * float(w));
                    y0 = std::min(y0, prof.spot[i].y * float(h));
                    y1 = std::max(y1, prof.spot[i].y * float(h));
                }
                const float m = 0.075f * l.u;
                on_dpad_ground = x >= x0 - m && x <= x1 + m && y >= y0 - m && y <= y1 + m;
            }
            if (!on_dpad_ground && !g_stick_down && std::abs(x - l.stick_x) <= 0.20f * l.w && std::abs(y - l.stick_y) <= 0.30f * l.h) {
                g_stick_down = true;
                g_stick_finger = id;
                if (game::Opt().dynamic_stick) {
                    g_origin_x = x;
                    g_origin_y = y;
                } else {
                    g_origin_x = l.stick_x;
                    g_origin_y = l.stick_y;
                }
                g_knob_x = x;
                g_knob_y = y;
                Rebuild(l);
                return true;
            }
            // a touch on the right of the screen that hits no control drags the camera
            if (!g_cam_down && x > 0.55f * l.w && y > 0.22f * l.h) {
                g_cam_down = true;
                g_cam_finger = id;
                g_cam_x = x;
                g_cam_y = y;
                return true;
            }
            return false;
        }
        case SDL_EVENT_FINGER_MOTION: {
            TapMotion(id, e.tfinger.x, e.tfinger.y);
            if (g_stick_down && id == g_stick_finger) {
                g_knob_x = x;
                g_knob_y = y;
                Rebuild(l);  // the knob clamps at the rim; the base does not move
                return true;
            }
            if (g_cam_down && id == g_cam_finger) {
                std::lock_guard lock(g_lock);
                g_cam_dx += x - g_cam_x;
                g_cam_dy += y - g_cam_y;
                g_cam_x = x;
                g_cam_y = y;
                return true;
            }
            for (Finger& f : g_fingers)
                if (f.used && f.id == id) {
                    f.control = HitControl(l, x, y);  // sliding across the buttons works
                    Rebuild(l);
                    return true;
                }
            return false;
        }
        default: {  // up or canceled: the finger lets go of whatever it held
            TapUp(id, e.type == SDL_EVENT_FINGER_UP);
            bool took = false;
            if (g_stick_down && id == g_stick_finger) {
                g_stick_down = false;
                took = true;
            }
            if (g_cam_down && id == g_cam_finger) {
                g_cam_down = false;
                took = true;
            }
            for (Finger& f : g_fingers)
                if (f.used && f.id == id) {
                    f.used = false;
                    f.control = -1;
                    took = true;
                }
            if (took) Rebuild(l);
            return took;
        }
    }
}

void Apply(int port, input::Pad& pad) {
    // input::Poll calls this only for the touch controls' own port (the player
    // assignment in native/input.cpp); the port itself needs no check here
    (void)port;
    float cdx, cdy;
    if (game::Opt().panel_open || controls::LayoutEdit()) {  // the panel or the layout editor is up: no game input
        std::lock_guard lock(g_lock);
        g_cam_dx = g_cam_dy = 0;
        return;
    }
    {
        std::lock_guard lock(g_lock);
        pad.connected = true;  // the touch controls are always this port's controller
        pad.buttons |= g_buttons;
        for (int i = 0; i < 8; i++) pad.analog[i] = std::max(pad.analog[i], g_analog[i]);
        // the panel's analog sensitivity scales the touch stick like the pad's sticks
        float ssens = float(game::Opt().pad_sens) / 100.0f;
        float stick_x = std::clamp(g_stick_x * ssens, -1.0f, 1.0f);
        if (std::abs(stick_x) > std::abs(pad.lx / 32767.0f)) pad.lx = int16_t(stick_x * 32767.0f);
        float stick_y = game::Opt().invert_stick_y ? -g_stick_y : g_stick_y;
        stick_y = std::clamp(stick_y * ssens, -1.0f, 1.0f);
        if (std::abs(stick_y) > std::abs(pad.ly / 32767.0f)) pad.ly = int16_t(stick_y * 32767.0f);
        cdx = g_cam_dx;
        cdy = g_cam_dy;
        g_cam_dx = g_cam_dy = 0;
    }
    // the camera drag steers the right stick. A drag is a pull on the world where a push
    // on the stick is a lean, so the travel enters negated: with the inverts off, dragging
    // feels like pushing the camera stick the same way (the section-36 build had this the
    // other way round, which played as permanently inverted). The panel's invert options
    // flip either axis from there, and its touch-view sensitivity scales the travel
    float csens = float(game::Opt().touch_cam_sens) / 100.0f;
    if (cdx != 0) {
        float drag = -cdx * csens;
        if (game::Opt().invert_camera_x) drag = -drag;
        int v = std::clamp(int(drag / 45.0f * 32767.0f), -32767, 32767);
        if (std::abs(v) > std::abs(int(pad.rx))) pad.rx = int16_t(v);
    }
    if (cdy != 0) {
        float drag = cdy * csens;
        if (game::Opt().invert_camera_y) drag = -drag;
        int v = std::clamp(int(drag / 45.0f * 32767.0f), -32767, 32767);
        if (std::abs(v) > std::abs(int(pad.ry))) pad.ry = int16_t(v);
    }
}

// Is a multiplayer game running? Then the touch controls belong to another
// player and must not vanish because someone pressed a gamepad (section 120).
// Netplay covers the online case; locally, two or more skaters in the world
// mean a 2P game. The count is a pure read of the skater manager's list - the
// same walk netplay's checksum uses - cached for half a second.
bool MultiplayerRunning() {
    if (netplay::Live()) return true;
    static uint64_t checked = 0;
    static bool multi = false;
    const uint64_t now = SDL_GetTicks();
    if (now - checked >= 500) {
        checked = now;
        multi = false;
        if (const uint32_t mgr = kernel::G<uint32_t>(0x27D714)) {
            int count = 0;
            for (uint32_t node = kernel::G<uint32_t>(mgr + 0x88); node && count < 64;) {
                if (kernel::G<uint32_t>(node + 0x04) == 0xFFFFFFFFu) break;
                count++;
                node = kernel::G<uint32_t>(node + 0x0C);
            }
            multi = count >= 2;
        }
    }
    return multi;
}

// scale a colour's alpha channel by a factor (each touch control's opacity)
ImU32 Fade(ImU32 c, float a) {
    const uint32_t alpha = uint32_t(float((c >> 24) & 0xFF) * a);
    return (c & 0x00FFFFFF) | (alpha << 24);
}

void Draw() {
    ImGuiIO& io = ImGui::GetIO();
    if (io.DisplaySize.x <= 0 || io.DisplaySize.y <= 0) return;
    if (game::Opt().panel_open) return;  // the settings panel has the screen
    const bool edit = controls::LayoutEdit();
    // the controls belong to whichever device the player used last: a gamepad button, a key
    // or the mouse hides them the moment it is pressed; a finger on the glass brings them
    // back. In a multiplayer game that rule stands down while the touch player is
    // active - their controls are not the gamepad player's to dismiss (section 120).
    if (!edit && g_last_touch < input::LastExternalActivity()) {
        const bool touch_player_active =
            g_last_touch && SDL_GetTicks() - g_last_touch < 60000 && MultiplayerRunning();
        if (!touch_player_active) return;
    }
    Layout l = LayoutNow(io.DisplaySize.x, io.DisplaySize.y);
    uint16_t buttons;
    uint8_t analog[8];
    float sx, sy;
    {
        std::lock_guard lock(g_lock);
        buttons = g_buttons;
        std::memcpy(analog, g_analog, sizeof(analog));
        sx = g_stick_x;
        sy = g_stick_y;
    }
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    // the skin is artwork now (section 49): PNG sprites in the game's own
    // style - smoked discs, a pale reticle ring, hazard yellow while pressed,
    // skate icons on the face buttons - shipped in the app's assets/touch and
    // loaded by the Vulkan backend (tools/touch-assets/make_touch_assets.py).
    // The disc fills 218/256 of each sprite, so a sprite is drawn a touch
    // larger than the control it skins. Any sprite that failed to load falls
    // back to the plain disc drawn underneath it all.
    constexpr float kSpriteHalf = 256.0f / 218.0f;  // control radius -> sprite half size
    constexpr ImU32 kRing = IM_COL32(235, 238, 242, 165);
    auto disc = [&](float x, float y, float r, ImU32 rim, bool pressed, const char* text, float alpha) {
        dl->AddCircleFilled(ImVec2(x, y), r,
                            Fade(pressed ? IM_COL32(70, 74, 84, 165) : IM_COL32(10, 11, 15, 105), alpha));
        ImU32 ring = (rim & 0x00FFFFFF) | (uint32_t(pressed ? 255 : 165) << 24);
        dl->AddCircle(ImVec2(x, y), r, Fade(ring, alpha), 0, 2.0f);
        if (*text) {
            // long names (WHITE, BLACK) ride smaller so they sit inside their disc
            float fs = ImGui::GetFontSize() * (std::strlen(text) > 2 ? 0.62f : 0.9f);
            ImVec2 size = ImGui::GetFont()->CalcTextSizeA(fs, FLT_MAX, 0, text);
            dl->AddText(ImGui::GetFont(), fs, ImVec2(x - size.x / 2, y - size.y / 2),
                        Fade(IM_COL32(255, 255, 255, 235), alpha), text);
        } else {
            dl->AddCircleFilled(ImVec2(x, y), r * 0.10f, Fade(IM_COL32(235, 238, 242, pressed ? 200 : 110), alpha));
        }
    };
    auto sprite = [&](const char* name, bool pressed, float x, float y, float half, float alpha) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%s%s", name, pressed ? "_p" : "");
        uint64_t id = ui::UiImage(buf);
        if (!id) return false;
        dl->AddImage((ImTextureID)id, ImVec2(x - half, y - half), ImVec2(x + half, y + half), ImVec2(0, 0),
                     ImVec2(1, 1), IM_COL32(255, 255, 255, uint8_t(255.0f * alpha)));
        return true;
    };
    for (int i = 0; i < l.count; i++) {
        const Control& c = l.controls[i];
        // kind 1 reads the analog slots; kinds 0 and 2 are button bits
        bool pressed = c.kind == 1 ? analog[c.index] != 0 : (buttons >> c.index) & 1;
        const char* name = nullptr;
        if (c.kind == 0) {
            static const char* kDpad[] = {"dpad_up", "dpad_down", "dpad_left", "dpad_right"};
            name = kDpad[c.index & 3];
        } else if (c.kind == 1) {
            static const char* kFace[] = {"a", "b", "x", "y", "black", "white", "lt", "rt"};
            name = kFace[c.index & 7];
        } else {
            name = c.index == 5 ? "back" : "start";
        }
        // in the editor every control stays findable, however faint its
        // own opacity is set (section 120)
        const float a = edit ? std::max(c.alpha, 0.35f) : c.alpha;
        if (!sprite(name, pressed, c.x, c.y, c.r * kSpriteHalf, a))
            disc(c.x, c.y, c.r, c.tint ? c.tint : kRing, pressed, c.label, a);
    }
    // the stick: its base sits where the thumb landed, its knob where the thumb is
    {
        float bx = g_stick_down ? g_origin_x : l.stick_x, by = g_stick_down ? g_origin_y : l.stick_y;
        float kx = bx + sx * l.stick_r, ky = by - sy * l.stick_r;
        const float sa = edit ? std::max(l.stick_alpha, 0.35f) : l.stick_alpha;
        if (!sprite("stick_base", false, bx, by, l.stick_r * (256.0f / 232.0f), sa)) {
            dl->AddCircleFilled(ImVec2(bx, by), l.stick_r, Fade(IM_COL32(10, 11, 15, 80), sa));
            dl->AddCircle(ImVec2(bx, by), l.stick_r, Fade(IM_COL32(235, 238, 242, 120), sa), 0, 2.0f);
        }
        if (!sprite("knob", g_stick_down, kx, ky, 0.048f * l.u * kSpriteHalf, sa)) {
            dl->AddCircleFilled(ImVec2(kx, ky), 0.048f * l.u,
                                Fade(g_stick_down ? IM_COL32(70, 74, 84, 190) : IM_COL32(18, 19, 24, 165), sa));
            dl->AddCircle(ImVec2(kx, ky), 0.048f * l.u, Fade(IM_COL32(255, 200, 0, 230), sa), 0, 2.0f);
            dl->AddCircleFilled(ImVec2(kx, ky), 0.048f * l.u * 0.16f, Fade(IM_COL32(255, 255, 255, 200), sa));
        }
    }
    if (edit) {
        // the editor's chrome: a yellow ring on everything movable and
        // the floating control bar (its rects are EditEvent's, above)
        const float W = io.DisplaySize.x, H = io.DisplaySize.y;
        for (int i = 0; i < l.count; i++)
            dl->AddCircle(ImVec2(l.controls[i].x, l.controls[i].y), l.controls[i].r + 5, IM_COL32(255, 200, 0, 130), 0,
                          1.5f);
        dl->AddCircle(ImVec2(l.stick_x, l.stick_y), l.stick_r + 5, IM_COL32(255, 200, 0, 130), 0, 1.5f);
        // the selected element wears a brighter ring (section 120)
        static const char* kElemNames[15] = {"Stick",    "D-pad Up", "D-pad Down", "D-pad Left", "D-pad Right",
                                             "A",        "B",        "X",          "Y",          "LT",
                                             "White",    "Black",    "RT",         "Back",       "Start"};
        const int lang = game::Opt().language;
        if (g_edit_sel >= 0 && g_edit_sel < 15) {
            if (g_edit_sel == 0)
                dl->AddCircle(ImVec2(l.stick_x, l.stick_y), l.stick_r + 9, IM_COL32(255, 220, 80, 255), 0, 3.0f);
            else {
                const Control& c = l.controls[g_edit_sel - 1];
                dl->AddCircle(ImVec2(c.x, c.y), c.r + 9, IM_COL32(255, 220, 80, 255), 0, 3.0f);
            }
        }
        // the floating bar (section 185): one compact pill holding the
        // grip, the selection's name and opacity, the - / + buttons and
        // Done - the rects EditEvent hit-tests. A short how-to line
        // rides under it, wherever the bar has been dragged to.
        const ImVec2 p0(g_pill_x * W, g_pill_y * H), p1((g_pill_x + kPillW) * W, (g_pill_y + kPillH) * H);
        const float ph = p1.y - p0.y, round = ph * 0.32f;
        dl->AddRectFilled(p0, p1, IM_COL32(10, 10, 12, 218), round);
        dl->AddRect(p0, p1, IM_COL32(255, 200, 0, 190), round, 0, 1.5f);
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 2; c++)
                dl->AddCircleFilled(ImVec2(p0.x + 0.014f * W + 0.009f * W * float(c),
                                           p0.y + ph * (0.30f + 0.20f * float(r))),
                                    1.8f, IM_COL32(255, 255, 255, 120));
        {
            char label[64];
            const char* text = label;
            if (g_edit_sel >= 0 && g_edit_sel < 15)
                std::snprintf(label, sizeof(label), "%s - %s %d%%", kElemNames[g_edit_sel],
                              lang == 1 ? "Transparansi" : lang == 2 ? "Transparencia" : lang == 3 ? "Transparência" : "Transparency",
                              int(controls::Prof().spot[g_edit_sel].o * 100.0f + 0.5f));
            else
                text = Lang4("Tap a control to select it", "Ketuk kontrol untuk memilihnya", "Toca un control para elegirlo", "Toque em um controle para escolher");
            const float fs = ImGui::GetFontSize() * 0.95f;
            ImVec2 ls = ImGui::GetFont()->CalcTextSizeA(fs, FLT_MAX, 0, text);
            dl->AddText(ImGui::GetFont(), fs, ImVec2(p0.x + 0.042f * W, p0.y + (ph - ls.y) / 2),
                        IM_COL32(255, 255, 255, g_edit_sel >= 0 ? 235 : 150), text);
        }
        auto op_button = [&](float f0, float f1, const char* glyph) {
            ImVec2 q0((g_pill_x + f0 * kPillW) * W, p0.y + ph * 0.16f),
                q1((g_pill_x + f1 * kPillW) * W, p1.y - ph * 0.16f);
            dl->AddRectFilled(q0, q1, IM_COL32(255, 200, 0, 40), 4.0f);
            dl->AddRect(q0, q1, IM_COL32(255, 200, 0, 255), 4.0f, 0, 1.5f);
            ImVec2 gs = ImGui::GetFont()->CalcTextSizeA(ImGui::GetFontSize() * 1.25f, FLT_MAX, 0, glyph);
            dl->AddText(ImGui::GetFont(), ImGui::GetFontSize() * 1.25f,
                        ImVec2((q0.x + q1.x - gs.x) / 2, (q0.y + q1.y - gs.y) / 2), IM_COL32(255, 220, 80, 255),
                        glyph);
        };
        op_button(0.50f, 0.625f, "-");
        op_button(0.645f, 0.77f, "+");
        {
            const char* done = Lang4("DONE", "SELESAI", "LISTO", "PRONTO");
            ImVec2 d0((g_pill_x + 0.79f * kPillW) * W + 2, p0.y + 3), d1(p1.x - 3, p1.y - 3);
            dl->AddRectFilled(d0, d1, IM_COL32(255, 200, 0, 255), round * 0.8f);
            ImVec2 ds = ImGui::GetFont()->CalcTextSizeA(ImGui::GetFontSize(), FLT_MAX, 0, done);
            dl->AddText(ImVec2((d0.x + d1.x - ds.x) / 2, (d0.y + d1.y - ds.y) / 2), IM_COL32(24, 20, 0, 255), done);
        }
        const char* hint = Lang4("Drag a control to move it - pinch to resize - this bar drags too", "Seret kontrol untuk memindah - cubit untuk ukuran - bar ini juga bisa digeser", "Arrastra un control para moverlo - pellizca para el tamaño - esta barra también se mueve", "Arraste um controle para mover - pinçe para o tamanho - esta barra também se move");
        const float hfs = ImGui::GetFontSize() * 0.72f;
        ImVec2 hs = ImGui::GetFont()->CalcTextSizeA(hfs, FLT_MAX, 0, hint);
        float hx = std::clamp((p0.x + p1.x - hs.x) / 2, 4.0f, std::max(4.0f, W - hs.x - 4.0f));
        dl->AddText(ImGui::GetFont(), hfs, ImVec2(hx, p1.y + 0.006f * H), IM_COL32(255, 255, 255, 165), hint);
    }
}

}  // namespace touch
