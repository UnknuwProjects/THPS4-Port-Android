// "My Music" (src/common/mymusic.h): the player's own songs from the shared folder's
// Music folder, decoded by the phone's own codecs (NDK media, so mp3, aac, ogg, opus,
// flac and wav need nothing of ours) and added to the DirectSound mix by the audio
// pump (native/audio.cpp). This one keeps no playlist file of its own: its list
// is the folder itself and the launcher's switches (game::Opt().music_disabled, the
// same keys native/soundtrack.cpp honours for the .wma import).
//
// The game's own music is ducked by game::MusicDuckFrame (src/game/hooks.cpp,
// section 74): while My Music is the source it holds the game's music volume at
// 0 through the game's own setter, and it publishes the player's Music Volume
// here (SetGameMusicLevel) so these songs follow the same slider.
#include "common/mymusic.h"

#include <fcntl.h>
#ifdef __ANDROID__
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaExtractor.h>
#include <media/NdkMediaFormat.h>
#endif
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

#include "audio/audio.h"
#include "common/options.h"
#include "core/log.h"
#include "host.h"

namespace mymusic {
namespace {

constexpr uint32_t kBufferFrames = audio::kRate * 4;
constexpr float kLevel = 0.8f;  // under the mix's own peaks, so the two rarely clip together
constexpr float kGainStep = 1.0f / (audio::kRate / 4);  // a quarter of a second from silence to full

struct Item {
    std::filesystem::path path;
    std::string label;  // "Artist - Title", or the file's stem
};

std::filesystem::path g_dir;

// the list, what the panel reads and the decoder walks
std::mutex g_list_lock;
std::vector<Item> g_items;
std::filesystem::path g_current;  // the song being decoded

std::atomic<bool> g_has_songs{false};
std::atomic<uint32_t> g_skips{0};  // each change that ends the song being decoded
std::atomic<bool> g_paused{false};  // the mini player's pause: decoder holds, mix fades out
std::atomic<int> g_request{-1};     // a track index the decoder should play next, or -1
std::atomic<float> g_game_level{1.0f};  // the game's Music Volume, 0..1, published per frame
std::atomic<bool> g_gate{false};   // the main menu gate (section 156): until it
                                   // opens, Mix stays silent and the decoder
                                   // parks against the full ring, so the first
                                   // song effectively starts at the menu
std::atomic<int64_t> g_duration_us{0};  // the playing song's length as its container
                                        // states it; 0 when it does not say (section 170)
std::atomic<uint64_t> g_written{0};     // frames the playing song has put in the ring;
                                        // what has been heard is this minus what the
                                        // ring still holds (section 170)
float g_ramp = 0;                  // audio thread

// where shuffle has been, so Prev can walk back through it (decoder thread,
// under g_list_lock together with the list it indexes)
std::vector<int> g_history;

// stereo frames decoded, not yet mixed
std::mutex g_lock;
std::condition_variable g_room;
std::vector<float> g_ring(size_t(kBufferFrames) * 2);
size_t g_read = 0, g_count = 0;  // in frames

bool IsSong(const std::filesystem::path& p) {
    std::string e = p.extension().string();
    std::transform(e.begin(), e.end(), e.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    // .wma is not here on purpose: the phone has no WMA codec to count on, and the
    // game's own decoder plays those through the custom soundtrack instead
    for (const char* known : {".mp3", ".m4a", ".aac", ".ogg", ".oga", ".opus", ".flac", ".wav"})
        if (e == known) return true;
    return false;
}

// "Artist - Title.mp3" reads as itself; underscores become spaces, as the sister port does
std::string Describe(const std::filesystem::path& path) {
    std::string stem = path.stem().string();
    std::replace(stem.begin(), stem.end(), '_', ' ');
    return stem;
}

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

// the folder's songs in path order (loose files and album subfolders together),
// minus the ones the launcher switched off; keys are paths under the Music folder
void Load() {
    std::vector<std::filesystem::path> found;
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(g_dir, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        std::error_code type;
        if (it->is_regular_file(type) && IsSong(it->path())) found.push_back(it->path());
    }
    std::sort(found.begin(), found.end());
    std::vector<std::string> disabled = SplitDisabled();
    g_items.clear();
    for (const auto& path : found) {
        std::string rel = std::filesystem::relative(path, g_dir, ec).generic_string();
        if (std::find(disabled.begin(), disabled.end(), rel) != disabled.end()) {
            LOGI("mymusic: %s is switched off in the launcher", rel.c_str());
            continue;
        }
        g_items.push_back({path, Describe(path)});
    }
}

// waits for room: the decoder keeps a few seconds ahead of the mix. False once the song is to end
bool Write(const float* frames, size_t count, uint32_t skips) {
    std::unique_lock<std::mutex> lock(g_lock);
    while (count) {
        // room to write and not paused, or the song is to end
        g_room.wait(lock, [&] { return (g_count < kBufferFrames && !g_paused.load()) || g_skips != skips; });
        if (g_skips != skips) return false;
        size_t at = (g_read + g_count) % kBufferFrames;
        size_t n = std::min({count, size_t(kBufferFrames) - g_count, size_t(kBufferFrames) - at});
        std::memcpy(&g_ring[at * 2], frames, n * 2 * sizeof(float));
        g_count += n;
        g_written += n;
        frames += n * 2;
        count -= n;
    }
    return true;
}

// one song's samples to stereo at the mixer's rate, linearly
struct Resampler {
    double step = 1, pos = 0;
    float last[2] = {};
    bool have_last = false;
    std::vector<float> out;
    uint32_t skips = 0;

    bool Add(const float* stereo, size_t frames) {
        out.clear();
        for (size_t i = 0; i < frames; i++) {
            const float* now = stereo + i * 2;
            if (!have_last) {
                last[0] = now[0], last[1] = now[1];
                have_last = true;
                continue;
            }
            while (pos < 1.0) {
                float f = float(pos);
                out.push_back(last[0] + (now[0] - last[0]) * f);
                out.push_back(last[1] + (now[1] - last[1]) * f);
                pos += step;
            }
            pos -= 1.0;
            last[0] = now[0], last[1] = now[1];
        }
        return out.empty() || Write(out.data(), out.size() / 2, skips);
    }
};

// false if nothing of it could be played
#ifdef __ANDROID__
bool PlaySong(const std::filesystem::path& path, uint32_t skips) {
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    off_t length = lseek(fd, 0, SEEK_END);
    AMediaExtractor* ex = AMediaExtractor_new();
    AMediaCodec* codec = nullptr;
    bool played = false;
    int64_t dur_us = 0;
    if (AMediaExtractor_setDataSourceFd(ex, fd, 0, length) == AMEDIA_OK) {
        for (size_t t = 0, n = AMediaExtractor_getTrackCount(ex); t < n && !codec; t++) {
            AMediaFormat* format = AMediaExtractor_getTrackFormat(ex, t);
            const char* mime = nullptr;
            if (AMediaFormat_getString(format, AMEDIAFORMAT_KEY_MIME, &mime) && mime && !std::strncmp(mime, "audio/", 6)) {
                codec = AMediaCodec_createDecoderByType(mime);
                if (codec && AMediaCodec_configure(codec, format, nullptr, nullptr, 0) != AMEDIA_OK) {
                    AMediaCodec_delete(codec);
                    codec = nullptr;
                }
                if (codec) {
                    AMediaExtractor_selectTrack(ex, t);
                    AMediaFormat_getInt64(format, AMEDIAFORMAT_KEY_DURATION, &dur_us);
                }
            }
            AMediaFormat_delete(format);
        }
    }
    if (codec && AMediaCodec_start(codec) == AMEDIA_OK) {
        // a new song: its length, and the heard-so-far count back to zero
        g_duration_us = dur_us;
        {
            std::lock_guard<std::mutex> lock(g_lock);
            g_written = 0;
        }
        int32_t channels = 2, rate = 44100, encoding = 2;  // 2: 16 bit PCM
        Resampler rs;
        rs.skips = skips;
        rs.step = double(rate) / audio::kRate;
        std::vector<float> stereo;
        bool input_done = false, output_done = false;
        while (!output_done && g_skips == skips) {
            if (!input_done) {
                ssize_t in = AMediaCodec_dequeueInputBuffer(codec, 5000);
                if (in >= 0) {
                    size_t room = 0;
                    uint8_t* buf = AMediaCodec_getInputBuffer(codec, size_t(in), &room);
                    ssize_t got = buf ? AMediaExtractor_readSampleData(ex, buf, room) : -1;
                    if (got < 0) {
                        AMediaCodec_queueInputBuffer(codec, size_t(in), 0, 0, 0, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
                        input_done = true;
                    } else {
                        AMediaCodec_queueInputBuffer(codec, size_t(in), 0, size_t(got), AMediaExtractor_getSampleTime(ex), 0);
                        AMediaExtractor_advance(ex);
                    }
                }
            }
            AMediaCodecBufferInfo info;
            ssize_t out = AMediaCodec_dequeueOutputBuffer(codec, &info, 5000);
            if (out == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
                AMediaFormat* f = AMediaCodec_getOutputFormat(codec);
                AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_CHANNEL_COUNT, &channels);
                AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_SAMPLE_RATE, &rate);
                if (!AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_PCM_ENCODING, &encoding)) encoding = 2;
                rs.step = double(rate) / audio::kRate;
                AMediaFormat_delete(f);
            } else if (out >= 0) {
                size_t size = 0;
                const uint8_t* buf = AMediaCodec_getOutputBuffer(codec, size_t(out), &size);
                if (buf && info.size > 0 && channels > 0) {
                    const uint8_t* data = buf + info.offset;
                    size_t sample = encoding == 4 ? sizeof(float) : sizeof(int16_t);
                    size_t frames = size_t(info.size) / (sample * size_t(channels));
                    stereo.resize(frames * 2);
                    for (size_t i = 0; i < frames; i++) {
                        const uint8_t* f = data + i * sample * size_t(channels);
                        float l, r;
                        if (encoding == 4) {
                            std::memcpy(&l, f, sizeof l);
                            r = l;
                            if (channels > 1) std::memcpy(&r, f + sizeof(float), sizeof r);
                        } else {
                            int16_t a, b;
                            std::memcpy(&a, f, sizeof a);
                            b = a;
                            if (channels > 1) std::memcpy(&b, f + sizeof(int16_t), sizeof b);
                            l = a / 32768.0f;
                            r = b / 32768.0f;
                        }
                        stereo[i * 2] = l;
                        stereo[i * 2 + 1] = r;
                    }
                    played = true;
                    if (!rs.Add(stereo.data(), frames)) output_done = true;
                }
                if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) output_done = true;
                AMediaCodec_releaseOutputBuffer(codec, size_t(out), false);
            } else if (out != AMEDIACODEC_INFO_TRY_AGAIN_LATER && out != AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
                break;
            }
        }
        AMediaCodec_stop(codec);
    }
    if (codec) AMediaCodec_delete(codec);
    AMediaExtractor_delete(ex);
    close(fd);
    return played;
}
#else
// the desktop build has no decoder of its own here: no song plays
bool PlaySong(const std::filesystem::path&, uint32_t) { return false; }
#endif

