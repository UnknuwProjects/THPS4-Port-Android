// Menu touch (BOOTSTRAP sections 82/86): a host registry of the menu
// items the game has on screen, built by prefix-hooking the screen-element
// CFuncs (config/game.toml), plus hit-testing of taps reported by the touch
// layer. Phase 1 (section 82) only observed; phase 2 (section 86) fires
// the choice into the game through its own event system: the tap applier
// (TapFrame, per presented frame on the guest thread) calls the game's
// FireEvent handler (sub_00028DE0) with a hand-built params CStruct -
// { type = focus, target = <item> } first, then, a few frames later,
// { type = pad_choose, target = <item> }. Scripts fire events exactly
// this way (FireEvent Type = focus target = root_window), and an item's
// pad_choose handler lives on the item itself, so a directly addressed
// event needs no focus tracking. The handler reads 'type'/'target' name
// components via its getters (sub_0001D030 / sub_00063E20) and dispatches
// through sub_00028C70 - all it needs from the struct is the head cell
// pointing at a two-node chain, built in a small ring of guest scratch
// buffers from mem::AllocSystem, with a zeroed scratch as the script
// context. Both calls and their returns are logged.
//
// Why the CFunc boundary: every element a menu creates arrives as one
// CreateScreenElement call whose params CStruct (the section-59 format the
// bridge walks: type@0, name CRC@4, value@8, next@0xC) carries the id,
// type, parent, Pos, Dims and - on a tappable item - an event_handlers
// array. The game's item helpers (make_text_sub_menu_item and kin) attach
// the focus/pad_choose handlers through that array at create time;
// pad_choose_script itself is the helper's argument and never appears as
// a component (a full device session's dumps contain zero of them -
// section 149). So "carries event_handlers" is the menu-item mark:
// gameplay HUD elements are created without handlers, which makes the
// mark double as the "a menu is up" signal. Handler VAs verified from
// the XBE's CFunc table (lab menu-touch-research.md): Create
// sub_00063710, Destroy sub_000642E0, SetScreenElementProps sub_00064480.
//
// Section 150: items are parented to the current_menu ALIAS, which
// the destroy subtree walk cannot follow, so leaked items kept the
// menu signal (and the touch overlay's menu button set) alive into
// gameplay - destroying the anchor now sweeps the alias-parented
// items with it.
//
// Section 151: the section-150 hit test resolved each item through
// the engine's element resolver (sub_00063E20) and read the layout
// floats at element+0xC8 - on device the resolver handed back the
// item's own id for the port screens' rows and the read faulted at
// id+0xC8 (the beta-1.19 force close, fault address 0x1BE651CEC for
// item BE651C24). The resolver is gone: positions are reconstructed
// host-side from the registry - the parent chain's create positions
// plus, for the position-less rows a vmenu stacks, each row's place
// in its parent's creation order and the rows' own heights. No guest
// calls happen at tap time at all.

#include "common/menutouch.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "common/options.h"
#include "common/qbkey.h"
#include "common/text_input.h"
#include "core/log.h"
#include "cpu/x86_context.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

