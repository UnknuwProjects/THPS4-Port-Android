// The Android host: SDL's window and event loop, the settings and folders, the app's lifecycle;
// the game is described by app::kGame (src/common/game_info.cpp). The boot order follows the SDK's
// own host (sdk/runtime/app/main.cpp) as the sister ports adapted it to Android: log, settings,
// window, find the game, kernel::Boot, then the event loop while the game runs on its own threads.
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <android/log.h>
#include <arpa/inet.h>
#include <csignal>
#include <dlfcn.h>
#include <fcntl.h>
#include <imgui.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>

#include "app/app.h"
#include "common/options.h"
#include "common/text_input.h"
#include "core/input.h"
#include "core/log.h"
#include "host.h"
#include "image_symbols.h"
#include "kernel/kernel.h"
#include "sigcheck.h"
#include "watchdog.h"

namespace {

SDL_Window* g_window = nullptr;
std::atomic<bool> g_foreground{true};
std::atomic<uint32_t> g_surface_epoch{0};

std::string Utf8(const wchar_t* w) {
    std::string s;
    for (; w && *w; w++) s += *w < 0x80 ? char(*w) : '?';
    return s;
}

// the log's lines to logcat as well: stderr is read on a thread of its own
void LogToLogcat() {
    int fds[2];
    if (pipe(fds)) return;
    dup2(fds[1], STDERR_FILENO);
    close(fds[1]);
    std::thread([fd = fds[0]] {
        char buf[1024];
        std::string line;
        for (ssize_t n; (n = read(fd, buf, sizeof(buf))) > 0;) {
            line.append(buf, size_t(n));
            for (size_t nl; (nl = line.find('\n')) != std::string::npos; line.erase(0, nl + 1))
                __android_log_write(ANDROID_LOG_INFO, "THPS4", line.substr(0, nl).c_str());
        }
    }).detach();
}

// ---------------------------------------------------------------------------
// Crash catcher: a fatal signal anywhere (the game runs on its own threads,
// and a fault inside recompiled guest code otherwise dies with no trace in
// the log at all - the System Link force close of beta-1.14 left the log
// ending mid-line) writes what it can into the log file - signal, fault
// address, pc/lr/sp, and a best-effort backtrace - then re-raises so the
// system still records its tombstone and the process dies as it would have.
// Only async-signal-safe work on the crash path: open/write/close on the
// log path, hand-rolled number formatting, and a frame-pointer walk for
// the return addresses (raw addresses - they resolve against this build's
// libmain.so with addr2line on the host side).
// ---------------------------------------------------------------------------

volatile std::sig_atomic_t g_crash_seen = 0;
// libmain.so's load base, captured at install time so the handler can
// print module-relative offsets: raw addresses change with every boot's
// ASLR, offsets resolve against the build's .so directly (section 155).
uint64_t g_main_base = 0;

void CrashStr(char*& p, const char* s) {
    while (*s) *p++ = *s++;
}

void CrashHex(char*& p, uint64_t v) {
    *p++ = '0';
    *p++ = 'x';
    bool any = false;
    for (int shift = 60; shift >= 0; shift -= 4) {
        int d = int((v >> shift) & 0xF);
        if (d || any || shift == 0) {
            *p++ = char(d < 10 ? '0' + d : 'a' + d - 10);
            any = true;
        }
    }
}

void CrashDec(char*& p, long v) {
    if (v < 0) {
        *p++ = '-';
        v = -v;
    }
    char tmp[24];
    int n = 0;
    do {
        tmp[n++] = char('0' + v % 10);
        v /= 10;
    } while (v);
    while (n) *p++ = tmp[--n];
}

void CrashHandler(int sig, siginfo_t* info, void* uc) {
    if (g_crash_seen) _exit(128 + sig);
    g_crash_seen = 1;
    const char* path = logx::Path().c_str();
    int fd = path && *path ? ::open(path, O_WRONLY | O_APPEND) : -1;
    if (fd < 0) fd = STDERR_FILENO;
    char buf[2048];
    char* p = buf;
    auto* ctx = static_cast<ucontext_t*>(uc);
    CrashStr(p, "CRASH: signal ");
    CrashDec(p, sig);
    CrashStr(p, " fault_addr ");
    CrashHex(p, uint64_t(info ? info->si_addr : nullptr));
    CrashStr(p, " si_code ");
    CrashDec(p, info ? info->si_code : 0);
    CrashStr(p, " tid ");
    CrashDec(p, long(::syscall(SYS_gettid)));
    if (ctx) {
        CrashStr(p, " pc ");
        CrashHex(p, ctx->uc_mcontext.pc);
        CrashStr(p, " lr ");
        CrashHex(p, ctx->uc_mcontext.regs[30]);
        CrashStr(p, " sp ");
        CrashHex(p, ctx->uc_mcontext.sp);
        if (g_main_base) {
            CrashStr(p, " pc_off ");
            CrashHex(p, ctx->uc_mcontext.pc - g_main_base);
            CrashStr(p, " lr_off ");
            CrashHex(p, ctx->uc_mcontext.regs[30] - g_main_base);
        }
        CrashStr(p, "\nCRASH: frames");
        // the ARM64 frame chain: [fp] is the caller's fp, [fp + 8] its
        // return address; walk it while it stays aligned and moving up
        uint64_t fp = ctx->uc_mcontext.regs[29];
        for (int i = 0; i < 24 && fp && (fp & 7) == 0; i++) {
            auto* rec = reinterpret_cast<const uint64_t*>(fp);
            uint64_t next = rec[0], ret = rec[1];
            if (ret) {
                CrashStr(p, " ");
                // frames inside libmain print as offsets, the rest raw
                CrashHex(p, g_main_base && ret >= g_main_base && ret < g_main_base + 0x10000000
                                ? ret - g_main_base
                                : ret);
            }
            if (next <= fp) break;
            fp = next;
        }
    }
    // section 169: the /proc/self/maps entry covering the fault address -
    // whether the page is mapped at crash time, its permissions and what
    // backs it, straight from the kernel. Read in small chunks and keep
    // only the matching line; the handler already does file IO for the
    // log itself.
    if (info && info->si_addr) {
        uint64_t want = uint64_t(reinterpret_cast<uintptr_t>(info->si_addr));
        int mfd = ::open("/proc/self/maps", O_RDONLY);
        if (mfd >= 0) {
            char line[256];
            int llen = 0;
            char chunk[512];
            ssize_t n;
            bool done = false;
            while (!done && (n = ::read(mfd, chunk, sizeof(chunk))) > 0) {
                for (ssize_t i = 0; i < n && !done; i++) {
                    char c = chunk[i];
                    if (c != '\n') {
                        if (llen < int(sizeof(line)) - 1) line[llen++] = c;
                        continue;
                    }
                    line[llen] = 0;
                    uint64_t lo = 0, hi = 0;
                    int k = 0;
                    auto hexv = [&](uint64_t& v) {
                        v = 0;
                        while (k < llen && line[k] != '-' && line[k] != ' ') {
                            char c = line[k++];
                            v = v * 16 + uint64_t(c <= '9' ? c - '0' : (c | 32) - 'a' + 10);
                        }
                    };
                    hexv(lo);
                    if (k < llen && line[k] == '-') {
                        k++;
                        hexv(hi);
                    }
                    if (want >= lo && want < hi) {
                        CrashStr(p, "\nCRASH: map ");
                        for (int j = 0; j < llen; j++) *p++ = line[j];
                        done = true;
                    }
                    llen = 0;
                }
            }
            ::close(mfd);
            if (!done) CrashStr(p, "\nCRASH: map <none>");
        }
    }
    CrashStr(p, "\n");
    ::write(fd, buf, size_t(p - buf));
    if (fd != STDERR_FILENO) ::close(fd);
    // die the way the process would have died without us
    std::signal(sig, SIG_DFL);
    ::raise(sig);
    _exit(128 + sig);
}

void InstallCrashCatcher() {
    Dl_info info{};
    if (::dladdr(reinterpret_cast<const void*>(&InstallCrashCatcher), &info) && info.dli_fbase)
        g_main_base = uint64_t(reinterpret_cast<uintptr_t>(info.dli_fbase));
    struct sigaction sa {};
    sa.sa_sigaction = &CrashHandler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    for (int sig : {SIGSEGV, SIGABRT, SIGBUS, SIGILL, SIGFPE}) ::sigaction(sig, &sa, nullptr);
}

void SetForeground(bool on) {
    if (on && !g_foreground) g_surface_epoch++;
    g_foreground = on;
    LOGI("app: %s", on ? "in front" : "in the background");
}

// the THPS4 folder can be written: the activity asks for all files access until it can
bool SharedWritable() {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories(host::kShared, ec);
    fs::path probe = fs::path(host::kShared) / ".write";
    if (std::FILE* f = std::fopen(probe.c_str(), "w")) {
        std::fclose(f);
        fs::remove(probe, ec);
        return true;
    }
    return false;
}

// the activity asks for the access (and asks again each time the app comes back without it);
// this waits, keeping SDL's events moving, while the player is on the settings page
void WaitForSharedAccess() {
    bool logged = false;
    while (!SharedWritable()) {
        if (!logged) {
            __android_log_print(ANDROID_LOG_WARN, "THPS4", "app: no access to %s yet, waiting for it", host::kShared);
            logged = true;
        }
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_TERMINATING) std::_Exit(0);
            if (e.type == SDL_EVENT_WILL_ENTER_BACKGROUND) SetForeground(false);
            if (e.type == SDL_EVENT_DID_ENTER_FOREGROUND) SetForeground(true);
        }
        SDL_Delay(200);
    }
}