// the song after the current one, when My Music is what plays: an explicit
// request first, then the list's order - or a shuffle pick (section 156:
// any song but the one playing, with the road here kept in g_history so
// Prev can walk back through it)
bool NextSong(std::filesystem::path* path) {
    std::lock_guard<std::mutex> lock(g_list_lock);
    if (game::Opt().music_source != kSourceMine || g_items.empty()) return false;
    int cur = -1;
    for (size_t i = 0; i < g_items.size(); i++)
        if (g_items[i].path == g_current) cur = int(i);
    int want = g_request.exchange(-1);
    if (want < 0) {
        if (game::Opt().music_shuffle && g_items.size() > 1) {
            // a small LCG is plenty for picking songs
            static uint32_t rng = 0x9E3779B9u;
            rng = rng * 1664525u + 1013904223u;
            want = int((rng >> 16) % uint32_t(g_items.size() - 1));
            if (want >= cur) want++;
        } else {
            want = cur + 1;
        }
    }
    want = int(size_t(want) % g_items.size());
    if (cur >= 0 && want != cur) {
        g_history.push_back(cur);
        if (g_history.size() > 64) g_history.erase(g_history.begin());
    }
    *path = g_items[size_t(want)].path;
    g_current = *path;
    return true;
}

// a folder that reads empty is read again: a song added now needs no new boot
void WaitForSongs() {
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(g_list_lock);
            Load();
            if (!g_items.empty()) {
                LOGI("mymusic: %zu songs in %s", g_items.size(), g_dir.c_str());
                g_has_songs = true;
                return;
            }
        }
        std::this_thread::sleep_for(std::chrono::seconds(5));
    }
}