namespace {

uint32_t KeyId() { static const uint32_t k = QbKey("id"); return k; }
uint32_t KeyParent() { static const uint32_t k = QbKey("parent"); return k; }
uint32_t KeyType() { static const uint32_t k = QbKey("type"); return k; }
uint32_t KeyPos() { static const uint32_t k = QbKey("Pos"); return k; }
uint32_t KeyDims() { static const uint32_t k = QbKey("Dims"); return k; }
uint32_t KeyChoose() { static const uint32_t k = QbKey("pad_choose_script"); return k; }
uint32_t KeyHandlers() { static const uint32_t k = QbKey("event_handlers"); return k; }
uint32_t KeyTarget() { static const uint32_t k = QbKey("target"); return k; }
uint32_t KeyFocus() { static const uint32_t k = QbKey("focus"); return k; }
uint32_t KeyChooseEvent() { static const uint32_t k = QbKey("pad_choose"); return k; }
uint32_t KeyNotFocusable() { static const uint32_t k = QbKey("not_focusable"); return k; }
uint32_t KeyAnchor() { static const uint32_t k = QbKey("current_menu_anchor"); return k; }
uint32_t KeyCurrentMenu() { static const uint32_t k = QbKey("current_menu"); return k; }
uint32_t KeyServerList() { static const uint32_t k = QbKey("server_list_menu"); return k; }

struct Item {
    uint32_t id = 0, parent = 0, type = 0;
    float px = 0, py = 0, dw = 0, dh = 0;
    bool has_pos = false, has_dims = false;
    bool has_choose = false, not_focusable = false;
    uint32_t seq = 0;  // creation order, for the vmenu stacking below
    uint32_t gen = 0;  // screen generation at creation (props guard)
};

std::mutex g_lock;
std::unordered_map<uint32_t, Item> g_items;
uint32_t g_gen = 0;  // bumps every time a menu anchor dies
uint32_t g_create_seq = 0;  // creation counter, stamped onto each item
int g_plain_dumps = 40;  // full component dumps for non-item creates, per process

struct Comps {
    bool has_id = false;
    uint32_t id = 0;
    bool has_parent = false;
    uint32_t parent = 0;
    bool has_type = false;
    uint32_t type = 0;
    bool has_pos = false;
    float px = 0, py = 0;
    bool has_dims = false;
    float dw = 0, dh = 0;
    bool has_choose = false, not_focusable = false, has_handlers = false;
};

// Walk a params CStruct once, collecting the fields the registry needs.
// With dump set, every component is logged (type, name CRC, raw value) -
// the calibration record for shapes this walk doesn't yet understand.
Comps Walk(uint32_t pParams, bool dump, const char* what) {
    Comps c;
    if (!pParams) return c;
    uint32_t comp = kernel::G<uint32_t>(pParams);
    for (int i = 0; comp && i < 96; i++) {
        const uint8_t type = kernel::G<uint8_t>(comp);
        const uint32_t name = kernel::G<uint32_t>(comp + 4);
        const uint32_t value = kernel::G<uint32_t>(comp + 8);
        if (dump)
            LOGI("menutouch: %s comp type %u name %08X value %08X", what, type, name, value);
        if (name == KeyId()) {
            c.has_id = true;
            c.id = value;
        } else if (name == KeyParent()) {
            c.has_parent = true;
            c.parent = value;
        } else if (name == KeyType()) {
            c.has_type = true;
            c.type = value;
        } else if (name == KeyPos() && type == 5 && value) {
            const uint32_t a = kernel::G<uint32_t>(value);
            const uint32_t b = kernel::G<uint32_t>(value + 4);
            std::memcpy(&c.px, &a, 4);
            std::memcpy(&c.py, &b, 4);
            c.has_pos = true;
        } else if (name == KeyDims() && type == 5 && value) {
            const uint32_t a = kernel::G<uint32_t>(value);
            const uint32_t b = kernel::G<uint32_t>(value + 4);
            std::memcpy(&c.dw, &a, 4);
            std::memcpy(&c.dh, &b, 4);
            c.has_dims = true;
        } else if (name == KeyChoose()) {
            // a direct pad_choose_script component (the props path)
            c.has_choose = true;
        } else if (name == KeyHandlers()) {
            c.has_handlers = true;
            // The event_handlers struct marks a menu element, but not
            // necessarily a choosable one: containers carry handlers
            // too (a scrolling menu's navigation handlers), and firing
            // pad_choose at a container takes the engine's dispatcher
            // down a null child (section 177 - the room screens'
            // scrolling container at (230, 50) was a tap target and
            // its "choose" crashed sub_00028E40 -> sub_00028C70 at
            // guest 0, three sessions running). Only an element whose
            // handlers actually contain a pad_choose entry counts.
            // The handlers value is an array of one-entry structs;
            // check the entries' names and, for a struct-typed entry,
            // the first level of the struct it points at. Every read
            // goes through ReadSafe: not every element's handlers
            // value is shaped like the standard chain (the first
            // beta-1.35 build walked one blind and faulted inside
            // CreateScreenElement on a wild next pointer), and a
            // failed read just ends the walk - the element is not a
            // tap target, which is the safe answer for a shape the
            // walk does not understand.
            auto rd = [](uint32_t va, uint32_t& out) {
                return mem::ReadSafe(va, &out, 4);
            };
            uint32_t node = value, word = 0;
            for (int i = 0; i < 48 && node && !c.has_choose; i++) {
                if (!rd(node + 4, word)) break;
                if (word == KeyChooseEvent()) {
                    c.has_choose = true;
                    break;
                }
                if (!rd(node, word)) break;
                if (word == 12) {
                    uint32_t inner = 0;
                    if (!rd(node + 8, inner)) break;
                    for (int j = 0; j < 16 && inner; j++) {
                        if (!rd(inner + 4, word)) break;
                        if (word == KeyChooseEvent()) {
                            c.has_choose = true;
                            break;
                        }
                        if (!rd(inner + 0x0C, inner)) break;
                    }
                }
                if (!rd(node + 0x0C, node)) break;
            }
        } else if (name == KeyNotFocusable()) {
            c.not_focusable = true;
        }
        comp = kernel::G<uint32_t>(comp + 0x0C);
    }
    return c;
}

uint32_t ParamsOf(X86Context& ctx) { return kernel::G<uint32_t>(ctx.esp + 4); }

// A recorded tap, waiting for the guest thread (guarded by g_lock).
bool g_tap_pending = false;
float g_tap_x = 0, g_tap_y = 0;

// The dispatch in flight: stage 1 fires focus, stage 2 pad_choose.
int g_stage = 0, g_wait = 0;
uint32_t g_target = 0;

// Menu churn (section 176): frames since the last element create or
// destroy. The room screens rebuild themselves inside a script (a
// leave or refresh act destroys the anchor and recreates every row
// in one go), and firing an event while the element tree is being
// torn down and rebuilt kills the engine inside its dispatcher
// (sub_00028E40 -> sub_00028C70, fault at guest 0 - the beta-1.33
// room-screen crashes). While churn is fresh, taps wait unconsumed
// and an in-flight dispatch holds its fire; a few frames later the
// new menu is stable and the same tap lands on the new registry.
std::atomic<int> g_churn{0};

// The link-room auto-join arm (section 152, see menutouch.h):
// set by the room start for a guest, read by the direct join's
// gate at the skater select's Done.
bool g_auto_armed = false;

constexpr uint32_t kFireEvent = 0x28DE0;  // the FireEvent CFunc handler

// One element's height for stacking: its declared dims when it has
// them, else the small font's line height the menu helpers lay out by.
float RowHeight(const Item& v) { return v.has_dims && v.dh > 0 ? v.dh : 18.0f; }

// Hit-test a tap (normalized window coords) against the registered
// items, host-side only (section 151, see the file header). A row's
// position is its parent chain's create positions summed; a row the
// vmenu stacks (created without a position) instead takes the chain's
// origin plus the heights of the siblings created before it under the
// same parent - the order and the heights are what the layout pass
// itself stacks by. Rows are then full-width bands running to the
// next row's top, which is how the menus treat a row. Logs every
// candidate and the verdict, phase 1's calibration format.
uint32_t HitTest(float nx, float ny) {
    const float mx = nx * 640.0f, my = ny * 480.0f;
    struct Cand {
        uint32_t id;
        float x, y, w, h;
    };
    std::vector<Cand> cs;
    {
        std::lock_guard lock(g_lock);
        // The chain origin of every element: its own create position
        // plus every ancestor's, resolved against the registry.
        auto chain = [&](const Item& v, float& ox, float& oy) {
            ox = v.px;
            oy = v.py;
            uint32_t p = v.parent;
            for (int guard = 0; p && guard < 16; guard++) {
                const auto f = g_items.find(p);
                if (f == g_items.end()) break;
                ox += f->second.px;
                oy += f->second.py;
                p = f->second.parent;
            }
        };
        for (const auto& [k, v] : g_items) {
            if (!v.has_choose || v.not_focusable) continue;
            // Rows parented to the current_menu alias have no
            // resolvable position: the alias is a script name, not an
            // element, so the chain stops at once and the stacking
            // below would invent bands starting at the screen's
            // top-left corner - where a tap on the corner (the meter,
            // a stray finger) then "hits" whichever row stacked
            // there. That is how a corner tap in beta-1.30 toggled
            // the cheat on the second row of the Port Settings cheat
            // list and saved it (section 175). Until the vmenu's real
            // origin can be reconstructed, these rows are not
            // tappable; the pad and the touch buttons still drive
            // them, and menus whose rows carry real positions are
            // unaffected.
            if (v.parent == KeyCurrentMenu()) continue;
            float x, y;
            chain(v, x, y);
            if (!v.has_pos) {
                // Stacked by the parent: add the heights of the
                // position-less siblings created earlier under it.
                float above = 0;
                for (const auto& [k2, s] : g_items) {
                    if (s.parent != v.parent || s.seq >= v.seq || s.has_pos) continue;
                    above += RowHeight(s);
                }
                y += above;
            }
            cs.push_back({v.id, x, y, v.dw, v.dh});
        }
    }
    std::sort(cs.begin(), cs.end(), [](const Cand& a, const Cand& b) {
        return a.y != b.y ? a.y < b.y : a.x < b.x;
    });
    uint32_t hit = 0;
    for (size_t i = 0; i < cs.size(); i++) {
        const Cand& c = cs[i];
        LOGI("menutouch:   item %08X at (%.0f, %.0f) dims (%.0f, %.0f)", c.id, c.x, c.y,
             c.w, c.h);
        if (c.x < -40 || c.x > 680 || c.y < -40 || c.y > 520) continue;
        float band = c.h > 0 ? c.h : 24.0f;
        if (i + 1 < cs.size() && cs[i + 1].y > c.y) band = cs[i + 1].y - c.y;
        const float w = c.w > 0 ? c.w : 440.0f;
        if (mx >= c.x - 24 && mx < c.x + w + 24 && my >= c.y && my < c.y + band) hit = c.id;
    }
    LOGI("menutouch: tap (%.3f, %.3f) -> (%.0f, %.0f): %d items, %s%08X", nx, ny, mx, my,
         int(cs.size()), hit ? "HIT " : "miss ", hit);
    return hit;
}

// Fire one event at one element through the game's own FireEvent
// handler, with a hand-built params CStruct (see the file header).
uint32_t FireEventCall(X86Context& ctx, uint32_t type_crc, uint32_t target_crc) {
    static uint32_t mem = 0;  // 8 param slots of 48 bytes + a 64-byte script scratch
    static uint32_t ring = 0;
    if (!mem) {
        mem = mem::AllocSystem(8 * 48 + 64);
        std::memset(kernel::HostPtr(mem), 0, 8 * 48 + 64);
    }
    const uint32_t base = mem + (ring++ % 8) * 48;
    const uint32_t n0 = base + 16, n1 = base + 32;
    auto w = [](uint32_t va, uint32_t v) { kernel::G<uint32_t>(va) = v; };
    w(base, n0);  // the struct's head cell points at the first component
    w(n0 + 0, 0x0D);
    w(n0 + 4, KeyType());
    w(n0 + 8, type_crc);
    w(n0 + 12, n1);
    w(n1 + 0, 0x0D);
    w(n1 + 4, KeyTarget());
    w(n1 + 8, target_crc);
    w(n1 + 12, 0);
    const uint32_t script = mem + 8 * 48;  // zeroed scratch CScript
    return kernel::CallGuest(ctx, kFireEvent, {base, script});
}

}  // namespace

