// portnet: a self-contained snapshot sync module. Each phone
// broadcasts its own skater's pose at 15 Hz over UDP and drives
// an adopted pedestrian proxy from the pose it receives. The v1
// transport is direct LAN UDP (host on 42426, joiner on 42427,
// broadcast discovery) so two installs work on one Wi-Fi; the
// room/relay channel can carry the same packets later. Nothing
// starts this module in the release build - it stays dormant.
#pragma once

namespace portnet {

bool StartHost();
bool StartJoin();
void Stop();
bool Active();
bool Linked();  // a peer pose arrived within the last second

// The pump publishes the local skater's pose every frame and
// reads the peer's latest pose for the proxy drive.
void SetLocalPose(const float pos[3], float facing);
bool RemotePose(float pos[3], float& facing, int& age_ms);

const char* Status();  // one short line for the panel and log

}  // namespace portnet