void Decoder() {
    WaitForSongs();
    for (;;) {
        std::filesystem::path path;
        if (!NextSong(&path)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            continue;
        }
        if (!PlaySong(path, g_skips)) {
            LOGW("mymusic: cannot play %s", path.c_str());
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
    }
}

// the song being decoded ends now, and what it had decoded with it
void Skip() {
    {
        std::lock_guard<std::mutex> lock(g_lock);
        g_read = g_count = 0;
        g_skips++;
    }
    g_room.notify_all();
}

}  // namespace

void Start(const std::string& dir) {
    static bool started = false;
    if (started) return;
    started = true;
    g_dir = dir;
    std::error_code ec;
    std::filesystem::create_directories(g_dir, ec);
    std::thread(Decoder).detach();
}

bool HasSongs() { return g_has_songs; }

std::string NowPlaying() {
    std::lock_guard<std::mutex> lock(g_list_lock);
    for (const Item& it : g_items)
        if (it.path == g_current) return it.label;
    return {};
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

std::string Summary() {
    std::lock_guard<std::mutex> lock(g_list_lock);
    if (g_items.empty())
        return Lang4("My Music: no songs it can play in the Music folder (mp3, ogg, flac, wav, ...)", "Musik Saya: tidak ada lagu yang bisa diputar di folder Music (mp3, ogg, flac, wav, ...)", "Mi Música: no hay canciones reproducibles en la carpeta Music (mp3, ogg, flac, wav, ...)", "Minha Música: sem músicas tocáveis na pasta Music (mp3, ogg, flac, wav, ...)");
    return std::string(Lang4("My Music: ", "Musik Saya: ", "Mi Música: ", "Minha Música: ")) + std::to_string(g_items.size()) + Lang4(" song(s) in the Music folder, played by the port itself", " lagu di folder Music, diputar oleh port sendiri", " canción(es) en la carpeta Music, reproducidas por el propio port", " música(s) na pasta Music, tocadas pelo próprio port");
}

void Next() { Skip(); }

std::vector<TrackInfo> Tracks() {
    std::lock_guard<std::mutex> lock(g_list_lock);
    std::vector<TrackInfo> out;
    for (const Item& it : g_items) out.push_back({it.label, it.path == g_current});
    return out;
}

int CurrentIndex() {
    std::lock_guard<std::mutex> lock(g_list_lock);
    for (size_t i = 0; i < g_items.size(); i++)
        if (g_items[i].path == g_current) return int(i);
    return -1;
}

double DurationSeconds() { return double(g_duration_us.load()) / 1e6; }

// what has actually been heard of the playing song: everything it has put
// in the ring except the part the ring still holds. The count stays exact
// at song changes - the old song's tail still in the ring is not the new
// song's, and the new song's heard part only starts once its own frames
// are the ones Mix takes - and it freezes while paused or gated, because
// then Mix leaves the ring be.
double PositionSeconds() {
    const uint64_t written = g_written.load();
    size_t in_ring = 0;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        in_ring = g_count;
    }
    const uint64_t heard = written > in_ring ? written - in_ring : 0;
    return double(heard) / double(audio::kRate);
}

