// The game on Android: its files or a disc image (.iso) in the THPS4 folder on the phone's storage
// or on an SD card (all files access granted), or in the app's own assets folder. Modelled on the
// sister ports' game_files.cpp (MostWanted-Android). The xbe must be the one this build was
// recompiled from; its sha1 is checked before anything boots.
#include <SDL3/SDL.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <set>

#include "app/app.h"
#include "common/mymusic.h"
#include "common/options.h"
#include "common/qbkey.h"
#include "common/translation.h"
#include "core/log.h"
#include "host.h"
#include "image_symbols.h"
#include "kernel/crypto.h"
#include "kernel/disc.h"
#include "kernel/kernel.h"

extern const char kImageSha1[];  // the xbe recompiled into this library, written by CMake

namespace app {

namespace {

namespace fs = std::filesystem;

// the THPS4 folders on each SD card or USB stick Android has mounted, /storage/<volume id>/THPS4;
// all files access reads them as it does the phone's own storage
std::vector<fs::path> RemovableFolders() {
    std::vector<fs::path> out;
    std::error_code ec, dir_ec;
    for (auto& e : fs::directory_iterator("/storage", ec)) {
        std::string name = e.path().filename().string();
        if (name == "emulated" || name == "self" || !e.is_directory(dir_ec)) continue;
        out.push_back(e.path() / "THPS4");
    }
    if (ec) LOGW("game: /storage cannot be listed: %s", ec.message().c_str());
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<fs::path> AssetFolders() {
    std::vector<fs::path> out = {fs::path(host::kShared), fs::path(host::kShared) / "assets"};
    for (const fs::path& card : RemovableFolders()) {
        out.push_back(card);
        out.push_back(card / "assets");
    }
    out.push_back(ExeDir() / "assets");
    return out;
}

// the game's data folder beside the xbe, in any case: a copy off a FAT card may be lower case
bool HasGameData(const fs::path& dir) {
    std::error_code ec;
    for (auto& e : fs::directory_iterator(dir, ec)) {
        std::string name = e.path().filename().string();
        std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return char(std::toupper(c)); });
        if (name == "DATA" && e.is_directory(ec)) return true;
    }
    return false;
}

std::string Sha1(const std::vector<uint8_t>& data) {
    alignas(8) uint8_t ctx[128];
    uint8_t digest[20];
    crypto::ShaInit(ctx);
    crypto::ShaUpdate(ctx, data.data(), data.size());
    crypto::ShaFinal(ctx, digest);
    std::string hex;
    for (uint8_t b : digest) {
        hex += "0123456789abcdef"[b >> 4];
        hex += "0123456789abcdef"[b & 15];
    }
    return hex;
}

bool ReadHostFile(const fs::path& path, std::vector<uint8_t>& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), {});
    return true;
}

std::string Utf8(const wchar_t* w) {
    std::string s;
    for (; w && *w; w++) s += *w < 0x80 ? char(*w) : '?';
    return s;
}

// an image cut short (a copy that stopped, a bad download) still opens, its folders being near the
// start; the game then fails a read later and shows its dirty disc screen. Its files are checked
// against its size, for the log
void CheckImage(const kernel::Disc& disc, const fs::path& iso) {
    std::error_code ec;
    uint64_t size = fs::file_size(iso, ec);
    if (ec) {
        LOGE("game: %s: its size cannot be read: %s", iso.string().c_str(), ec.message().c_str());
        return;
    }
    uint64_t end = 0;
    size_t files = 0, past = 0;
    std::string first;
    std::vector<std::pair<const kernel::Disc::Entry*, std::string>> todo{{disc.Find(std::string_view()), ""}};
    while (!todo.empty()) {
        auto [dir, path] = todo.back();
        todo.pop_back();
        if (!dir) continue;
        for (const kernel::Disc::Entry& e : dir->children) {
            std::string name = path.empty() ? e.name : path + "\\" + e.name;
            if (e.dir) {
                todo.push_back({&e, name});
                continue;
            }
            files++;
            uint64_t file_end = e.offset + e.size;
            end = std::max(end, file_end);
            if (file_end > size && past++ == 0) first = name;
        }
    }
    LOGR("Game: image %llu bytes, %zu files up to byte %llu", (unsigned long long)size, files, (unsigned long long)end);
    if (past)
        LOGE("game: %s is cut short: %zu of its files end past its %llu bytes, %s the first; copy the image again",
             iso.string().c_str(), past, (unsigned long long)size, first.c_str());
}

// no game yet: the log says where it goes; this waits a moment before looking again, keeping
// SDL's events moving
void WaitForGame() {
    static bool logged = false;
    if (!logged) {
        std::string cards;
        for (const fs::path& card : RemovableFolders()) cards += ", " + card.string();
        LOGE("game: no game files in %s%s or %s, waiting for them", host::kShared, cards.c_str(),
             (ExeDir() / "assets").string().c_str());
        logged = true;
    }
    for (int i = 0; i < 10; i++) {
        SDL_Event e;
        while (SDL_PollEvent(&e))
            if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_TERMINATING) {
                logx::Flush();
                std::_Exit(0);
            }
        SDL_Delay(100);
    }
}