// Prefix on CreateScreenElement (sub_00063710): register the element.
// The registry is kept even when tap-to-choose is off: it doubles as
// the touch overlay's "a menu is up" signal (section 148), and only
// the tap dispatch itself is gated by the option.
void MenuTouchCreate(X86Context& ctx, uint8_t*) {
    g_churn.store(3);
    // Dump an item create in full, always: items are few (a menu's worth)
    // and their exact component shapes are the calibration data. Plain
    // creates get a bounded number of dumps per process.
    const uint32_t pParams = ParamsOf(ctx);
    Comps probe = Walk(pParams, false, "create");
    bool dump = probe.has_choose;
    if (!dump) {
        std::lock_guard lock(g_lock);
        if (g_plain_dumps > 0) {
            g_plain_dumps--;
            dump = true;
        }
    }
    const Comps c = dump ? Walk(pParams, true, "create") : probe;
    if (!c.has_id || !c.id) return;
    // Section 177: an element with handlers but no pad_choose among
    // them is a container, not a tap target - say so a few times per
    // process so a device log can confirm the exclusion (and catch a
    // real row wrongly excluded).
    if (c.has_handlers && !c.has_choose) {
        static int noted = 0;
        if (noted < 8) {
            noted++;
            LOGI("menutouch: item %08X has handlers but no pad_choose - not a tap target",
                 c.id);
        }
    }
    Item it;
    it.id = c.id;
    it.parent = c.has_parent ? c.parent : 0;
    it.type = c.has_type ? c.type : 0;
    it.px = c.px;
    it.py = c.py;
    it.has_pos = c.has_pos;
    it.dw = c.dw;
    it.dh = c.dh;
    it.has_dims = c.has_dims;
    it.has_choose = c.has_choose;
    it.not_focusable = c.not_focusable;
    std::lock_guard lock(g_lock);
    it.seq = ++g_create_seq;
    it.gen = g_gen;
    g_items[it.id] = it;
    if (it.has_choose)
        LOGI("menutouch: item %08X type %08X parent %08X pos (%.0f, %.0f)%s dims (%.0f, %.0f)%s",
             it.id, it.type, it.parent, it.px, it.py, it.has_pos ? "" : " NONE",
             it.dw, it.dh, it.has_dims ? "" : " NONE");
}

