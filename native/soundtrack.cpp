// The music import: the Xbox dashboard's custom soundtracks, fed from a
// folder the player controls. THPS4 carries the whole dashboard machinery
// (the Sound Options screen's Soundtrack choice, AddMusicTrack and
// friends): it reads E:\TDATA\FFFE0000\MUSIC\ST.DB - the soundtrack
// database documented on xboxdevwiki ("Soundtracks") - and plays the WMA
// files the database points at, MUSIC\<soundtrack %04x>\<song %08x>.WMA.
//
// So the import needs no game patch at all: at boot the port scans
// THPS4\Music in the shared folder (loose .wma files form one soundtrack,
// each subfolder is a soundtrack of its own, named after the folder),
// writes a fresh ST.DB into the emulated E: drive and copies the songs
// into the dashboard's layout beside it. In the game: Sound Options ->
// Soundtrack, and the imported albums play like dashboard rips did in
// 2002. Songs must be real WMA - the game's own decoder plays them, and
// it knows nothing else.
#include <SDL3/SDL.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "common/options.h"
#include "core/log.h"
#include "host.h"

namespace app {

namespace {

namespace fs = std::filesystem;

std::string g_summary = "Soundtrack: not scanned yet";  // replaced by the scan, in the boot language

fs::path StDbDir() {
    return fs::path(host::kShared) / "hdd" / "E" / "TDATA" / "FFFE0000" / "MUSIC";
}

std::string Lower(std::string s) {
    for (char& c : s) c = char(std::tolower((unsigned char)c));
    return s;
}

// a song's length from its ASF header: the File Properties object carries
// the play duration in 100-ns units and the preroll in milliseconds.
// Anything unparseable reports 0; the database tolerates it.
uint32_t WmaDurationMs(const fs::path& file) {
    std::ifstream f(file, std::ios::binary);
    if (!f) return 0;
    std::vector<uint8_t> buf(1 << 16);
    f.read((char*)buf.data(), (std::streamsize)buf.size());
    buf.resize(size_t(f.gcount()));
    static const uint8_t kHeader[16] = {0x30, 0x26, 0xB2, 0x75, 0x8E, 0x66, 0xCF, 0x11,
                                        0xA6, 0xD9, 0x00, 0xAA, 0x00, 0x62, 0xCE, 0x6C};
    // ASF object GUIDs sit on disk in text order (A1DCAB8C-47A9-CF11-...);
    // an earlier field-reversed spelling here never matched a real file,
    // so every duration read as 0 (found with a real ffmpeg WMA, sec. 72)
    static const uint8_t kFileProps[16] = {0xA1, 0xDC, 0xAB, 0x8C, 0x47, 0xA9, 0xCF, 0x11,
                                           0x8E, 0xE4, 0x00, 0xC0, 0x0C, 0x20, 0x53, 0x65};
    if (buf.size() < 30 || std::memcmp(buf.data(), kHeader, 16) != 0) return 0;
    auto u64 = [&](size_t off) {
        uint64_t v = 0;
        for (int i = 0; i < 8; i++) v |= uint64_t(buf[off + i]) << (8 * i);
        return v;
    };
    size_t pos = 30;  // the header object's own fields end here; objects follow
    while (pos + 24 <= buf.size()) {
        uint64_t size = u64(pos + 16);
        if (size < 24) break;
        if (std::memcmp(buf.data() + pos, kFileProps, 16) == 0 && pos + 24 + 64 <= buf.size()) {
            uint64_t play100ns = u64(pos + 24 + 40);
            uint64_t preroll = u64(pos + 24 + 56);
            uint64_t ms = play100ns / 10000;
            return uint32_t(ms > preroll ? ms - preroll : ms);
        }
        pos += size_t(size);
    }
    return 0;
}

// UTF-8 -> UTF-16 code units, capped; anything unconvertible becomes '?'
std::vector<uint16_t> Utf16(const std::string& s, size_t cap) {
    std::vector<uint16_t> out;
    for (size_t i = 0; i < s.size() && out.size() < cap;) {
        unsigned char c = (unsigned char)s[i];
        uint32_t cp = '?';
        size_t adv = 1;
        if (c < 0x80) {
            cp = c;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
            cp = ((c & 0x1F) << 6) | (s[i + 1] & 0x3F);
            adv = 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
            cp = ((c & 0x0F) << 12) | ((s[i + 1] & 0x3F) << 6) | (s[i + 2] & 0x3F);
            adv = 3;
        }
        out.push_back(uint16_t(cp > 0xFFFF ? '?' : cp));
        i += adv;
    }
    return out;
}

void Put32(std::vector<uint8_t>& b, size_t off, uint32_t v) {
    for (int i = 0; i < 4; i++) b[off + i] = uint8_t(v >> (8 * i));
}

void PutName(std::vector<uint8_t>& b, size_t off, const std::string& s, size_t cap_wchars) {
    auto u = Utf16(s, cap_wchars - 1);
    for (size_t i = 0; i < u.size(); i++) {
        b[off + 2 * i] = uint8_t(u[i]);
        b[off + 2 * i + 1] = uint8_t(u[i] >> 8);
    }
}

struct Song {
    std::string name;
    fs::path file;
    uint32_t ms = 0;
};
struct Album {
    std::string name;
    std::vector<Song> songs;
};

std::vector<std::string> SplitDisabled() {
    std::vector<std::string> out;
    const std::string& s = game::Opt().music_disabled;
    size_t pos = 0;
    while (pos <= s.size()) {
        size_t bar = s.find('|', pos);
        std::string item = s.substr(pos, bar == std::string::npos ? bar : bar - pos);
        if (!item.empty()) out.push_back(item);
        if (bar == std::string::npos) break;
        pos = bar + 1;
    }
    return out;
}

// one folder of songs: the launcher's switched-off tracks are skipped,
// and so is anything over the 64 MB per-file limit the Music menu states
std::vector<Song> ScanSongs(const fs::path& dir, const std::string& prefix,
                            const std::vector<std::string>& disabled) {
    std::vector<Song> out;
    std::error_code ec;
    std::vector<fs::path> files;
    for (auto& e : fs::directory_iterator(dir, ec))
        if (e.is_regular_file(ec) && Lower(e.path().extension().string()) == ".wma")
            files.push_back(e.path());
    std::sort(files.begin(), files.end());
    for (const fs::path& f : files) {
        if (out.size() >= 500) break;
        std::string rel = prefix + f.filename().string();
        if (std::find(disabled.begin(), disabled.end(), rel) != disabled.end()) {
            LOGI("soundtrack: %s is switched off in the launcher", rel.c_str());
            continue;
        }
        auto size = fs::file_size(f, ec);
        if (!ec && size > 64ull * 1024 * 1024) {
            LOGW("soundtrack: %s skipped - over the 64 MB per-file limit", rel.c_str());
            continue;
        }
        out.push_back({f.stem().string(), f, WmaDurationMs(f)});
    }
    return out;
}

}  // namespace


// a summary string in the player's language (0 EN, 1 ID, 2 ES, 3 PT-BR)
static const char* Lang4(const char* en, const char* id, const char* es, const char* pt) {
    switch (game::Opt().language) {
        case 1: return id;
        case 2: return es;
        case 3: return pt;
        default: return en;
    }
}

void PrepareSoundtrack() {
    std::error_code ec;
    const fs::path music = fs::path(host::kShared) / "Music";
    const fs::path root = StDbDir();
    const fs::path marker = root / ".thps4-import";

    std::vector<Album> albums;
    if (fs::is_directory(music, ec)) {
        std::vector<std::string> disabled = SplitDisabled();
        auto loose = ScanSongs(music, "", disabled);
        if (!loose.empty()) albums.push_back({"Custom Soundtrack", std::move(loose)});
        std::vector<fs::path> subs;
        for (auto& e : fs::directory_iterator(music, ec))
            if (e.is_directory(ec)) subs.push_back(e.path());
        std::sort(subs.begin(), subs.end());
        for (const fs::path& sub : subs) {
            if (albums.size() >= 100) break;
            auto songs = ScanSongs(sub, sub.filename().string() + "/", disabled);
            if (!songs.empty()) albums.push_back({sub.filename().string(), std::move(songs)});
        }
    }
    size_t total_songs = 0;
    for (const Album& a : albums) total_songs += a.songs.size();

    // retire a tree this importer generated earlier (the marker is ours);
    // a foreign tree is left alone and reported instead
    if (fs::exists(marker, ec)) {
        for (auto& e : fs::directory_iterator(root, ec))
            if (e.is_directory(ec)) fs::remove_all(e.path(), ec);
        fs::remove(root / "ST.DB", ec);
        fs::remove(marker, ec);
    } else if (fs::exists(root / "ST.DB", ec) && total_songs > 0) {
        g_summary = Lang4("Soundtrack: an existing ST.DB was left untouched", "Soundtrack: ST.DB yang ada dibiarkan apa adanya", "Soundtrack: un ST.DB existente quedó intacto", "Soundtrack: um ST.DB existente ficou intacto");
        LOGW("soundtrack: %s already has an ST.DB that is not this port's; leaving it alone",
             root.string().c_str());
        return;
    }
    if (total_songs == 0) {
        g_summary = Lang4("Soundtrack: no songs (put .wma files in the Music folder)", "Soundtrack: tidak ada lagu (taruh file .wma di folder Music)", "Soundtrack: sin canciones (pon archivos .wma en la carpeta Music)", "Soundtrack: sem músicas (coloque arquivos .wma na pasta Music)");
        LOGI("soundtrack: no .wma songs in %s", music.string().c_str());
        return;
    }

    fs::create_directories(root, ec);
    // ids: soundtracks and songs count up globally, groups of six songs
    uint32_t next_song = 0, next_group = 0;
    struct Placed {
        const Album* album;
        uint32_t id, first_group, groups;
        uint64_t time_ms = 0;
    };
    std::vector<Placed> placed;
    std::vector<uint8_t> groups_blob;  // the song-group structs, in id order
    char name_buf[32];
    for (size_t ai = 0; ai < albums.size(); ai++) {
        const Album& a = albums[ai];
        Placed p{&a, uint32_t(ai), next_group, uint32_t((a.songs.size() + 5) / 6), 0};
        std::snprintf(name_buf, sizeof name_buf, "%04x", unsigned(ai));
        const fs::path folder = root / name_buf;
        fs::create_directories(folder, ec);
        for (size_t gi = 0; gi < p.groups; gi++) {
            std::vector<uint8_t> g(512, 0);
            Put32(g, 0, 0x00031073);
            Put32(g, 4, uint32_t(ai));
            Put32(g, 8, next_group);
            for (size_t k = 0; k < 6; k++) {
                size_t si = gi * 6 + k;
                if (si >= a.songs.size()) break;
                const Song& s = a.songs[si];
                uint32_t song_id = next_song++;
                Put32(g, 16 + 4 * k, song_id);
                Put32(g, 40 + 4 * k, s.ms);
                PutName(g, 64 + 64 * k, s.name, 32);
                p.time_ms += s.ms;
                std::snprintf(name_buf, sizeof name_buf, "%08x.WMA", song_id);
                fs::copy_file(s.file, folder / name_buf, fs::copy_options::overwrite_existing, ec);
                if (ec) LOGW("soundtrack: cannot copy %s: %s", s.file.string().c_str(), ec.message().c_str());
            }
            groups_blob.insert(groups_blob.end(), g.begin(), g.end());
            next_group++;
        }
        placed.push_back(p);
    }

    // the database: header block, one block per soundtrack, then the groups
    std::vector<uint8_t> db(0xCA00, 0);
    Put32(db, 0, 1);
    Put32(db, 4, uint32_t(albums.size()));
    Put32(db, 8, uint32_t(albums.size()));  // nextSoundtrackId
    for (size_t ai = 0; ai < albums.size(); ai++) Put32(db, 12 + 4 * ai, uint32_t(ai));
    Put32(db, 412, next_song);  // nextSongId
    for (const Placed& p : placed) {
        size_t off = 0x200 + 0x200 * p.id;
        Put32(db, off + 0, 0x00021371);
        Put32(db, off + 4, p.id);
        Put32(db, off + 8, uint32_t(p.album->songs.size()));
        for (uint32_t gi = 0; gi < p.groups; gi++) Put32(db, off + 12 + 4 * gi, p.first_group + gi);
        Put32(db, off + 348, uint32_t(p.time_ms));
        PutName(db, off + 352, p.album->name, 48);
    }
    db.insert(db.end(), groups_blob.begin(), groups_blob.end());
    const fs::path tmp = root / "ST.DB.tmp";
    {
        std::ofstream f(tmp, std::ios::binary);
        f.write((const char*)db.data(), (std::streamsize)db.size());
    }
    fs::rename(tmp, root / "ST.DB", ec);
    if (ec) {  // shared storage can refuse a rename; write it in place instead
        std::ofstream f(root / "ST.DB", std::ios::binary);
        f.write((const char*)db.data(), (std::streamsize)db.size());
        fs::remove(tmp, ec);
    }
    { std::ofstream f(marker); f << "generated by the THPS4 port's music import\n"; }

    g_summary = "Soundtrack: " + std::to_string(total_songs) + Lang4(" songs in ", " lagu dalam ", " canciones en ", " músicas em ") +
                std::to_string(albums.size()) + Lang4(" album(s) imported", " album terimpor", " álbum(es) importados", " álbum(ns) importados");
    LOGI("soundtrack: %s (from %s)", g_summary.c_str(), music.string().c_str());
    for (const Placed& p : placed)
        LOGI("soundtrack: album '%s': %zu songs", p.album->name.c_str(), p.album->songs.size());
}

std::string SoundtrackSummary() { return g_summary; }

}  // namespace app