// The logs go in the THPS4 folder beside the game, where the player finds them without
// Android/data (which Android 11 on hides from file managers); the app's own folder only
// if the shared one can't be written after all
std::filesystem::path LogDir() {
    std::filesystem::path shared = std::filesystem::path(host::kShared) / "logs";
    std::error_code ec;
    std::filesystem::create_directories(shared, ec);
    std::filesystem::path probe = shared / ".write";
    if (std::FILE* f = std::fopen(probe.c_str(), "w")) {
        std::fclose(f);
        std::filesystem::remove(probe, ec);
        return shared;
    }
    return app::ExeDir() / "logs";
}

// the ImGui context the renderer's UI pass draws with (the touch controls today, the
// settings panel later): it must exist before the game boots and the backend comes up
void InitUi() {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad | ImGuiConfigFlags_IsTouchScreen;
    io.BackendPlatformName = "android_sdl3";
    io.FontGlobalScale = 1.6f;  // the default font is sized for a desktop monitor, not a phone
}

void Dispatch(const SDL_Event& e) {
    switch (e.type) {
        case SDL_EVENT_QUIT:
        case SDL_EVENT_TERMINATING:
            app::Save();  // the last settings land even if the panel was never closed
            logx::Flush();
            kernel::Shutdown(0);
            break;
        case SDL_EVENT_WILL_ENTER_BACKGROUND:
            app::Save();  // Android may kill a backgrounded app with no further word
            SetForeground(false);
            break;
        case SDL_EVENT_DID_ENTER_FOREGROUND:
            SetForeground(true);
            break;
        case SDL_EVENT_LOW_MEMORY:
            LOGW("app: Android is low on memory");
            break;
        default:
            break;
    }
    if (e.type == SDL_EVENT_GAMEPAD_ADDED || e.type == SDL_EVENT_GAMEPAD_REMOVED) input::OnPadEvent(e);
    // while the game's own text-entry screen is up (section 247), typed text
    // belongs to the game: queue it for the guest-side pump and keep it away
    // from the panel and the pad. Backspace and Return arrive as key events,
    // everything else as text input; a paste arrives as one text input run.
    if (game::text::Active()) {
        if (e.type == SDL_EVENT_TEXT_INPUT) {
            const char* s = e.text.text;
            while (s && *s) {
                const uint8_t b = uint8_t(*s);
                uint32_t cp;
                int n;
                if (b < 0x80) {
                    cp = b;
                    n = 1;
                } else if ((b & 0xE0) == 0xC0) {
                    cp = b & 0x1F;
                    n = 2;
                } else if ((b & 0xF0) == 0xE0) {
                    cp = b & 0x0F;
                    n = 3;
                } else if ((b & 0xF8) == 0xF0) {
                    cp = b & 0x07;
                    n = 4;
                } else {
                    cp = 0;
                    n = 1;
                }
                for (int i = 1; i < n && s[i]; i++) cp = (cp << 6) | (uint8_t(s[i]) & 0x3F);
                s += n;
                if (cp == '\n' || cp == '\r')
                    game::text::Push('\r');
                else if (cp >= 0x20 && cp <= 0xFF && cp != 0x7F)
                    game::text::Push(cp);  // the game's strings are Latin-1; anything wider is dropped
            }
            return;
        }
        if (e.type == SDL_EVENT_KEY_DOWN) {
            if (e.key.key == SDLK_BACKSPACE) {
                game::text::Push('\b');
                return;
            }
            if (e.key.key == SDLK_RETURN || e.key.key == SDLK_KP_ENTER) {
                game::text::Push('\r');
                return;
            }
        }
    }
    // the touch controls take the touches they land on; everything else is the UI's input
    if (touch::OnEvent(e)) return;
    std::lock_guard lock(app::UiLock());
    ui::OnEvent(e);
}

}  // namespace

