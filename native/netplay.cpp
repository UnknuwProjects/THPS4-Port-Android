// 2P Online (BOOTSTRAP sections 93-94, phase 1): one UDP socket, a
// HELLO handshake, a START barrier both players arm from the panel,
// and per-frame INPUT packets carrying the sender's last 32 frame
// inputs (redundancy against packet loss). While the session is live,
// FrameBoundary (the D3D swap hook) stamps the local input
// kInputDelay frames ahead and latches, for the frame about to be
// simulated, the pair (player 1's input, player 2's input) that
// input::Poll serves - waiting for the remote half when it is late,
// so both phones always simulate the same inputs in the same order.
// The wait NEVER substitutes a guessed input (section 116: one
// guessed frame during the host's level load split the two worlds
// for good); it freezes both games instead, and only a peer that
// stays silent past the stall budget ends the session, cleanly.
// Every 60 frames both sides exchange a checksum over the two
// skaters' score state; a mismatch is logged as a desync (the phase 1
// verdict on whether the identical binary stays in sync).
//
// Section 126 adds the internet routes and the guards his two-phone
// sessions asked for: a server mode (both phones connect OUT to a
// server server that pairs them by session code - carrier NAT lets
// neither phone be reached directly, as his 10.x attempts proved), a
// game-data fingerprint in the START handshake (same build + same mod
// set, or the session is held before it can desync - his "phone 1 has
// a character phone 2 doesn't" case), and an order-independent
// checksum with the raw score triples in the desync log (the LAN
// session's repeated re-convergences said the old one cried wolf).
#include "netplay.h"

#include "host.h"  // app::ModsSetHash / app::BaseDataHash (section 137)
#include "modshare.h"
#include "app/app.h"      // app::Get() - the saved server address (section 140)
#include "app/linknet.h"  // link rooms, for JoinListedRoom / UiState (section 140)

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#include <ctime>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>

#include "build_info.h"
#include "common/options.h"
#include "core/log.h"
#include "cpu/x86_context.h"
#include "kernel/kernel.h"

