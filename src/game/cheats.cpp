// The cheat panel's guest half (BOOTSTRAP section 83): applies the
// panel's queued toggles to the game's own global flags, on the guest
// thread, from the D3DDevice_Swap HLE (game::CheatsFrame, beside
// MusicDuckFrame).
//
// The flag machinery, proven from the generated code:
// - SetGlobalFlag / UnSetGlobalFlag / GetGlobalFlag (CFunc handlers
//   sub_000E3E60 / E3E90 / E3EC0) read the "flag" param through the core
//   getter sub_0001CB00, whose type-0x0D branch resolves the name through
//   the symbol lookup sub_0001EB10 and returns the symbol's payload
//   [sym+0x0C] - for a flag symbol, its index.
// - The engine set/clear/test (sub_000B4580 / B45B0 / B45E0) take that
//   index and touch one bit of an array at [flags_obj+0x444], word
//   index>>5, bit index&31, where flags_obj = [[0x27D714]+0x20].
// So a cheat's state is one bit, addressed by resolving its name once.
// Resolution is logged in full (symbol, type byte, payload) the first
// time it runs - if a payload is ever not a plausible index, that cheat
// is left alone and the log says why.
//
// The game's own menu (create_real_cheats_menu) gates each item on
// CHEAT_UNLOCKED_n and toggles the named flag; its toggle_cheat also
// keeps Big Head and Gorilla mutually exclusive, which the queue below
// mirrors. Inline is the odd one: it has no item in that menu - its
// unlock script toggles CHEAT_ON_19 directly - so its toggle drives
// CHEAT_ON_19 (and CHEAT_INLINE with it, until a device log separates
// them). Model cheats (Gorilla, Kid, Big Head, Hoverboard, Invisible,
// Inline) get the same on-the-spot treatment the game's menu gives
// them: its on/off callbacks run refresh_skater_model_for_cheats,
// whose whole body is RefreshSkaterScale + RefreshSkaterVisibility
// calls - the queue below issues those same calls after a model
// toggle, so the skater changes at once.

#include "common/cheats.h"

#include <atomic>
#include <cstdint>
#include <cstring>

#include "common/options.h"
#include "common/qbkey.h"
#include "core/log.h"
#include "cpu/x86_context.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

