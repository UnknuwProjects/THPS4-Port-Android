#pragma once

// Frame watchdog (section 196): when the guest thread stops
// presenting frames without crashing and without parking in any
// instrumented wait - the stock System Link freeze does exactly
// that - a monitor thread samples the guest thread's host stack
// once, so the log names the function it is stuck in.
namespace watchdog {

// called once from main() after the crash catcher is installed
void Start();

// called on every presented frame from the swap path; the first
// caller becomes the thread the monitor samples
void Beat();

}  // namespace watchdog
