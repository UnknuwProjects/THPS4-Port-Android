#pragma once

// Boot-time check that the APK still carries the project's own signing
// certificate (sigcheck.cpp). Repacked copies - the kind ad and
// watermark sites redistribute with extra libraries inside - have to be
// re-signed with the repacker's key, so their certificate never
// matches. Verify() returns false only on a proven mismatch; a check
// that could not run at all lets the game start and just leaves a line
// in the log.
namespace sigcheck {
bool Verify();
}  // namespace sigcheck