bool AskOtherRelease(const fs::path& name) {
    // the player's language, like every other text (section 146)
    static const char* kSuffix[4] = {
        " is a different release of the game than this build was made from, and will most "
        "likely crash.\n\nStart it anyway?",
        " adalah rilis game yang berbeda dari yang dipakai build ini, dan kemungkinan "
        "besar akan crash.\n\nTetap mulai?",
        " es una versión del juego distinta de la que usa esta build y lo más probable "
        "es que falle.\n\n¿Iniciarla de todos modos?",
        " é uma versão do jogo diferente da que este build usa, e o mais provável é "
        "que trave.\n\nIniciar mesmo assim?",
    };
    static const char* kNo[4] = {"No", "Tidak", "No", "Não"};
    static const char* kYes[4] = {"Yes", "Ya", "Sí", "Sim"};
    uint32_t lang = game::Opt().language;
    if (lang > 3) lang = 0;
    std::string text = name.filename().string() + kSuffix[lang];
    const SDL_MessageBoxButtonData buttons[] = {
        {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 0, kNo[lang]},
        {0, 1, kYes[lang]},
    };
    std::string title = Utf8(kGame.short_title);
    SDL_MessageBoxData box{SDL_MESSAGEBOX_WARNING, nullptr, title.c_str(), text.c_str(), 2, buttons, nullptr};
    int answer = 0;
    return SDL_ShowMessageBox(&box, &answer) && answer == 1;
}

// 1 found, 0 none there, -1 the player turned down another release
int Search(GameFiles& game) {
    // the first copy with this xbe wins, the extracted files before any image; another release is kept to offer
    GameFiles other;
    std::unique_ptr<kernel::Disc> other_disc;
    fs::path other_name;
    auto consider = [&](const fs::path& assets, const fs::path& name, std::vector<uint8_t> xbe,
                        std::unique_ptr<kernel::Disc> disc) {
        std::string sha = Sha1(xbe);
        bool match = sha == kImageSha1;
        LOGR("Game: %s in %s, sha1 %s%s", IMAGE_XBE, name.string().c_str(), sha.c_str(),
             match ? "" : ", another release");
        if (match) {
            game = {assets, std::move(xbe)};
            kernel::MountDisc(std::move(disc));
            return true;
        }
        if (other_name.empty()) {
            other = {assets, std::move(xbe)};
            other_disc = std::move(disc);
            other_name = name;
        }
        return false;
    };

    std::error_code ec;
    for (const fs::path& assets : AssetFolders()) {
        if (!fs::is_directory(assets, ec)) continue;
        std::vector<uint8_t> xbe;
        // the extracted files: the xbe with the game's data folder beside it. An xbe alone is not the game
        if (HasGameData(assets) && ReadHostFile(assets / IMAGE_XBE, xbe) &&
            consider(assets, assets, std::move(xbe), nullptr))
            return 1;
        std::vector<fs::path> isos;
        for (auto& e : fs::directory_iterator(assets, ec)) {
            std::string ext = e.path().extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return char(std::tolower(c)); });
            if (ext == ".iso" && e.is_regular_file(ec)) isos.push_back(e.path());
        }
        std::sort(isos.begin(), isos.end());
        for (const fs::path& iso : isos) {
            auto disc = std::make_unique<kernel::Disc>();
            std::string error;
            if (!disc->Open(iso, error)) {
                LOGW("game: %s: %s", iso.string().c_str(), error.c_str());
                continue;
            }
            if (!disc->Load(IMAGE_XBE, xbe)) {
                LOGW("game: %s has no %s", iso.string().c_str(), IMAGE_XBE);
                continue;
            }
            CheckImage(*disc, iso);
            if (consider(assets, iso, std::move(xbe), std::move(disc))) return 1;
        }
    }

    if (other_name.empty()) return 0;
    if (!AskOtherRelease(other_name)) return -1;
    game = std::move(other);
    kernel::MountDisc(std::move(other_disc));
    return 1;
}

}  // namespace