namespace host {

SDL_Window* Window() { return g_window; }
bool Foreground() { return g_foreground; }
uint32_t SurfaceEpoch() { return g_surface_epoch; }

void WindowPixels(int& w, int& h) {
    w = h = 0;
    if (g_window) SDL_GetWindowSizeInPixels(g_window, &w, &h);
}

// the route trick the network layer uses too: a UDP connect sends nothing, it
// only makes the kernel pick the source address of the default route - on
// Wi-Fi that is the phone's LAN address
std::string LocalAddress() {
    int s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s < 0) return {};
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(53);
    to.sin_addr.s_addr = htonl(0x08080808);
    sockaddr_in me{};
    socklen_t len = sizeof(me);
    std::string out;
    if (::connect(s, reinterpret_cast<sockaddr*>(&to), sizeof(to)) == 0 &&
        ::getsockname(s, reinterpret_cast<sockaddr*>(&me), &len) == 0 && me.sin_addr.s_addr) {
        char buf[INET_ADDRSTRLEN] = {};
        if (inet_ntop(AF_INET, &me.sin_addr, buf, sizeof(buf))) out = buf;
    }
    ::close(s);
    return out;
}

}  // namespace host

int main(int, char**) {
    LogToLogcat();
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
    SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "0");
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
    // no poll sentinel: on Android each pump inside SDL_WaitEventTimeout pushes a new one, which
    // wakes the wait at once, and the event loop spun a whole core until the timeout (SDL 3.4)
    SDL_SetHint(SDL_HINT_POLL_SENTINEL, "0");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMEPAD | SDL_INIT_AUDIO)) {
        __android_log_print(ANDROID_LOG_ERROR, "THPS4", "SDL_Init: %s", SDL_GetError());
        return 1;
    }
    WaitForSharedAccess();
    logx::Init(LogDir().string(), app::kGame.log);
    LOGR("app: log %s", logx::Path().c_str());
    InstallCrashCatcher();
    watchdog::Start();
    app::Load();
    if (app::kGame.init) app::kGame.init();
    app::LogSystem();

    std::string title = Utf8(app::kGame.title);
    g_window = SDL_CreateWindow(title.c_str(), 0, 0,
                                SDL_WINDOW_FULLSCREEN | SDL_WINDOW_VULKAN | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!g_window) {
        LOGE("app: no window: %s", SDL_GetError());
        return 1;
    }
    InitUi();

    // a re-signed copy (the repacks that circulate with extra libraries
    // inside) never gets past this: say why, in the player's language,
    // and stop
    if (!sigcheck::Verify()) {
        static const char* kRepackText[4] = {
            "This copy of the game was modified and re-signed. It is not an official "
            "release, and it may contain code that does not belong to the game.\n\n"
            "Please get the official build from:\n"
            "github.com/UnknuwProjects/THPS4-Port-Android",
            "Salinan game ini telah diubah dan ditandatangani ulang. Ini bukan rilis "
            "resmi, dan mungkin berisi kode yang bukan bagian dari game.\n\n"
            "Silakan unduh versi resmi dari:\n"
            "github.com/UnknuwProjects/THPS4-Port-Android",
            "Esta copia del juego fue modificada y firmada de nuevo. No es una "
            "versión oficial y puede contener código que no pertenece al juego.\n\n"
            "Descarga la versión oficial desde:\n"
            "github.com/UnknuwProjects/THPS4-Port-Android",
            "Esta cópia do jogo foi modificada e assinada de novo. Não é uma versão "
            "oficial e pode conter código que não pertence ao jogo.\n\n"
            "Baixe a versão oficial em:\n"
            "github.com/UnknuwProjects/THPS4-Port-Android",
        };
        uint32_t lang = game::Opt().language;
        if (lang > 3) lang = 0;
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR,
                                 Utf8(app::kGame.short_title).c_str(),
                                 kRepackText[lang], g_window);
        logx::Flush();
        return 1;
    }

    app::GameFiles game;
    if (!app::FindGame(game)) {
        logx::Flush();
        return 1;
    }

    input::Init();
    if (app::kGame.window) app::kGame.window(g_window);
    // the saves (the console's hard disk) in the THPS4 folder beside the game, where the
    // player can reach, back up and move them
    std::filesystem::path hdd = std::filesystem::path(host::kShared) / "hdd";
    std::error_code ec;
    std::filesystem::create_directories(hdd, ec);
    LOGR("app: saves in %s", hdd.c_str());
    if (!kernel::Boot(std::move(game.xbe), IMAGE_XBE, game.dir.string(), hdd.string())) {
        static const char* kBootFailText[4] = {
            "The game failed to start, see the log in the logs folder.",
            "Game gagal dimulai, lihat log di folder logs.",
            "El juego no pudo iniciarse, mira el registro en la carpeta logs.",
            "O jogo não conseguiu iniciar, veja o log na pasta logs.",
        };
        uint32_t lang = game::Opt().language;
        if (lang > 3) lang = 0;
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, Utf8(app::kGame.short_title).c_str(),
                                 kBootFailText[lang], g_window);
        return 1;
    }

    uint64_t last_flush = SDL_GetTicks();
    for (;;) {
        SDL_Event e;
        // a few milliseconds: a HIDAPI controller is read in the pump, which events from Java do not wake
        if (SDL_WaitEventTimeout(&e, 4)) {
            Dispatch(e);
            while (SDL_PollEvent(&e)) Dispatch(e);
        }
        // the log reaches its file while the game runs, not only at a clean shutdown Android
        // rarely grants: a log copied mid-session used to stop at the boot lines, the rest
        // still sitting in the buffer
        if (SDL_GetTicks() - last_flush >= 1000) {
            last_flush = SDL_GetTicks();
            logx::Flush();
        }
    }
}
