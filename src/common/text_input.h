#pragma once

#include <cstdint>

struct X86Context;

// Phone keyboard for the game's own text-entry screens (BOOTSTRAP
// section 247). One QB on-screen keyboard (scripts\keyboard.qb)
// serves every text entry in the game - chat messages, profile
// fields, cheat entry, save names. While it is up, the SDL layer
// shows the phone's keyboard and queues what is typed here; a
// per-frame guest-side pump feeds the queue to the game through
// the keyboard's own scripts and event system, so the game's
// length caps, character sets, password masking and cursor all
// behave exactly as they do for its own key buttons.
namespace game {

namespace text {

// Called by the hooks on the game's StartKeyboardHandler and
// StopKeyboardHandler CFuncs, which the keyboard screen calls
// exactly once when it opens and once when it closes. host is
// the script object that opened the screen; the pump spawns
// the keyboard's scripts on it.
void SetOpen(uint32_t host);
void SetClosed();

// Is a text-entry screen up? Read by the SDL layer (main thread)
// to show the phone keyboard and to route typed text here.
bool Active();

// The script object that stepped most recently, noted by the
// stepper hook on the guest thread. The pump spawns the
// keyboard's scripts on it: the create script's own instance
// ends the moment the screen is built, while the spawned
// scripts only touch the screen's global elements and run
// happily on any live script object - the game's own key
// presses run them on the screen's button scripts.
void NoteLiveScript(uint32_t obj);

// Queue one typed item from the SDL layer: a Latin-1 codepoint,
// or '\b' for backspace and '\r' for the keyboard's Done action.
// Paste arrives as ordinary text input and lands here as a run
// of codepoints.
void Push(uint32_t cp);

}  // namespace text

// Per-frame guest-side pump, called from the D3D swap next to
// menutouch::TapFrame: feeds one queued item to the game.
void TextInputFrame(X86Context& ctx);

// Spawn a parameterless script by name CRC on the most recent
// live script object (section 251), through the same spawn-and-
// run entry the keyboard pump uses. The room screen's Start
// script is fired this way when a join the player picked has
// landed, so one press on a room row carries him into the game.
// Returns false when no live script object can host the spawn.
bool SpawnScriptOnLive(X86Context& ctx, uint32_t script_crc);

}  // namespace game
