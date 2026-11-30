#pragma once

namespace game {

// SpinTrace (sections 199 and 202): the QB script stepper hook in
// src/game/hooks.cpp keeps a short trail of where the script
// engine has been - a step counter and a ring of recent
// (script object, bytecode pointer) samples. The frame watchdog
// in native/watchdog.cpp reads the trail back when the guest
// stalls, so the stall's log entry names the script activity
// behind it whichever shape the loop takes: one object spinning
// in place, or the scheduler cycling objects that each run a
// little and end.
void SpinDump(char* out, int cap);

}  // namespace game