namespace {

// the found game's folder, kept so the panel's language switch can rebuild the
// translation without searching again
fs::path g_game_dir;

// one folder level down, any case (a copy off a FAT card may be lower case)
bool FindChild(const fs::path& dir, const char* name, fs::path& out) {
    std::error_code ec;
    for (auto& e : fs::directory_iterator(dir, ec)) {
        std::string n = e.path().filename().string();
        std::transform(n.begin(), n.end(), n.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        if (n == name) {
            out = e.path();
            return true;
        }
    }
    return false;
}

}  // namespace

// ---------------------------------------------------------------------------
// The mod loader (docs/MODS.md). A Mods folder beside the game mirrors the
// disc's layout; every file under data\ in it (or in a pack subfolder that
// holds a data folder) is registered as a memory substitute, so the game
// reads the mod's file instead of its own - replacement textures, decks,
// sounds, models, whole levels. Registered before PrepareTranslation, and
// data\pre\qb.prx is refused outright: that file belongs to the port's own
// in-memory patch (translation, Exit item, Port Settings screen).
// ---------------------------------------------------------------------------

std::string g_mods_summary = "Mods: not scanned yet";  // replaced by the scan, in the boot language
uint32_t g_mods_hash = 0;  // the loaded mod set's fingerprint (section 137), set by LoadMods
std::string g_mods_root;   // the Mods folder LoadMods scanned
std::vector<std::pair<std::string, std::string>> g_pack_dirs;  // enabled packs: (key, folder)

std::string ModKey(const fs::path& rel) {
    std::string key = rel.generic_string();
    for (char& c : key) c = char(std::toupper((unsigned char)c));
    std::replace(key.begin(), key.end(), '/', '\\');
    return key;
}

// the launcher's '|'-separated settings lists (pack order and switches)
std::vector<std::string> SplitList(const std::string& s) {
    std::vector<std::string> out;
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

bool PackDisabled(const std::string& key) {
    for (const std::string& d : SplitList(game::Opt().mods_disabled))
        if (d == key) return true;
    return false;
}

// fingerprint mixing (section 137): FNV-1a over labelled parts, and a
// plain CRC-32 for file contents
void FnvBytes(uint32_t& h, const void* data, size_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
}
void FnvStr(uint32_t& h, const std::string& s) {
    FnvBytes(h, s.data(), s.size());
    h ^= 0xFF;
    h *= 16777619u;
}
void FnvU32(uint32_t& h, uint32_t v) { FnvBytes(h, &v, sizeof(v)); }
void FnvU64(uint32_t& h, uint64_t v) { FnvBytes(h, &v, sizeof(v)); }
uint32_t ModsCrc32(const uint8_t* data, size_t len) {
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


// a summary string in the player's language (0 EN, 1 ID, 2 ES, 3 PT-BR)
static const char* Lang4(const char* en, const char* id, const char* es, const char* pt) {
    switch (game::Opt().language) {
        case 1: return id;
        case 2: return es;
        case 3: return pt;
        default: return en;
    }
}

void LoadMods() {
    if (!game::Opt().enable_mods) {
        g_mods_summary = Lang4("Mods: disabled in settings", "Mod: nonaktif di pengaturan", "Mods: desactivados en los ajustes", "Mods: desativados nos ajustes");
        uint32_t h = 2166136261u;
        FnvStr(h, "mods-off");
        g_mods_hash = h;
        LOGI("mods: disabled in settings");
        return;
    }
    if (g_game_dir.empty()) {
        g_mods_summary = Lang4("Mods: not scanned yet", "Mod: belum dipindai", "Mods: aún sin escanear", "Mods: ainda não verificados");
        return;
    }
    fs::path mods;
    if (!FindChild(g_game_dir, "mods", mods)) {
        g_mods_summary = Lang4("Mods: none (no Mods folder beside the game)", "Mod: tidak ada (tidak ada folder Mods di samping game)", "Mods: ninguno (no hay carpeta Mods junto al juego)", "Mods: nenhum (sem pasta Mods ao lado do jogo)");
        uint32_t h = 2166136261u;
        FnvStr(h, "no-mods");
        g_mods_hash = h;
        LOGI("mods: no Mods folder beside the game");
        return;
    }
    g_mods_root = mods.string();
    g_pack_dirs.clear();
    std::error_code ec;
    // the packs: the Mods folder itself ("<loose>") plus each subfolder
    // holding a data folder, a skater.ini or a mod.ini. The launcher's
    // order string names the priority (highest first); registration runs
    // lowest priority first because later registrations win. Packs the
    // launcher switched off are skipped; packs it has never seen keep
    // the old behaviour (name order, under the listed ones).
    std::vector<std::pair<fs::path, std::string>> found{{mods, {}}};
    std::vector<fs::path> packs;
    for (auto& e : fs::directory_iterator(mods, ec)) {
        if (!e.is_directory(ec)) continue;
        fs::path probe;
        if (FindChild(e.path(), "data", probe) || FindChild(e.path(), "skater.ini", probe) ||
            FindChild(e.path(), "mod.ini", probe) || FindChild(e.path(), "textures", probe))
            packs.push_back(e.path());
    }
    std::sort(packs.begin(), packs.end());
    for (const fs::path& p : packs) found.push_back({p, p.filename().string()});
    auto key_of = [](const std::string& display) {
        return display.empty() ? std::string("<loose>") : display;
    };
    std::vector<std::string> order = SplitList(game::Opt().mods_order);
    std::vector<std::pair<fs::path, std::string>> roots, listed;
    for (const auto& r : found) {
        if (PackDisabled(key_of(r.second))) {
            LOGI("mods: pack %s is switched off in the launcher", key_of(r.second).c_str());
            continue;
        }
        if (std::find(order.begin(), order.end(), key_of(r.second)) != order.end())
            listed.push_back(r);
        else
            roots.push_back(r);
    }
    std::sort(listed.begin(), listed.end(), [&](const auto& a, const auto& b) {
        return std::find(order.begin(), order.end(), key_of(a.second)) >
               std::find(order.begin(), order.end(), key_of(b.second));
    });
    roots.insert(roots.end(), listed.begin(), listed.end());
    for (const auto& r : roots)
        if (!r.second.empty()) g_pack_dirs.push_back({key_of(r.second), r.first.string()});

    size_t total = 0;
    int loaded = 0, skipped = 0;
    uint32_t mh = 2166136261u;
    FnvStr(mh, "modset-v1");
    for (const auto& [root, pack] : roots) {
        FnvStr(mh, key_of(pack));
        fs::recursive_directory_iterator it(root, ec), end;
        for (; !ec && it != end; it.increment(ec)) {
            if (!it->is_regular_file(ec)) continue;
            const fs::path file = it->path();
            fs::path rel = file.lexically_relative(root);
            std::string key = ModKey(rel);
            if (key.rfind("DATA\\", 0) != 0) continue;  // only the game's data tree is served
            auto size = fs::file_size(file, ec);
            if (ec || size == 0 || size > 96ull * 1024 * 1024 || total + size > 384ull * 1024 * 1024) {
                skipped++;
                LOGW("mods: skipped %s (%llu bytes)", file.string().c_str(), (unsigned long long)size);
                continue;
            }
            if (key == "DATA\\PRE\\QB.PRX") {
                skipped++;
                LOGI("mods: %s not loaded - qb.prx belongs to the port's own patch", file.string().c_str());
                continue;
            }
            std::vector<uint8_t> bytes;
            if (!ReadHostFile(file, bytes)) {
                skipped++;
                continue;
            }
            total += bytes.size();
            loaded++;
            FnvStr(mh, key);
            FnvU64(mh, bytes.size());
            FnvU32(mh, ModsCrc32(bytes.data(), bytes.size()));
            if (loaded <= 200)
                LOGI("mods: %s (%zu bytes)%s", key.c_str(), bytes.size(),
                     pack.empty() ? "" : (" [pack " + pack + "]").c_str());
            kernel::SetFileSubstitute(rel.generic_string(),
                                      std::make_shared<const std::vector<uint8_t>>(std::move(bytes)));
        }
    }
    // the fingerprint also covers what the substitute loop does not read:
    // skater.ini (character packs) by content, texture replacements by
    // path + size (they change looks, not the simulation)
    for (const auto& [root, pack] : roots) {
        fs::path ini;
        if (FindChild(root, "skater.ini", ini)) {
            std::vector<uint8_t> bytes;
            if (ReadHostFile(ini, bytes)) {
                FnvStr(mh, "skater.ini");
                FnvU32(mh, ModsCrc32(bytes.data(), bytes.size()));
            }
        }
        fs::path tex;
        if (FindChild(root, "textures", tex)) {
            std::error_code tec;
            fs::recursive_directory_iterator tit(tex, tec), tend;
            for (; !tec && tit != tend; tit.increment(tec)) {
                if (!tit->is_regular_file(tec)) continue;
                auto sz = fs::file_size(tit->path(), tec);
                if (tec) continue;
                FnvStr(mh, ModKey(tit->path().lexically_relative(root)));
                FnvU64(mh, sz);
            }
        }
    }
    g_mods_hash = mh ? mh : 1;
    g_mods_summary = std::string(Lang4("Mods: ", "Mod: ", "Mods: ", "Mods: ")) + std::to_string(loaded) + Lang4(" files loaded (", " file termuat (", " archivos cargados (", " arquivos carregados (") +
                     std::to_string(total / (1024 * 1024)) + " MB)" +
                     (roots.size() > 1 ? ", " + std::to_string(roots.size() - 1) + Lang4(" packs", " paket", " paquetes", " pacotes") : "") +
                     (skipped ? ", " + std::to_string(skipped) + Lang4(" skipped", " dilewati", " omitidos", " ignorados") : "");
    LOGI("mods: %s", g_mods_summary.c_str());
    // texture replacements follow the same priority: roots are in
    // registration order (lowest priority first), so walk them backwards;
    // each pack may carry its own Textures folder beside the loose one
    std::vector<std::string> tex_dirs;
    for (auto it = roots.rbegin(); it != roots.rend(); ++it) {
        fs::path tex;
        if (FindChild(it->first, "textures", tex)) tex_dirs.push_back(tex.string());
    }
    if (!tex_dirs.empty())
        app::SetTextureModDirs(tex_dirs, (fs::path(host::kShared) / "Textures" / "Dump").string());
}

std::string ModsSummary() { return g_mods_summary; }

uint32_t ModsSetHash() { return g_mods_hash; }

std::string ModsRoot() {
    if (!g_mods_root.empty()) return g_mods_root;
    if (g_game_dir.empty()) return "";
    fs::path m;
    if (FindChild(g_game_dir, "mods", m)) return m.string();
    return (g_game_dir / "Mods").string();
}

std::vector<std::pair<std::string, std::string>> ModPackDirs() { return g_pack_dirs; }

std::vector<std::string> AllPackKeys() {
    std::vector<std::string> out;
    if (g_mods_root.empty()) return out;
    std::error_code ec;
    for (auto& e : fs::directory_iterator(g_mods_root, ec)) {
        if (!e.is_directory(ec)) continue;
        fs::path probe;
        if (FindChild(e.path(), "data", probe) || FindChild(e.path(), "skater.ini", probe) ||
            FindChild(e.path(), "mod.ini", probe) || FindChild(e.path(), "textures", probe))
            out.push_back(e.path().filename().string());
    }
    std::sort(out.begin(), out.end());
    return out;
}

uint32_t BaseDataHash() {
    static std::once_flag once;
    static uint32_t hash = 0;
    std::call_once(once, [] {
        uint32_t h = 2166136261u;
        FnvStr(h, "basedata-v1");
        std::error_code ec;
        if (!g_game_dir.empty()) {
            std::vector<fs::path> isos;
            for (auto& e : fs::directory_iterator(g_game_dir, ec)) {
                std::string ext = e.path().extension().string();
                std::transform(ext.begin(), ext.end(), ext.begin(),
                               [](unsigned char c) { return char(std::tolower(c)); });
                if (ext == ".iso" && e.is_regular_file(ec)) isos.push_back(e.path());
            }
            std::sort(isos.begin(), isos.end());
            if (!isos.empty()) {
                const fs::path& iso = isos.front();
                auto size = fs::file_size(iso, ec);
                if (!ec) {
                    FnvU64(h, size);
                    std::ifstream f(iso, std::ios::binary);
                    if (f) {
                        std::vector<uint8_t> buf(64 * 1024);
                        const uint64_t offs[3] = {0, size / 2, size > buf.size() ? size - buf.size() : 0};
                        for (uint64_t off : offs) {
                            f.seekg(std::streamoff(off));
                            f.read(reinterpret_cast<char*>(buf.data()), std::streamsize(buf.size()));
                            FnvU32(h, ModsCrc32(buf.data(), size_t(f.gcount())));
                        }
                    }
                }
            } else {
                // extracted files: the listing is the identity (names + sizes)
                fs::recursive_directory_iterator it(g_game_dir, ec), end;
                size_t walked = 0;
                for (; !ec && it != end && walked < 100000; it.increment(ec), walked++) {
                    if (!it->is_regular_file(ec)) continue;
                    std::string rel = it->path().lexically_relative(g_game_dir).generic_string();
                    if (rel.rfind("Mods/", 0) == 0 || rel.rfind("mods/", 0) == 0) continue;
                    auto sz = fs::file_size(it->path(), ec);
                    if (ec) continue;
                    FnvStr(h, rel);
                    FnvU64(h, sz);
                }
            }
        }
        hash = h ? h : 1;
    });
    return hash;
}

namespace {

// the game's own qb.prx, before any patch: the extracted file when the game is
// a folder, the disc image's copy when it is an .iso
// ---------------------------------------------------------------------------
// Character packs: a skater.ini in the Mods folder (or in any of its
// subfolders) describes one custom skater - a clone of an existing pro
// with a new name and optional stat/stance overrides. Parsed here and
// applied inside the qb.prx patch (src/common/translation.cpp), because
// the profiles live in skater_profile.qb, which that patch owns.
// Format (docs/MODS.md): key = value lines; clone/id/display_name/
// first_name, the stance family as names, the stats as integers.
// ---------------------------------------------------------------------------

std::string TrimCopy(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    size_t b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

// a QB internal name: lower case, [a-z0-9_] only
std::string SlugName(const std::string& s) {
    std::string out;
    for (char ch : s) {
        unsigned char c = (unsigned char)ch;
        if (c >= 'A' && c <= 'Z') out += char(c - 'A' + 'a');
        else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_') out += char(c);
        else out += '_';
    }
    if (out.empty() || out[0] < 'a' || out[0] > 'z') out = "custom_" + out;
    return out;
}

std::string CleanText(const std::string& s) {
    std::string out;
    for (char ch : s) {
        unsigned char c = (unsigned char)ch;
        if (c >= 0x20 && c != 0x7F) out += ch;
    }
    if (out.size() > 48) out.resize(48);
    return out;
}

// a QB asset path from a skater.ini: quotes stripped, backslashes folded to
// the forward slashes the game's own strings use
std::string CleanPath(const std::string& s) {
    std::string t = TrimCopy(s);
    if (t.size() >= 2 && t.front() == '"' && t.back() == '"') t = t.substr(1, t.size() - 2);
    std::string out;
    for (char ch : t) {
        unsigned char c = (unsigned char)ch;
        if (c < 0x20 || c == 0x7F) continue;
        out += (ch == '\\') ? '/' : ch;
    }
    if (out.size() > 96) out.resize(96);
    return out;
}

bool ParseSkaterIni(const fs::path& file, const std::string& folder_name,
                    game::translation::CustomSkater& spec) {
    std::ifstream f(file);
    if (!f) return false;
    static const char* kNameKeys[] = {"stance", "pushstyle", "trickstyle", "default_appearance"};
    static const char* kIntKeys[] = {"air", "hangtime", "ollie", "speed", "spin", "switch",
                                     "flip_speed", "rail_balance", "lip_balance",
                                     "manual_balance", "age", "is_male", "points_available"};
    std::string line;
    while (std::getline(f, line)) {
        std::string t = TrimCopy(line);
        if (t.empty() || t[0] == '#' || t[0] == ';') continue;
        size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        std::string key = SlugName(TrimCopy(t.substr(0, eq)));
        std::string val = TrimCopy(t.substr(eq + 1));
        if (val.empty()) continue;
        if (key == "clone") spec.clone = SlugName(val);
        else if (key == "id") spec.id = SlugName(val);
        else if (key == "display_name") spec.display_name = CleanText(val);
        else if (key == "first_name") spec.first_name = CleanText(val);
        else if (key == "hometown") spec.str_fields.push_back({key, CleanText(val)});
        // character-pack isolation (section 78): the pack's own model and
        // texture asset strings; paths keep their case, slashes normalised
        // to the QB convention
        else if (key == "head_mesh") spec.head_mesh = CleanPath(val);
        else if (key == "shirt_name") spec.shirt_name = CleanText(val);
        else if (key == "shirt_mesh") spec.shirt_mesh = CleanPath(val);
        else if (key == "pants_name") spec.pants_name = CleanText(val);
        else if (key == "pants_mesh") spec.pants_mesh = CleanPath(val);
        else if (key == "body_name") spec.body_name = CleanText(val);
        else if (key == "body_mesh") spec.body_mesh = CleanPath(val);
        else if (key == "shoes_name") spec.shoes_name = CleanText(val);
        else if (key == "shoes_mesh") spec.shoes_mesh = CleanPath(val);
        else if (key == "head_texture") spec.head_texture = CleanPath(val);
        else if (key == "shirt_texture") spec.shirt_texture = CleanPath(val);
        else if (key == "pants_texture") spec.pants_texture = CleanPath(val);
        else if (key == "shoes_texture") spec.shoes_texture = CleanPath(val);
        else if (key == "board_name") spec.board_name = CleanText(val);
        else if (key == "board_mesh") spec.board_mesh = CleanPath(val);
        else if (key == "deck_name") spec.deck_name = CleanText(val);
        else if (key == "deck_frontend") spec.deck_frontend = CleanText(val);
        else if (key == "grip_texture") spec.grip_texture = CleanPath(val);
        else if (key == "deck_texture") spec.deck_texture = CleanPath(val);
        else if (std::find(std::begin(kNameKeys), std::end(kNameKeys), key) != std::end(kNameKeys))
            spec.name_fields.push_back({key, SlugName(val)});
        else if (std::find(std::begin(kIntKeys), std::end(kIntKeys), key) != std::end(kIntKeys)) {
            char* endp = nullptr;
            long v = std::strtol(val.c_str(), &endp, 10);
            if (endp != val.c_str()) spec.int_fields.push_back({key, int32_t(v)});
        }
    }
    if (spec.id.empty()) spec.id = SlugName(folder_name);
    if (spec.display_name.empty()) spec.display_name = spec.id;
    if (spec.first_name.empty()) spec.first_name = spec.display_name.substr(0, spec.display_name.find(' '));
    return true;
}

std::vector<game::translation::CustomSkater> ScanCustomSkaters() {
    std::vector<game::translation::CustomSkater> out;
    fs::path mods;
    if (g_game_dir.empty() || !FindChild(g_game_dir, "mods", mods)) return out;
    std::error_code ec;
    std::vector<fs::path> folders{mods};
    std::vector<fs::path> subs;
    for (auto& e : fs::directory_iterator(mods, ec))
        if (e.is_directory(ec)) subs.push_back(e.path());
    std::sort(subs.begin(), subs.end());
    folders.insert(folders.end(), subs.begin(), subs.end());
    for (const fs::path& folder : folders) {
        if (out.size() >= 8) break;
        std::string key = folder == mods ? "<loose>" : folder.filename().string();
        if (PackDisabled(key)) continue;
        fs::path ini;
        if (!FindChild(folder, "skater.ini", ini)) continue;
        game::translation::CustomSkater spec;
        if (ParseSkaterIni(ini, folder.filename().string(), spec)) {
            LOGI("mods: character pack '%s' (clone of %s) from %s", spec.display_name.c_str(),
                 spec.clone.c_str(), ini.string().c_str());
            out.push_back(std::move(spec));
        }
    }
    return out;
}

// Save-compatibility rescue (section 109). A save stores one profile record
// per roster skater, each headed by the profile's name checksum followed by
// the fixed bytes 10 F0 C8 02 19 02. When a record names a custom skater
// whose pack was removed, the roster no longer contains that profile and
// loading the save dereferences a null profile (section 108's crash, whose
// deeper site the script-query guards cannot reach). The scan below reads
// the saves under hdd/E/UDATA, recovers each record's display name from the
// record itself, and keeps only the names whose slug reproduces the record
// checksum exactly (QbKey) - those become rescue skaters: plain clones
// registered by BuildPatchedPrx so the save's records resolve again. Stock
// profiles and active packs collide with the roster first and are skipped
// by AddOneSkater itself, so the scan can stay dumb.
std::vector<game::translation::CustomSkater> ScanSaveRescue() {
    std::vector<game::translation::CustomSkater> out;
    if (g_game_dir.empty()) return out;
    std::error_code ec;
    const fs::path udata = g_game_dir / "hdd" / "E" / "UDATA";
    if (!fs::exists(udata, ec)) return out;
    static const uint8_t kSig[6] = {0x10, 0xF0, 0xC8, 0x02, 0x19, 0x02};
    std::set<uint32_t> seen_crc;
    std::set<std::string> seen_id;
    for (auto it = fs::recursive_directory_iterator(udata, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) break;
        if (!it->is_regular_file(ec)) continue;
        std::error_code sec;
        auto size = it->file_size(sec);
        if (sec || size < 1024 || size > 8 * 1024 * 1024) continue;
        std::vector<uint8_t> bytes;
        if (!ReadHostFile(it->path(), bytes)) continue;
        for (size_t i = 4; i + 6 <= bytes.size() && out.size() < 8; i++) {
            if (std::memcmp(bytes.data() + i, kSig, 6) != 0) continue;
            uint32_t crc;
            std::memcpy(&crc, bytes.data() + i - 4, 4);
            if (!seen_crc.insert(crc).second) continue;
            // the record runs to the next record's head or 1 KB, whichever
            // comes first; the display name string lives inside it
            size_t end = std::min(bytes.size(), i + 1024);
            for (size_t j = i + 6; j + 10 <= end; j++)
                if (std::memcmp(bytes.data() + j, kSig, 6) == 0) { end = j - 4; break; }
            for (size_t p = i; p < end;) {
                if (bytes[p] < 0x20 || bytes[p] > 0x7E) { p++; continue; }
                size_t q = p;
                while (q < end && bytes[q] >= 0x20 && bytes[q] <= 0x7E) q++;
                if (q - p >= 4) {
                    std::string text((const char*)bytes.data() + p, q - p);
                    // a run can swallow a framing byte of the string
                    // component (e.g. 0x28 before a display name): trim
                    // non-alphanumerics at both ends
                    while (!text.empty() && !std::isalnum((unsigned char)text.front()))
                        text.erase(text.begin());
                    while (!text.empty() && !std::isalnum((unsigned char)text.back()))
                        text.pop_back();
                    if (text.size() < 4) { p = q; continue; }
                    // two slug shapes: drop separators, or the underscore
                    // form; the checksum decides which one is the id
                    std::string drop;
                    for (char ch : text) {
                        unsigned char c = (unsigned char)ch;
                        if (c >= 'A' && c <= 'Z') drop += char(c - 'A' + 'a');
                        else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) drop += char(c);
                    }
                    for (const std::string& id : {drop, SlugName(text)}) {
                        if (id.empty() || QbKey(id) != crc) continue;
                        if (!seen_id.insert(id).second) break;
                        game::translation::CustomSkater spec;
                        spec.clone = "hawk";
                        spec.id = id;
                        spec.display_name = CleanText(text);
                        spec.first_name =
                            spec.display_name.substr(0, spec.display_name.find(' '));
                        LOGI("saves: rescue skater '%s' (%s) recovered from save data",
                             spec.display_name.c_str(), spec.id.c_str());
                        out.push_back(std::move(spec));
                        break;
                    }
                }
                p = q;
            }
        }
    }
    return out;
}

// the game's own qb.prx, before any patch: the extracted file when the game is
// a folder, the disc image's copy when it is an .iso
bool ReadOriginalQbPrx(std::vector<uint8_t>& out) {
    fs::path data, pre, qb;
    if (FindChild(g_game_dir, "data", data) && FindChild(data, "pre", pre) && FindChild(pre, "qb.prx", qb))
        return ReadHostFile(qb, out);
    if (const kernel::Disc* disc = kernel::MountedDisc()) return disc->Load("data\\pre\\qb.prx", out);
    return false;
}

// one of the game's own files under data\pre, before any patch - the level
// archives the translation setup reads the same way as qb.prx
bool ReadOriginalPre(const char* name, std::vector<uint8_t>& out) {
    fs::path data, pre, file;
    if (FindChild(g_game_dir, "data", data) && FindChild(data, "pre", pre) &&
        FindChild(pre, name, file))
        return ReadHostFile(file, out);
    if (const kernel::Disc* disc = kernel::MountedDisc())
        return disc->Load((std::string("data\\pre\\") + name).c_str(), out);
    return false;
}

}  // namespace

void PrepareTranslation() {
    if (g_game_dir.empty()) return;
    std::error_code ec;
    // Retire the file-based delivery of sections 51-52: a qb.prx this port
    // generated into the patch folder (the marker beside it is the proof, in
    // either marker format) is removed, so the game folder goes back to
    // holding only the game, its saves and its logs. A patch file without
    // the marker is the player's own and is never touched - and it cannot
    // shadow the translation either, because the memory substitute below is
    // resolved before the patch folder in the kernel's file layer.
    const fs::path dir = g_game_dir / "patch" / "data" / "pre";
    if (fs::exists(dir / ".thps4-id", ec)) {
        fs::remove(dir / "qb.prx", ec);
        fs::remove(dir / ".thps4-id", ec);
        LOGI("translation: the old generated patch qb.prx is removed; the translation now lives in memory");
    }
    std::vector<uint8_t> prx;
    if (!ReadOriginalQbPrx(prx)) {
        kernel::SetFileSubstitute("data\\pre\\qb.prx", nullptr);
        LOGW("translation: the game's qb.prx cannot be read; the game keeps its original file");
        return;
    }
    // the patch always rides: the main menu's Exit item in both languages,
    // the Indonesian texts when the language setting asks for them, and any
    // custom skaters the Mods folder's character packs describe
    int language = game::Opt().language;
    {
        uint64_t fnv = 14695981039346656037ull;
        for (uint8_t b : prx) { fnv ^= b; fnv *= 1099511628211ull; }
        LOGI("translation: source qb.prx %zu bytes, fnv %016llx", prx.size(),
             (unsigned long long)fnv);
    }
    std::vector<game::translation::CustomSkater> skaters = ScanCustomSkaters();
    std::vector<game::translation::CustomSkater> rescue = ScanSaveRescue();
    int skaters_added = 0;
    bool iso_applied = false;
    int iso_stage = 0;
    int rescue_added = 0;
    int texts = game::translation::BuildPatchedPrx(prx, language, skaters, &skaters_added,
                                                   &iso_applied, &iso_stage, rescue,
                                                   &rescue_added);
    for (const auto& s : skaters)
        LOGI("translation: pack '%s' isolation requested %d, applied %d, fail stage %d",
             s.id.c_str(), s.HasIsolation() ? 1 : 0, iso_applied ? 1 : 0, iso_stage);
    if (skaters_added > 0) LOGI("translation: %d custom skater(s) added to the roster", skaters_added);
    if (rescue_added > 0)
        LOGI("translation: %d rescue skater(s) registered so existing saves keep loading",
             rescue_added);
    if (texts < 0) {
        // fail safe: no substitute, the game reads its own unmodified file
        kernel::SetFileSubstitute("data\\pre\\qb.prx", nullptr);
        LOGW("translation: the qb.prx patch could not be built; the game keeps its original file");
        return;
    }
    size_t bytes = prx.size();
    kernel::SetFileSubstitute("data\\pre\\qb.prx",
                              std::make_shared<const std::vector<uint8_t>>(std::move(prx)));
    static const char* kLangNames[] = {"English", "Indonesian", "Spanish", "Portuguese (BR)"};
    LOGI("translation: qb.prx patched in memory (%zu bytes): Exit item with confirmation dialog + in-game Port Settings screen%s; nothing is written to the game folder",
         bytes, language != 0 ? " + translated texts" : "");
    if (language != 0)
        LOGI("translation: %d %s texts applied", texts,
             kLangNames[language >= 0 && language <= 3 ? language : 0]);
    // the level archives carry each level's goal and dialogue texts, which
    // the qb.prx patch never sees (section 265): the same in-memory
    // treatment per level, when a language is chosen. The same pass also
    // restores the decorative ambient nodes the game hides in net games
    // (section 267), in every language. A file a mod already claimed
    // stays the mod's - its texts are the mod author's to carry.
    {
        static const char* kLevelPrx[] = {"alc.prx", "cnv.prx", "hof.prx", "jnk.prx",
                                          "kon.prx", "lon.prx", "motox.prx", "sch.prx",
                                          "sf2.prx", "zoo.prx", "skateshop.prx"};
        int level_texts = 0, text_files = 0, net_nodes = 0, net_files = 0;
        for (const char* name : kLevelPrx) {
            const std::string key = std::string("data\\pre\\") + name;
            if (kernel::HasFileSubstitute(key)) continue;
            std::vector<uint8_t> level;
            if (!ReadOriginalPre(name, level)) continue;
            int strips = 0;
            int n = game::translation::BuildPatchedLevelPrx(level, language, &strips);
            if (n < 0) continue;
            if (n == 0 && strips == 0) continue;
            if (n > 0) {
                level_texts += n;
                text_files++;
            }
            if (strips > 0) {
                net_nodes += strips;
                net_files++;
            }
            kernel::SetFileSubstitute(
                key, std::make_shared<const std::vector<uint8_t>>(std::move(level)));
        }
        if (language != 0 && text_files)
            LOGI("translation: %d %s level texts applied across %d level archives",
                 level_texts, kLangNames[language], text_files);
        if (net_files)
            LOGI("net: %d ambient nodes restored for net games across %d level archives",
                 net_nodes, net_files);
    }
}

bool FindGame(GameFiles& game) {
    // the activity is up and the player can still be copying the game over: keep looking
    for (;;) {
        int found = Search(game);
        if (found) {
            if (found > 0) {
                g_game_dir = game.dir;
                {
                    fs::path mods_dir;
                    if (!FindChild(g_game_dir, "mods", mods_dir)) mods_dir = g_game_dir / "Mods";
                    app::SetTextureModDirs({(mods_dir / "Textures").string()},
                                           (fs::path(host::kShared) / "Textures" / "Dump").string());
                }
                LoadMods();
                PrepareSoundtrack();
                mymusic::Start((fs::path(host::kShared) / "Music").string());
                PrepareTranslation();
            }
            return found > 0;
        }
        WaitForGame();
    }
}

}  // namespace app