// Prefix on DestroyScreenElement (sub_000642E0): drop the element and its
// whole subtree - menus die by destroying their anchor.
void MenuTouchDestroy(X86Context& ctx, uint8_t*) {
    g_churn.store(3);
    const Comps c = Walk(ParamsOf(ctx), false, "destroy");
    if (!c.has_id || !c.id) return;
    std::lock_guard lock(g_lock);
    std::vector<uint32_t> stack{c.id};
    while (!stack.empty()) {
        const uint32_t cur = stack.back();
        stack.pop_back();
        g_items.erase(cur);
        for (const auto& [k, v] : g_items)
            if (v.parent == cur) stack.push_back(k);
    }
    // Menu items are created with parent = current_menu, the ALIAS the
    // scripts address the vmenu by - not the vmenu's own id - so the
    // subtree walk above can never reach them and they would leak past
    // the menu's death (the overlay then kept the menu button set into
    // gameplay, section 150). Items parented to the alias belong to the
    // one menu the anchor holds: when the anchor dies, they die with it.
    if (c.id == KeyAnchor()) {
        g_gen++;  // a menu died: everything registered before this
                  // belongs to a screen that is gone (props guard)
        std::vector<uint32_t> dead;
        for (const auto& [k, v] : g_items)
            if (v.parent == KeyCurrentMenu()) dead.push_back(k);
        for (const uint32_t id : dead) g_items.erase(id);
    }
}