namespace netplay {
// the Wi-Fi fallback's pieces (section 239), defined with the
// room-hosting functions further down
void SwitchToLan2P();
void LanAnnounce2P(std::chrono::steady_clock::time_point now);
void SendLanJoin();
namespace {

constexpr uint32_t kMagic = 0x50323454;  // 'T42P'
enum class Pkt : uint8_t { Hello = 1, Start = 2, Input = 3, Checksum = 4, Bye = 5, Resync = 6, ModShare = 7 };

struct Header {
    uint32_t magic = kMagic;
    Pkt type = Pkt::Hello;
    uint8_t role = 0;  // sender's role: 1 host, 2 guest
    uint16_t reserved = 0;
};

constexpr int kRedundancy = 32;  // frames of input history per packet

struct InputPkt {
    Header h;
    uint32_t first_frame = 0;
    WirePad frames[kRedundancy];
};

struct ChecksumPkt {
    Header h;
    uint32_t frame = 0;
    uint32_t hash = 0;
};

// The host's score state, sent when checksum mismatches persist
// (section 137): the guest writes these triples into its own score
// objects - same sorted order StateChecksumInfo produces - and the
// next checksums judge whether the worlds agree again.
struct ResyncPkt {
    Header h;
    uint32_t frame = 0;
    uint32_t v[6] = {};  // sorted score triples, as in SumInfo
    uint32_t count = 0;
};

// START carries the sender's game-data fingerprint (section 126): the
// build version plus the mod set. Lockstep over different data can
// only desync, so a mismatch holds the session at the barrier. Peers
// too old to send one (a bare Header) are accepted as unknown.
struct StartPkt {
    Header h;
    uint32_t fingerprint = 0;
};

uint32_t Fingerprint() {
    uint32_t h = 2166136261u;
    auto mix = [&h](const char* s) {
        for (const uint8_t* p = reinterpret_cast<const uint8_t*>(s); *p; p++) {
            h ^= *p;
            h *= 16777619u;
        }
        h ^= 0xFF;
        h *= 16777619u;
    };
    mix(BUILD_VERSION);
    mix(game::Opt().enable_mods ? "mods-on" : "mods-off");
    mix(game::Opt().mods_order.c_str());
    mix(game::Opt().mods_disabled.c_str());
    // section 137: the data itself, not just the settings - the base
    // game's identity and the mod set's content fingerprint
    auto mix32 = [&h](uint32_t v) {
        for (int i = 0; i < 4; i++) {
            h ^= uint8_t(v >> (8 * i));
            h *= 16777619u;
        }
    };
    mix32(app::BaseDataHash());
    mix32(app::ModsSetHash());
    return h;
}

uint32_t g_peer_fingerprint = 0;
bool g_peer_fp_seen = false;
bool g_mismatch_logged = false;

bool DataMismatch() { return g_peer_fp_seen && g_peer_fingerprint != Fingerprint(); }

std::atomic<Role> g_role{Role::None};
std::atomic<bool> g_linked{false};
std::atomic<bool> g_armed{false};
std::atomic<bool> g_peer_armed{false};
std::atomic<bool> g_live{false};
std::atomic<int> g_desyncs{0};
std::atomic<const char*> g_last_end{""};  // why the last session ended ("peer lost" / "peer left")
int g_sock = -1;
sockaddr_in g_peer{};
bool g_have_peer = false;
std::mutex g_lock;
std::map<uint32_t, WirePad> g_remote;        // frame -> the other phone's input
std::map<uint32_t, WirePad> g_local_frames;  // frame -> our stamped input
std::deque<std::pair<uint32_t, WirePad>> g_sent;  // our last inputs, for redundancy
struct SumInfo {
    uint32_t hash = 0;
    uint32_t v[6] = {};  // the sorted score triples: [skater][base, mult, landed]
    int count = 0;
};
std::map<uint32_t, uint32_t> g_peer_sums;
std::map<uint32_t, SumInfo> g_own_sums;
// desync rescue (section 137): a lone mismatch is usually a sampling
// transient (the 1.0.3 logs re-converged on their own); three in a row
// confirm a real split of the score state
int g_suspect = 0;               // consecutive mismatched comparisons
bool g_resync_sent = false;      // host: a Resync went out for this episode
bool g_post_apply_watch = false; // guest: applied, watching whether it held
struct PendingResync {
    bool valid = false;
    uint32_t v[6] = {};
    int count = 0;
};
PendingResync g_pending_resync;
std::atomic<int> g_resync_count{0};
WirePad g_live_local{};   // the freshest real local pad (input layer)
WirePad g_latched[2]{};   // the pair Poll serves: [player 1, player 2]
bool g_latched_valid = false;
uint32_t g_frame = 0;     // boundary thread only
uint32_t g_stat_sent = 0, g_stat_recv = 0;

uint8_t RoleByte() { return g_role.load() == Role::Host ? 1 : 2; }

void Send(const void* data, size_t len) {
    if (g_sock < 0 || !g_have_peer) return;
    sendto(g_sock, data, len, 0, reinterpret_cast<sockaddr*>(&g_peer), sizeof(g_peer));
    g_stat_sent++;
}

void SendHello() {
    Header h;
    h.type = Pkt::Hello;
    h.role = RoleByte();
    Send(&h, sizeof(h));
}

void SendStart() {
    StartPkt p;
    p.h.type = Pkt::Start;
    p.h.role = RoleByte();
    p.fingerprint = Fingerprint();
    Send(&p, sizeof(p));
}

void SendInputs() {
    InputPkt p;
    p.h.type = Pkt::Input;
    p.h.role = RoleByte();
    size_t n = 0;
    {
        std::lock_guard lock(g_lock);
        for (const auto& [frame, pad] : g_sent) {
            if (n == 0) p.first_frame = frame;
            if (n < size_t(kRedundancy)) p.frames[n++] = pad;
        }
    }
    if (n) Send(&p, sizeof(Header) + 4 + n * sizeof(WirePad));
}

bool OpenSocket() {
    g_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_sock < 0) return false;
    int flags = fcntl(g_sock, F_GETFL, 0);
    fcntl(g_sock, F_SETFL, flags | O_NONBLOCK);
    int one = 1;
    setsockopt(g_sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    return true;
}

// ---- server mode (section 126) ----
// Both phones send OUT to the server, so carrier NAT never has to let
// anything in. Control packets are told apart from game packets by
// their magic: REGISTER 'T4R1' (+ role byte + code), PAIRED 'T4P1'
// (+ code, server -> phone), KEEPALIVE 'T4K1' (+ code). Game packets
// ('T42P') pass through the server untouched; to the code above, the
// server's address simply IS the peer.
constexpr uint32_t kCtlRegister = 0x31523454;   // 'T4R1'
constexpr uint32_t kCtlPaired = 0x31503454;     // 'T4P1'
constexpr uint32_t kCtlKeepalive = 0x314B3454;  // 'T4K1'

std::atomic<bool> g_relay{false};
std::atomic<bool> g_relay_paired{false};
sockaddr_in g_server{};
char g_code[9] = "";
std::chrono::steady_clock::time_point g_relay_next_reg{};
std::chrono::steady_clock::time_point g_relay_next_keep{};
std::vector<sockaddr_in> g_relay_servers;  // the anchors a session tries, in order
size_t g_relay_server_idx = 0;
std::chrono::steady_clock::time_point g_relay_anchor_at{};
// The server answers a room-list query even when no room is on it,
// which a lone host's registration never gets - so "no pairing
// yet" cannot tell a dead server from a quiet one (section 250).
// A host probes with list queries while it waits; any list reply
// (recorded by Tick) proves the server is alive, and only a
// server that never answers earns the Wi-Fi fallback.
std::chrono::steady_clock::time_point g_relay_list_seen{};
std::chrono::steady_clock::time_point g_relay_next_probe{};
int g_relay_probes_unanswered = 0;
// 2P rooms on this Wi-Fi (section 239): the fallback when no server
// answers - the host announces the room on the local network and
// pairs directly with the phone that picks it
std::atomic<bool> g_lan2p{false};
sockaddr_in g_lan_guest{};
bool g_lan_guest_set = false;
int g_lan_sock = -1;  // the announcement socket while hosting on Wi-Fi
std::chrono::steady_clock::time_point g_lan_announce_at{};

// Public-room registration (section 129): set by StartHostServerRoom.
// A registering host appends a trailer to REGISTER - flags byte (bit 0
// = public) + name length + name - and the server lists the room until
// a joiner takes it. Private sessions register exactly as before.
bool g_room_public = false;
char g_room_name[25] = "";

void SendRelayCtl(uint32_t magic, bool with_role) {
    if (g_sock < 0) return;
    uint8_t buf[13 + 2 + 24 + 4];
    std::memcpy(buf, &magic, 4);
    size_t len;
    if (with_role) {
        buf[4] = RoleByte();
        std::memcpy(buf + 5, g_code, 8);
        len = 13;
        if (magic == kCtlRegister && g_room_public && g_role.load() == Role::Host && g_room_name[0]) {
            const size_t n = std::strlen(g_room_name);
            buf[13] = 1;
            buf[14] = uint8_t(n);
            std::memcpy(buf + 15, g_room_name, n);
            // section 137: the mod-set hash rides after the name, so the
            // room list can warn players whose mods differ
            const uint32_t mh = app::ModsSetHash();
            buf[15 + n + 0] = uint8_t(mh >> 24);
            buf[15 + n + 1] = uint8_t(mh >> 16);
            buf[15 + n + 2] = uint8_t(mh >> 8);
            buf[15 + n + 3] = uint8_t(mh);
            len = 15 + n + 4;
        }
    } else {
        std::memcpy(buf + 4, g_code, 8);
        len = 12;
    }
    sendto(g_sock, buf, len, 0, reinterpret_cast<sockaddr*>(&g_server), sizeof(g_server));
}

// Registration until paired (~1 s cadence), keepalives while paired
// (~5 s) so the server - and the NAT mappings in front of it - keep
// both endpoints. Runs on the boundary thread only.
void RelayPump() {
    if (g_sock < 0) return;
    const auto now = std::chrono::steady_clock::now();
    if (g_lan2p.load()) {
        // on this Wi-Fi there is no server to register with: the
        // host announces, the guest re-offers its join packet
        if (g_role.load() == Role::Host) {
            LanAnnounce2P(now);
        } else if (!g_linked.load() &&
                   now - g_lan_announce_at >= std::chrono::seconds(1)) {
            g_lan_announce_at = now;
            SendLanJoin();
        }
        return;
    }
    if (!g_relay.load()) return;
    if (!g_relay_paired.load()) {
        // walk the server list while unpaired (section 239): three
        // seconds per server, then settle on the last one. A public
        // host no server answers falls back to this Wi-Fi instead,
        // so a dead server never locks out the players next to him.
        if (g_relay_servers.size() > 1 &&
            now - g_relay_anchor_at >= std::chrono::seconds(3)) {
            if (g_relay_server_idx + 1 < g_relay_servers.size()) {
                g_relay_server_idx++;
                g_server = g_relay_servers[g_relay_server_idx];
                g_peer = g_server;
                g_relay_anchor_at = now;
                g_relay_next_reg = now;
                g_relay_probes_unanswered = 0;
                LOGI("netplay: that server did not answer, trying the next one");
            }
            // on the last server the anchor stays where it landed:
            // the probe below judges this server by its answers,
            // not by the pairing that may never come (section 250)
        }
        if (g_role.load() == Role::Host && g_room_public &&
            !g_relay_servers.empty() &&
            g_relay_server_idx + 1 >= g_relay_servers.size()) {
            // Settled on the last server. A lone host's registration
            // is never answered, so pairing cannot tell a dead
            // server from a quiet one - but a room-list query always
            // gets a reply, so probe with one and believe it. Only
            // a server that leaves two probes unanswered earns the
            // Wi-Fi fallback; the old rule moved every public room
            // off the server three seconds after it opened, long
            // before a guest could find it (section 250).
            if (now >= g_relay_next_probe) {
                static constexpr char kProbe[4] = {'T', '4', 'L', '1'};
                sendto(g_sock, kProbe, 4, 0,
                       reinterpret_cast<sockaddr*>(&g_server), sizeof(g_server));
                g_relay_next_probe = now + std::chrono::seconds(3);
                g_relay_probes_unanswered++;
            }
            if (g_relay_probes_unanswered >= 2 &&
                now - g_relay_anchor_at >= std::chrono::seconds(4)) {
                SwitchToLan2P();
                return;
            }
        }
        if (now >= g_relay_next_reg) {
            g_relay_next_reg = now + std::chrono::seconds(1);
            SendRelayCtl(kCtlRegister, true);
        }
    } else if (now >= g_relay_next_keep) {
        g_relay_next_keep = now + std::chrono::seconds(5);
        SendRelayCtl(kCtlKeepalive, false);
    }
}

bool ParseServer(const char* server, sockaddr_in* out) {
    if (!server || !*server) return false;
    std::string s(server);
    std::string host = s;
    uint16_t port = kRelayPort;
    if (const size_t colon = s.rfind(':'); colon != std::string::npos) {
        const int p = std::atoi(s.c_str() + colon + 1);
        if (p <= 0 || p > 65535) return false;
        port = uint16_t(p);
        host = s.substr(0, colon);
    }
    if (host.empty()) return false;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        addrinfo* res = nullptr;
        if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res) return false;
        addr.sin_addr = reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr;
        freeaddrinfo(res);
    }
    *out = addr;
    return true;
}

