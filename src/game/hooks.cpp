// Hooks for default.xbe. A strong definition replaces the recompiled function at that address, for example:
//
// #include "xdk/hle.h"
#include "xdk/d3d8.h"
//
// X86_EXTERN_FUNC(__imp__sub_00012345);
// X86_FUNC(sub_00012345) {
//     __imp__sub_00012345(ctx, base);  // the original
// }
//
// THPS4 hooks land here as the port finds the functions that need them (Bink movie
// playback and the push-buffer fast paths are the known candidates so far).

#include <SDL3/SDL.h>

#include <cmath>
#include <cstring>

#include "common/aspect.h"
#include "common/menutouch.h"
#include "common/mymusic.h"
#include "common/spin_trace.h"
#include "common/text_input.h"
#include "common/options.h"
#include "kernel/memory.h"

#include <deque>
#include <mutex>
#include "core/log.h"
#include "cpu/x86_context.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"

// WidenAspect: the widescreen hook for the Neversoft engine.
// sub_0003BD50 is the engine's camera setup - (camera, position, fovX in
// degrees, aspect, b) - and the ONLY caller of the projection builder
// sub_00126771 in the whole game. The builder computes m00 = 2*zn/A with
// A = 4*tan(fovX/2), and m11 = 2*zn/arg3 where the caller passes
// arg3 = A/a - so m11 = a * m00, i.e. the argument at [esp+0x10] IS the
// aspect the engine assumed.
//
// Section 200 corrects what "widen" means here (Connor, on device:
// the old form felt like a zoom, not a wider view - he was right).
// m00 depends on fovX alone and m11 = a * m00, so swapping the aspect
// while keeping fovX left the horizontal view untouched and shrank
// the vertical one: same width, less height, a crop. A wider view
// keeps the vertical angle and grows the horizontal one instead -
// m11 stays, so m00 must fall by a0/a1, which means fovX grows:
// tan(new/2) = tan(old/2) * a1/a0. The hook now rewrites both
// arguments and the engine builds the genuinely wider picture
// itself (true Hor+). Only the camera path is touched, so the HUD -
// drawn by the engine's separate 2D path - keeps its place.
// Split-screen viewports and render targets pass aspects outside
// the fullscreen pair and keep the engine's numbers.
void WidenAspect(X86Context& ctx, uint8_t*) {
    if (!game::Ultrawide()) return;
    const uint32_t esp = ctx.esp;  // at the entry instruction [esp] is the return address
    const float fov = kernel::G<float>(esp + 0x0C);
    if (!(fov > 30.0f && fov < 120.0f)) return;
    const float a = kernel::G<float>(esp + 0x10);
    if (!(a > 1.30f && a < 1.80f)) return;  // 4:3 .. 16:9, the fullscreen pair
    const float out = game::Aspect();
    const double wide = 2.0 * std::atan(std::tan(double(fov) * 3.141592653589793 / 360.0) * (out / a)) *
                        180.0 / 3.141592653589793;
    if (!(wide > fov && wide < 150.0)) return;
    kernel::G<float>(esp + 0x10) = out;
    kernel::G<float>(esp + 0x0C) = float(wide);
    LOG_FIRST(4, "wide: camera fov %.1f -> %.1f, engine aspect %.3f -> output %.3f",
              fov, wide, a, out);
}

// ExitGame (section 55): GotoXboxDashboard (0xD5E00) is the game's own quit
// builtin - the QB builtin table at 0x1B2C98 names it, and its body builds a
// launch block and calls XLaunchNewImageA, which the HLE refuses (there is
// no dashboard to launch). Turn the builtin into a host quit instead: the
// SDL_EVENT_QUIT reaches the main loop's Dispatch, which shuts the process
// down cleanly (native/main.cpp). The original body still runs after this
// prefix hook and its refused launch is harmless. This is the landing pad:
// the bridge stage adds the visible Exit item to the main menu
// (scripts\skateshop.qb) pointing at this builtin, and any script path that
// already calls it starts working the moment it is reached.
void ExitGame(X86Context&, uint8_t*) {
    LOG_FIRST(1, "exit: GotoXboxDashboard called, quitting");
    SDL_Event e{};
    e.type = SDL_EVENT_QUIT;
    SDL_PushEvent(&e);
}

