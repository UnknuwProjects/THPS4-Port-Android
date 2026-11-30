// portnet implementation (see portnet.h). One worker thread
// owns the socket; the game pump only touches the pose slots.
#include "portnet.h"

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstring>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#include "core/log.h"

namespace portnet {
namespace {

constexpr int kHostPort = 42426;
constexpr int kJoinPort = 42427;

std::atomic<bool> g_run{false};
std::atomic<bool> g_host{false};
std::thread g_thread;
int g_sock = -1;

std::atomic<bool> g_local_set{false};
float g_local_pos[3] = {0, 0, 0};
float g_local_facing = 0.0f;

std::atomic<bool> g_remote_set{false};
float g_remote_pos[3] = {0, 0, 0};
float g_remote_facing = 0.0f;
std::chrono::steady_clock::time_point g_remote_at{};
uint32_t g_rx = 0, g_tx = 0;
bool g_have_peer = false;
sockaddr_in g_peer{};

struct SnapPacket {
    char magic[4];  // "T4PS"
    uint32_t seq;
    float pos[3];
    float facing;
};

void Worker() {
    uint32_t seq = 0;
    auto last_send = std::chrono::steady_clock::now();
    auto last_hello = last_send;
    while (g_run.load()) {
        // Receive whatever is waiting (short poll).
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(g_sock, &rf);
        timeval tv{0, 10000};
        if (select(g_sock + 1, &rf, nullptr, nullptr, &tv) > 0) {
            uint8_t buf[256];
            sockaddr_in from{};
            socklen_t fl = sizeof(from);
            const ssize_t n = recvfrom(g_sock, buf, sizeof(buf), 0,
                                       reinterpret_cast<sockaddr*>(&from),
                                       &fl);
            if (n >= 4 && std::memcmp(buf, "T4PH", 4) == 0) {
                g_peer = from;
                g_have_peer = true;
            } else if (n == (ssize_t)sizeof(SnapPacket) &&
                       std::memcmp(buf, "T4PS", 4) == 0) {
                SnapPacket p;
                std::memcpy(&p, buf, sizeof(p));
                g_remote_pos[0] = p.pos[0];
                g_remote_pos[1] = p.pos[1];
                g_remote_pos[2] = p.pos[2];
                g_remote_facing = p.facing;
                g_remote_at = std::chrono::steady_clock::now();
                g_remote_set = true;
                g_peer = from;
                g_have_peer = true;
                g_rx++;
            }
        }
        const auto now = std::chrono::steady_clock::now();
        // The joiner announces itself by broadcast until the
        // host's snapshots identify the peer address.
        if (!g_host.load() && !g_have_peer &&
            now - last_hello >= std::chrono::milliseconds(500)) {
            last_hello = now;
            sockaddr_in b{};
            b.sin_family = AF_INET;
            b.sin_port = htons(kHostPort);
            b.sin_addr.s_addr = INADDR_BROADCAST;
            sendto(g_sock, "T4PH", 4, 0,
                   reinterpret_cast<sockaddr*>(&b), sizeof(b));
        }
        // Snapshots at 15 Hz once a peer is known (the host
        // learns it from HELLO, the joiner from any packet).
        if (g_have_peer && g_local_set.load() &&
            now - last_send >= std::chrono::milliseconds(66)) {
            last_send = now;
            SnapPacket p{};
            std::memcpy(p.magic, "T4PS", 4);
            p.seq = seq++;
            p.pos[0] = g_local_pos[0];
            p.pos[1] = g_local_pos[1];
            p.pos[2] = g_local_pos[2];
            p.facing = g_local_facing;
            if (sendto(g_sock, &p, sizeof(p), 0,
                       reinterpret_cast<sockaddr*>(&g_peer),
                       sizeof(g_peer)) == (ssize_t)sizeof(p))
                g_tx++;
        }
    }
}

bool Start(bool host) {
    if (g_run.load()) Stop();
    g_sock = int(socket(AF_INET, SOCK_DGRAM, 0));
    if (g_sock < 0) return false;
    const int yes = 1;
    setsockopt(g_sock, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));
    setsockopt(g_sock, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(host ? kHostPort : kJoinPort);
    a.sin_addr.s_addr = INADDR_ANY;
    if (bind(g_sock, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
        close(g_sock);
        g_sock = -1;
        return false;
    }
    g_host = host;
    g_have_peer = false;
    g_remote_set = false;
    g_rx = g_tx = 0;
    g_run = true;
    g_thread = std::thread(Worker);
    LOGI("portnet: %s on port %d", host ? "hosting" : "joining",
         host ? kHostPort : kJoinPort);
    return true;
}

}  // namespace

bool StartHost() { return Start(true); }
bool StartJoin() { return Start(false); }

void Stop() {
    if (!g_run.load()) return;
    g_run = false;
    if (g_thread.joinable()) g_thread.join();
    if (g_sock >= 0) close(g_sock);
    g_sock = -1;
    g_have_peer = false;
    g_remote_set = false;
    LOGI("portnet: stopped (tx %u rx %u)", g_tx, g_rx);
}

bool Active() { return g_run.load(); }

bool Linked() {
    if (!g_remote_set.load()) return false;
    const auto age = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - g_remote_at)
                         .count();
    return age < 1000;
}

void SetLocalPose(const float pos[3], float facing) {
    g_local_pos[0] = pos[0];
    g_local_pos[1] = pos[1];
    g_local_pos[2] = pos[2];
    g_local_facing = facing;
    g_local_set = true;
}

bool RemotePose(float pos[3], float& facing, int& age_ms) {
    if (!g_remote_set.load()) return false;
    pos[0] = g_remote_pos[0];
    pos[1] = g_remote_pos[1];
    pos[2] = g_remote_pos[2];
    facing = g_remote_facing;
    age_ms = int(std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now() - g_remote_at)
                     .count());
    return true;
}

const char* Status() {
    static char buf[96];
    if (!g_run.load()) return "portnet: off";
    std::snprintf(buf, sizeof(buf), "portnet: %s tx %u rx %u%s",
                  g_host.load() ? "host" : "join", g_tx, g_rx,
                  Linked() ? " linked" : "");
    return buf;
}

}  // namespace portnet