namespace {

struct Cheat {
    const char* label;      // the game's own menu text
    const char* label_id;   // its Indonesian name on the panel
    const char* label_es;   // Spanish
    const char* label_pt;   // Brazilian Portuguese
    const char* flag;       // the named flag the game's menu toggles
    const char* flag2;      // a second flag driven with it (Inline only)
    const char* unlock;     // CHEAT_UNLOCKED_n
    bool model;             // applies on the next model build
};

constexpr Cheat kCheats[cheats::kCount] = {
    {"Cool Specials", "Trik Spesial Keren", "Especiales geniales", "Especiais legais", "CHEAT_COOL_SPECIAL_TRICKS", nullptr, "CHEAT_UNLOCKED_1", false},
    {"Gorilla Mode", "Mode Gorila", "Modo Gorila", "Modo Gorila", "CHEAT_GORILLA", nullptr, "CHEAT_UNLOCKED_2", true},
    {"Kid Mode", "Mode Anak", "Modo Niño", "Modo Criança", "CHEAT_KID", nullptr, "CHEAT_UNLOCKED_3", true},
    {"Big Head Mode", "Mode Kepala Besar", "Cabeza grande", "Cabeça grande", "CHEAT_BIGHEAD", nullptr, "CHEAT_UNLOCKED_4", true},
    {"Hoverboard", "Hoverboard", "Hoverboard", "Hoverboard", "CHEAT_HOVERBOARD", nullptr, "CHEAT_UNLOCKED_5", true},
    {"Slomo", "Gerak Lambat", "Cámara lenta", "Câmera lenta", "CHEAT_SLOMO", nullptr, "CHEAT_UNLOCKED_6", false},
    {"Disco Mode", "Mode Disko", "Modo Disco", "Modo Disco", "CHEAT_DISCO", nullptr, "CHEAT_UNLOCKED_7", false},
    {"Invisible", "Tak Terlihat", "Invisible", "Invisível", "CHEAT_INVISIBLE", nullptr, "CHEAT_UNLOCKED_8", true},
    {"Super Blood", "Darah Super", "Sangre super", "Sangue super", "CHEAT_SUPER_BLOOD", nullptr, "CHEAT_UNLOCKED_9", false},
    {"Flame", "Api", "Llama", "Chama", "CHEAT_FLAME", nullptr, "CHEAT_UNLOCKED_10", false},
    {"Sim Mode", "Mode Simulasi", "Modo Sim", "Modo Sim", "CHEAT_SIM", nullptr, "CHEAT_UNLOCKED_11", false},
    {"Always Special", "Spesial Terus", "Especial siempre", "Especial sempre", "CHEAT_ALWAYS_SPECIAL", nullptr, "CHEAT_UNLOCKED_12", false},
    {"Perfect Rail", "Rail Sempurna", "Raíl perfecto", "Corrimão perfeito", "CHEAT_PERFECT_RAIL", nullptr, "CHEAT_UNLOCKED_13", false},
    {"Perfect Skitch", "Skitch Sempurna", "Skitch perfecto", "Skitch perfeito", "CHEAT_PERFECT_SKITCH", nullptr, "CHEAT_UNLOCKED_14", false},
    {"Stats 13", "Stat 13", "Stats 13", "Stats 13", "CHEAT_STATS_13", nullptr, "CHEAT_UNLOCKED_15", false},
    {"Perfect Manual", "Manual Sempurna", "Manual perfecto", "Manual perfeito", "CHEAT_PERFECT_MANUAL", nullptr, "CHEAT_UNLOCKED_16", false},
    {"Moon Gravity", "Gravitasi Bulan", "Gravedad lunar", "Gravidade lunar", "CHEAT_MOON", nullptr, "CHEAT_UNLOCKED_17", false},
    {"Matrix Mode", "Mode Matrix", "Modo Matrix", "Modo Matrix", "CHEAT_MATRIX", nullptr, "CHEAT_UNLOCKED_18", false},
    {"Inline", "Inline", "Inline", "Inline", "CHEAT_ON_19", "CHEAT_INLINE", "CHEAT_UNLOCKED_19", true},
};

// The one-shot extras (section 87), read out of cheats.qb the same way:
// cheat_unlockmovies sets these 24 MOVIE_UNLOCKED_* flags and nothing else.
constexpr const char* kMovieFlags[] = {
    "MOVIE_UNLOCKED_HAWK", "MOVIE_UNLOCKED_CABALLERO", "MOVIE_UNLOCKED_CAMPBELL",
    "MOVIE_UNLOCKED_GLIFBERG", "MOVIE_UNLOCKED_KOSTON", "MOVIE_UNLOCKED_LASEK",
    "MOVIE_UNLOCKED_MARGERA", "MOVIE_UNLOCKED_MULLEN", "MOVIE_UNLOCKED_MUSKA",
    "MOVIE_UNLOCKED_REYNOLDS", "MOVIE_UNLOCKED_ROWLEY", "MOVIE_UNLOCKED_STEAMER",
    "MOVIE_UNLOCKED_THOMAS", "MOVIE_UNLOCKED_BURNQUIST", "MOVIE_UNLOCKED_VALLELEY",
    "MOVIE_UNLOCKED_JENNA", "MOVIE_UNLOCKED_JENGO", "MOVIE_UNLOCKED_EDDIE",
    "MOVIE_UNLOCKED_CAS", "MOVIE_UNLOCKED_HOMIES1", "MOVIE_UNLOCKED_HOMIES2",
    "MOVIE_UNLOCKED_OUTTAKES", "MOVIE_UNLOCKED_BAILS2", "MOVIE_UNLOCKED_KONA"};
constexpr int kMovieCount = int(sizeof(kMovieFlags) / sizeof(kMovieFlags[0]));
// cheat_give_skaters + cheat_give_jenna: UnlockSkater { name = ... } calls.
constexpr const char* kSecretSkaters[] = {"jango", "eddie", "vallely", "jenna"};

constexpr uint32_t kUnlockSkaterFn = 0xE4C20;    // the UnlockSkater CFunc handler
constexpr uint32_t kAwardStatPointFn = 0xE45E0;  // the AwardStatPoint CFunc handler

// Section 123: the GoalManager money/points handlers and the career
// object they all share. sub_000C7E30 (thiscall on the manager at
// [0x27D714]) returns the career struct; its fields, read out of the
// handlers themselves: goal points +0x1C (current) / +0x20 (lifetime),
// cash +0x24 (current) / +0x28 (lifetime). AddCash takes one bare int
// (the game's own cheats menu calls it with 5000); AddGoalPoint takes
// nothing and adds one point (its GoPro script loops it 89 times).
constexpr uint32_t kGetCareerFn = 0xC7E30;     // manager -> career struct
constexpr uint32_t kAddCashFn = 0xBF030;       // GoalManager_AddCash handler
constexpr uint32_t kAddGoalPointFn = 0xBEF20;  // GoalManager_AddGoalPoint handler
constexpr int32_t kCashPin = 999999;           // the infinite-cash ceiling
constexpr int32_t kProPointsPin = 190;         // "Pro Points: %i of 190"

// refresh_skater_model_for_cheats (casmenu.qb) is, in full: when both
// skaters are in play (split-screen or the skateshop) it calls
// RefreshSkaterScale and RefreshSkaterVisibility for profiles 0 and 1,
// otherwise for the current profile only. The panel cannot ask the
// script for its profile index without a script context, so it counts
// the manager's skater list instead - two or more skaters in the list
// refreshes both, exactly the script's split-screen outcome.
constexpr uint32_t kRefreshScaleFn = 0xE4500;       // RefreshSkaterScale CFunc handler
constexpr uint32_t kRefreshVisibilityFn = 0xE4570;  // RefreshSkaterVisibility CFunc handler

std::atomic<int> g_extra_pending{0};
std::atomic<int> g_extra_done{0};  // session record of applied extras (bit per extra)
uint32_t g_movie_idx[kMovieCount]{};
bool g_movie_ok[kMovieCount]{};
uint32_t g_levels_sym = 0;
uint8_t g_levels_type = 0;
bool g_levels_seen = false;

// Big Head (index 3) and Gorilla (index 1) exclude each other in the
// game's own toggle_cheat; turning one on queues the other off.
constexpr int kGorilla = 1, kBigHead = 3;

constexpr uint32_t kLookupSymbol = 0x1EB10;   // sub_0001EB10(crc) -> symbol*
constexpr uint32_t kManagerGlobal = 0x27D714; // the script-system manager
constexpr uint32_t kMaxIndex = 8192;          // a plausible flag index bound

std::atomic<bool> g_current[cheats::kCount]{};
std::atomic<int8_t> g_pending[cheats::kCount]{};  // 0 none, 1 off, 2 on (zero-init = none)
int16_t g_reassert_miss[cheats::kCount]{};        // frames a saved-on cheat has read off
uint8_t g_reassert_count[cheats::kCount]{};       // re-applies this session (capped)
std::atomic<bool> g_ready{false};

struct Resolved {
    bool done = false;
    uint32_t flag_idx = 0, flag2_idx = 0, unlock_idx = 0;
    bool flag_ok = false, flag2_ok = false, unlock_ok = false;
};
Resolved g_res[cheats::kCount];
bool g_unlocked_all = false;

uint32_t ResolveOne(X86Context& ctx, const char* name, bool* ok) {
    *ok = false;
    const uint32_t crc = QbKey(name);
    const uint32_t sym = kernel::CallGuest(ctx, kLookupSymbol, {crc});
    if (!sym) {
        LOGE("cheats: no symbol for %s (crc %08X)", name, crc);
        return 0;
    }
    const uint8_t type = kernel::G<uint8_t>(sym + 1);
    const uint32_t payload = kernel::G<uint32_t>(sym + 0x0C);
    LOGI("cheats: %s sym %08X type %u payload %u", name, sym, type, payload);
    if (payload >= kMaxIndex) {
        LOGE("cheats: %s payload %u is not a plausible flag index - left alone", name, payload);
        return 0;
    }
    *ok = true;
    return payload;
}

uint32_t FlagsArray() {
    const uint32_t mgr = kernel::G<uint32_t>(kManagerGlobal);
    if (!mgr) return 0;
    const uint32_t obj = kernel::G<uint32_t>(mgr + 0x20);
    return obj ? obj + 0x444 : 0;
}

bool GetBit(uint32_t array, uint32_t idx) {
    return (kernel::G<uint32_t>(array + (idx >> 5) * 4) >> (idx & 31)) & 1;
}

void SetBit(uint32_t array, uint32_t idx, bool on) {
    uint32_t& word = kernel::G<uint32_t>(array + (idx >> 5) * 4);
    if (on) word |= 1u << (idx & 31);
    else word &= ~(1u << (idx & 31));
}

}  // namespace

