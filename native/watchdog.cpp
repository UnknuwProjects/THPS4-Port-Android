#include "watchdog.h"

#include "kernel/memory.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <thread>
#include <ucontext.h>
#include <unistd.h>

#include "common/spin_trace.h"
#include "core/log.h"

namespace watchdog {
namespace {

// the last presented frame, and the thread that presented it (the
// guest's main thread drives the swap). The monitor samples that
// thread once per stall.
std::atomic<int64_t> g_last_beat_ms{0};
std::atomic<pthread_t> g_guest_thread{};
std::atomic<bool> g_have_thread{false};
std::atomic<bool> g_reported{false};
uint64_t g_main_base = 0;

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// async-signal-safe formatting, mirroring the crash catcher's
void PutStr(char*& p, const char* s) {
    while (*s) *p++ = *s++;
}

void PutHex(char*& p, uint64_t v) {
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

// the captured sample, filled by the handler on the stalled
// thread and printed by the monitor through the normal log path:
// a raw write from the handler raced the logger's own buffered
// writes and lost its head on the first field use (section 199),
// while the logger's calls are not safe to make from a signal
uint64_t g_sample_pc = 0;
uint64_t g_sample_frames[24] = {};
std::atomic<bool> g_sample_ready{false};

// runs ON the stalled guest thread: keep where it is parked -
// the interrupted pc and the frame chain, as offsets into
// libmain.so where they land inside it (they resolve with
// addr2line against the build's own library, like crash frames).
// Stores only: async-signal-safe, no logging from here.
void SampleHandler(int, siginfo_t*, void* uc) {
    auto* ctx = static_cast<ucontext_t*>(uc);
    if (!ctx) return;
    g_sample_pc = ctx->uc_mcontext.pc;
    int n = 0;
    uint64_t fp = ctx->uc_mcontext.regs[29];
    for (int i = 0; i < 24 && fp && (fp & 7) == 0; i++) {
        auto* rec = reinterpret_cast<const uint64_t*>(fp);
        uint64_t next = rec[0], ret = rec[1];
        if (ret)
            g_sample_frames[n++] = g_main_base && ret >= g_main_base && ret < g_main_base + 0x10000000
                                       ? ret - g_main_base
                                       : ret;
        if (next <= fp) break;
        fp = next;
    }
    for (int i = n; i < 24; i++) g_sample_frames[i] = 0;
    g_sample_ready.store(true, std::memory_order_release);
}

void Monitor() {
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        if (!g_have_thread.load(std::memory_order_acquire)) continue;
        const int64_t last = g_last_beat_ms.load(std::memory_order_acquire);
        if (!last) continue;
        // 3 s, tightened in section 202: the first field use was
        // closed about five seconds in, before the 5 s sample
        // could land - a shorter fuse still clears any real load
        const bool stalled = NowMs() - last > 3000;
        if (!stalled) {
            g_reported.store(false, std::memory_order_release);
            continue;
        }
        if (g_reported.exchange(true, std::memory_order_acq_rel)) continue;
        LOGI("watchdog: no frame for 3 s - sampling the guest thread");
        g_sample_ready.store(false, std::memory_order_release);
        ::pthread_kill(g_guest_thread.load(std::memory_order_acquire), SIGUSR2);
        // the handler only stores; print its capture from here,
        // through the logger, once it has had a moment to run
        for (int i = 0; i < 20 && !g_sample_ready.load(std::memory_order_acquire); i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (!g_sample_ready.load(std::memory_order_acquire)) {
            LOGI("watchdog: the sample did not land");
            continue;
        }
        char line[1024];
        char* p = line;
        PutStr(p, "stalled, pc ");
        PutHex(p, g_sample_pc);
        if (g_main_base) {
            PutStr(p, " pc_off ");
            PutHex(p, g_sample_pc - g_main_base);
        }
        PutStr(p, " frames");
        for (uint64_t f : g_sample_frames) {
            if (!f) break;
            PutStr(p, " ");
            PutHex(p, f);
        }
        *p = 0;
        LOGI("watchdog: %s", line);
        // the script engine's trail rides along (section 202):
        // wherever the guest is parked, this says whether its
        // scripts were running, and the samples name the objects
        // and bytecode positions they cycled through
        char trail[1152];  // the trail plus section 206's hot-spot bytes
        game::SpinDump(trail, int(sizeof(trail)));
        LOGI("watchdog: script %s", trail);
        // the process loop's state rides along (section 224):
        // the object at [0x1C46E8], its completion byte and its
        // two counters, read safely from here - a stall inside
        // sub_000296D0 with the byte still clear is the freeze's
        // signature, proven at runtime instead of by model
        uint32_t obj = 0;
        static int byte_stalls = 0;
        if (mem::ReadSafe(0x1C46E8, &obj, 4) && obj) {
            uint8_t byte = 0;
            uint32_t c4 = 0, c8 = 0;
            mem::ReadSafe(obj, &byte, 1);
            mem::ReadSafe(obj + 0xC4, &c4, 4);
            mem::ReadSafe(obj + 0xC8, &c8, 4);
            LOGI("watchdog: process obj %08X byte %u c4 %u c8 %u", obj, byte, c4, c8);
            // the rescue (section 226): the process loop turns
            // until this byte is set, and in the stock link
            // back-out the completion it waits for is a signal
            // this HLE never sends - the body has run in full
            // hundreds of times by now. On the second straight
            // stalled sample with the byte still clear, set it:
            // the loop finishes its pass and the frame completes
            // exactly as it does when the signal arrives.
            if (byte == 0) {
                if (++byte_stalls >= 2) {
                    *reinterpret_cast<volatile uint8_t*>(mem::Base() + obj) = 1;
                    LOGI("watchdog: process completion byte set (rescue)");
                    byte_stalls = 0;
                }
                // sample again on the next tick while this lasts
                g_reported.store(false, std::memory_order_release);
            } else {
                byte_stalls = 0;
            }
        }
    }
}

}  // namespace

void Start() {
    Dl_info info{};
    if (::dladdr(reinterpret_cast<const void*>(&Beat), &info) && info.dli_fbase)
        g_main_base = uint64_t(reinterpret_cast<uintptr_t>(info.dli_fbase));
    struct sigaction sa {};
    sa.sa_sigaction = &SampleHandler;
    sa.sa_flags = SA_SIGINFO;  // no SA_RESTART: the sample is the point
    ::sigaction(SIGUSR2, &sa, nullptr);
    std::thread(&Monitor).detach();
}

void Beat() {
    if (!g_have_thread.load(std::memory_order_acquire)) {
        g_guest_thread.store(::pthread_self(), std::memory_order_release);
        g_have_thread.store(true, std::memory_order_release);
    }
    g_last_beat_ms.store(NowMs(), std::memory_order_release);
}

}  // namespace watchdog
