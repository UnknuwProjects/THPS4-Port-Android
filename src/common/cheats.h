#pragma once

// The cheat panel (BOOTSTRAP section 83): on/off toggles for the game's
// OWN cheats, driving the game's own global flags - the same flags its
// built-in Cheats menu toggles (create_real_cheats_menu / toggle_cheat in
// gamemenu.qb, the unlock scripts in cheats.qb). The complete list was
// read out of the game's data, not from the internet: 18 cheats in the
// game's menu plus Inline, whose unlock script toggles it directly.
//
// The panel queues changes here; game::CheatsFrame (src/game/cheats.cpp)
// applies them on the guest thread - resolving each flag name through
// the game's symbol table to its bit in the engine's flag array - and
// mirrors the live states back, so the panel also shows changes made in
// the game's own menu. Applying a cheat also sets its CHEAT_UNLOCKED_n
// flag (and, the first time, all of them), so the game's own Cheats menu
// lists everything too.
namespace cheats {

inline constexpr int kCount = 19;

// The game's own menu text for cheat i (0..kCount-1).
const char* Name(int i);
// The game's live on/off state, mirrored from its flags each frame.
bool Current(int i);
// True once the guest side has resolved the flag table.
bool Ready();
// Queue cheat i on or off. Applied on the next guest frame.
void Set(int i, bool on);
void SetAll(bool on);

// One-shot extras (section 87): the game's own unlock cheats from
// cheats.qb - the ones its cheat codes used to trigger. They unlock and
// give; they are not toggles. QueueExtra takes a bitmask of these.
inline constexpr int kExtraMovies = 1;      // cheat_unlockmovies (the MOVIE_UNLOCKED_* flags)
inline constexpr int kExtraSkaters = 2;     // cheat_give_skaters + cheat_give_jenna (UnlockSkater)
inline constexpr int kExtraLevels = 4;      // cheat_reallygivelevels (ALL_LEVELS_UNLOCKED)
inline constexpr int kExtraStatPoints = 8;  // give_50_stat_points (AwardStatPoint 50)
inline constexpr int kExtraUnlocks = 16;    // every CHEAT_UNLOCKED_n
inline constexpr int kExtraAll = 31;
void QueueExtra(int mask);
// Whether a one-shot extra's effect is in place, for the cheat
// screen's state column (section 177): 0 movies, 1 levels,
// 2 skaters, 3 stat points, 4 everything. Movies and levels read
// the game's own flags back; skaters and stat points have no
// readable state, so they report what this session applied.
bool ExtraDone(int which);

}  // namespace cheats

struct X86Context;

namespace game {
// Per-frame guest-side cheat applier, called from the D3DDevice_Swap HLE
// next to MusicDuckFrame (sdk/LOCAL_PATCHES section 83).
void CheatsFrame(X86Context& ctx);
}  // namespace game