void PlayIndex(int index) {
    if (index < 0) return;
    g_request = index;
    Skip();
}

void Prev() {
    int cur = CurrentIndex();
    int n = 0;
    {
        std::lock_guard<std::mutex> lock(g_list_lock);
        n = int(g_items.size());
        // shuffled: back means where the shuffle actually came from
        if (game::Opt().music_shuffle && !g_history.empty()) {
            g_request = g_history.back();
            g_history.pop_back();
            Skip();
            return;
        }
    }
    if (n == 0) return;
    g_request = (cur < 0 ? 0 : (cur + n - 1) % n);
    Skip();
}

void SetPaused(bool paused) {
    g_paused = paused;
    g_room.notify_all();  // wake a decoder held in Write so it can re-check
}

void OpenGate() {
    if (!g_gate.exchange(true)) LOGI("mymusic: main menu reached, playback open");
}

// ---------------------------------------------------------------------------
// The equalizer (section 156): five biquads in the RBJ cookbook shapes - a
// low shelf at 60 Hz, peaks at 250 / 1k / 4k, a high shelf at 12k - run on
// the mixed samples in Mix, so a change is heard as it is made. The panel
// stores gains as dB + 12 in game::Opt().music_eq0..4; all five at 0 dB
// bypass the filters entirely.
struct Biquad {
    float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    float x1 = 0, x2 = 0, y1 = 0, y2 = 0;
    float Run(float x) {
        float y = b0 * x + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
        x2 = x1;
        x1 = x;
        y2 = y1;
        y1 = y;
        return y;
    }
    void Clear() { x1 = x2 = y1 = y2 = 0; }
};