namespace cheats {

const char* Name(int i) {
    if (i < 0 || i >= kCount) return "";
    switch (game::Opt().language) {
        case 1: return kCheats[i].label_id;
        case 2: return kCheats[i].label_es;
        case 3: return kCheats[i].label_pt;
        default: return kCheats[i].label;
    }
}
bool Current(int i) { return (i >= 0 && i < kCount) && g_current[i].load(); }
bool Ready() { return g_ready.load(); }

void Set(int i, bool on) {
    if (i < 0 || i >= kCount) return;
    g_pending[i].store(on ? 2 : 1);
    // the panel's choices are the saved ones (section 118): record them
    // in the persisted mask the settings file carries (game::Opt())
    uint32_t& mask = game::Opt().cheat_mask;
    if (on)
        mask |= 1u << i;
    else
        mask &= ~(1u << i);
    if (on && i == kGorilla) {
        g_pending[kBigHead].store(1);
        mask &= ~(1u << kBigHead);
    }
    if (on && i == kBigHead) {
        g_pending[kGorilla].store(1);
        mask &= ~(1u << kGorilla);
    }
}

void SetAll(bool on) {
    for (int i = 0; i < kCount; i++) g_pending[i].store(on ? 2 : 1);
    uint32_t& mask = game::Opt().cheat_mask;
    if (on) {
        g_pending[kBigHead].store(1);  // Gorilla wins the pair, as in the game
        mask = (1u << kCount) - 1;
        mask &= ~(1u << kBigHead);
    } else {
        mask = 0;
    }
}

void QueueExtra(int mask) { g_extra_pending.fetch_or(mask); }

bool ExtraDone(int which) {
    const int done = g_extra_done.load();
    switch (which) {
        case 0: {  // movies: the game's own 24 flags, when resolved
            const uint32_t array = FlagsArray();
            bool resolved = array != 0;
            for (int i = 0; i < kMovieCount && resolved; i++)
                resolved = g_movie_ok[i];
            if (resolved) {
                for (int i = 0; i < kMovieCount; i++)
                    if (!GetBit(array, g_movie_idx[i])) return false;
                return true;
            }
            return (done & 1) != 0;
        }
        case 1:  // levels: the ALL_LEVELS_UNLOCKED global itself
            if (g_levels_seen && g_levels_type == 1)
                return kernel::G<uint32_t>(g_levels_sym + 0x0C) != 0;
            return (done & 2) != 0;
        case 2:
            return (done & 4) != 0;
        case 3:
            return (done & 8) != 0;
        case 4:
            return ExtraDone(0) && ExtraDone(1) && ExtraDone(2);
        default:
            return false;
    }
}

}  // namespace cheats

