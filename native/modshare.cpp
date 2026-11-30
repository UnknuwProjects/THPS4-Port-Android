// Mod share: pulling a room host's mod packs over the room's own
// channel (see modshare.h). One transfer at a time; the host serves,
// the guest pulls file by file with a small windowed protocol - the
// channels are UDP through a server, so chunks are acked and resent
// rather than trusted.
#include "modshare.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <vector>

#include "app/app.h"
#include "app/linknet.h"
#include "common/options.h"
#include "core/log.h"
#include "host.h"
#include "netplay.h"

namespace modshare {
namespace {

namespace fs = std::filesystem;

constexpr uint8_t kReq = 1, kManifest = 2, kPackReq = 3, kFileHdr = 4, kChunk = 5,
                  kAck = 6, kFileEnd = 7, kPackEnd = 8, kAbort = 10, kClientDone = 11;
constexpr size_t kChunkPayload = 1000;
constexpr uint32_t kWindow = 24;
constexpr uint64_t kMaxFile = 16ull * 1024 * 1024;
constexpr uint64_t kMaxPack = 32ull * 1024 * 1024;

void PutU16(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(uint8_t(x >> 8));
    v.push_back(uint8_t(x));
}
void PutU32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(uint8_t(x >> 24));
    v.push_back(uint8_t(x >> 16));
    v.push_back(uint8_t(x >> 8));
    v.push_back(uint8_t(x));
}
void PutU64(std::vector<uint8_t>& v, uint64_t x) {
    PutU32(v, uint32_t(x >> 32));
    PutU32(v, uint32_t(x));
}
uint32_t GetU32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
uint64_t GetU64(const uint8_t* p) { return (uint64_t(GetU32(p)) << 32) | GetU32(p + 4); }

uint32_t Crc32(const uint8_t* data, size_t len) {
    static uint32_t table[256];
    static std::once_flag once;
    std::call_once(once, [] {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
    });
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}
void FnvStr(uint32_t& h, const std::string& s) {
    for (uint8_t c : s) {
        h ^= c;
        h *= 16777619u;
    }
    h ^= 0xFF;
    h *= 16777619u;
}

bool ReadFile(const fs::path& path, std::vector<uint8_t>& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), {});
    return true;
}

std::string Lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return s;
}

// ---- pack contents -------------------------------------------------

struct FileEntry {
    std::string rel;  // pack-relative, '/' separators
    uint64_t size = 0;
};
struct PackInfo {
    std::string name;
    std::string dir;
    std::vector<FileEntry> files;
    uint64_t total = 0;
    uint32_t crc = 0;
    bool too_large = false;
};

// What a pack may share: the game's data tree, the two pack metadata
// files, and texture replacements. qb.prx is never shared - the mod
// loader refuses it on the receiving side too.
std::vector<FileEntry> ShareableFiles(const fs::path& root) {
    std::vector<FileEntry> out;
    std::error_code ec;
    fs::recursive_directory_iterator it(root, ec), end;
    for (; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        auto size = fs::file_size(it->path(), ec);
        if (ec || size == 0) continue;
        std::string rel = it->path().lexically_relative(root).generic_string();
        std::string low = Lower(rel);
        if (low == "data/pre/qb.prx") continue;
        if (low.rfind("data/", 0) == 0 || low.rfind("textures/", 0) == 0 || low == "skater.ini" ||
            low == "mod.ini")
            out.push_back({rel, size});
    }
    std::sort(out.begin(), out.end(), [](const FileEntry& a, const FileEntry& b) { return a.rel < b.rel; });
    return out;
}

PackInfo DescribePack(const std::string& name, const std::string& dir) {
    PackInfo p;
    p.name = name;
    p.dir = dir;
    p.files = ShareableFiles(fs::path(dir));
    uint32_t h = 2166136261u;
    FnvStr(h, name);
    for (const FileEntry& f : p.files) {
        p.total += f.size;
        FnvStr(h, f.rel);
        h ^= uint32_t(f.size) ^ (uint32_t(f.size >> 32) << 1);
        h *= 16777619u;
        if (f.size > kMaxFile) {
            p.too_large = true;
            continue;  // content never moves, so it stays out of the CRC
        }
        std::vector<uint8_t> bytes;
        if (ReadFile(fs::path(dir) / f.rel, bytes)) {
            uint32_t c = Crc32(bytes.data(), bytes.size());
            h ^= c;
            h *= 16777619u;
        }
    }
    if (p.total > kMaxPack) p.too_large = true;
    p.crc = h;
    return p;
}

