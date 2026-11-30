#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

// Mod share (section 137): a player who joins a room whose mod set
// differs from theirs can pull the missing packs straight from the
// room's host, over the channel the room already uses - the paired 2P
// channel, or the link room's slot channel. Packs land in the guest's
// Mods folder and are enabled in the host's order; like every mod
// change, they take effect from the next game start.
namespace modshare {

enum class State : uint8_t { Idle, Asking, Downloading, Done, Failed };

void StartClient2P();    // the host is the paired 2P partner
void StartClientLink();  // the host is slot 1 of the link room
void Cancel();

State GetState();
int ProgressPct();          // of the pack currently moving, 0-100
std::string CurrentPack();  // the pack being asked for / downloaded
int FailCode();             // 0 none, 1 no answer, 2 connection lost, 3 bad data, 4 aborted
bool Activated();           // Done, and the host's set is now our enabled set
int SkippedLarge();         // packs the host has that are too large to pull

// Retransmit timers and the link channel's inbox; call regularly (the
// panel's Multiplayer page and the 2P frame boundary both do).
void Tick();

// Transport entry points.
void OnPacket2P(const uint8_t* data, size_t len);
void PollLink();  // drains linknet's share queue (called from Tick)

}  // namespace modshare