// Prefix on SetScreenElementProps (sub_00064480): positions and sizes move
// (morphs, in-place updates), so a registered element follows its props.
void MenuTouchSetProps(X86Context& ctx, uint8_t*) {
    const uint32_t pParams = ParamsOf(ctx);
    const Comps c = Walk(pParams, false, "props");
    if (!c.has_id || !c.id) return;
    // Section 283: this hook no longer guards the call. Five
    // revisions of prediction (sections 273-282) each met a shape
    // they could not see: a registry hit the game disagreed with,
    // an exempt call, a walk that found no id. The root fix lives
    // in the memory layer instead - guest page 0 is mapped now,
    // with a planted vtable whose slot 1 is a bare ret 4, so a
    // props call on a dead element completes as the no-op it is
    // on the console, whatever shape it takes (see memory.cpp).
    // What remains here is the hook's first job: a registered
    // element follows its props, so touch targets track morphs
    // and in-place updates.
    std::lock_guard lock(g_lock);
    auto f = g_items.find(c.id);
    if (f == g_items.end()) return;
    f->second.gen = g_gen;
    if (c.has_pos) {
        f->second.px = c.px;
        f->second.py = c.py;
        f->second.has_pos = true;
    }
    if (c.has_dims) {
        f->second.dw = c.dw;
        f->second.dh = c.dh;
        f->second.has_dims = true;
    }
    if (c.has_choose) f->second.has_choose = true;
    if (c.not_focusable) f->second.not_focusable = true;
}