std::vector<PackInfo> LocalPacks() {
    std::vector<PackInfo> out;
    for (const auto& [key, dir] : app::ModPackDirs()) out.push_back(DescribePack(key, dir));
    return out;
}

// ---- state -----------------------------------------------------------

enum class Chan : uint8_t { None, P2P, Link };

std::mutex g_mu;
State g_state = State::Idle;
Chan g_chan = Chan::None;
uint8_t g_link_peer = 1;
int g_fail = 0;
bool g_activated = false;
int g_skipped_large = 0;
std::string g_current_pack;
uint64_t g_base_bytes = 0;  // wanted packs already fully written
uint64_t g_pack_bytes = 0;  // files of the current pack already written
uint64_t g_total_bytes = 0;
std::chrono::steady_clock::time_point g_last_activity{};
std::chrono::steady_clock::time_point g_last_req{};
int g_req_tries = 0;

// client
struct RemotePack {
    std::string name;
    uint64_t size = 0;
    uint32_t crc = 0;
    bool too_large = false;
};
std::vector<RemotePack> g_manifest;
std::string g_remote_order;
bool g_manifest_done = false;
std::vector<RemotePack> g_wanted;
size_t g_wanted_idx = 0;
int g_pack_retries = 0;
bool g_receiving = false;
std::string g_rx_rel;
std::vector<uint8_t> g_rx_buf;
uint32_t g_rx_next = 0;
uint32_t g_rx_crc = 0;
uint64_t g_rx_size = 0;
int g_rx_file = -1;        // file index within the pack, from the header
int g_done_file = -1;      // last completed file, for acking late resends
uint32_t g_done_chunks = 0;

// server
bool g_serving = false;
std::vector<PackInfo> g_serve_packs;
int g_serve_pack = -1;
size_t g_serve_file = 0;
std::vector<uint8_t> g_serve_data;
uint32_t g_serve_sent = 0, g_serve_acked = 0;
std::chrono::steady_clock::time_point g_serve_last_send{};

void SendRaw(const uint8_t* data, size_t len) {
    if (g_chan == Chan::P2P)
        netplay::SendModShare(data, len);
    else if (g_chan == Chan::Link)
        linknet::SendShare(data, len, g_link_peer);
}
void SendMsg(const std::vector<uint8_t>& v) { SendRaw(v.data(), v.size()); }
std::vector<uint8_t> Msg(uint8_t kind) { return {'T', '4', 'M', 'S', kind}; }

void Fail(int code) {
    LOGW("modshare: failed (%d)", code);
    g_state = State::Failed;
    g_fail = code;
    g_receiving = false;
    g_serving = false;
}

bool ValidPackName(const std::string& name) {
    if (name.empty() || name.size() > 64 || name == "." || name == "..") return false;
    for (char c : name)
        if (c == '/' || c == '\\' || c == ':') return false;
    return true;
}

// A received path must stay inside the pack and inside the shareable set.
bool ValidRelPath(const std::string& rel) {
    if (rel.empty() || rel.size() > 240 || rel.front() == '/') return false;
    size_t pos = 0;
    while (pos <= rel.size()) {
        size_t slash = rel.find('/', pos);
        std::string part = rel.substr(pos, slash == std::string::npos ? slash : slash - pos);
        if (part.empty() || part == "." || part == "..") return false;
        for (char c : part)
            if (c == '\\' || c == ':') return false;
        if (slash == std::string::npos) break;
        pos = slash + 1;
    }
    std::string low = Lower(rel);
    return low.rfind("data/", 0) == 0 || low.rfind("textures/", 0) == 0 || low == "skater.ini" ||
           low == "mod.ini";
}