Biquad g_eq[5][2];       // audio thread
int g_eq_shown[5] = {};  // the gains the coefficients were built from, dB
bool g_eq_built = false;

void BuildEq(const int db[5]) {
    const double rate = audio::kRate;
    const double freq[5] = {60, 250, 1000, 4000, 12000};
    for (int band = 0; band < 5; band++) {
        const double a = std::pow(10.0, db[band] / 40.0);
        const double w = 2.0 * 3.141592653589793 * freq[band] / rate;
        const double cw = std::cos(w), sw = std::sin(w);
        double b0, b1, b2, a0, a1, a2;
        if (band == 0 || band == 4) {  // shelves, slope 1
            const double alpha = sw / 2 * std::sqrt((a + 1 / a) * (1.0 / 1.0 - 1) + 2);
            const double sq = 2 * std::sqrt(a) * alpha;
            if (band == 0) {
                b0 = a * ((a + 1) - (a - 1) * cw + sq);
                b1 = 2 * a * ((a - 1) - (a + 1) * cw);
                b2 = a * ((a + 1) - (a - 1) * cw - sq);
                a0 = (a + 1) + (a - 1) * cw + sq;
                a1 = -2 * ((a - 1) + (a + 1) * cw);
                a2 = (a + 1) + (a - 1) * cw - sq;
            } else {
                b0 = a * ((a + 1) + (a - 1) * cw + sq);
                b1 = -2 * a * ((a - 1) + (a + 1) * cw);
                b2 = a * ((a + 1) + (a - 1) * cw - sq);
                a0 = (a + 1) - (a - 1) * cw + sq;
                a1 = 2 * ((a - 1) - (a + 1) * cw);
                a2 = (a + 1) - (a - 1) * cw - sq;
            }
        } else {  // peaks, Q 1
            const double alpha = sw / 2;  // sin(w) / (2Q), Q = 1
            b0 = 1 + alpha * a;
            b1 = -2 * cw;
            b2 = 1 - alpha * a;
            a0 = 1 + alpha / a;
            a1 = -2 * cw;
            a2 = 1 - alpha / a;
        }
        for (int ch = 0; ch < 2; ch++) {
            Biquad& q = g_eq[band][ch];
            q.b0 = float(b0 / a0);
            q.b1 = float(b1 / a0);
            q.b2 = float(b2 / a0);
            q.a1 = float(a1 / a0);
            q.a2 = float(a2 / a0);
            q.Clear();
        }
        g_eq_shown[band] = db[band];
    }
    g_eq_built = true;
}

// one stereo frame through the five bands; true when the filters are live
bool EqRun(float& l, float& r) {
    const game::Options& o = game::Opt();
    const int db[5] = {int(o.music_eq0) - 12, int(o.music_eq1) - 12, int(o.music_eq2) - 12,
                       int(o.music_eq3) - 12, int(o.music_eq4) - 12};
    bool flat = true;
    for (int b = 0; b < 5; b++) flat = flat && db[b] == 0;
    if (flat) {
        g_eq_built = false;
        return false;
    }
    if (!g_eq_built || std::memcmp(db, g_eq_shown, sizeof db) != 0) BuildEq(db);
    for (int b = 0; b < 5; b++) {
        l = g_eq[b][0].Run(l);
        r = g_eq[b][1].Run(r);
    }
    return true;
}

