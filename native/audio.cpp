// Sound output through an SDL audio stream (AAudio underneath): the platform side of the
// SDK's audio contract (sdk/runtime/audio/audio.h) - it pulls interleaved stereo float
// frames from the DirectSound mixer's render callback, with My Music
// (native/mymusic.cpp) added to the mix. Modelled on the sister ports' native/audio.cpp,
// minus their video/replay mixing.
#include <SDL3/SDL.h>

#include <algorithm>
#include <functional>
#include <vector>

#include "audio/audio.h"
#include "common/mymusic.h"
#include "core/log.h"

namespace audio {

namespace {

constexpr uint32_t kBlock = kRate / 100;  // frames the mixer renders a call: 10 ms

struct Pump {
    std::function<void(float*, uint32_t)> render;
    std::vector<float> mix = std::vector<float>(kBlock * 2);
};

void SDLCALL Feed(void* user, SDL_AudioStream* stream, int additional, int) {
    auto& p = *static_cast<Pump*>(user);
    int frames = additional / int(2 * sizeof(float));  // stereo float frames SDL still wants
    while (frames > 0) {
        uint32_t block = std::min(uint32_t(frames), kBlock);
        p.render(p.mix.data(), block);
        mymusic::Mix(p.mix.data(), block);  // My Music rides on the same mix, when it is what plays
        SDL_PutAudioStreamData(stream, p.mix.data(), int(block * 2 * sizeof(float)));
        frames -= int(block);
    }
}

}  // namespace

void StartOutput(std::function<void(float*, uint32_t)> render) {
    if (!SDL_WasInit(SDL_INIT_AUDIO) && !SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        LOGE("audio: SDL audio unavailable, no sound: %s", SDL_GetError());
        return;
    }
    SDL_AudioSpec spec{SDL_AUDIO_F32, 2, int(kRate)};
    // the pump lives as long as the stream: the output is never stopped, as in the sister ports
    auto* pump = new Pump{std::move(render)};
    SDL_AudioStream* stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, Feed, pump);
    if (!stream) {
        LOGE("audio: no output device, no sound: %s", SDL_GetError());
        delete pump;
        return;
    }
    LOGI("audio: stereo output through %s", SDL_GetCurrentAudioDriver());
    SDL_ResumeAudioStreamDevice(stream);
}

}  // namespace audio