void MakeCode() {
    static constexpr char kAlphabet[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
    uint32_t x = uint32_t(std::chrono::steady_clock::now().time_since_epoch().count()) ^
                 (uint32_t(std::time(nullptr)) << 16) ^ (uint32_t(getpid()) << 8);
    if (!x) x = 0x9E3779B9u;
    for (int i = 0; i < 8; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        g_code[i] = kAlphabet[x % 32];
    }
    g_code[8] = '\0';
}

// A typed code: case-insensitive, dashes and spaces ignored.
bool SetCode(const char* code) {
    if (!code) return false;
    int n = 0;
    for (const char* p = code; *p; p++) {
        char c = *p;
        if (c == '-' || c == ' ' || c == '\t') continue;
        if (c >= 'a' && c <= 'z') c = char(c - 32);
        if (n >= 8) return false;
        g_code[n++] = c;
    }
    g_code[n] = '\0';
    return n == 8;
}

void EndLive(const char* reason);
void SendResync();
bool ApplyScoreState(X86Context& ctx, const uint32_t sorted_v[6], int count);

// Runs under g_lock (both callers hold it). A mismatch starts or grows
// a suspect streak; a match clears it. Three mismatches in a row
// confirm the split: the host offers its score state, the guest
// applies it at its next frame boundary, and the following checksums
// judge the repair. If the split survives the repair, the session
// ends as "diverged" instead of playing on in two different worlds.
void CompareSum(uint32_t frame) {
    auto own = g_own_sums.find(frame);
    auto peer = g_peer_sums.find(frame);
    if (own == g_own_sums.end() || peer == g_peer_sums.end()) return;
    if (own->second.hash != peer->second) {
        g_desyncs.fetch_add(1);
        g_suspect++;
        const SumInfo& s = own->second;
        LOGE("netplay: DESYNC at frame %u (mine %08X [%u,%u,%u|%u,%u,%u], theirs %08X, streak %d)",
             frame, s.hash, s.v[0], s.v[1], s.v[2], s.v[3], s.v[4], s.v[5],
             peer->second, g_suspect);
        if (g_role.load() == Role::Host && (g_suspect == 3 || g_suspect == 5)) {
            SendResync();
            g_resync_sent = true;
        }
        if (g_role.load() == Role::Guest && g_post_apply_watch && g_suspect >= 3) {
            LOGE("netplay: still split after the host's correction - ending the session");
            EndLive("diverged");
        }
        if (g_role.load() == Role::Host && g_resync_sent && g_suspect >= 8) {
            LOGE("netplay: still split long after the correction - ending the session");
            EndLive("diverged");
        }
    } else {
        if (g_suspect) {
            LOGI("netplay: frame %u in sync (%08X) - the split cleared (streak was %d)",
                 frame, own->second.hash, g_suspect);
            g_suspect = 0;
            g_resync_sent = false;
            g_post_apply_watch = false;
        } else {
            LOGI("netplay: frame %u in sync (%08X)", frame, own->second.hash);
        }
    }
    g_own_sums.erase(own);
    g_peer_sums.erase(peer);
}

// The host's offer: its freshest checksummed score state.
void SendResync() {
    if (g_own_sums.empty()) return;
    const auto& latest = g_own_sums.rbegin();
    ResyncPkt p;
    p.h.type = Pkt::Resync;
    p.h.role = RoleByte();
    p.frame = latest->first;
    std::memcpy(p.v, latest->second.v, sizeof(p.v));
    p.count = uint32_t(latest->second.count);
    Send(&p, sizeof(p));
    LOGI("netplay: sent the host score state (frame %u) for correction", p.frame);
}

// A small FNV-1a over the two skaters' score state (base, multiplier,
// last landed - the score object's int fields, section 88's map). In
// menus there are no skaters and both sides hash the same constant.
// The two triples are SORTED before mixing (section 126): the phones
// do not promise to enumerate the skaters in the same order, and an
// order-only difference is not a desync - the 1.0.3 LAN session's
// checksums split and repeatedly re-converged, which a truly split
// world never does. The raw triples ride along for the desync log.
SumInfo StateChecksumInfo(X86Context& ctx) {
    SumInfo info;
    const uint32_t mgr = kernel::G<uint32_t>(0x27D714);
    if (!mgr) return info;  // hash 0, as before the rework
    int count = 0;
    for (uint32_t node = kernel::G<uint32_t>(mgr + 0x88); node && count < 64;) {
        if (kernel::G<uint32_t>(node + 0x04) == 0xFFFFFFFFu) break;
        count++;
        node = kernel::G<uint32_t>(node + 0x0C);
    }
    if (count > 2) count = 2;
    info.count = count;
    uint32_t triples[2][3] = {};
    for (int i = 0; i < count; i++) {
        ctx.ecx = mgr;
        const uint32_t skater = kernel::CallGuest(ctx, 0xC9130, {uint32_t(i)});
        if (!skater || !kernel::G<uint8_t>(skater + 0x3538)) continue;
        const uint32_t score = kernel::G<uint32_t>(skater + 0x3818);
        if (!score) continue;
        triples[i][0] = kernel::G<uint32_t>(score + 0x50);  // base
        triples[i][1] = kernel::G<uint32_t>(score + 0x0C);  // multiplier
        triples[i][2] = kernel::G<uint32_t>(score + 0x18);  // last landed
    }
    if (count == 2) {
        bool swap = false;
        for (int k = 0; k < 3; k++) {
            if (triples[0][k] != triples[1][k]) {
                swap = triples[0][k] > triples[1][k];
                break;
            }
        }
        if (swap)
            for (int k = 0; k < 3; k++) std::swap(triples[0][k], triples[1][k]);
    }
    uint32_t h = 2166136261u;
    auto mix = [&h](uint32_t v) {
        for (int i = 0; i < 4; i++) {
            h ^= uint8_t(v >> (8 * i));
            h *= 16777619u;
        }
    };
    mix(uint32_t(count));
    for (int i = 0; i < count; i++)
        for (int k = 0; k < 3; k++) {
            mix(triples[i][k]);
            info.v[i * 3 + k] = triples[i][k];
        }
    info.hash = h;
    return info;
}

// Writes the host's sorted score triples into our own score objects,
// pairing by sorted position: the skater our sort puts first receives
// the host's first triple, and so on (StateChecksumInfo's order on both
// sides). Runs on the frame thread, like the checksum itself.
bool ApplyScoreState(X86Context& ctx, const uint32_t sorted_v[6], int count) {
    const uint32_t mgr = kernel::G<uint32_t>(0x27D714);
    if (!mgr) return false;
    int n = 0;
    for (uint32_t node = kernel::G<uint32_t>(mgr + 0x88); node && n < 64;) {
        if (kernel::G<uint32_t>(node + 0x04) == 0xFFFFFFFFu) break;
        n++;
        node = kernel::G<uint32_t>(node + 0x0C);
    }
    if (n > 2) n = 2;
    if (count > n) count = n;
    if (count <= 0) return false;
    uint32_t scores[2] = {};
    uint32_t triples[2][3] = {};
    for (int i = 0; i < n; i++) {
        ctx.ecx = mgr;
        const uint32_t skater = kernel::CallGuest(ctx, 0xC9130, {uint32_t(i)});
        if (!skater || !kernel::G<uint8_t>(skater + 0x3538)) continue;
        const uint32_t score = kernel::G<uint32_t>(skater + 0x3818);
        if (!score) continue;
        scores[i] = score;
        triples[i][0] = kernel::G<uint32_t>(score + 0x50);
        triples[i][1] = kernel::G<uint32_t>(score + 0x0C);
        triples[i][2] = kernel::G<uint32_t>(score + 0x18);
    }
    int order[2] = {0, 1};
    if (n == 2) {
        bool swap = false;
        for (int k = 0; k < 3; k++) {
            if (triples[0][k] != triples[1][k]) {
                swap = triples[0][k] > triples[1][k];
                break;
            }
        }
        if (swap) std::swap(order[0], order[1]);
    }
    for (int s = 0; s < count; s++) {
        const uint32_t score = scores[order[s]];
        if (!score) continue;
        kernel::W32(score + 0x50, sorted_v[s * 3 + 0]);
        kernel::W32(score + 0x0C, sorted_v[s * 3 + 1]);
        kernel::W32(score + 0x18, sorted_v[s * 3 + 2]);
    }
    return true;
}

// Ends the live session without tearing the socket/role down: the
// games fall back to local play and the panel can show why. Called
// from the boundary thread when the peer is gone for good.
void EndLive(const char* reason) {
    g_live.store(false);
    g_linked.store(false);
    g_armed.store(false);
    g_peer_armed.store(false);
    g_last_end.store(reason);
    LOGE("netplay: session ended - %s", reason);
}

// Waits (pumping the socket) for the other phone's input for a frame.
// There is NO substitution: a late input freezes this game (and, a few
// frames later, the other one too) until it lands - a stall, even a
// level load on the other phone, must never split the simulation.
// Only a peer silent for the whole stall budget (long enough to cover
// any level load) ends the session. False return = the session ended
// while waiting (peer lost, peer left, or Stop from the panel).
bool WaitRemote(uint32_t frame, WirePad* out) {
    constexpr int kStallBudgetMs = 20000;
    const auto started = std::chrono::steady_clock::now();
    auto last_resend = started;
    bool warned = false;
    for (;;) {
        if (FetchRemoteInput(frame, out)) return true;
        if (!g_live.load() || g_sock < 0) return false;
        Tick();
        if (!g_live.load() || g_sock < 0) return false;
        const auto now = std::chrono::steady_clock::now();
        const auto waited =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - started).count();
        if (waited > 2000 && !warned) {
            warned = true;
            LOGI("netplay: frame %u waiting for the other phone (%lld ms)", frame,
                 static_cast<long long>(waited));
        }
        if (waited >= kStallBudgetMs) {
            EndLive("peer lost");
            return false;
        }
        // loss insurance: while we wait, keep re-offering our input
        // window in case the other side is waiting on a lost packet
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_resend).count() >= 250) {
            last_resend = now;
            SendInputs();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

}  // namespace

