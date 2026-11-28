// SDL device output for the portable mix in audio.cpp. Desktop only; Android uses
// audio_aaudio.cpp, which is the same handful of lines against a different API.
#include "runtime.h"
#include <SDL.h>
#include <cstdio>
#include <string>

void audio_render_channels(int16_t* out, int frames, int channels);
bool audio_surround();
void audio_open_wav();

static constexpr int OUT_RATE = 48000;
static SDL_AudioDeviceID g_dev;
static int g_channels = 2;
static std::string g_device;  // empty: the system's default

// A device by the name SDL lists it under, for a headset whose runtime names its own.
void audio_set_device(const char* name) { g_device = name ? name : ""; }

static void audio_callback(void*, uint8_t* stream, int len) {
    audio_render_channels((int16_t*)stream, len / (2 * g_channels), g_channels);
}

// How many channels the device mixes in: its shared-mode format, as SDL reports it.
static int device_channels() {
    SDL_AudioSpec spec{};
    char* name = nullptr;
    if (g_device.empty()) {
        if (SDL_GetDefaultAudioInfo(&name, &spec, 0) != 0) return 2;
        SDL_free(name);
        return spec.channels;
    }
    for (int i = 0, n = SDL_GetNumAudioDevices(0); i < n; i++)
        if (const char* d = SDL_GetAudioDeviceName(i, 0); d && g_device == d)
            return SDL_GetAudioDeviceSpec(i, 0, &spec) == 0 ? spec.channels : 2;
    return 2;
}

static bool open_device() {
    if (const char* e = getenv("GCN_AUDIO_DEVICE"); e && *e) g_device = e;
    SDL_AudioSpec want{}, have{};
    // With the surround decoder on, a device that takes 5.1 or 7.1 gets it; a stereo one
    // gets the decoder's stereo mixdown (audio.cpp).
    // GCN_AUDIO_CHANNELS=<n> stands for the device's count, to try the 5.1 and 7.1 paths
    // without such a device (with SDL_AUDIODRIVER=disk, SDL_DISKAUDIOFILE=<file>, say).
    const char* force = getenv("GCN_AUDIO_CHANNELS");
    const int dev_ch = !audio_surround() ? 2 : force && *force ? atoi(force) : device_channels();
    g_channels = dev_ch >= 8 ? 8 : dev_ch >= 6 ? 6 : 2;
    want.freq = OUT_RATE;
    want.format = AUDIO_S16SYS;
    want.channels = (Uint8)g_channels;
    want.samples = 512;
    want.callback = audio_callback;
    g_dev = 0;
    if (!g_device.empty()) {
        g_dev = SDL_OpenAudioDevice(g_device.c_str(), 0, &want, &have, 0);
        if (g_dev) fprintf(stderr, "audio: %s\n", g_device.c_str());
        else fprintf(stderr, "audio: cannot open %s (%s); using the default\n", g_device.c_str(), SDL_GetError());
    }
    if (!g_dev) {
        g_dev = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
        char* name = nullptr;
        SDL_AudioSpec spec;
        if (g_dev && SDL_GetDefaultAudioInfo(&name, &spec, 0) == 0 && name) {
            LOG(LOG_AI, "audio: the default device, %s", name);
            SDL_free(name);
        }
    }
    if (!g_dev) {
        LOG(LOG_AI, "audio: cannot open device: %s", SDL_GetError());
        return false;
    }
    if (audio_surround())
        LOG(LOG_AI, "audio: surround decoder on, %d channels to the device (it mixes in %d)", g_channels, dev_ch);
    SDL_PauseAudioDevice(g_dev, 0);
    return true;
}

bool audio_open() {
    audio_open_wav();
    return open_device();
}

// After the surround setting changed: the device again, with the channels that now fit.
bool audio_reopen() {
    if (g_dev) SDL_CloseAudioDevice(g_dev);
    g_dev = 0;
    return open_device();
}