// Null-profile guards (section 108): the skater profile object's script
// query methods - every one reads or writes the CStruct embedded at
// this+0x44 through the CStruct getters, so a call with this == NULL reads
// guest address 0x44 and the process dies (SIGSEGV, device tombstone
// 2026-11-19). That is exactly what an orphaned save produces: the save
// was written while a mod skater was the stored profile, the mod is later
// disabled or removed, and loading ends with no current profile while the
// front-end scripts still ask it questions (the tombstone's chain ends in
// sub_000B55E0 'is_pro'). The engine's own answer for a missing component
// is 0, so each guard answers 0 - not pro, not secret, no points - and the
// game stays alive to let the player pick a stock skater and re-save.
// The strong definitions replace the recompiled bodies; with a real
// profile they forward to the original untouched. The stack adjustment
// mirrors each original's ret exactly (4 for the return address plus its
// ret immediate). The is_locked query (sub_000B5600) has no standalone
// recompiled body - its only caller, sub_000E2520, tail-jumps into it and
// the recomp inlined it there - so it cannot be guarded by symbol and is
// deliberately left out.
#define PROFILE_GUARD(func, ret_imm)                                     \
    X86_EXTERN_FUNC(__imp__##func);                                      \
    X86_FUNC(func) {                                                     \
        if (ctx.ecx != 0) {                                              \
            __imp__##func(ctx, base);                                    \
            return;                                                      \
        }                                                                \
        LOG_FIRST(6, "profile: " #func " with no active profile, "       \
                     "answered 0 (orphaned save?)");                     \
        ctx.eax = 0;                                                     \
        ctx.esp += 4 + (ret_imm);                                        \
    }

PROFILE_GUARD(sub_000B5400, 4)  // add points_available
PROFILE_GUARD(sub_000B5450, 0)  // get points_available
PROFILE_GUARD(sub_000B5470, 4)  // add max_specials
PROFILE_GUARD(sub_000B54C0, 0)  // get max_specials
PROFILE_GUARD(sub_000B54E0, 4)  // get profile string by crc (stance, ...)
PROFILE_GUARD(sub_000B5580, 4)  // get component by name
PROFILE_GUARD(sub_000B55A0, 0)  // get specials
PROFILE_GUARD(sub_000B55C0, 0)  // get name
PROFILE_GUARD(sub_000B55E0, 0)  // is_pro - the tombstone's crash site
PROFILE_GUARD(sub_000B5620, 0)  // is_secret
PROFILE_GUARD(sub_000B56D0, 4)  // get component for save compression
PROFILE_GUARD(sub_000B57B0, 4)  // its mirror
PROFILE_GUARD(sub_000B5890, 8)  // assign trick (specials/trickname/trickslot)

#undef PROFILE_GUARD

namespace game {

// MusicDuckFrame (section 74): the automatic duck for My Music (section 73),
// A per-frame host function the D3DDevice_Swap HLE calls, driving the game's
// own music switch while the host's songs play. THPS4's switch is its music
// volume, proven from the generated code:
//
// - The SetMusicVolume builtin (CFunc table at 0x1B2838, entry 216, handler
//   sub_000D4970) reads a float parameter (default 100) and calls the engine
//   setter sub_0002C0A0 with it - nothing else.
// - sub_0002C0A0 validates 0..100 (against the constants at 0x18ED28/0x18FECC),
//   stores the value in the float global at 0x1AC440 and applies it to the
//   live music stream (tail call sub_0002AFD0 -> sub_0002A740, which turns
//   0..100 into hundredths of a dB, 0 = -6400 = silence, and sets the music
//   stream's mix-bin volumes). It no-ops while the sound state at 0x2D0468
//   is 2 or the enable byte at 0x1AC43C is 0 - the states where the music
//   system is not running and there is nothing to duck.
// - The global is the value everything else reads: the music init
//   (sub_0002BEA0) loads it from the profile's "MusicVolume" int (QbKey
//   0xABD4A575, default 50 - also its initial value in the image), a stream
//   start (sub_0002CA30) takes its initial volume from it, and sub_0002C370
//   re-applies it. So holding the global at 0 through the game's own setter
//   silences the soundtrack completely - current track, next tracks, fades -
//   while the game's music state machine keeps running, and the player's own
//   slider writes land in the same global, where this frame reads them.
//
// While My Music is the source: any nonzero value found in the global is the
// player's own (a slider move, a profile load), so it is adopted as the value
// to restore, then the setter is called with 0. When the source returns to
// the game, the saved value is written back through the same setter, and the
// duck is only considered lifted once the global reads back as that value
// (a setter call the game refuses, in its not-running states, is retried on
// later frames). kernel::CallGuest saves and restores every guest register
// and the stack, so the call from inside the Swap HLE is transparent.
// The player's value, as 0..1, is also published to the host player each
// frame: My Music follows the game's Music Volume slider (section 74,
// mymusic::SetGameMusicLevel).
void MusicDuckFrame(X86Context& ctx) {
    constexpr uint32_t kMusicVolumeGlobal = 0x1AC440;  // float, 0..100
    constexpr uint32_t kSetMusicVolume = 0x2C0A0;      // the engine setter (cdecl, one float)
    static bool ducked = false;
    static float saved = 0.0f;
    const float cur = kernel::G<float>(kMusicVolumeGlobal);
    if (Opt().music_source == mymusic::kSourceMine) {
        if (cur != 0.0f) {
            saved = cur;  // the player's own value, possibly just changed
            ducked = true;
            const uint32_t zero = 0;  // 0.0f
            kernel::CallGuest(ctx, kSetMusicVolume, {zero});
            LOG_FIRST(6, "musicduck: game music %.0f -> 0 (My Music is playing)", cur);
        }
        mymusic::SetGameMusicLevel((ducked ? saved : cur) / 100.0f);
    } else {
        if (ducked) {
            uint32_t bits;
            std::memcpy(&bits, &saved, sizeof bits);
            kernel::CallGuest(ctx, kSetMusicVolume, {bits});
            if (kernel::G<float>(kMusicVolumeGlobal) == saved) {
                ducked = false;
                LOG_FIRST(6, "musicduck: game music restored to %.0f", saved);
            }
        }
        mymusic::SetGameMusicLevel(cur / 100.0f);
    }
}

// TextInput (section 247): the phone keyboard for the game's own
// text-entry screens - see common/text_input.h. The state lives
// here because the open/close hooks and the pump are all guest
// side; the SDL layer only reads Active() and queues with Push().
namespace text {

std::atomic<bool> g_open{false};
std::mutex g_mu;
std::deque<uint32_t> g_queue;
uint32_t g_host = 0;         // guest thread only: the script object that opened the screen
uint32_t g_live_script = 0;  // guest thread only: the script object that stepped most recently
bool g_anchor_next = false;  // guest thread only: Done was fired and the screen is still up

void NoteLiveScript(uint32_t obj) { g_live_script = obj; }

void SetOpen(uint32_t host) {
    g_host = host;
    g_anchor_next = false;
    g_open.store(true);
    LOGI("text: on-screen keyboard open, host %08X", host);
}

void SetClosed() {
    // StopKeyboardHandler also fires on menu exits that never
    // opened a screen; only a real close counts (and clears).
    if (!g_open.exchange(false)) return;
    g_host = 0;
    g_anchor_next = false;
    std::lock_guard lock(g_mu);
    g_queue.clear();
    LOGI("text: on-screen keyboard closed");
}

bool Active() { return g_open.load(); }

void Push(uint32_t cp) {
    std::lock_guard lock(g_mu);
    if (g_queue.size() < 256) g_queue.push_back(cp);
}

}  // namespace text

namespace {

// The keyboard screen's own pieces, by name CRC: the scripts the
// pump spawns, the elements the Done action fires at, and the
// create script whose instance is the spawn host.
constexpr uint32_t kCreateKeyboard = 0xF0425254;   // create_onscreen_keyboard
constexpr uint32_t kButtonPressed = 0x3894D264;    // keyboard_button_pressed
constexpr uint32_t kHandleBackspace = 0xE98F5150;  // keyboard_handle_backspace
constexpr uint32_t kDoneButton = 0x7B30FF78;       // keyboard_done_button
constexpr uint32_t kAnchor = 0x31631B98;           // keyboard_anchor
constexpr uint32_t kNameText = 0xC4745838;         // 'text'
constexpr uint32_t kNameMaxLength = 0x69E3A1C4;    // 'max_length'

// Spawn one of the keyboard's scripts on the host that opened
// the screen, through the engine's own spawn-and-run entry
// (sub_0001C300: the host in ecx, the script CRC and the params
// struct on the stack). For a character the params are
// { text = "<c>", max_length = <the screen's own cap> } - the
// same params the screen's key buttons carry - in a scratch
// struct built the way menutouch builds its event params; the
// script itself applies the cap, the caller's character set,
// the display mirror (stars on password screens) and the
// cursor. max_length comes from the field StartKeyboardHandler
// stored on the input manager ([[0x27D720]+0x58]); when it
// reads 0 the member is left out and the script skips its cap.
void SpawnKeyboardScript(X86Context& ctx, uint32_t host, uint32_t crc, uint32_t cp, bool is_char) {
    static uint32_t mem = 0;  // head cell + two components + the char buffer
    if (!mem) {
        mem = mem::AllocSystem(128);
        std::memset(kernel::HostPtr(mem), 0, 128);
    }
    const uint32_t head = mem, c1 = mem + 16, c2 = mem + 32, buf = mem + 64;
    auto w = [](uint32_t va, uint32_t v) { kernel::G<uint32_t>(va) = v; };
    if (is_char) {
        const uint32_t mgr = kernel::G<uint32_t>(0x27D720);
        const uint32_t maxlen = mgr ? kernel::G<uint32_t>(mgr + 0x58) : 0;
        kernel::G<uint8_t>(buf) = uint8_t(cp);
        kernel::G<uint8_t>(buf + 1) = 0;
        w(head, c1);
        w(c1 + 0, 3);  // string
        w(c1 + 4, kNameText);
        w(c1 + 8, buf);
        w(c1 + 12, maxlen ? c2 : 0);
        if (maxlen) {
            w(c2 + 0, 1);  // int
            w(c2 + 4, kNameMaxLength);
            w(c2 + 8, maxlen);
            w(c2 + 12, 0);
        }
    } else {
        w(head, 0);  // no params
    }
    ctx.ecx = host;
    kernel::CallGuest(ctx, 0x1C300, {crc, head});
}

}  // namespace

// The pump: one queued item per frame, so a pasted line lands
// at the game's own pace and the screen's feedback (the key
// clicks, the cursor) stays readable.
void TextInputFrame(X86Context& ctx) {
    if (!text::g_open.load()) return;
    // A Done fired last frame that left the screen up means the
    // Done button is not the way out of this variant - the
    // no_buttons screen hangs its Done on the anchor itself.
    if (text::g_anchor_next) {
        text::g_anchor_next = false;
        menutouch::FirePadChoose(ctx, kAnchor);
        return;
    }
    uint32_t cp;
    {
        std::lock_guard lock(text::g_mu);
        if (text::g_queue.empty()) return;
        cp = text::g_queue.front();
        text::g_queue.pop_front();
    }
    if (cp == '\r') {
        menutouch::FirePadChoose(ctx, kDoneButton);
        text::g_anchor_next = true;  // SetClosed clears it if the screen went away
        return;
    }
    // The spawn host: the create script's instance ends the
    // moment the screen is built (beta-1.60's log: every spawn
    // was dropped on it), so fall back to the most recent live
    // script object. The keyboard's scripts touch only the
    // screen's global elements, and the game's own key presses
    // run them on the screen's button scripts - any live script
    // object is the same class of host. Either way the object
    // is validated before use: committed, with a name and a
    // dispatch table still in place.
    uint32_t host = text::g_host;
    if (!host || !mem::IsCommitted(host) || kernel::G<uint32_t>(host + 0x3A0) != kCreateKeyboard ||
        !kernel::G<uint32_t>(host + 0x394))
        host = text::g_live_script;
    if (!host || !mem::IsCommitted(host) || !kernel::G<uint32_t>(host + 0x3A0) ||
        !kernel::G<uint32_t>(host + 0x394)) {
        LOG_FIRST(4, "text: no live script to spawn on, input dropped");
        return;
    }
    if (host != text::g_host)
        LOG_FIRST(8, "text: spawning on live script %08X name %08X", host,
                  kernel::G<uint32_t>(host + 0x3A0));
    if (cp == '\b')
        SpawnKeyboardScript(ctx, host, kHandleBackspace, 0, false);
    else
        SpawnKeyboardScript(ctx, host, kButtonPressed, cp, true);
}

// Spawn a parameterless script on the most recent live script
// object (section 251). The host rule is the keyboard pump's:
// the object that created a screen ends with it, so spawn on
// whatever script stepped last, validated the same way - the
// scripts spawned this way touch only global screen elements
// and run happily on any live host.
bool SpawnScriptOnLive(X86Context& ctx, uint32_t script_crc) {
    const uint32_t host = text::g_live_script;
    if (!host || !mem::IsCommitted(host) || !kernel::G<uint32_t>(host + 0x3A0) ||
        !kernel::G<uint32_t>(host + 0x394))
        return false;
    static uint32_t mem = 0;  // one empty params struct: head, no components
    if (!mem) {
        mem = mem::AllocSystem(16);
        std::memset(kernel::HostPtr(mem), 0, 16);
    }
    kernel::G<uint32_t>(mem) = 0;
    ctx.ecx = host;
    kernel::CallGuest(ctx, 0x1C300, {script_crc, mem});
    return true;
}

}  // namespace game

// ParticleTrace (section 172): the fountain investigation. The level
// scripts build the fountain's spray by calling the particle builtins
// in the CFunc table (guest 0x1B2838, {name, handler} entries - the
// handlers were read out of the XBE in the lab): CreateParticleSystem
// at 0xD5E70, LoadParticleTexture at 0x5EFE0, DestroyParticleSystem at
// 0xD60E0, ShouldEmitParticles at 0xDAA20, ParticlesOn at 0xDAA60,
// ParticlesOff at 0xDAAA0. The draw census (section 166) proved the
// spray is never submitted to the backend, so the chain stops on the
// guest side; these prefix hooks log each call and its parameter
// struct (components: type, name checksum, value) so a London log
// shows which calls happen at all, and with what.
void ParticleCall(const char* name, X86Context& ctx) {
    const uint32_t p = ctx.ecx;
    uint32_t t0 = 0, n0 = 0, v0 = 0, t1 = 0, n1 = 0, v1 = 0;
    if (p) {
        t0 = kernel::G<uint32_t>(p);
        n0 = kernel::G<uint32_t>(p + 4);
        v0 = kernel::G<uint32_t>(p + 8);
        const uint32_t nx = kernel::G<uint32_t>(p + 0x0C);
        if (nx) {
            t1 = kernel::G<uint32_t>(nx);
            n1 = kernel::G<uint32_t>(nx + 4);
            v1 = kernel::G<uint32_t>(nx + 8);
        }
    }
    LOGI("particle: %s params %08X [%u %08X %08X] [%u %08X %08X]", name, p, t0, n0, v0, t1, n1,
         v1);
}

// The budget lives in each wrapper, not in ParticleCall (section
// 181's correction): the first cut shared one LOG_FIRST counter
// across every builtin, the front end's emission polls ate all
// 120 lines in the first seconds, and the log went silent for
// the rest of the session - which read exactly like "particles
// stop in gameplay" and was only the trace running out. The
// rare, decisive calls (create, destroy, on, off, exists) get
// deep budgets of their own; the per-frame poll gets a handful.
#define PARTICLE_HOOK(fn, call_name, budget)                             \
    void fn(X86Context& ctx, uint8_t*) {                                 \
        static std::atomic<int> s_n{0};                                  \
        if (s_n.fetch_add(1, std::memory_order_relaxed) < (budget))      \
            ParticleCall(call_name, ctx);                                \
    }

// SpawnTrace (section 181): the native spawn sites for the skater
// particle scripts. The XBE references the name strings
// InitSkaterParticles from sub_000CA020 and sub_000A15B0, and
// sparks_on from sub_00092860 and sub_00097750 - the engine spawns
// those QB scripts from native code. A gameplay log with these
// lines but no particle builtin calls puts the break inside the
// script spawn; no lines at all puts it above, in whatever state
// machine was supposed to call these functions. Each site keeps
// its own budget for the same reason as the builtins below.
void SpawnSite(const char* name, X86Context& ctx) {
    LOGI("particle: spawn site %s ecx %08X edx %08X ret %08X", name, ctx.ecx, ctx.edx,
         ctx.esp ? kernel::G<uint32_t>(ctx.esp) : 0);
}

#define SPAWN_HOOK(fn, site_name, budget)                                \
    void fn(X86Context& ctx, uint8_t*) {                                 \
        static std::atomic<int> s_n{0};                                  \
        if (s_n.fetch_add(1, std::memory_order_relaxed) < (budget))      \
            SpawnSite(site_name, ctx);                                   \
    }

// Online proxy: the two skater sites also log their stack
// arguments. The natural boot-time creation call carries the genuine
// recipe the direct creation sequence has to reproduce - CA020's
// four arguments (profile value, mode, profile index, list index)
// and A15B0's seven (the new skater's init set).
// Online proxy: the genuine skater-init arguments, captured
// from the boot-time A15B0 call so the bridge can replay the creation
// sequence for a proxy skater. g_proxy_init_for is the skater the args
// belong to; the bridge only replays them while that skater is the
// local one.
uint32_t g_proxy_init_args[7] = {};
uint32_t g_proxy_init_for = 0;

void SpawnSiteSkater(const char* name, X86Context& ctx, int nargs) {
    uint32_t a[7] = {};
    for (int i = 0; i < nargs && i < 7; i++)
        a[i] = ctx.esp ? kernel::G<uint32_t>(ctx.esp + 4 + uint32_t(i) * 4) : 0;
    if (nargs == 7 && !g_proxy_init_for) {
        // First call only: the boot-time creation of the local skater.
        // The bridge's own replay calls A15B0 again for the proxy, and
        // that call must not overwrite the genuine recipe (beta-1.142's
        // later presses were refused for exactly that reason).
        for (int i = 0; i < 7; i++) g_proxy_init_args[i] = a[i];
        g_proxy_init_for = ctx.ecx;
    }
    LOGI("particle: spawn site %s ecx %08X edx %08X ret %08X ebx %08X esi %08X edi "
         "%08X args %08X %08X %08X %08X %08X %08X %08X",
         name, ctx.ecx, ctx.edx, ctx.esp ? kernel::G<uint32_t>(ctx.esp) : 0, ctx.ebx,
         ctx.esi, ctx.edi, a[0], a[1], a[2], a[3], a[4], a[5], a[6]);
}

#define SPAWN_HOOK_SKATER(fn, site_name, nargs, budget)                  \
    void fn(X86Context& ctx, uint8_t*) {                                 \
        static std::atomic<int> s_n{0};                                  \
        if (s_n.fetch_add(1, std::memory_order_relaxed) < (budget))      \
            SpawnSiteSkater(site_name, ctx, nargs);                      \
    }

SPAWN_HOOK_SKATER(SpawnSiteInit, "CA020 (skater init)", 4, 120)
SPAWN_HOOK_SKATER(SpawnSiteInitB, "A15B0 (skater init)", 7, 120)
SPAWN_HOOK(SpawnSiteSparks, "92860 (sparks_on)", 300)
SPAWN_HOOK(SpawnSiteSparksB, "97750 (sparks_on)", 300)

// NodeTrace (section 193): the level node creator and the lazy
// cluster driver. The creator takes the node index on the stack;
// its return address names the caller - 0xD821D is the level-load
// parse pass (which only creates CreatedAtStart nodes), 0xDB840
// is the cluster dispatcher. Parse calls are sampled (a level has
// thousands of nodes); every other caller is logged in full, and
// the driver itself is logged whenever it is entered at all.
// Section 446: per-index level-node create counts, shared between
// the NodeCreate trace and the ClusterCall veto below. The cluster
// dispatcher (sub_000DB7D0) is skater-aware: with a second skater
// in the world that the roster cannot account for (the online proxy's
// unlisted proxy), its create cycle for the node in the spawn
// area's cluster never settles - it re-issues a mode-0 create
// every few frames (273 creates of node 3312 in one beta-1.157
// session, against 0-2 in any session without the proxy), and the
// churn is what stalls or crashes those sessions minutes later.
// The node itself is created by the first call; the repeats are
// pure waste the game would never issue for a listed skater.
static uint8_t g_node_creates[65536];
extern uint32_t g_proxy_proxy;

void NodeCreate(X86Context& ctx, uint8_t*) {
    static std::atomic<int> s_parse{0}, s_other{0};
    if (!ctx.esp) return;
    const uint32_t ret = kernel::G<uint32_t>(ctx.esp);
    const uint32_t index = kernel::G<uint32_t>(ctx.esp + 4);
    if (ret == 0xD821D) {
        // the parse pass starts a level at index 0: a new level
        // re-arms every node's first create
        if (index == 0) std::memset(g_node_creates, 0, sizeof(g_node_creates));
        if (index < 65536 && g_node_creates[index] < 255) g_node_creates[index]++;
        if (s_parse.fetch_add(1, std::memory_order_relaxed) < 40)
            LOGI("particle: node create (parse) index %u", index);
    } else {
        if (index < 65536 && g_node_creates[index] < 255) g_node_creates[index]++;
        if (s_other.fetch_add(1, std::memory_order_relaxed) < 300)
            LOGI("particle: node create index %u ret %08X", index, ret);
    }
}

void ClusterDrive(X86Context& ctx, uint8_t*) {
    static std::atomic<int> s_n{0};
    if (s_n.fetch_add(1, std::memory_order_relaxed) >= 200 || !ctx.esp) return;
    LOGI("particle: cluster driver ret %08X args %08X %08X ecx %08X edx %08X",
         kernel::G<uint32_t>(ctx.esp), kernel::G<uint32_t>(ctx.esp + 4),
         kernel::G<uint32_t>(ctx.esp + 8), ctx.ecx, ctx.edx);
}

// EmitTrace (section 204): the emit script of a particle
// system is spawned once at creation - the fix-up sub_0005C3E0
// (system in ecx, the emit script's checksum as the first
// stack arg) resolves it through sub_0001C150 into the spawn
// sub_0001BF40 (host in ecx), which turns the host object at
// [sys+0x690] into the running script instance. The spawn
// registers its host here; the ScriptStep hook below watches
// for steps on a registered host, which is the difference
// between "spawned but never scheduled" and "running but
// invisible". Guest thread only, like the rest of the script
// engine traces.
uint32_t g_emit_hosts[64] = {};
uint32_t g_emit_crcs[64] = {};
uint64_t g_emit_steps[64] = {};
int g_emit_count = 0;

void EmitFixup(X86Context& ctx, uint8_t*) {
    static std::atomic<int> s_n{0};
    if (s_n.fetch_add(1, std::memory_order_relaxed) >= 200 || !ctx.esp) return;
    LOGI("particle: emit fixup sys %08X crc %08X", ctx.ecx,
         kernel::G<uint32_t>(ctx.esp + 4));
}

// On sub_0001C150 (section 207): the host arrives in ecx,
// the script checksum is the first stack argument, the
// shared context the second, the system the third. Only the
// two particle fix-up call sites register - return 0x5C4A6
// from the emit fix-up, 0x5C576 from the update fix-up; the
// helper's other callers (menus, goals, the rest of the
// engine) pass through unseen, which is what beta-1.44's
// registry drowned in.
void EmitSpawn(X86Context& ctx, uint8_t*) {
    static std::atomic<int> s_n{0};
    if (!ctx.esp) return;
    const uint32_t ret = kernel::G<uint32_t>(ctx.esp);
    if (ret != 0x5C4A6 && ret != 0x5C576) return;
    const uint32_t crc = kernel::G<uint32_t>(ctx.esp + 4);
    if (g_emit_count < 64) {
        const int slot = g_emit_count++;
        g_emit_hosts[slot] = ctx.ecx;
        g_emit_crcs[slot] = crc;
    }
    if (s_n.fetch_add(1, std::memory_order_relaxed) >= 200) return;
    LOGI("particle: emit spawn host %08X crc %08X sys %08X ret %08X", ctx.ecx, crc,
         kernel::G<uint32_t>(ctx.esp + 12), ret);
}

// PoolTrace (section 209): the per-system update's view of
// the pool. A system's live count only matters when it
// changes, so log first sight and changes, a few lines per
// system; a fountain system pinned at zero while its emit
// script loops convicts the emit command's aim, a healthy
// count moves the hunt to the draw.
void PoolUpdate(X86Context& ctx, uint8_t*) {
    // the segment snapshot (section 228): the first time a big
    // system holds live particles, read the push segment itself -
    // the device fields and every begin header in it. The drains
    // at the dispatch and at Swap parsed ranges that held no
    // packet while the pools were live, so where the packet
    // actually sits is read off the memory, not the pointer.
    {
        static bool snapped = false;
        const uint32_t cap = kernel::G<uint32_t>(ctx.ecx + 0x634);
        const int32_t live0 = int32_t(kernel::G<uint32_t>(ctx.ecx + 0x638));
        if (!snapped && cap >= 100 && live0 > 0) {
            snapped = true;
            const uint32_t dev = kernel::G<uint32_t>(0x122E10);
            if (dev) {
                const uint32_t w = kernel::G<uint32_t>(dev);
                const uint32_t thr = kernel::G<uint32_t>(dev + 4);
                LOGI("segsnap: dev %08X w %08X thr %08X flags %08X seg %08X/%08X",
                     dev, w, thr, kernel::G<uint32_t>(dev + 8), kernel::G<uint32_t>(dev + 0x350),
                     kernel::G<uint32_t>(dev + 0x354));
                if (thr > 0xF000) {
                    const uint32_t base = thr - 0xF000;  // the scratch segment's base
                    char line[512];
                    int n = 0;
                    for (uint32_t p = base; p + 4 <= thr && n < 10; p += 4)
                        if (kernel::G<uint32_t>(p) == 0x000417FCu) {
                            char* q = line;
                            q += std::snprintf(q, 24, "%08X ", p);
                            for (int i = 0; i < 6; i++)
                                q += std::snprintf(q, 40, "%08X ", kernel::G<uint32_t>(p + 4 + i * 4));
                            *q = 0;
                            LOGI("segsnap: begin at %s", line);
                            n++;
                        }
                    LOGI("segsnap: %d begin headers in [%08X, %08X)", n, base, thr);
                }
            }
        }
    }
    struct Seen {
        uint32_t sys;
        int32_t live;
        int lines;
    };
    static Seen s_seen[96] = {};
    static int s_n = 0;
    const uint32_t sys = ctx.ecx;
    if (!sys) return;
    const int32_t live = int32_t(kernel::G<uint32_t>(sys + 0x638));
    Seen* s = nullptr;
    for (int i = 0; i < s_n; i++)
        if (s_seen[i].sys == sys) {
            s = &s_seen[i];
            break;
        }
    if (!s) {
        if (s_n >= 96) return;
        s = &s_seen[s_n++];
        s->sys = sys;
        s->live = -1;
        s->lines = 0;
    }
    if (s->live == live || s->lines >= 8) return;
    s->live = live;
    s->lines++;
    LOGI("particle: pool sys %08X name %08X live %d cap %u f688 %u", sys,
         kernel::G<uint32_t>(sys + 0x684), live, kernel::G<uint32_t>(sys + 0x634),
         kernel::G<uint8_t>(sys + 0x688));
}

// ProcessTrace (section 217): witnesses for the process
// loop behind the stock link freeze (section 213). A loop
// entry with the completion byte still 0 is the abnormal
// shape; the setter and ResetEngine logs name who completes
// a process in the healthy flow, if anyone does.
std::atomic<uint32_t> g_process_iter{0};

void ProcessRun(X86Context& ctx, uint8_t*) {
    static std::atomic<int> budget{60};
    g_process_iter.store(0);
    const uint32_t obj = ctx.ecx;
    if (!obj || kernel::G<uint8_t>(obj) != 0) return;
    if (budget.fetch_sub(1) <= 0) return;
    LOGI("process: run obj %08X byte 0 c4 %u c8 %u ret %08X", obj, kernel::G<uint32_t>(obj + 0xC4),
         kernel::G<uint32_t>(obj + 0xC8), kernel::G<uint32_t>(ctx.esp));
}

void ProcessDone(X86Context& ctx, uint8_t*) {
    static std::atomic<int> budget{60};
    if (budget.fetch_sub(1) <= 0) return;
    LOGI("process: done obj %08X ret %08X", ctx.ecx, kernel::G<uint32_t>(ctx.esp));
}

void ResetEngineCall(X86Context& ctx, uint8_t*) {
    static std::atomic<int> budget{20};
    if (budget.fetch_sub(1) <= 0) return;
    LOGI("process: ResetEngine ret %08X", kernel::G<uint32_t>(ctx.esp));
}

// ProcessStep (sections 220 and 224): the shared witness on
// the process loop's body components. beta-1.50's run showed
// every component entry sees the completion byte clear, in
// health and (by the watchdog) in the freeze alike - and the
// flat budget burned at boot, before the freeze ever came.
// Now ProcessRun (the loop's entry) resets an iteration
// counter and only the SECOND and later passes through the
// body are logged: a healthy call runs the body once, so any
// logged step is the loop repeating - the freeze's shape.
void ProcessStep(X86Context& ctx, uint8_t*) {
    static std::atomic<int> budget{80};
    const uint32_t ret = kernel::G<uint32_t>(ctx.esp);
    if (ret < 0x29700 || ret > 0x297D0) return;
    if (ret == 0x29718) g_process_iter.fetch_add(1);  // the arena flip opens each body pass
    if (g_process_iter.load() < 2) return;
    const uint32_t obj = kernel::G<uint32_t>(0x1C46E8);
    if (!obj || budget.fetch_sub(1) <= 0) return;
    LOGI("process: step ret %08X iter %u byte %u c4 %u", ret, g_process_iter.load(), kernel::G<uint8_t>(obj),
         kernel::G<uint32_t>(obj + 0xC4));
}

// LibPush (sections 218 and 224): drain the D3D library's
// own pushbuffer through the HLE's interpreter. The context
// pointer lives at [0x122E10]; its first field is the write
// pointer, the second the buffer end. beta-1.50's log
// redrew the model: the buffer is a per-frame scratch (the
// write pointer resets to the segment base between runs),
// and the commit function is never actually called by the
// executing path - the kick is. So allocations only track
// where the current run began, and the kick drains it.
namespace {
// the start of the pushbuffer run being built: the lowest
// allocation pointer seen since the last kick (section 224)
uint32_t g_lib_run_start = 0;
}

void PushAlloc(X86Context&, uint8_t*) {
    static std::atomic<int> budget{12};
    const uint32_t dev = kernel::G<uint32_t>(0x122E10);
    if (!dev) return;
    const uint32_t cur = kernel::G<uint32_t>(dev), end = kernel::G<uint32_t>(dev + 4);
    if (budget.fetch_sub(1) > 0)
        LOGI("push: alloc dev %08X cur %08X end %08X run %08X", dev, cur, end, g_lib_run_start);
    if (cur && (!g_lib_run_start || cur < g_lib_run_start)) g_lib_run_start = cur;
    d3d::NotePushAlloc(cur, end);
}

// DrawDrain (section 226): the particle draw dispatch runs
// once per system per frame, after the previous system's
// packet is complete in the segment but before anything can
// reset the write pointer - drain up to it and follow.
void DrawDrain(X86Context&, uint8_t*) {
    const uint32_t dev = kernel::G<uint32_t>(0x122E10);
    if (!dev) return;
    const uint32_t w = kernel::G<uint32_t>(dev);
    if (!w) return;
    if (g_lib_run_start && w > g_lib_run_start) d3d::DrainPush(g_lib_run_start, w);
    g_lib_run_start = w;
}

void PushCommit(X86Context& ctx, uint8_t*) {
    static std::atomic<int> budget{24};
    const uint32_t dev = kernel::G<uint32_t>(0x122E10);
    if (!dev) return;
    const uint32_t to = kernel::G<uint32_t>(ctx.esp + 4);
    if (budget.fetch_sub(1) > 0)
        LOGI("push: commit dev %08X cur %08X arg %08X run %08X", dev, kernel::G<uint32_t>(dev), to, g_lib_run_start);
}

// the kick (section 224): the run since the last kick is
// complete the moment the put register is written - drain
// it, from the lowest allocation pointer the run saw up to
// the device's current write pointer
void PushKick(X86Context&, uint8_t*) {
    static std::atomic<int> budget{8};
    const uint32_t dev = kernel::G<uint32_t>(0x122E10);
    if (!dev) return;
    const uint32_t cur = kernel::G<uint32_t>(dev);
    if (budget.fetch_sub(1) > 0) LOGI("push: kick cur %08X run %08X", cur, g_lib_run_start);
    if (g_lib_run_start && cur > g_lib_run_start) d3d::DrainPush(g_lib_run_start, cur);
    g_lib_run_start = 0;
}

// SpinTrace (sections 199 and 202): one hook call per executed
// bytecode instruction of the QB script engine (sub_0001B370;
// the script object arrives in ecx, its current bytecode
// pointer lives at [obj+0xC]). Two detectors share the call:
//
// - one object running a quarter million steps without the
//   runner returning is a loop that will never leave; the dump
//   at doubling thresholds logs the object, the pointer and
//   the bytes there, which name the script in the level data.
// - a global step counter and a ring of recent (object,
//   pointer) samples, read back by the frame watchdog when the
//   guest stalls (game::SpinDump below): the shape the first
//   field use could not rule out is the scheduler cycling
//   objects that each run briefly, which no per-object counter
//   ever catches, and a stall can also be closed before any
//   threshold lands - the ring is already written by then.
//
// Scripts run on the one guest thread, so the per-object
// statics are plain; the ring and counter are atomic because
// the watchdog's monitor reads them from its own thread.
// Diagnostic weight: a few relaxed atomics per instruction -
// it comes back out once the loop is convicted.
std::atomic<uint64_t> g_spin_steps{0};
struct SpinSlot {
    uint32_t obj, pos;
};
SpinSlot g_spin_ring[32] = {};
std::atomic<uint32_t> g_spin_head{0};

void ScriptStep(X86Context& ctx, uint8_t*) {
    static uint32_t s_obj = 0;
    static uint64_t s_count = 0, s_next = 250000;
    const uint32_t obj = ctx.ecx;
    game::text::NoteLiveScript(obj);
    const uint64_t n = g_spin_steps.fetch_add(1, std::memory_order_relaxed);
    if ((n & 0xFFF) == 0 && obj) {
        const uint32_t head = g_spin_head.fetch_add(1, std::memory_order_relaxed);
        g_spin_ring[head & 31] = {obj, kernel::G<uint32_t>(obj + 0xC)};
    }
    if (obj != s_obj) {
        s_obj = obj;
        s_count = 0;
        s_next = 250000;
    }
    // EmitTrace (section 204): a step on a registered emit host
    // proves the spawned instance is being scheduled.
    if (obj && g_emit_count) {
        for (int i = 0; i < g_emit_count; i++) {
            if (g_emit_hosts[i] != obj) continue;
            const uint64_t c = ++g_emit_steps[i];
            if (c <= 3 || c == 10 || c == 100 || c == 1000)
                LOGI("particle: emit script alive host %08X crc %08X steps %llu",
                     obj, g_emit_crcs[i], (unsigned long long)c);
            break;
        }
    }
    if (++s_count != s_next) return;
    s_next *= 2;
    const uint32_t pos = obj ? kernel::G<uint32_t>(obj + 0xC) : 0;
    char hex[144];
    int hp = 0;
    for (int i = 0; i < 48 && pos; i++)
        hp += std::snprintf(hex + hp, int(sizeof(hex)) - hp, "%02X", kernel::G<uint8_t>(pos + i));
    hex[hp] = 0;
    LOGI("script: spin obj %08X steps %llu pos %08X ctx %08X code %s", obj,
         (unsigned long long)s_count, pos, obj ? kernel::G<uint32_t>(obj + 0x10) : 0, hex);
}

// ArgWalkGuard (sections 246/248/249): the freeze behind the
// stock link menus. The argument walker sub_00018FB0 finds the
// end of a call's argument list by skipping one value at a
// time through sub_000184B0, the single-value skipper, with
// the position in eax. The skipper's dispatch is a byte table
// at guest 0x18974 plus a jump table at 0x18934 covering
// tokens 0x03..0x38; a token outside that range, or one whose
// table entry lands on the 0x1892A exit, comes back with the
// position unchanged - and every caller loop then presents
// the same token forever. Section 246 guarded the walk's
// entry (never sees a token reached mid-walk) and section 248
// guarded only the resolved-call tokens 0x43/0x44; beta-1.61
// froze with that guard in place and it never fired, which
// pins the stuck token to one of the table's no-case entries
// instead. So the guard now asks the skipper's own tables the
// exact question - would this token come back unchanged? -
// and steps over the token when the answer is yes: 5 bytes
// for a resolved call (the length the stepper's own call
// cases consume, so the walk continues into the call's
// arguments), 1 byte for anything else. A value never
// occupies zero bytes, so an unchanged return cannot be a
// correct skip; the worst case is one call whose argument
// boundary is computed a few bytes off, against a guaranteed
// freeze otherwise. The first firings log the token, the
// position and the guest return address, naming the exact
// token and call site if this ever triggers again.
// ListInsertGuard (sections 337/340): sub_00028F40 is the
// script engine's list splice. It stores its register
// argument into the node's +8 field (a value, often a name
// checksum - section 340's correction: the first version of
// this guard treated it as a pointer and zeroed real
// values; the register is never touched now), then reads
// the list's tail from [ecx + 4] and, when the tail is
// non-zero, writes the node into [tail + 4] before making
// the node the new tail. Two beta sessions died at that
// tail write with the tail holding 0x90909094, a value
// field read as an address. The guard therefore checks the
// node argument and the list head against the guest's real
// ranges (a bogus one is swapped for a zeroed scratch node
// in the low pages, guest 0x800) and zeroes a poisoned
// tail, so the body skips the tail write and installs the
// node. The first firings log the values and the return
// address, naming the list that carried the poison.
void ListInsertGuard(X86Context& ctx, uint8_t*) {
    auto plausible = [](uint32_t v) {
        return (v >= 0x10000 && v < 0x400000) ||       // the image
               (v >= 0x08000000 && v < 0x0C000000) ||  // the RAM mirror
               (v >= 0x80000000 && v < 0x84000000) ||  // the RAM window
               (v >= 0xC0000000 && v < 0xF0000000);    // the guest stacks
    };
    const uint32_t node = kernel::G<uint32_t>(ctx.esp + 4);
    const uint32_t list = ctx.ecx;
    const bool bad_node = !plausible(node);
    const bool bad_list = !plausible(list);
    // the write that faulted reads the list's own tail field,
    // [list + 4]: a poisoned tail is zeroed, and the body then
    // skips its tail write and just installs the node
    const uint32_t tail = bad_list ? 0 : kernel::G<uint32_t>(list + 4);
    const bool bad_tail = !bad_list && tail != 0 && !plausible(tail);
    if (!bad_node && !bad_list && !bad_tail) return;
    if (bad_node) kernel::G<uint32_t>(ctx.esp + 4) = 0x800;
    if (bad_list) ctx.ecx = 0x800;
    if (bad_tail) kernel::G<uint32_t>(list + 4) = 0;
    static int s_logged = 0;
    if (s_logged < 16) {
        s_logged++;
        LOGI("script: list insert guard node %08X list %08X tail %08X from %08X",
             node, list, tail, kernel::G<uint32_t>(ctx.esp));
    }
}

void ArgWalkGuard(X86Context& ctx, uint8_t*) {
    const uint32_t pos = ctx.eax;
    if (pos < 0x80000000 || pos >= 0x84000000) return;  // guest RAM only
    const uint8_t tok = kernel::G<uint8_t>(pos);
    uint32_t step = 0;
    if (tok == 0x43 || tok == 0x44) {
        step = 5;
    } else {
        const uint32_t rel = uint8_t(tok - 3);
        bool stuck = rel > 0x35;
        if (!stuck) {
            const uint32_t idx = kernel::G<uint8_t>(0x18974 + rel);
            stuck = kernel::G<uint32_t>(0x18934 + idx * 4) == 0x1892A;
        }
        if (stuck) step = 1;
    }
    if (!step) return;
    ctx.eax = pos + step;
    static int s_logged = 0;
    if (s_logged < 16) {
        s_logged++;
        LOGI("script: arg walk guard pos %08X tok %02X step %u from %08X",
             pos, tok, step, kernel::G<uint32_t>(ctx.esp));
    }
}

// TextInput hooks (section 247): StartKeyboardHandler and
// StopKeyboardHandler are CFuncs the game's on-screen keyboard
// calls once when it opens and once when it closes. A CFunc
// handler's ecx is the script object doing the calling - here
// the create script's instance, which the pump later spawns
// the keyboard's own scripts on.
void KbOpen(X86Context& ctx, uint8_t*) { game::text::SetOpen(ctx.ecx); }

void KbClose(X86Context&, uint8_t*) { game::text::SetClosed(); }

namespace game {

// the watchdog's half of SpinTrace: the total step count and
// the recent trail, oldest first, as (object, pointer) pairs.
// Section 206: the trail also carries the bytecode at the
// hottest position - the object that appears most often in
// the ring, read at its sampled pointer. A rotating livelock
// (the shape beta-1.44's freeze took: some ten objects
// cycling, none reaching the per-object threshold) names its
// script through those bytes alone, matched against the
// loaded members' plains.
void SpinDump(char* out, int cap) {
    const uint32_t head = g_spin_head.load(std::memory_order_acquire);
    const uint32_t count = head < 32 ? head : 32;
    const uint32_t start = head - count;
    int p = std::snprintf(out, cap, "steps %llu trail",
                          (unsigned long long)g_spin_steps.load(std::memory_order_acquire));
    uint32_t hot_obj = 0, hot_pos = 0;
    int hot_n = 0;
    for (uint32_t i = 0; i < count && p < cap - 24; i++) {
        const SpinSlot s = g_spin_ring[(start + i) & 31];
        if (!s.obj) continue;
        p += std::snprintf(out + p, cap - p, " %08X@%08X", s.obj, s.pos);
        int n = 0;
        for (uint32_t j = 0; j < count; j++)
            if (g_spin_ring[(start + j) & 31].obj == s.obj) n++;
        if (n > hot_n) {
            hot_n = n;
            hot_obj = s.obj;
            hot_pos = s.pos;
        }
    }
    if (hot_pos && p < cap - 110) {
        p += std::snprintf(out + p, cap - p, " hot %08X@%08X code", hot_obj, hot_pos);
        for (int i = 0; i < 48 && p < cap - 3; i++)
            p += std::snprintf(out + p, cap - p, "%02X", kernel::G<uint8_t>(hot_pos + i));
    }
    out[p] = 0;
}

}  // namespace game

// EmitterTrace (section 200): the emitter initializer's entries
// (its node argument is the first stack argument) and the cluster
// dispatcher's entries (arguments plus caller - sub_000DB94D is
// one caller and section 196's log proved there is at least one
// more; the mode argument rides along in one of the slots). A
// load that runs the fountain scripts shows initializer entries
// followed by CreateParticleSystem calls; a load that does not
// shows which of the two links stayed silent instead.
void EmitterInit(X86Context& ctx, uint8_t*) {
    static std::atomic<int> s_n{0};
    if (s_n.fetch_add(1, std::memory_order_relaxed) >= 120 || !ctx.esp) return;
    LOGI("particle: emitter init node %08X ret %08X", kernel::G<uint32_t>(ctx.esp + 4),
         kernel::G<uint32_t>(ctx.esp));
}

void ClusterCall(X86Context& ctx, uint8_t*) {
    static std::atomic<int> s_n{0}, s_veto{0};
    if (!ctx.esp) return;
    // Section 446: the flood veto. While a online proxy exists,
    // a mode-0 (create) call for a node that has already been
    // created - with no mode-1 (destroy) since - is rewritten to
    // mode 6, which lands on the dispatcher's out-of-range path:
    // it returns at once having done nothing, and the driver's
    // loop moves to the next node. First creates, destroys and
    // every other mode pass through untouched, as does everything
    // when no proxy exists.
    const uint32_t index = kernel::G<uint32_t>(ctx.esp + 4);
    const uint32_t mode = kernel::G<uint32_t>(ctx.esp + 8);
    // The count is deliberately NOT reset by destroys: beta-1.159's
    // log showed the flood is an oscillation - create, destroy,
    // create - and zeroing the count on every destroy disarmed the
    // veto for as long as the player kept moving (the first veto
    // landed 12 s after the flood started, in the moment he stood
    // still). With the count sticky, the second create of a node
    // is dropped whether or not a destroy came between, the cycle
    // collapses to cheap no-ops, and the node simply stays gone
    // while a proxy is active - a fair trade for a live session.
    if (index < 65536 && mode == 0 && g_proxy_proxy && g_node_creates[index] >= 1) {
        kernel::G<uint32_t>(ctx.esp + 8) = 6;
        if (s_veto.fetch_add(1, std::memory_order_relaxed) < 20)
            LOGI("particle: cluster repeat create of node %u dropped (proxy active)",
                 index);
    }
    if (s_n.fetch_add(1, std::memory_order_relaxed) >= 400) return;
    LOGI("particle: cluster call args %08X %08X ecx %08X edx %08X ret %08X",
         kernel::G<uint32_t>(ctx.esp + 4), kernel::G<uint32_t>(ctx.esp + 8), ctx.ecx, ctx.edx,
         kernel::G<uint32_t>(ctx.esp));
}

PARTICLE_HOOK(ParticleCreate, "CreateParticleSystem", 600)
PARTICLE_HOOK(ParticleLoadTex, "LoadParticleTexture", 200)
PARTICLE_HOOK(ParticleDestroy, "DestroyParticleSystem", 600)
PARTICLE_HOOK(ParticleExists, "ParticleExists", 300)
PARTICLE_HOOK(ParticleShouldEmit, "ShouldEmitParticles", 24)
PARTICLE_HOOK(ParticleOn, "ParticlesOn", 1000)
PARTICLE_HOOK(ParticleOff, "ParticlesOff", 1000)

// EffectTrace (section 172): the fog and screen-blur builtins, found
// in the same CFunc table pass as the particle builtins. The engine
// exposes fog to scripts as EnableFog (0xD8420), DisableFog (0xD8430),
// SetFogDistance (0xD8440) and SetFogColor (0xD8480), and the screen
// blur - the fullscreen blur the other console versions lean on - as
// SetScreenBlur (0x569F0). A static scan of every script container in
// the game data shows the fog builtins are never called anywhere,
// while SetScreenBlur is called from the global scripts; these hooks
// log the runtime truth per session, parameters included.
void EffectCall(const char* name, X86Context& ctx) {
    const uint32_t p = ctx.ecx;
    uint32_t t0 = 0, n0 = 0, v0 = 0, t1 = 0, n1 = 0, v1 = 0;
    if (p) {
        t0 = kernel::G<uint32_t>(p);
        n0 = kernel::G<uint32_t>(p + 4);
        v0 = kernel::G<uint32_t>(p + 8);
        const uint32_t nx = kernel::G<uint32_t>(p + 0x0C);
        if (nx) {
            t1 = kernel::G<uint32_t>(nx);
            n1 = kernel::G<uint32_t>(nx + 4);
            v1 = kernel::G<uint32_t>(nx + 8);
        }
    }
    LOG_FIRST(120, "effect: %s params %08X [%u %08X %08X] [%u %08X %08X]", name, p, t0, n0, v0, t1,
              n1, v1);
}

void FogEnableHook(X86Context& ctx, uint8_t*) { EffectCall("EnableFog", ctx); }
void FogDisableHook(X86Context& ctx, uint8_t*) { EffectCall("DisableFog", ctx); }
void FogDistanceHook(X86Context& ctx, uint8_t*) { EffectCall("SetFogDistance", ctx); }
void FogColorHook(X86Context& ctx, uint8_t*) { EffectCall("SetFogColor", ctx); }
void ScreenBlurHook(X86Context& ctx, uint8_t*) { EffectCall("SetScreenBlur", ctx); }