bool StartHost() {
    Stop();
    g_last_end.store("");
    if (!OpenSocket()) return false;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(kPort);
    if (bind(g_sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        Stop();
        return false;
    }
    g_role.store(Role::Host);
    LOGI("netplay: hosting 2P Online on udp/%u", kPort);
    return true;
}

bool StartJoin(const char* ip) {
    Stop();
    g_last_end.store("");
    if (!OpenSocket() || !ip) return false;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kPort);
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
        Stop();
        return false;
    }
    g_peer = addr;
    g_have_peer = true;
    g_role.store(Role::Guest);
    SendHello();
    LOGI("netplay: joining 2P Online host %s on udp/%u", ip, kPort);
    return true;
}

// Every address in a ';'-separated server list that resolves, in
// order (section 239). Sessions walk this list and settle on the
// first server that answers.
std::vector<sockaddr_in> ParseServerList(const char* list) {
    std::vector<sockaddr_in> out;
    if (!list) return out;
    const std::string all(list);
    for (size_t at = 0;;) {
        const size_t semi = all.find(';', at);
        const std::string one =
            all.substr(at, semi == std::string::npos ? semi : semi - at);
        sockaddr_in a{};
        if (ParseServer(one.c_str(), &a)) out.push_back(a);
        if (semi == std::string::npos) break;
        at = semi + 1;
    }
    return out;
}

bool HostRelayImpl(const char* server) {
    Stop();
    g_last_end.store("");
    g_relay_servers = ParseServerList(server);
    if (g_relay_servers.empty() || !OpenSocket()) {
        Stop();
        return false;
    }
    g_relay_server_idx = 0;
    g_relay_anchor_at = std::chrono::steady_clock::now();
    g_relay_list_seen = {};
    g_relay_next_probe = {};
    g_relay_probes_unanswered = 0;
    const sockaddr_in addr = g_relay_servers[0];
    g_server = addr;
    g_peer = addr;  // the relay is the peer as far as Send/Tick know
    g_have_peer = true;
    MakeCode();
    g_role.store(Role::Host);
    g_relay.store(true);
    g_relay_paired.store(false);
    SendRelayCtl(kCtlRegister, true);
    g_relay_next_reg = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    if (g_room_public)
        LOGI("netplay: hosting public room '%s' via server %s - session code %s", g_room_name, server, g_code);
    else
        LOGI("netplay: hosting 2P Online via server %s - session code %s", server, g_code);
    return true;
}

bool StartHostRelay(const char* server) {
    g_room_public = false;
    g_room_name[0] = 0;
    return HostRelayImpl(server);
}

bool StartHostRelayRoom(const char* server, const char* room_name) {
    g_room_name[0] = 0;
    if (room_name) {
        size_t w = 0;
        for (const char* p = room_name; *p && w < 24; p++)
            if (uint8_t(*p) >= 0x20 && uint8_t(*p) != 0x7F) g_room_name[w++] = *p;
        g_room_name[w] = 0;
    }
    g_room_public = g_room_name[0] != 0;
    return HostRelayImpl(server);
}

bool StartJoinRelay(const char* server, const char* code) {
    g_room_public = false;
    g_room_name[0] = 0;
    Stop();
    g_last_end.store("");
    g_relay_servers = ParseServerList(server);
    if (g_relay_servers.empty() || !SetCode(code) || !OpenSocket()) {
        Stop();
        return false;
    }
    g_relay_server_idx = 0;
    g_relay_anchor_at = std::chrono::steady_clock::now();
    g_relay_list_seen = {};
    g_relay_next_probe = {};
    g_relay_probes_unanswered = 0;
    const sockaddr_in addr = g_relay_servers[0];
    g_server = addr;
    g_peer = addr;
    g_have_peer = true;
    g_role.store(Role::Guest);
    g_relay.store(true);
    g_relay_paired.store(false);
    SendRelayCtl(kCtlRegister, true);
    g_relay_next_reg = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    SendHello();
    LOGI("netplay: joining 2P Online via server %s - session code %s", server, g_code);
    return true;
}

// --- 2P rooms on this Wi-Fi (section 239) ----------------------------
// When no server answers, a public host stops knocking on servers
// and hosts the room on the local network instead: it announces the
// room the way a link host does, and the phone that picks the room
// pairs with it directly. The lockstep above never learns the
// difference.
void SendLanJoin() {
    if (g_sock < 0) return;
    uint8_t p[12];
    std::memcpy(p, "T4LJ", 4);
    std::memcpy(p + 4, g_code, 8);
    sendto(g_sock, p, 12, 0, reinterpret_cast<const sockaddr*>(&g_peer), sizeof(g_peer));
}

void OpenLanSock() {
    if (g_lan_sock >= 0) return;
    g_lan_sock = int(socket(AF_INET, SOCK_DGRAM, 0));
    if (g_lan_sock >= 0) {
        int yes = 1;
        setsockopt(g_lan_sock, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));
    }
}