bool WriteReceived(const std::string& pack, const std::string& rel, const std::vector<uint8_t>& bytes) {
    std::string root = app::ModsRoot();
    if (root.empty() || !ValidPackName(pack) || !ValidRelPath(rel)) return false;
    fs::path file = fs::path(root) / pack / rel;
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    if (ec) return false;
    std::ofstream f(file, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    return f.good();
}

// ---- client ----------------------------------------------------------

void RequestPack(const RemotePack& p) {
    g_current_pack = p.name;
    g_pack_bytes = 0;
    g_receiving = false;
    g_done_file = -1;
    g_done_chunks = 0;
    auto v = Msg(kPackReq);
    v.push_back(uint8_t(p.name.size()));
    v.insert(v.end(), p.name.begin(), p.name.end());
    SendMsg(v);
    g_last_activity = std::chrono::steady_clock::now();
    LOGI("modshare: asking for pack %s", p.name.c_str());
}

void FinishClient() {
    // adopt the host's set: its order, and every local pack it does not
    // have switched off - the next start then loads exactly its set
    game::Options& o = game::Opt();
    o.mods_order = g_remote_order;
    std::vector<std::string> disabled;
    for (const std::string& key : app::AllPackKeys()) {
        bool in_manifest = false;
        for (const RemotePack& p : g_manifest) in_manifest = in_manifest || p.name == key;
        if (!in_manifest) disabled.push_back(key);
    }
    std::string joined;
    for (size_t i = 0; i < disabled.size(); i++) {
        if (i) joined += '|';
        joined += disabled[i];
    }
    o.mods_disabled = joined;
    o.enable_mods = true;
    app::Save();
    g_activated = true;
    g_state = State::Done;
    SendMsg(Msg(kClientDone));
    LOGI("modshare: the host's mod set is now ours (order saved, %zu packs off)", disabled.size());
}

void Decide() {
    std::vector<PackInfo> local = LocalPacks();
    g_wanted.clear();
    g_skipped_large = 0;
    for (const RemotePack& rp : g_manifest) {
        if (rp.too_large || rp.size > kMaxPack) {
            g_skipped_large++;
            continue;
        }
        const PackInfo* mine = nullptr;
        for (const PackInfo& lp : local)
            if (lp.name == rp.name) mine = &lp;
        if (!mine || mine->crc != rp.crc) g_wanted.push_back(rp);
    }
    if (g_wanted.empty()) {
        // the packs already agree; whatever else differs is not mods
        g_state = State::Done;
        SendMsg(Msg(kClientDone));
        LOGI("modshare: our packs already match the host's");
        return;
    }
    g_total_bytes = 0;
    for (const RemotePack& rp : g_wanted) g_total_bytes += rp.size;
    g_base_bytes = 0;
    g_wanted_idx = 0;
    g_pack_retries = 0;
    g_state = State::Downloading;
    RequestPack(g_wanted[0]);
}

void OnManifest(const uint8_t* d, size_t n) {
    // 'T4MS' kind hash(4) order_len(2) order count entries... more(1)
    size_t p = 5;
    if (p + 4 > n) return;
    p += 4;  // the hash itself is the panel's business; packs decide here
    if (p + 2 > n) return;
    const size_t olen = (size_t(d[p]) << 8) | d[p + 1];
    p += 2;
    if (p + olen > n) return;
    if (olen) g_remote_order.assign(reinterpret_cast<const char*>(d + p), olen);
    p += olen;
    if (p >= n) return;
    const int count = d[p++];
    for (int i = 0; i < count; i++) {
        if (p >= n) return;
        const size_t nl = d[p++];
        if (p + nl + 13 > n) return;
        RemotePack rp;
        rp.name.assign(reinterpret_cast<const char*>(d + p), nl);
        p += nl;
        rp.size = GetU64(d + p);
        p += 8;
        rp.crc = GetU32(d + p);
        p += 4;
        rp.too_large = d[p++] != 0;
        bool seen = false;
        for (const RemotePack& q : g_manifest) seen = seen || q.name == rp.name;
        if (!seen && ValidPackName(rp.name)) g_manifest.push_back(rp);
    }
    if (p >= n) return;
    g_last_activity = std::chrono::steady_clock::now();
    if (d[p] == 0 && !g_manifest_done) {
        g_manifest_done = true;
        Decide();
    }
}

void OnFileHdr(const uint8_t* d, size_t n) {
    if (g_state != State::Downloading || g_receiving) return;
    size_t p = 5;
    if (p + 4 > n) return;
    const int file_idx = (int(d[p]) << 8) | d[p + 1];
    p += 2;
    const size_t plen = (size_t(d[p]) << 8) | d[p + 1];
    p += 2;
    if (p + plen + 12 > n) return;
    std::string rel(reinterpret_cast<const char*>(d + p), plen);
    p += plen;
    const uint64_t size = GetU64(d + p);
    p += 8;
    const uint32_t crc = GetU32(d + p);
    if (!ValidRelPath(rel) || size > kMaxFile) {
        SendMsg(Msg(kAbort));
        Fail(3);
        return;
    }
    g_rx_rel = rel;
    g_rx_size = size;
    g_rx_crc = crc;
    g_rx_file = file_idx;
    g_rx_buf.clear();
    g_rx_buf.reserve(size_t(size));
    g_rx_next = 0;
    g_receiving = true;
    g_last_activity = std::chrono::steady_clock::now();
}

void SendAck(int file_idx, uint32_t next) {
    auto v = Msg(kAck);
    PutU16(v, uint32_t(file_idx));
    PutU32(v, next);
    SendMsg(v);
}

void OnChunk(const uint8_t* d, size_t n) {
    if (n < 11) return;
    const int file_idx = (int(d[5]) << 8) | d[6];
    const uint32_t seq = GetU32(d + 7);
    if (!g_receiving) {
        // a resend of the file we just finished: ack it in full so the
        // host can move on even if its FileEnd or our last ack was lost
        if (file_idx == g_done_file) SendAck(file_idx, g_done_chunks);
        return;
    }
    if (file_idx != g_rx_file) return;
    if (seq == g_rx_next && g_rx_buf.size() + (n - 11) <= g_rx_size) {
        g_rx_buf.insert(g_rx_buf.end(), d + 11, d + n);
        g_rx_next++;
        g_last_activity = std::chrono::steady_clock::now();
    }
    SendAck(file_idx, g_rx_next);
}

void OnFileEnd() {
    if (!g_receiving) return;
    g_receiving = false;
    if (g_rx_buf.size() == g_rx_size && Crc32(g_rx_buf.data(), g_rx_buf.size()) == g_rx_crc &&
        WriteReceived(g_current_pack, g_rx_rel, g_rx_buf)) {
        g_pack_bytes += g_rx_size;
        g_done_file = g_rx_file;
        g_done_chunks = uint32_t((g_rx_size + kChunkPayload - 1) / kChunkPayload);
        g_rx_buf.clear();
        return;  // the host moves on to the next file on its own
    }
    LOGW("modshare: file %s failed its check - asking for the pack again", g_rx_rel.c_str());
    if (++g_pack_retries > 2) {
        Fail(3);
        return;
    }
    RequestPack(g_wanted[g_wanted_idx]);
}

void OnPackEnd(const uint8_t* d, size_t n) {
    if (g_state != State::Downloading || n < 6) return;
    const size_t nl = d[5];
    if (5 + 1 + nl > n) return;
    std::string name(reinterpret_cast<const char*>(d + 6), nl);
    if (name != g_current_pack) return;
    g_base_bytes += g_wanted[g_wanted_idx].size;
    g_pack_bytes = 0;
    g_wanted_idx++;
    g_pack_retries = 0;
    if (g_wanted_idx >= g_wanted.size()) {
        FinishClient();
        return;
    }
    RequestPack(g_wanted[g_wanted_idx]);
}

// ---- server ----------------------------------------------------------

void SendManifest() {
    const uint32_t hash = app::ModsSetHash();
    const std::string& order = game::Opt().mods_order;
    size_t idx = 0;
    bool first = true;
    do {
        auto v = Msg(kManifest);
        PutU32(v, hash);
        if (first) {
            v.push_back(uint8_t(order.size() >> 8));
            v.push_back(uint8_t(order.size()));
            v.insert(v.end(), order.begin(), order.end());
        } else {
            v.push_back(0);
            v.push_back(0);
        }
        size_t part_begin = idx;
        size_t part_count = 0;
        // count byte goes here; patch it after filling
        const size_t count_pos = v.size();
        v.push_back(0);
        while (idx < g_serve_packs.size() && part_count < 8) {
            const PackInfo& p = g_serve_packs[idx];
            v.push_back(uint8_t(p.name.size()));
            v.insert(v.end(), p.name.begin(), p.name.end());
            PutU64(v, p.total);
            PutU32(v, p.crc);
            v.push_back(p.too_large ? 1 : 0);
            idx++;
            part_count++;
        }
        v[count_pos] = uint8_t(part_count);
        v.push_back(idx < g_serve_packs.size() ? 1 : 0);  // more parts follow
        SendMsg(v);
        first = false;
        (void)part_begin;
    } while (idx < g_serve_packs.size());
}

uint32_t ServeChunksTotal() {
    return uint32_t((g_serve_data.size() + kChunkPayload - 1) / kChunkPayload);
}

void ServeFillWindow() {
    const uint32_t total = ServeChunksTotal();
    while (g_serve_sent < total && g_serve_sent - g_serve_acked < kWindow) {
        auto v = Msg(kChunk);
        PutU16(v, uint32_t(g_serve_file));
        PutU32(v, g_serve_sent);
        const size_t off = size_t(g_serve_sent) * kChunkPayload;
        const size_t len = std::min(kChunkPayload, g_serve_data.size() - off);
        v.insert(v.end(), g_serve_data.begin() + off, g_serve_data.begin() + off + len);
        SendMsg(v);
        g_serve_sent++;
    }
    g_serve_last_send = std::chrono::steady_clock::now();
}

void ServeNextFile() {
    const PackInfo& pack = g_serve_packs[size_t(g_serve_pack)];
    if (g_serve_file >= pack.files.size()) {
        auto v = Msg(kPackEnd);
        v.push_back(uint8_t(pack.name.size()));
        v.insert(v.end(), pack.name.begin(), pack.name.end());
        SendMsg(v);
        g_serve_pack = -1;
        g_serve_data.clear();
        return;
    }
    const FileEntry& f = pack.files[g_serve_file];
    if (!ReadFile(fs::path(pack.dir) / f.rel, g_serve_data)) {
        g_serve_file++;
        ServeNextFile();
        return;
    }
    auto v = Msg(kFileHdr);
    PutU16(v, uint32_t(g_serve_file));
    v.push_back(uint8_t(f.rel.size() >> 8));
    v.push_back(uint8_t(f.rel.size()));
    v.insert(v.end(), f.rel.begin(), f.rel.end());
    PutU64(v, g_serve_data.size());
    PutU32(v, Crc32(g_serve_data.data(), g_serve_data.size()));
    SendMsg(v);
    g_serve_sent = 0;
    g_serve_acked = 0;
    ServeFillWindow();
}

void OnReq(uint8_t link_src) {
    if (g_chan == Chan::Link) g_link_peer = link_src;
    g_serve_packs = LocalPacks();
    g_serving = true;
    g_serve_pack = -1;
    g_last_activity = std::chrono::steady_clock::now();
    SendManifest();
    LOGI("modshare: serving our manifest (%zu packs)", g_serve_packs.size());
}

void OnPackReq(const uint8_t* d, size_t n) {
    if (!g_serving || n < 6) return;
    const size_t nl = d[5];
    if (5 + 1 + nl > n) return;
    std::string name(reinterpret_cast<const char*>(d + 6), nl);
    for (size_t i = 0; i < g_serve_packs.size(); i++) {
        if (g_serve_packs[i].name == name) {
            g_serve_pack = int(i);
            g_serve_file = 0;
            g_last_activity = std::chrono::steady_clock::now();
            ServeNextFile();
            return;
        }
    }
    SendMsg(Msg(kAbort));  // a pack we do not have
}

void OnAck(const uint8_t* d, size_t n) {
    if (!g_serving || g_serve_pack < 0 || n < 11) return;
    const int file_idx = (int(d[5]) << 8) | d[6];
    if (file_idx != int(g_serve_file)) return;  // a stale ack for an older file
    const uint32_t next = GetU32(d + 7);
    if (next <= g_serve_acked) return;
    g_serve_acked = std::min(next, ServeChunksTotal());
    g_last_activity = std::chrono::steady_clock::now();
    if (g_serve_acked >= ServeChunksTotal()) {
        SendMsg(Msg(kFileEnd));
        g_serve_file++;
        ServeNextFile();
    } else {
        ServeFillWindow();
    }
}

// ---- entry points ------------------------------------------------------

void OnPacket(const uint8_t* d, size_t len, Chan chan, uint8_t link_src) {
    if (len < 5 || std::memcmp(d, "T4MS", 4) != 0) return;
    std::lock_guard lock(g_mu);
    const uint8_t kind = d[4];
    const bool client_active = g_state == State::Asking || g_state == State::Downloading;
    if (client_active && chan == g_chan) {
        switch (kind) {
            case kManifest: OnManifest(d, len); break;
            case kFileHdr: OnFileHdr(d, len); break;
            case kChunk: OnChunk(d, len); break;
            case kFileEnd: OnFileEnd(); break;
            case kPackEnd: OnPackEnd(d, len); break;
            case kAbort: Fail(4); break;
            default: break;
        }
        return;
    }
    // otherwise we may be the host of this room: serve, if that is our seat
    const bool seat = chan == Chan::P2P ? netplay::GetRole() == netplay::Role::Host
                                        : linknet::Slot() == 1;
    if (!seat) return;
    if (chan != g_chan && g_chan != Chan::None && g_serving) return;
    g_chan = chan;
    switch (kind) {
        case kReq: OnReq(link_src); break;
        case kPackReq: OnPackReq(d, len); break;
        case kAck: OnAck(d, len); break;
        case kClientDone: g_serving = false; break;
        case kAbort: g_serving = false; break;
        default: break;
    }
}

void StartClient(Chan chan) {
    std::lock_guard lock(g_mu);
    if (g_state == State::Asking || g_state == State::Downloading) return;
    g_chan = chan;
    if (chan == Chan::Link) g_link_peer = 1;
    g_state = State::Asking;
    g_fail = 0;
    g_activated = false;
    g_skipped_large = 0;
    g_manifest.clear();
    g_manifest_done = false;
    g_wanted.clear();
    g_receiving = false;
    g_current_pack.clear();
    g_base_bytes = 0;
    g_total_bytes = 0;
    g_req_tries = 0;
    g_last_activity = std::chrono::steady_clock::now();
    g_last_req = g_last_activity - std::chrono::seconds(2);
    LOGI("modshare: asking the host for its mod list");
}

}  // namespace