namespace game {

void CheatsFrame(X86Context& ctx) {
    const uint32_t array = FlagsArray();
    if (!array) return;  // the script system is not up yet
    // Resolve the flag indices once, on the guest thread.
    static bool resolving = true;
    if (resolving) {
        resolving = false;
        for (int i = 0; i < cheats::kCount; i++) {
            Resolved& r = g_res[i];
            r.flag_idx = ResolveOne(ctx, kCheats[i].flag, &r.flag_ok);
            if (kCheats[i].flag2) r.flag2_idx = ResolveOne(ctx, kCheats[i].flag2, &r.flag2_ok);
            r.unlock_idx = ResolveOne(ctx, kCheats[i].unlock, &r.unlock_ok);
            r.done = true;
        }
        for (int i = 0; i < kMovieCount; i++)
            g_movie_idx[i] = ResolveOne(ctx, kMovieFlags[i], &g_movie_ok[i]);
        {  // ALL_LEVELS_UNLOCKED is a QB global int, NOT a flag: the stock
           // cheat_reallygivelevels is `change ALL_LEVELS_UNLOCKED = 1`, and
           // the core getter's name-ref branch proves where the value lives -
           // for a symbol whose type byte equals the requested type (1 =
           // int), the payload [sym+0x0C] IS the value. Section 87 treated
           // the payload as a flag index and set that bit instead, which is
           // why the extra never unlocked anything (section 123). Keep the
           // symbol address; the extra writes the value cell directly.
            const uint32_t sym = kernel::CallGuest(ctx, kLookupSymbol, {QbKey("ALL_LEVELS_UNLOCKED")});
            if (sym) {
                g_levels_sym = sym;
                g_levels_type = kernel::G<uint8_t>(sym + 1);
                g_levels_seen = true;
                LOGI("cheats: ALL_LEVELS_UNLOCKED sym %08X type %u value %u", sym,
                     g_levels_type, kernel::G<uint32_t>(sym + 0x0C));
            } else {
                LOGE("cheats: no symbol for ALL_LEVELS_UNLOCKED");
            }
        }
        g_ready.store(true);
        LOGI("cheats: flag table resolved, array at %08X", array);
        // Restore the panel's saved toggles (section 118): queue every
        // cheat the settings file says was on; the apply loop below
        // picks the queue up this same frame. Off bits need nothing -
        // a fresh boot starts with every cheat flag off.
        const uint32_t mask = game::Opt().cheat_mask;
        int restored = 0;
        for (int i = 0; i < cheats::kCount; i++)
            if (mask & (1u << i)) {
                g_pending[i].store(2);
                restored++;
            }
        if (restored) LOGI("cheats: restored %d saved cheat(s) from the panel settings", restored);
    }
    // The first applied toggle unlocks every cheat in the game's own
    // menu too - the panel is the complete list, the game should agree.
    // Apply queued changes, then mirror the live states for the panel.
    bool model_changed = false;
    for (int i = 0; i < cheats::kCount; i++) {
        const Resolved& r = g_res[i];
        if (!r.done || !r.flag_ok) continue;
        const int8_t want = g_pending[i].exchange(0);
        if (want != 0) {
            if (!g_unlocked_all) {
                g_unlocked_all = true;
                for (int j = 0; j < cheats::kCount; j++)
                    if (g_res[j].unlock_ok) SetBit(array, g_res[j].unlock_idx, true);
                LOGI("cheats: all cheats unlocked in the game's menu");
            }
            SetBit(array, r.flag_idx, want == 2);
            if (r.flag2_ok) SetBit(array, r.flag2_idx, want == 2);
            if (kCheats[i].model) model_changed = true;
            LOGI("cheats: %s -> %s", kCheats[i].label, want == 2 ? "ON" : "OFF");
        }
        const bool on = GetBit(array, r.flag_idx);
        g_current[i].store(on);
        // The saved state wins over the game's own resets (section
        // 175): the game clears cheat flags it did not set itself, so
        // a boot-restored cheat can be gone again by the time a level
        // loads - which left the Port Settings screen reading "off"
        // for a cheat the skater models were still deformed by. If a
        // cheat the settings file says is on reads off for a stretch
        // with nothing queued, queue it on again; the mirror then
        // tells the truth on every screen. A cheat the player turns
        // off through the game's own menu clears the same way, so the
        // re-apply gives up after a few rounds in a session.
        if ((game::Opt().cheat_mask & (1u << i)) && !on && g_pending[i].load() == 0) {
            if (++g_reassert_miss[i] >= 90) {
                g_reassert_miss[i] = 0;
                if (g_reassert_count[i] < 10) {
                    g_reassert_count[i]++;
                    g_pending[i].store(2);
                    if (g_reassert_count[i] <= 3)
                        LOGI("cheats: %s was cleared by the game - re-applying the saved state",
                             kCheats[i].label);
                }
            }
        } else {
            g_reassert_miss[i] = 0;
        }
    }
    // A model cheat changed: refresh the skater(s) on the spot, the
    // game's own menu callbacks in native form (see the note at
    // kRefreshScaleFn). Params are a hand-built CStruct {profile, skater}
    // in a static guest scratch; the handlers take them in ECX and on
    // the stack alike.
    static bool model_refresh_pending = false;
    if (model_changed) model_refresh_pending = true;
    if (model_refresh_pending) {
        // The refresh handlers look the skater up in the manager and
        // dereference the result unchecked, so they may only run once
        // the skaters they name exist. A model cheat restored from the
        // saved mask reaches this point at boot, frames before the
        // first skater is created; calling the handlers then reads
        // through a null skater (the beta-1.31 boot crash). While no
        // skater exists the refresh stays pending and retries on
        // later frames; the cheat flags themselves are already set.
        const uint32_t mgr = kernel::G<uint32_t>(kManagerGlobal);
        uint32_t skater_ptrs[2] = {0, 0};
        int count = 0;
        if (mgr) {
            for (uint32_t node = kernel::G<uint32_t>(mgr + 0x88); node && count < 64;) {
                const uint32_t skater = kernel::G<uint32_t>(node + 0x04);
                if (skater == 0xFFFFFFFFu) break;
                if (count < 2) skater_ptrs[count] = skater;
                count++;
                node = kernel::G<uint32_t>(node + 0x0C);
            }
        }
        const int skaters = count > 2 ? 2 : count;
        bool ready = skaters > 0;
        for (int s = 0; s < skaters; s++)
            if (!skater_ptrs[s]) ready = false;
        if (ready) {
            model_refresh_pending = false;
            static uint32_t rscratch = 0;
            if (!rscratch) rscratch = mem::AllocSystem(128);
            auto w = [](uint32_t va, uint32_t v) { kernel::G<uint32_t>(va) = v; };
            std::memset(kernel::HostPtr(rscratch), 0, 128);
            w(rscratch, rscratch + 16);  // the head cell points at the first node
            const uint32_t script = rscratch + 64;  // a zeroed script context
            for (int s = 0; s < skaters; s++) {
                const uint32_t n1 = rscratch + 16, n2 = rscratch + 32;
                w(n1 + 0, 1);
                w(n1 + 4, QbKey("profile"));
                w(n1 + 8, uint32_t(s));
                w(n1 + 12, n2);
                w(n2 + 0, 1);
                w(n2 + 4, QbKey("skater"));
                w(n2 + 8, uint32_t(s));
                w(n2 + 12, 0);
                ctx.ecx = rscratch;
                kernel::CallGuest(ctx, kRefreshScaleFn, {rscratch, script});
                ctx.ecx = rscratch;
                kernel::CallGuest(ctx, kRefreshVisibilityFn, {rscratch, script});
            }
            LOGI("cheats: skater model refreshed for %d skater(s)", skaters);
        }
    }
    // A hand-built params CStruct for CFunc calls (the section-86 shape):
    // a head cell + one component node, in a static guest scratch. CFunc
    // handlers take the params in ECX and on the stack alike - set both.
    static uint32_t scratch = 0;
    if (!scratch) {
        scratch = mem::AllocSystem(64);
        std::memset(kernel::HostPtr(scratch), 0, 64);
        kernel::G<uint32_t>(scratch) = scratch + 16;
    }
    auto call_cfunc = [&](uint32_t fn, uint32_t node_type, uint32_t node_name, uint32_t node_value) {
        const uint32_t node = scratch + 16;
        auto w = [](uint32_t va, uint32_t v) { kernel::G<uint32_t>(va) = v; };
        w(node + 0, node_type);
        w(node + 4, node_name);
        w(node + 8, node_value);
        w(node + 12, 0);
        ctx.ecx = scratch;
        return kernel::CallGuest(ctx, fn, {scratch, 0});
    };
    // The one-shot extras (section 87): unlocks and gifts, applied once.
    if (const int extra = g_extra_pending.exchange(0)) {
        if (extra & cheats::kExtraUnlocks) {
            for (int j = 0; j < cheats::kCount; j++)
                if (g_res[j].unlock_ok) SetBit(array, g_res[j].unlock_idx, true);
            g_unlocked_all = true;
            LOGI("cheats: extra - all cheats unlocked");
        }
        if (extra & cheats::kExtraMovies) {
            int applied = 0;
            for (int i = 0; i < kMovieCount; i++)
                if (g_movie_ok[i]) {
                    SetBit(array, g_movie_idx[i], true);
                    applied++;
                }
            g_extra_done.fetch_or(1);
            LOGI("cheats: extra - %d/%d movie flags set", applied, kMovieCount);
        }
        if (extra & cheats::kExtraLevels) {
            // The stock cheat is `change ALL_LEVELS_UNLOCKED = 1`: write
            // the global's value cell (see the resolve block). Type 1 = the
            // symbol holds a plain int, the only shape the game's readers
            // (istrue / IntegerEquals) accept.
            if (g_levels_seen && g_levels_type == 1) {
                kernel::G<uint32_t>(g_levels_sym + 0x0C) = 1;
                g_extra_done.fetch_or(2);
                LOGI("cheats: extra - ALL_LEVELS_UNLOCKED set to 1");
            } else {
                LOGE("cheats: extra - ALL_LEVELS_UNLOCKED not applied (seen %d, type %u)",
                     int(g_levels_seen), g_levels_type);
            }
        }
        if (extra & cheats::kExtraSkaters) {
            for (const char* name : kSecretSkaters) {
                const uint32_t r = call_cfunc(kUnlockSkaterFn, 0x0D, QbKey("name"), QbKey(name));
                LOGI("cheats: extra - UnlockSkater %s returned %08X", name, r);
            }
            g_extra_done.fetch_or(4);
        }
        if (extra & cheats::kExtraStatPoints) {
            // give_50_stat_points is `AwardStatPoint 50`: a bare int
            // argument is a component with name CRC 0, type 1.
            const uint32_t r = call_cfunc(kAwardStatPointFn, 1, 0, 50);
            g_extra_done.fetch_or(8);
            LOGI("cheats: extra - AwardStatPoint 50 returned %08X", r);
        }
    }
    // The resource pins (section 123): while the panel's Infinite cash /
    // Full Pro Points toggles are on, keep the career counters topped up.
    // Current values are read straight from the career struct; the top-ups
    // go through the game's own AddCash / AddGoalPoint handlers, so their
    // side effects (lifetime totals, the HUD) are the game's own. Checked
    // twice a second - spending between checks can never outrun it.
    const bool pin_cash = game::Opt().inf_cash;
    const bool pin_points = game::Opt().inf_pro_points;
    static int pin_tick = 0;
    if ((pin_cash || pin_points) && ++pin_tick >= 30) {
        pin_tick = 0;
        const uint32_t mgr = kernel::G<uint32_t>(kManagerGlobal);
        if (mgr) {
            ctx.ecx = mgr;
            const uint32_t career = kernel::CallGuest(ctx, kGetCareerFn, {});
            if (career) {
                if (pin_cash) {
                    const int32_t cur = int32_t(kernel::G<uint32_t>(career + 0x24));
                    if (cur >= 0 && cur < kCashPin) {
                        call_cfunc(kAddCashFn, 1, 0, uint32_t(kCashPin - cur));
                        LOGI("cheats: infinite cash topped up (%d -> %d)", cur, kCashPin);
                    }
                }
                if (pin_points) {
                    const int32_t total = int32_t(kernel::G<uint32_t>(career + 0x20));
                    if (total >= 0 && total < kProPointsPin) {
                        for (int32_t i = total; i < kProPointsPin; i++)
                            call_cfunc(kAddGoalPointFn, 1, 0, 0);
                        LOGI("cheats: pro points topped up (%d -> %d)", total, kProPointsPin);
                    }
                }
            }
        }
    }

}

}  // namespace game
