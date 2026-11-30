#pragma once

// Menu touch (tap-to-select in the game's own menus, BOOTSTRAP sections
// 82/86): the touch layer reports taps here; the guest-side registry in
// src/game/menutouch.cpp hit-tests them against the menu items the game
// currently has on screen and, since phase 2, fires the choice into the
// game through its own event system (FireEvent focus, then pad_choose,
// aimed at the tapped element - the mechanism the game's scripts use).
namespace menutouch {

// A tap at normalized window coordinates (0..1, the SDL tfinger space).
// Records the tap; TapFrame consumes it on the guest thread. No-op
// unless the menu_touch option is on.
void TapAt(float nx, float ny);

// Is a game menu on screen right now? The registry is kept whether or
// not tap-to-choose is on (the hooks register every element either
// way), and any live element carrying a pad_choose_script means a
// menu is up - gameplay HUD elements never carry one. The touch
// overlay reads this to show only the controls a menu needs
// (section 148).
bool MenuOpen();

// Is a screen element with this id on screen right now? The room
// screen's pump (section 251) rebuilds the screen when the state
// it displays changes, but only while the screen itself is up -
// once the player has moved on into the game, the element is gone
// and nothing may call him back.
bool ElementExists(uint32_t id_crc);

// Link-room auto-join (section 152): a guest who picked a room on
// the room screen and pressed Start should land inside that room's
// game, not pick the same server again from the stock browser. The
// room start arms this; the skater select's Done reads the arm
// through the bridge's link_direct probe and hands the guest to
// the direct join drive (section 321) instead of the browser.
// The room's leave action disarms it.
void ArmAutoJoin();
void DisarmAutoJoin();
bool AutoJoinArmed();

}  // namespace menutouch

struct X86Context;

namespace menutouch {
// Per-frame guest-side tap applier, called from the D3DDevice_Swap HLE
// next to CheatsFrame (sdk/LOCAL_PATCHES section 86).
void TapFrame(X86Context& ctx);

// Fire a pad_choose event at one element by id, through the same
// FireEvent call the tap dispatch uses. The phone-keyboard pump
// (section 247) confirms the game's text-entry screens this way:
// the Done button's stored handler carries the screen's own done
// script and its min_length rule, which no outside caller can
// reconstruct.
void FirePadChoose(X86Context& ctx, uint32_t target_crc);
}  // namespace menutouch
