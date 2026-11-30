#pragma once

struct X86Context;

// The QB bridge's per-frame housekeeping (src/game/bridge.cpp), called
// from the D3D swap hook next to game::CheatsFrame: performs the
// settings save PortSetSetting deferred out of its CFunc handler.
// No-op when nothing was set.
void PortBridgePumpSave();

// The room screens' name pump (section 140): resolves the QB string
// globals the in-game room list reads (port_room_text_0..7) once, then
// keeps their text in step with the server's room list - the writes the
// PortNetAct / PortNetIs handlers must not do themselves.
void PortNetPump(X86Context& ctx);

// Dev proof hooks, disabled in the release build: the request
// functions in bridge.cpp are no-ops, so the proof machinery in
// the pump can never be triggered from any screen.
void PortProxyRequestSpawn();
void PortProxyRequestDump();
void PortProxyRequestPed();
void PortProxyNetRequest(int role);  // 0 stop, 1 host, 2 join