namespace menutouch {

bool MenuOpen() {
    std::lock_guard lock(g_lock);
    for (const auto& [k, v] : g_items)
        if (v.has_choose && !v.not_focusable) return true;
    return false;
}

bool ElementExists(uint32_t id_crc) {
    std::lock_guard lock(g_lock);
    return g_items.find(id_crc) != g_items.end();
}

void TapAt(float nx, float ny) {
    if (!game::Opt().menu_touch) return;
    std::lock_guard lock(g_lock);
    g_tap_x = nx;
    g_tap_y = ny;
    g_tap_pending = true;
}

// One step of an in-flight focus -> pad_choose dispatch. Returns
// true while a dispatch is in flight (including its wait frames).
bool DispatchStep(X86Context& ctx) {
    if (g_stage == 0) return false;
    // Hold the fire while the menu is being rebuilt (section 176):
    // the dispatch stays in flight and lands once the tree settles.
    if (g_churn.load() > 0) return true;
    if (g_wait > 0) {
        g_wait--;
        return true;
    }
    bool alive;
    {
        std::lock_guard lock(g_lock);
        alive = g_items.find(g_target) != g_items.end();
    }
    if (!alive) {
        LOGI("menutouch: item %08X gone before %s - dispatch aborted", g_target,
             g_stage == 1 ? "focus" : "pad_choose");
        g_stage = 0;
        return false;
    }
    if (g_stage == 1) {
        LOGI("menutouch: firing focus -> %08X", g_target);
        const uint32_t r = FireEventCall(ctx, KeyFocus(), g_target);
        LOGI("menutouch: FireEvent focus -> %08X returned %08X", g_target, r);
        g_stage = 2;
        g_wait = 3;
    } else {
        LOGI("menutouch: firing pad_choose -> %08X", g_target);
        const uint32_t r = FireEventCall(ctx, KeyChooseEvent(), g_target);
        LOGI("menutouch: FireEvent pad_choose -> %08X returned %08X", g_target, r);
        g_stage = 0;
    }
    return true;
}

void TapFrame(X86Context& ctx) {
    // Churn ages once per presented frame, whatever the option says:
    // the auto-join's dispatch reads the same counter.
    const bool churned = g_churn.load() > 0;
    if (churned) g_churn.fetch_sub(1);
    if (!game::Opt().menu_touch) return;
    if (DispatchStep(ctx)) return;
    // A tap that lands while the menu rebuilds waits for a settled
    // tree and hit-tests against the new registry (section 176).
    if (churned) return;
    float nx = 0, ny = 0;
    bool have = false;
    {
        std::lock_guard lock(g_lock);
        if (g_tap_pending) {
            have = true;
            nx = g_tap_x;
            ny = g_tap_y;
            g_tap_pending = false;
        }
    }
    if (!have) return;
    // The menu space is 640x480; the window maps onto it by plain stretch.
    if (const uint32_t hit = HitTest(nx, ny)) {
        g_target = hit;
        g_stage = 1;
        g_wait = 0;
    }
}

void ArmAutoJoin() {
    std::lock_guard lock(g_lock);
    g_auto_armed = true;
    LOGI("menutouch: auto-join armed (link room guest)");
}

void DisarmAutoJoin() {
    std::lock_guard lock(g_lock);
    if (g_auto_armed) LOGI("menutouch: auto-join disarmed");
    g_auto_armed = false;
}

bool AutoJoinArmed() {
    std::lock_guard lock(g_lock);
    return g_auto_armed;
}

void FirePadChoose(X86Context& ctx, uint32_t target_crc) {
    FireEventCall(ctx, KeyChooseEvent(), target_crc);
}

}  // namespace menutouch
