#pragma once
// 2P Online (BOOTSTRAP sections 93-94): the local 2-Player mode played
// with the second player on another phone - host is player 1, the
// joiner is player 2, both phones run their own copy of the game and
// exchange controller inputs per frame (lockstep). NOT System Link
// (each phone there runs its own session) and NOT remote play (nothing
// is streamed; each phone renders its own game).
#include <cstdint>
#include <string>
#include <vector>

struct X86Context;

namespace netplay {

// One frame of one player's controller, wire form: mirrors input::Pad
// (sdk/runtime/core/input.h) minus the connected flag.
struct WirePad {
    uint16_t buttons = 0;
    uint8_t analog[8] = {};
    int16_t lx = 0, ly = 0, rx = 0, ry = 0;
};

enum class Role { None, Host, Guest };

// The UDP port both sides use. (System Link keeps its own; this is the
// port's private 2P Online channel.)
inline constexpr uint16_t kPort = 42424;
// Local inputs are scheduled this many frames ahead, so a packet in
// flight still lands before its frame is due on the other phone.
inline constexpr uint32_t kInputDelay = 3;

// Host: listen for a joiner. Guest: connect to the host's address (the
// panel Multiplayer page's join target / host code feeds this).
bool StartHost();
bool StartJoin(const char* ip);

// Server mode (section 126): across carrier NAT neither phone can be
// reached directly, so both connect OUT to a server server instead. The
// server pairs them by an 8-character session code and forwards their
// packets verbatim; the lockstep above it never knows the difference.
// The server string is "host" or "host:port" (default port kServerPort).
inline constexpr uint16_t kRelayPort = 42425;
// The community servers' public addresses, baked in so players type
// nothing: open the Multiplayer page and the rooms are just there
// (section 131). A ';'-separated list on purpose (section 134): the
// room list is merged from every server that answers, so the rooms do
// not depend on one host being online - any one of them being up is
// enough. Empty = no defaults; the panel then uses whatever address
// the player saved. Only bake addresses that will stay (a free tunnel
// address changes if the tunnel is recreated).
// The one entry is the project's community server: server.py on the
// maintainer's phone, reached through a playit.gg UDP tunnel
// (Singapore), live since 2026-11-24.
inline constexpr const char* kDefaultRelayAddrs = "wap-movable.tun.ply.gg:5176";
// A second community server, when one exists: rooms try the baked
// servers in order and settle on the first that answers, so a single
// dead tunnel no longer takes the room list down with it (section
// 239). Empty until a second tunnel is live - do not bake an address
// that is not answering yet.
inline constexpr const char* kDefaultRelayAddrs2 = "";
bool StartHostRelay(const char* server);
bool StartJoinRelay(const char* server, const char* code);
bool RelayMode();
bool RelayPaired();        // the relay has both phones registered
const char* RelayCode();   // the session code (host generates, guest typed)

// Public rooms (section 129): a host can open a NAMED room on the server.
// The room shows up in the server's room list until a joiner takes it, so
// players can find each other without trading codes: fetch the list,
// join a room from it, done. The room is just the meeting point - the
// session itself is the same server lockstep as above.
bool StartHostRelayRoom(const char* server, const char* room_name);

struct RoomInfo {
    char code[9] = "";
    char name[25] = "";
    char server[128] = "";  // the relay this room lives on - Join uses it
    uint8_t kind = 0;       // 0 = 2P room, 1 = link room (System Link, up to 8 players)
    uint8_t members = 1;    // players in the room right now (link rooms)
    uint32_t mod_hash = 0;  // the host's mod-set fingerprint; 0 = not sent
};
// Asks every server in `server_list` (';'-separated addresses) for its
// public rooms and merges the answers into Rooms(). Dead servers just
// never answer. Rooms() is updated as replies land; RoomsQuerying()
// is true while any query is still out.
void QueryRooms(const char* server_list);
bool RoomsQuerying();
std::vector<RoomInfo> Rooms();
// What the last completed room query heard, for the room screen's
// idle status line (section 251): 0 = no round has finished yet
// (still contacting), 1 = a server answered, 2 = only this Wi-Fi
// answered, 3 = nothing answered at all.
int ConnectionState();

// The Main Online transport choice (section 380): server (the
// default - rooms through the community servers, the merged room
// list, the Wi-Fi fallback when no server answers) or LAN (this
// Wi-Fi only - no server is contacted at all: the list is this
// network's rooms and hosting serves the room from this phone).
// The player's pick, kept in the settings like the saved server
// address; the mode screen inside Main Online is where it is set.
bool LanMode();
void SetLanMode(bool lan);

// The in-game room screens' host side (section 140): the panel page
// that used to compose the server list and join rooms is gone, so that
// work lives here now, shared by the QB bridge.
// The server a new room is hosted on: the player's saved address when
// set, else the baked community list.
std::string PrimaryRelay();
// Every server the game knows, ';'-separated: the player's saved
// address first, then the baked community servers, duplicates out.
// Rooms are hosted against the whole list and settle on the first
// server that answers; the room list is merged from all of them.
std::string ServerList();
// The list QueryRooms is asked with.
std::string RelayQueryList();
// Host a named 2P room the automatic way: against ServerList(),
// settling on the first server that pairs, and onto this Wi-Fi
// itself when no server answers at all.
bool StartHostRoomAuto(const char* room_name);
// Host a named 2P room on this Wi-Fi directly (the LAN transport
// choice): the same hosting StartHostRoomAuto falls back to when
// no server is configured at all.
bool StartHostRoomLan(const char* room_name);
// Join a 2P room hosted on this Wi-Fi (from its announcement): the
// join packet carries the room code, so the host only pairs with
// the phone that picked its room.
bool StartJoinLan(const char* host_ip, const char* code);
// Join Rooms()[index] through the server that hosts it: a 2P room
// starts the server lockstep, a link room enters the virtual LAN. The
// room's mod-set hash is remembered for the download offer.
bool JoinListedRoom(int index);
uint32_t JoinedRoomHash();  // 0 = nothing remembered, or none sent
void ClearJoinedRoom();     // on leave: forget the remembered room

// One state code for the in-game screens, which cannot read the flags
// the panel read: 0 idle, 1 hosting - waiting for a joiner, 2 joining,
// 3 paired, 4 live, 5 held (the two phones' game data differs),
// 6 the last session ended, 7 in a link room, 8 downloading the
// host's mods, 9 mods downloaded (they apply after a restart),
// 10 the mod download failed.
int UiState();

void Stop();
Role GetRole();
bool Linked();  // handshake completed with the other phone

// One mod-share datagram to the paired partner (section 137); the
// payload is modshare's own protocol, this just carries it.
void SendModShare(const uint8_t* data, size_t len);

// "" while the session may go live, else why it is held: the two
// phones' game data (build version + mod set) differs, and lockstep
// over different data can only desync (section 126).
const char* BlockReason();

// Both players press Start (the panel button) once they are inside the
// same 2P game; the session goes live at the next frame boundary after
// both sides armed, with the first kInputDelay frames neutral on both
// sides so the frame numbering lines up by construction.
void Arm();
bool Live();
int Desyncs();          // checksum mismatches so far
int Resyncs();          // times the guest's score state was corrected from the host (section 137)
const char* LastEnd();  // "" or why the last live session ended ("peer lost" / "peer left" / "diverged")

// The input layer's hooks (native/input.cpp): while the session is
// live, Poll(0) reports every real local pad here (the freshest one is
// stamped for frame + kInputDelay at the boundary) ...
void NoteLiveLocal(const WirePad& pad);
// ... and Poll serves the latched pair for the frame being simulated.
bool ServeLatched(int port, WirePad* out);

// Per presented frame, from the D3D swap hook (LOCAL_PATCHES section
// 94): pumps the socket, runs the arm/live transitions, stamps the
// local input, waits for the remote input of the frame about to be
// simulated - a late packet freezes both games instead of desyncing
// them (section 116: guessed inputs are never substituted; only a
// peer silent past the stall budget ends the session, cleanly) -
// latches the pair Poll serves, and every 60 frames exchanges a state
// checksum with the other phone.
void FrameBoundary(X86Context& ctx);

// Per frame, from the input layer: record this phone's input for the
// frame (it is broadcast with redundancy) ...
void QueueLocalInput(uint32_t frame, const WirePad& pad);
// ... and fetch the other phone's input for a frame. False while it
// has not arrived.
bool FetchRemoteInput(uint32_t frame, WirePad* out);

// Pumps the socket (non-blocking).
void Tick();

}  // namespace netplay