void SwitchToLan2P() {
    char code[9];
    std::memcpy(code, g_code, 9);
    if (!StartHost()) return;  // Stop() inside clears the code; restored below
    SetCode(code);
    g_lan2p.store(true);
    g_lan_guest_set = false;
    g_lan_announce_at = std::chrono::steady_clock::now() - std::chrono::seconds(10);
    OpenLanSock();
    LOGI("netplay: no server answered - room '%s' (code %s) is hosted on this Wi-Fi instead",
         g_room_name, g_code);
}

void LanAnnounce2P(std::chrono::steady_clock::time_point now) {
    if (g_lan_sock < 0 || now - g_lan_announce_at < std::chrono::seconds(1)) return;
    g_lan_announce_at = now;
    uint8_t p[19 + 24];
    std::memcpy(p, "T4LB", 4);
    std::memcpy(p + 4, g_code, 8);
    p[12] = 0;  // kind: 2P room
    p[13] = g_linked.load() ? 2 : 1;
    const uint32_t mh = app::ModsSetHash();
    p[14] = uint8_t(mh >> 24);
    p[15] = uint8_t(mh >> 16);
    p[16] = uint8_t(mh >> 8);
    p[17] = uint8_t(mh);
    const size_t nl = std::strlen(g_room_name);
    p[18] = uint8_t(nl);
    std::memcpy(p + 19, g_room_name, nl);
    sockaddr_in bcast{};
    bcast.sin_family = AF_INET;
    bcast.sin_port = htons(linknet::kLanPort);
    bcast.sin_addr.s_addr = INADDR_BROADCAST;
    sendto(g_lan_sock, p, 19 + nl, 0,
           reinterpret_cast<const sockaddr*>(&bcast), sizeof(bcast));
}

bool StartHostRoomLan(const char* room_name) {
    g_room_name[0] = 0;
    if (room_name) {
        size_t w = 0;
        for (const char* p = room_name; *p && w < 24; p++)
            if (uint8_t(*p) >= 0x20 && uint8_t(*p) != 0x7F) g_room_name[w++] = *p;
        g_room_name[w] = 0;
    }
    g_room_public = g_room_name[0] != 0;
    if (!StartHost()) return false;
    MakeCode();
    g_lan2p.store(true);
    g_lan_guest_set = false;
    g_lan_announce_at = std::chrono::steady_clock::now() - std::chrono::seconds(10);
    OpenLanSock();
    LOGI("netplay: hosting room '%s' on this Wi-Fi - session code %s", g_room_name, g_code);
    return true;
}

bool StartHostRoomAuto(const char* room_name) {
    const std::string servers = ServerList();
    if (!servers.empty()) return StartHostRelayRoom(servers.c_str(), room_name);
    // no server configured at all: straight onto this Wi-Fi
    return StartHostRoomLan(room_name);
}

bool StartJoinLan(const char* host_ip, const char* code) {
    Stop();
    g_last_end.store("");
    if (!OpenSocket() || !host_ip || !SetCode(code)) {
        Stop();
        return false;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kPort);
    if (inet_pton(AF_INET, host_ip, &addr.sin_addr) != 1) {
        Stop();
        return false;
    }
    g_peer = addr;
    g_have_peer = true;
    g_role.store(Role::Guest);
    g_lan2p.store(true);
    g_lan_announce_at = std::chrono::steady_clock::now();
    SendLanJoin();  // first, so the host's hello gate knows this phone
    SendHello();
    LOGI("netplay: joining the Wi-Fi room %s at %s", g_code, host_ip);
    return true;
}

// --- public room list (sections 129 + 134) ----------------------------
// A one-shot query per server, each on its own socket and thread:
// 'T4L1' out, one or more 'T4L2' replies back (count byte, then per
// room: 8-byte code, name length, name). The panel reads the merged
// Rooms(); several servers are asked at once so the list survives any
// one of them being offline.
constexpr uint32_t kCtlList = 0x314C3454;       // 'T4L1'
constexpr uint32_t kCtlListReply = 0x324C3454;  // 'T4L2'

std::mutex g_rooms_mu;
std::vector<RoomInfo> g_rooms;
std::atomic<bool> g_rooms_querying{false};

// One query round collects into its own list, and the last thread
// out swaps it in whole (section 250). The list on screen is never
// cleared first: a refresh used to blank every row until the new
// answers landed - and forever when a round's packets were lost -
// so live rooms looked like they vanished and came back.
struct RoomsRound {
    std::mutex mu;
    std::vector<RoomInfo> rooms;
    std::atomic<int> pending{0};
    bool server_answered = false;  // any list reply, even an empty one
    bool lan_answered = false;     // any room announcement heard
};

// The last completed round's reachability, published by
// FinishRound for ConnectionState(): bit 0 a server answered,
// bit 1 the Wi-Fi answered. Until a round completes the screen
// can only say it is still contacting (section 251).
std::atomic<int> g_conn_bits{0};
std::atomic<bool> g_conn_known{false};

void FinishRound(const std::shared_ptr<RoomsRound>& round) {
    if (round->pending.fetch_sub(1) == 1) {
        std::lock_guard<std::mutex> lock(g_rooms_mu);
        g_rooms = std::move(round->rooms);
        g_rooms_querying.store(false);
        g_conn_bits.store((round->server_answered ? 1 : 0) |
                          (round->lan_answered ? 2 : 0));
        g_conn_known.store(true);
    }
}

int ConnectionState() {
    if (!g_conn_known.load()) return 0;
    const int bits = g_conn_bits.load();
    if (bits & 1) return 1;
    if (bits & 2) return 2;
    return 3;
}