bool Paused() { return g_paused.load(); }

void SetGameMusicLevel(float level) { g_game_level = std::clamp(level, 0.0f, 1.0f); }

void Mix(float* out, uint32_t frames) {
    if (!g_has_songs) return;
    float target = game::Opt().music_source == kSourceMine && host::Foreground() && !g_paused.load() &&
                           g_gate.load()
                       ? kLevel * g_game_level.load()
                       : 0.0f;
    if (target == 0.0f && g_ramp == 0.0f) return;  // silent and staying so: leave the ring (and the decoder) be
    std::unique_lock<std::mutex> lock(g_lock, std::try_to_lock);
    if (!lock.owns_lock()) return;
    size_t n = std::min<size_t>(frames, g_count);
    for (size_t i = 0; i < n; i++) {
        size_t at = (g_read + i) % kBufferFrames;
        g_ramp += std::clamp(target - g_ramp, -kGainStep, kGainStep);
        float l = g_ring[at * 2], r = g_ring[at * 2 + 1];
        EqRun(l, r);
        float* f = out + i * 2;
        f[0] = std::clamp(f[0] + l * g_ramp, -1.0f, 1.0f);
        f[1] = std::clamp(f[1] + r * g_ramp, -1.0f, 1.0f);
    }
    g_read = (g_read + n) % kBufferFrames;
    g_count -= n;
    lock.unlock();
    if (n) g_room.notify_all();
}

// The game soundtrack's ranges inside music_wma.wad (section 196):
// {offset, size, playlist index} for the 35 songs, read out of the
// disc's own music_wma.dat - each entry there is keyed by the
// QbKey of the song's id in skater_sfx.qb's playlist, which is
// what ties a range to a title. The archive's other eleven
// streams are not songs; reads landing in them clear the index.
namespace {
struct WadSong {
    uint32_t offset, size;
    int list_index;
};
constexpr WadSong kWadSongs[] = {
    {0u, 2572334u, 0},       {2580480u, 1854254u, 1},   {4440064u, 1275302u, 2},
    {29466624u, 2329982u, 3}, {31801344u, 2549894u, 18}, {34357248u, 2258174u, 4},
    {36618240u, 2226758u, 5}, {38846464u, 2500526u, 6},  {41353216u, 2424230u, 7},
    {43778048u, 2195342u, 28}, {45973504u, 2680046u, 8}, {48660480u, 1333646u, 29},
    {49995776u, 2774294u, 9}, {52772864u, 2401790u, 10}, {55181312u, 1840790u, 11},
    {57024512u, 3133334u, 12}, {60162048u, 2370374u, 13}, {62537728u, 3209630u, 14},
    {65748992u, 1773470u, 19}, {67526656u, 2168414u, 15}, {69697536u, 2294078u, 16},
    {71999488u, 2002358u, 17}, {76308480u, 2567846u, 20}, {78880768u, 2846102u, 21},
    {81731584u, 3182702u, 22}, {84918272u, 2460134u, 30}, {87384064u, 2985230u, 23},
    {90374144u, 1374038u, 24}, {91750400u, 2051726u, 25}, {93806592u, 2567846u, 31},
    {96378880u, 1342622u, 26}, {97722368u, 2590286u, 27}, {100319232u, 2190854u, 32},
    {102514688u, 1638830u, 33}, {104161280u, 1625366u, 34},
};
std::atomic<int> g_game_track{-1};
}  // namespace

void NoteGameWadRead(uint32_t offset) {
    int found = -1;
    for (const WadSong& s : kWadSongs) {
        if (offset >= s.offset && offset - s.offset < s.size) {
            found = s.list_index;
            break;
        }
    }
    if (found != g_game_track.load(std::memory_order_relaxed))
        g_game_track.store(found, std::memory_order_relaxed);
}

int GameTrackIndex() { return g_game_track.load(std::memory_order_relaxed); }

}  // namespace mymusic