void StartClient2P() { StartClient(Chan::P2P); }
void StartClientLink() { StartClient(Chan::Link); }

void Cancel() {
    std::lock_guard lock(g_mu);
    if (g_state == State::Asking || g_state == State::Downloading) SendMsg(Msg(kAbort));
    if (g_serving) SendMsg(Msg(kAbort));
    g_state = State::Idle;
    g_receiving = false;
    g_serving = false;
}

State GetState() {
    std::lock_guard lock(g_mu);
    return g_state;
}
int ProgressPct() {
    std::lock_guard lock(g_mu);
    if (!g_total_bytes) return 0;
    const uint64_t done = g_base_bytes + g_pack_bytes + g_rx_buf.size();
    return int(std::min<uint64_t>(done * 100 / g_total_bytes, 100));
}
std::string CurrentPack() {
    std::lock_guard lock(g_mu);
    return g_current_pack;
}
int FailCode() {
    std::lock_guard lock(g_mu);
    return g_fail;
}
bool Activated() {
    std::lock_guard lock(g_mu);
    return g_activated;
}
int SkippedLarge() {
    std::lock_guard lock(g_mu);
    return g_skipped_large;
}

void OnPacket2P(const uint8_t* data, size_t len) { OnPacket(data, len, Chan::P2P, 0); }

void PollLink() {
    uint8_t src = 0;
    std::vector<uint8_t> payload;
    while (linknet::PollShare(src, payload)) OnPacket(payload.data(), payload.size(), Chan::Link, src);
}

void Tick() {
    PollLink();
    std::lock_guard lock(g_mu);
    const auto now = std::chrono::steady_clock::now();
    if (g_state == State::Asking) {
        if (now - g_last_req >= std::chrono::seconds(1)) {
            if (++g_req_tries > 10) {
                Fail(1);
                return;
            }
            g_last_req = now;
            SendMsg(Msg(kReq));
        }
    } else if (g_state == State::Downloading) {
        if (now - g_last_activity > std::chrono::seconds(15)) Fail(2);
    }
    if (g_serving && g_serve_pack >= 0) {
        if (now - g_last_activity > std::chrono::seconds(30)) {
            g_serving = false;
            g_serve_pack = -1;
        } else if (g_serve_acked < ServeChunksTotal() &&
                   now - g_serve_last_send > std::chrono::milliseconds(400)) {
            // go back to the first unacked chunk and offer the window again
            g_serve_sent = g_serve_acked;
            ServeFillWindow();
        }
    }
}

}  // namespace modshare