// One server's share of a room-list query: asks, collects, merges its
// rooms into the round tagged with the server's own address (Join
// needs to know which server a room lives on), then counts down.
void QueryOneRelay(sockaddr_in addr, std::string server, std::shared_ptr<RoomsRound> round) {
    std::vector<RoomInfo> found;
    const int sock = int(socket(AF_INET, SOCK_DGRAM, 0));
    if (sock >= 0) {
        timeval tv{0, 200 * 1000};
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        const uint32_t magic = kCtlList;
        sendto(sock, &magic, 4, 0, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1200);
        auto last_reply = std::chrono::steady_clock::time_point{};
        bool resent = false;
        uint8_t buf[1024];
        while (std::chrono::steady_clock::now() < deadline) {
            const ssize_t n = recv(sock, buf, sizeof(buf), 0);
            if (n < 0) {
                if (!resent && found.empty()) {  // one resend, UDP loses packets
                    sendto(sock, &magic, 4, 0, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
                    resent = true;
                }
                if (!found.empty() && std::chrono::steady_clock::now() - last_reply > std::chrono::milliseconds(300)) break;
                continue;
            }
            uint32_t m;
            std::memcpy(&m, buf, 4);
            if (n < 5 || m != kCtlListReply) continue;
            round->server_answered = true;  // an answer, however empty
            last_reply = std::chrono::steady_clock::now();
            size_t p = 5;
            for (int i = 0, count = buf[4]; i < count; i++) {
                if (p + 9 > size_t(n)) break;
                RoomInfo room;
                std::memcpy(room.code, buf + p, 8);
                room.code[8] = 0;
                const size_t nl = std::min<size_t>(buf[p + 8], 24);
                if (p + 9 + nl > size_t(n)) break;
                std::memcpy(room.name, buf + p + 9, nl);
                room.name[nl] = 0;
                std::snprintf(room.server, sizeof(room.server), "%s", server.c_str());
                p += 9 + nl;
                if (p + 2 <= size_t(n)) {  // relay trailer: kind + member count + mod hash
                    room.kind = buf[p];
                    room.members = buf[p + 1];
                    p += 2;
                    if (p + 4 <= size_t(n)) {
                        room.mod_hash = (uint32_t(buf[p]) << 24) | (uint32_t(buf[p + 1]) << 16) |
                                        (uint32_t(buf[p + 2]) << 8) | uint32_t(buf[p + 3]);
                        p += 4;
                    }
                }
                bool dup = false;
                for (const RoomInfo& r : found) dup = dup || std::strcmp(r.code, room.code) == 0;
                if (!dup) found.push_back(room);
            }
        }
        close(sock);
    }
    {
        std::lock_guard<std::mutex> lock(round->mu);
        for (const RoomInfo& room : found) {
            // a room heard on the Wi-Fi and listed by a server is
            // the same room; the server entry wins - it works from
            // anywhere, the LAN one only from this network
            round->rooms.erase(std::remove_if(round->rooms.begin(), round->rooms.end(),
                                              [&](const RoomInfo& r) {
                                                  return std::strcmp(r.code, room.code) == 0 &&
                                                         std::strncmp(r.server, "lan:", 4) == 0;
                                              }),
                               round->rooms.end());
            bool dup = false;
            for (const RoomInfo& r : round->rooms)
                dup = dup || (std::strcmp(r.code, room.code) == 0 && std::strcmp(r.server, room.server) == 0);
            if (!dup) round->rooms.push_back(room);
        }
    }
    LOGI("netplay: room list via %s found %zu public room(s)", server.c_str(), found.size());
    FinishRound(round);
}

// Rooms hosted on this Wi-Fi (section 239) announce themselves
// once a second on the LAN port; a query just listens for a window
// and merges what it hears, tagged with a "lan:" server so Join
// knows to go direct instead of through a server.
void QueryLanRooms(std::shared_ptr<RoomsRound> round) {
    std::vector<RoomInfo> found;
    const int sock = int(socket(AF_INET, SOCK_DGRAM, 0));
    if (sock >= 0) {
        int yes = 1;
        setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        sockaddr_in any{};
        any.sin_family = AF_INET;
        any.sin_addr.s_addr = INADDR_ANY;
        any.sin_port = htons(linknet::kLanPort);
        if (bind(sock, reinterpret_cast<const sockaddr*>(&any), sizeof(any)) == 0) {
            timeval tv{0, 200 * 1000};
            setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(1200);
            uint8_t buf[256];
            while (std::chrono::steady_clock::now() < deadline) {
                sockaddr_in from{};
                socklen_t fl = sizeof(from);
                const ssize_t n = recvfrom(sock, buf, sizeof(buf), 0,
                                           reinterpret_cast<sockaddr*>(&from), &fl);
                if (n < 19 || std::memcmp(buf, "T4LB", 4) != 0) continue;
                round->lan_answered = true;  // a room on this Wi-Fi answered
                RoomInfo room;
                std::memcpy(room.code, buf + 4, 8);
                room.code[8] = 0;
                room.kind = buf[12];
                room.members = buf[13];
                room.mod_hash = (uint32_t(buf[14]) << 24) | (uint32_t(buf[15]) << 16) |
                                (uint32_t(buf[16]) << 8) | uint32_t(buf[17]);
                const size_t nl = std::min<size_t>(buf[18], 24);
                if (19 + nl > size_t(n)) continue;
                std::memcpy(room.name, buf + 19, nl);
                room.name[nl] = 0;
                std::snprintf(room.server, sizeof(room.server), "lan:%s",
                              inet_ntoa(from.sin_addr));
                bool dup = false;
                for (const RoomInfo& r : found) dup = dup || std::strcmp(r.code, room.code) == 0;
                if (!dup) found.push_back(room);
            }
        }
        close(sock);
    }
    {
        std::lock_guard<std::mutex> lock(round->mu);
        for (const RoomInfo& room : found) {
            bool dup = false;
            for (const RoomInfo& r : round->rooms) dup = dup || std::strcmp(r.code, room.code) == 0;
            if (!dup) round->rooms.push_back(room);
        }
    }
    if (!found.empty())
        LOGI("netplay: room list via this Wi-Fi found %zu room(s)", found.size());
    FinishRound(round);
}

void QueryRooms(const char* server_list) {
    if (!server_list) return;
    // ';'-separated addresses - the player's own first, then the baked
    // community servers. Every target is asked in parallel; a dead one
    // simply never answers, and the merged list is the union.
    std::vector<std::pair<std::string, sockaddr_in>> targets;
    for (const char* p = server_list;;) {
        const char* sep = std::strchr(p, ';');
        std::string one(p, sep ? size_t(sep - p) : std::strlen(p));
        const size_t b = one.find_first_not_of(" "), e = one.find_last_not_of(" ");
        one = b == std::string::npos ? "" : one.substr(b, e - b + 1);
        sockaddr_in addr{};
        if (!one.empty() && ParseServer(one.c_str(), &addr)) {
            bool dup = false;
            for (const auto& t : targets) dup = dup || t.first == one;
            if (!dup) targets.emplace_back(one, addr);
        }
        if (!sep) break;
        p = sep + 1;
    }
    if (g_rooms_querying.exchange(true)) return;
    // every server in parallel, plus the Wi-Fi itself: rooms hosted
    // on this network show up in the same list with no setup at all.
    // The round collects on the side; the visible list is replaced
    // only when the round completes (section 250).
    auto round = std::make_shared<RoomsRound>();
    round->pending.store(int(targets.size()) + 1);
    for (const auto& t : targets)
        std::thread([t, round] { QueryOneRelay(t.second, t.first, round); }).detach();
    std::thread([round] { QueryLanRooms(round); }).detach();
}

bool RoomsQuerying() { return g_rooms_querying.load(); }

std::vector<RoomInfo> Rooms() {
    std::vector<RoomInfo> out;
    {
        std::lock_guard<std::mutex> lock(g_rooms_mu);
        out = g_rooms;
    }
    // A room this phone hosts is not a room it can join. Offering
    // it once let a host tap his own row and restart himself as a
    // guest of his own room, killing the session he was serving
    // (section 250). The host reads his room's state from the
    // status line, not from the list.
    const bool link_host = linknet::IsHost();
    const std::string link_code = link_host ? linknet::RoomCode() : "";
    const bool host_2p = GetRole() == Role::Host && g_code[0] != 0;
    if (link_host || host_2p) {
        out.erase(std::remove_if(out.begin(), out.end(),
                                 [&](const RoomInfo& r) {
                                     return (link_host && link_code == r.code) ||
                                            (host_2p && std::strcmp(r.code, g_code) == 0);
                                 }),
                  out.end());
    }
    // the LAN transport choice (section 380) scopes the list to
    // this Wi-Fi's rooms; server mode keeps the merged list as-is.
    // JoinListedRoom reads through this same function, so the row
    // a player picks is the row he joins in either mode.
    if (LanMode()) {
        out.erase(std::remove_if(out.begin(), out.end(),
                                 [](const RoomInfo& r) {
                                     return std::strncmp(r.server, "lan:", 4) != 0;
                                 }),
                  out.end());
    }
    return out;
}

// ---- the in-game room screens' host side (section 140) ----

bool LanMode() { return app::Get().online_lan; }

void SetLanMode(bool lan) { app::Get().online_lan = lan; }

std::string PrimaryRelay() {
    const std::string& saved = app::Get().relay_addr;
    return saved.empty() ? std::string(kDefaultRelayAddrs) : saved;
}

std::string ServerList() {
    // the player's saved address first, then the baked community
    // servers, duplicates out - the composition the panel used to
    // build, now shared by hosting, joining and the room list
    std::vector<std::string> out;
    auto add = [&out](const char* s) {
        if (!s) return;
        const std::string all(s);
        for (size_t at = 0;;) {
            const size_t semi = all.find(';', at);
            std::string one =
                all.substr(at, semi == std::string::npos ? semi : semi - at);
            const size_t b = one.find_first_not_of(" \t"), e = one.find_last_not_of(" \t");
            one = b == std::string::npos ? "" : one.substr(b, e - b + 1);
            if (!one.empty() &&
                std::find(out.begin(), out.end(), one) == out.end())
                out.push_back(one);
            if (semi == std::string::npos) break;
            at = semi + 1;
        }
    };
    add(app::Get().relay_addr.c_str());
    add(kDefaultRelayAddrs);
    add(kDefaultRelayAddrs2);
    std::string list;
    for (const std::string& s : out) {
        if (!list.empty()) list += ";";
        list += s;
    }
    return list;
}

std::string RelayQueryList() { return ServerList(); }

namespace {
uint32_t g_joined_room_hash = 0;  // the listed room last joined, its mod set
}  // namespace

bool JoinListedRoom(int index) {
    const std::vector<RoomInfo> rooms = Rooms();
    if (index < 0 || index >= int(rooms.size())) return false;
    const RoomInfo& r = rooms[size_t(index)];
    g_joined_room_hash = r.mod_hash;
    // Joining the room this phone is already in must not restart
    // anything (section 250): a link restart closes the socket,
    // and the server hands the re-register a fresh slot while the
    // old one lingers as a ghost member - a few extra presses
    // filled a room with copies of the same phones until the real
    // join was refused as "full".
    if (r.kind == 1 && linknet::Active() && !linknet::Rejected() &&
        std::strcmp(linknet::RoomCode(), r.code) == 0)
        return true;
    if (r.kind == 0 && GetRole() != Role::None &&
        std::strcmp(g_code, r.code) == 0)
        return true;
    if (std::strncmp(r.server, "lan:", 4) == 0) {
        // a room on this Wi-Fi: go direct, and leave the saved
        // server address alone - "lan:..." is not a server
        const char* ip = r.server + 4;
        if (r.kind == 1) return linknet::JoinRoomLan(ip, r.code);
        return StartJoinLan(ip, r.code);
    }
    app::Get().relay_addr = r.server;  // the panel saved this too; it persists on the next app::Save
    if (r.kind == 1) return linknet::JoinRoom(r.server, r.code);
    return StartJoinRelay(r.server, r.code);
}

uint32_t JoinedRoomHash() { return g_joined_room_hash; }

void ClearJoinedRoom() { g_joined_room_hash = 0; }

int UiState() {
    switch (modshare::GetState()) {
        case modshare::State::Asking:
        case modshare::State::Downloading: return 8;
        case modshare::State::Done: return 9;
        case modshare::State::Failed: return 10;
        case modshare::State::Idle: break;
    }
    // a link room whose server slot has not landed yet is
    // still connecting (section 233): the status line must
    // not promise a Start that cannot fire yet
    if (linknet::Active()) {
        if (linknet::Slot() == 0) return 11;
        return linknet::Lan() ? 12 : 7;  // 12: the room runs on this Wi-Fi
    }
    if (Live()) return 4;
    if (BlockReason()[0]) return 5;
    if (RelayPaired()) return 3;
    if (Linked()) return g_lan2p.load() ? 12 : 3;
    if (GetRole() == Role::Host) return 1;
    if (GetRole() == Role::Guest) return 2;
    if (LastEnd()[0]) return 6;
    return 0;
}

void Stop() {
    if (g_sock >= 0 && g_have_peer && g_role.load() != Role::None) {
        Header h;
        h.type = Pkt::Bye;
        h.role = RoleByte();
        Send(&h, sizeof(h));
    }
    if (g_sock >= 0) close(g_sock);
    g_sock = -1;
    g_have_peer = false;
    g_lan2p.store(false);
    g_lan_guest_set = false;
    if (g_lan_sock >= 0) {
        close(g_lan_sock);
        g_lan_sock = -1;
    }
    g_relay.store(false);
    g_relay_paired.store(false);
    g_code[0] = '\0';
    g_peer_fp_seen = false;
    g_mismatch_logged = false;
    g_linked.store(false);
    g_armed.store(false);
    g_peer_armed.store(false);
    g_live.store(false);
    g_role.store(Role::None);
    std::lock_guard lock(g_lock);
    g_remote.clear();
    g_local_frames.clear();
    g_sent.clear();
    g_peer_sums.clear();
    g_own_sums.clear();
    g_latched_valid = false;
    g_frame = 0;
}

Role GetRole() { return g_role.load(); }
bool Linked() { return g_linked.load(); }
bool Live() { return g_live.load(); }
int Desyncs() { return g_desyncs.load(); }
int Resyncs() { return g_resync_count.load(); }

void SendModShare(const uint8_t* data, size_t len) {
    std::vector<uint8_t> p(sizeof(Header) + len);
    Header& h = *reinterpret_cast<Header*>(p.data());
    h.type = Pkt::ModShare;
    h.role = RoleByte();
    if (len) std::memcpy(p.data() + sizeof(Header), data, len);
    Send(p.data(), p.size());
}
const char* LastEnd() { return g_last_end.load(); }
bool RelayMode() { return g_relay.load(); }
bool RelayPaired() { return g_relay_paired.load(); }
const char* RelayCode() { return g_code; }
const char* BlockReason() { return DataMismatch() ? "game data differs" : ""; }

void Arm() {
    if (g_role.load() == Role::None) return;
    const bool was = g_armed.exchange(true);
    SendStart();
    if (!was) LOGI("netplay: armed - waiting for the other player to arm too");
}

void NoteLiveLocal(const WirePad& pad) {
    std::lock_guard lock(g_lock);
    g_live_local = pad;
}

bool ServeLatched(int port, WirePad* out) {
    if (!g_live.load() || (port != 0 && port != 1)) return false;
    std::lock_guard lock(g_lock);
    if (!g_latched_valid) return false;
    if (out) *out = g_latched[port];
    return true;
}

void QueueLocalInput(uint32_t frame, const WirePad& pad) {
    {
        std::lock_guard lock(g_lock);
        g_local_frames[frame] = pad;
        g_sent.emplace_back(frame, pad);
        while (g_sent.size() > size_t(kRedundancy)) g_sent.pop_front();
    }
    SendInputs();
}

bool FetchRemoteInput(uint32_t frame, WirePad* out) {
    std::lock_guard lock(g_lock);
    auto it = g_remote.find(frame);
    if (it == g_remote.end()) return false;
    if (out) *out = it->second;
    return true;
}

void Tick() {
    if (g_sock < 0) return;
    for (;;) {
        alignas(4) uint8_t buf[sizeof(InputPkt)];
        sockaddr_in from{};
        socklen_t flen = sizeof(from);
        ssize_t n = recvfrom(g_sock, buf, sizeof(buf), 0,
                             reinterpret_cast<sockaddr*>(&from), &flen);
        if (n <= 0) break;
        if (size_t(n) < sizeof(Header)) continue;
        if (g_relay.load()) {
            // in server mode the only legitimate sender is the server
            if (from.sin_addr.s_addr != g_server.sin_addr.s_addr ||
                from.sin_port != g_server.sin_port)
                continue;
            if (*reinterpret_cast<const uint32_t*>(buf) == kCtlPaired) {
                if (!g_relay_paired.exchange(true)) {
                    g_relay_next_keep = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                    LOGI("netplay: server paired - the other phone is in");
                }
                continue;
            }
            if (n >= 4 && std::memcmp(buf, "T4L2", 4) == 0) {
                // an answer to a RelayPump probe: the server is
                // alive, however quiet the room itself is
                g_relay_list_seen = std::chrono::steady_clock::now();
                g_relay_probes_unanswered = 0;
                continue;
            }
        }
        if (n >= 12 && std::memcmp(buf, "T4LJ", 4) == 0) {
            // a phone on this Wi-Fi picked our room (section 239):
            // its address is the only one the hello gate below lets in
            if (g_lan2p.load() && g_role.load() == Role::Host &&
                std::memcmp(buf + 4, g_code, 8) == 0) {
                g_lan_guest = from;
                g_lan_guest_set = true;
                LOGI("netplay: a phone on this Wi-Fi picked the room");
            }
            continue;
        }
        const Header& h = *reinterpret_cast<const Header*>(buf);
        if (h.magic != kMagic) continue;
        g_stat_recv++;
        if (!g_have_peer) {
            if (g_lan2p.load() && g_role.load() == Role::Host &&
                (!g_lan_guest_set ||
                 from.sin_addr.s_addr != g_lan_guest.sin_addr.s_addr ||
                 from.sin_port != g_lan_guest.sin_port))
                continue;  // only the phone that picked the room pairs
            g_peer = from;
            g_have_peer = true;
            LOGI("netplay: peer %s:%u", inet_ntoa(from.sin_addr), ntohs(from.sin_port));
        }
        switch (h.type) {
            case Pkt::Hello:
                if (!g_linked.exchange(true))
                    LOGI("netplay: linked with the other phone");
                if (g_role.load() == Role::Host) SendHello();  // answer so the guest links too
                break;
            case Pkt::Start:
                if (size_t(n) >= sizeof(StartPkt)) {
                    const StartPkt& p = *reinterpret_cast<const StartPkt*>(buf);
                    g_peer_fingerprint = p.fingerprint;
                    g_peer_fp_seen = true;
                }
                if (!g_peer_armed.exchange(true))
                    LOGI("netplay: the other player armed");
                break;
            case Pkt::Input: {
                if (size_t(n) < sizeof(Header) + 4) break;
                const InputPkt& p = *reinterpret_cast<const InputPkt*>(buf);
                const size_t count = (size_t(n) - sizeof(Header) - 4) / sizeof(WirePad);
                std::lock_guard lock(g_lock);
                for (size_t i = 0; i < count && i < size_t(kRedundancy); i++)
                    g_remote[p.first_frame + uint32_t(i)] = p.frames[i];
                break;
            }
            case Pkt::Checksum: {
                if (size_t(n) < sizeof(ChecksumPkt)) break;
                const ChecksumPkt& p = *reinterpret_cast<const ChecksumPkt*>(buf);
                std::lock_guard lock(g_lock);
                g_peer_sums[p.frame] = p.hash;
                CompareSum(p.frame);
                break;
            }
            case Pkt::Resync: {
                if (size_t(n) < sizeof(ResyncPkt)) break;
                if (g_role.load() != Role::Guest) break;  // only the guest takes corrections
                const ResyncPkt& p = *reinterpret_cast<const ResyncPkt*>(buf);
                std::lock_guard lock(g_lock);
                g_pending_resync.valid = true;
                std::memcpy(g_pending_resync.v, p.v, sizeof(p.v));
                g_pending_resync.count = int(p.count);
                LOGI("netplay: the host sent its score state (frame %u) - applying it", p.frame);
                break;
            }
            case Pkt::ModShare: {
                if (size_t(n) <= sizeof(Header)) break;
                modshare::OnPacket2P(buf + sizeof(Header), size_t(n) - sizeof(Header));
                break;
            }
            case Pkt::Bye:
                LOGI("netplay: the other phone left");
                if (g_live.load()) g_last_end.store("peer left");
                g_linked.store(false);
                g_peer_armed.store(false);
                g_live.store(false);
                break;
            default:
                break;
        }
    }
}

void FrameBoundary(X86Context& ctx) {
    // Mod share serves both transports, and its tick is what drains
    // the link room's share channel: in a link room the 2P role is
    // None, and the early return below used to freeze a guest's
    // download at its first request - the ask was logged, the host
    // never saw it, and no retry or timeout ever ran (section 299).
    if (g_role.load() != Role::None || linknet::Active()) modshare::Tick();
    if (g_role.load() == Role::None) return;
    Tick();
    RelayPump();
    // a pending correction from the host lands before this frame's play
    {
        PendingResync pr;
        {
            std::lock_guard lock(g_lock);
            pr = g_pending_resync;
            g_pending_resync.valid = false;
        }
        if (pr.valid && ApplyScoreState(ctx, pr.v, pr.count)) {
            g_resync_count.fetch_add(1);
            std::lock_guard lock(g_lock);
            g_suspect = 0;
            g_post_apply_watch = true;
            LOGI("netplay: score state corrected from the host");
        }
    }
    if (!g_live.load()) {
        if (g_armed.load() && g_peer_armed.load() && DataMismatch()) {
            // held at the barrier: lockstep over different game data
            // can only desync, so the session waits until both phones
            // run the same build with the same mods (section 126)
            if (!g_mismatch_logged) {
                g_mismatch_logged = true;
                LOGE("netplay: game data differs (mine %08X, theirs %08X) - session held",
                     Fingerprint(), g_peer_fingerprint);
            }
        } else if (g_armed.load() && g_peer_armed.load()) {
            {
                std::lock_guard lock(g_lock);
                g_remote.clear();
                g_local_frames.clear();
                g_sent.clear();
                g_latched_valid = false;
            }
            g_frame = 0;
            g_live.store(true);
            LOGI("netplay: session LIVE - %s, input delay %u frames",
                 g_role.load() == Role::Host ? "host is player 1" : "guest is player 2",
                 kInputDelay);
        } else if (g_armed.load() && (g_frame++ % 30 == 0)) {
            SendStart();  // re-offer until the other side arms too
            if (!g_linked.load()) SendHello();
        }
        return;
    }
    const uint32_t f = g_frame;
    // Stamp this phone's freshest real input for f + delay and send it.
    WirePad live_local;
    {
        std::lock_guard lock(g_lock);
        live_local = g_live_local;
    }
    QueueLocalInput(f + kInputDelay, live_local);
    // The pair for frame f: the first kInputDelay frames are neutral on
    // both sides by construction; afterwards each half is the input
    // stamped f - the local half from our own stamp book, the remote
    // half from the network (waiting for it if it is late).
    WirePad local_f{}, remote_f{};
    if (f >= kInputDelay) {
        {
            std::lock_guard lock(g_lock);
            auto it = g_local_frames.find(f);
            if (it != g_local_frames.end()) local_f = it->second;
        }
        // no guessed inputs, ever: WaitRemote either delivers the real
        // input or reports that the session ended while waiting
        if (!WaitRemote(f, &remote_f)) return;
    }
    {
        std::lock_guard lock(g_lock);
        if (g_role.load() == Role::Host) {
            g_latched[0] = local_f;
            g_latched[1] = remote_f;
        } else {
            g_latched[0] = remote_f;
            g_latched[1] = local_f;
        }
        g_latched_valid = true;
        // consumed stamps are history now
        const uint32_t keep_from = f >= 64 ? f - 64 : 0;
        g_local_frames.erase(g_local_frames.begin(), g_local_frames.lower_bound(keep_from));
        g_remote.erase(g_remote.begin(), g_remote.lower_bound(keep_from));
    }
    if (f > 0 && f % 60 == 0) {
        ChecksumPkt p;
        p.h.type = Pkt::Checksum;
        p.h.role = RoleByte();
        p.frame = f;
        const SumInfo info = StateChecksumInfo(ctx);
        p.hash = info.hash;
        Send(&p, sizeof(p));
        std::lock_guard lock(g_lock);
        g_own_sums[f] = info;
        CompareSum(f);
    }
    g_frame = f + 1;
}

}  // namespace netplay
