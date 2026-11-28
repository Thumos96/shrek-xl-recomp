// Host audio: mixes the AI DMA stream (32 kHz, from the AX HLE) with DVD streamed
// music (48 kHz DTK ADPCM read from the disc) into 48 kHz stereo.
//
// Everything here is portable. The device that pulls on it is not, so opening it lives
// in a backend beside this file -- audio_sdl.cpp on the desktop, audio_aaudio.cpp on
// Android -- each of which supplies audio_open() and calls audio_render() from whatever
// callback its API hands it.
#include "runtime.h"
#include "hw/dtk.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <vector>

uint32_t ai_volume_left();
uint32_t ai_volume_right();
bool ai_stream_playing();
uint32_t ai_stream_rate();
void ai_stream_advance(uint32_t samples);

static constexpr int OUT_RATE = 48000;
// Handed every block that goes to the device, when set: the movie recorder (record.h).
void (*g_audio_tap)(const int16_t* samples, int frames) = nullptr;
void audio_wav_capture(const int16_t* s, int frames);

// ---- AI DMA ring buffer (stereo L,R at 32 kHz) ----
static constexpr int DMA_RATE = 32000;
// How much to keep in hand. The guest delivers 5 ms blocks when it gets round to polling
// for them, and the device takes 10 ms at a gulp, so a ring allowed to sit near empty
// comes up short many times a second. Mostly the blocks are on time, but the guest
// cannot take an interrupt while it is inside a host-side GX drain, which can hold one
// up for 30-50 ms when a frame is heavy, nor while it waits at the end of a frame for a
// slow render stage to take the last one -- 40-60 ms at a time in a headset's heaviest
// scenes, which a 60 ms cushion did not ride through: each time it ran dry the sound
// stopped until the cushion was back, a dropout of 60 ms or more. GCN_AUDIO_CUSHION_MS
// sets it; read on first use, since the headset app sets its environment late.
static size_t ring_cushion() {
    static const size_t c = [] {
        const char* e = getenv("GCN_AUDIO_CUSHION_MS");
        const int ms = e ? atoi(e) : 100;
        return (size_t)DMA_RATE * std::clamp(ms, 10, 500) / 1000;
    }();
    return c;
}
static size_t ring_limit() { return ring_cushion() + DMA_RATE * 100 / 1000; }
static std::mutex g_ring_mutex;
static std::vector<int16_t> g_ring(DMA_RATE * 2);  // 1 second
static size_t g_ring_r, g_ring_w, g_ring_count;  // in frames
static double g_dma_pos;  // fractional read position for resampling
static bool g_ring_filling = true;  // silent until the cushion is (back) in hand
static double g_ring_avg;  // smoothed fill level, which the resampling rate steers by
static int g_stat_underruns;
static size_t g_stat_min_fill = SIZE_MAX;   // the lowest level a callback found, since asked

void audio_push_dma(const int16_t* samples_be, uint32_t frames) {
    std::lock_guard<std::mutex> lk(g_ring_mutex);
    size_t cap = g_ring.size() / 2;
    for (uint32_t i = 0; i < frames; i++) {
        // AX writes interleaved R, L (big endian)
        int16_t r = (int16_t)GCN_BSWAP16((uint16_t)samples_be[2 * i]);
        int16_t l = (int16_t)GCN_BSWAP16((uint16_t)samples_be[2 * i + 1]);
        if (g_ring_count == cap) { g_ring_r = (g_ring_r + 1) % cap; g_ring_count--; }  // drop oldest
        g_ring[2 * g_ring_w] = l;
        g_ring[2 * g_ring_w + 1] = r;
        g_ring_w = (g_ring_w + 1) % cap;
        g_ring_count++;
    }
}

// ---- DTK (DVD streaming ADPCM) ----
DtkState g_dtk;
// --no-music: the stream still runs, decodes and ends as it would, so the game sees
// what it expects of it; only its samples are left out of the mix.
static bool g_music_muted;
void audio_mute_music(bool muted) { g_music_muted = muted; }
std::mutex g_dtk_mutex;

static int16_t adp_decode(int32_t bits, int32_t q, int32_t& h1, int32_t& h2) {
    int32_t hist = 0;
    switch (q >> 4) {
    case 1: hist = h1 * 0x3c; break;
    case 2: hist = h1 * 0x73 - h2 * 0x34; break;
    case 3: hist = h1 * 0x62 - h2 * 0x37; break;
    }
    hist = std::clamp((hist + 0x20) >> 6, -0x200000, 0x1fffff);
    int32_t cur = (((int16_t)(bits << 12) >> (q & 0xf)) << 6) + hist;
    h2 = h1;
    h1 = cur;
    cur >>= 6;
    return (int16_t)std::clamp(cur, -0x8000, 0x7fff);
}

static std::vector<int16_t> g_dtk_buf;  // decoded stereo samples not yet consumed
static size_t g_dtk_buf_pos;
static double g_dtk_pos;  // fractional position for rate conversion

// Decode one 32-byte block (28 stereo samples). Caller holds g_dtk_mutex.
static bool dtk_decode_block() {
    if (!g_dtk.playing || g_dtk.len == 0) return false;
    if (g_dtk.cur >= g_dtk.start + g_dtk.len) {
        if (g_dtk.stop_at_end || g_dtk.next_len == 0) { g_dtk.playing = false; return false; }
        g_dtk.start = g_dtk.cur = g_dtk.next_start;
        g_dtk.len = g_dtk.next_len;
    }
    uint8_t blk[32];
    if (!iso_read(g_dtk.cur, blk, 32)) { g_dtk.playing = false; return false; }
    g_dtk.cur += 32;
    g_dtk_buf.erase(g_dtk_buf.begin(), g_dtk_buf.begin() + g_dtk_buf_pos);
    g_dtk_buf_pos = 0;
    for (int i = 0; i < 28; i++) {
        g_dtk_buf.push_back(adp_decode(blk[4 + i] & 0xF, blk[0], g_dtk.hist[0][0], g_dtk.hist[0][1]));
        g_dtk_buf.push_back(adp_decode(blk[4 + i] >> 4, blk[1], g_dtk.hist[1][0], g_dtk.hist[1][1]));
    }
    return true;
}

// For a frontend's stats: the underruns so far, and the lowest the ring has been, in
// milliseconds, since the last call (-1 if it has been refilling throughout).
void audio_ring_stats(int* underruns, int* min_fill_ms) {
    std::lock_guard<std::mutex> lk(g_ring_mutex);
    *underruns = g_stat_underruns;
    *min_fill_ms = g_stat_min_fill == SIZE_MAX ? -1 : (int)(g_stat_min_fill * 1000 / DMA_RATE);
    g_stat_min_fill = SIZE_MAX;
}

// ---- Mix one buffer ----
//
// Called from the backend's device callback, so it runs on an audio thread with a
// deadline: it takes two short locks and does no allocation beyond the DTK decode's
// amortised growth.
static void mix_stereo(int16_t* out, int frames) {
    // DMA part: resample 32k -> 48k
    {
        std::lock_guard<std::mutex> lk(g_ring_mutex);
        size_t cap = g_ring.size() / 2;
        // Far too much buffered means this side stalled. Cut back to the cushion once,
        // rather than shaving the excess off a little at every callback.
        if (g_ring_count > ring_limit()) {
            size_t drop = g_ring_count - ring_cushion();
            g_ring_r = (g_ring_r + drop) % cap;
            g_ring_count -= drop;
        }
        if (g_ring_filling && g_ring_count >= ring_cushion()) {
            g_ring_filling = false;
            g_ring_avg = (double)g_ring_count;
            g_dma_pos = 0;
        }
        // The guest's clock and the device's are not the same clock, so the level drifts.
        // Resample up to half a percent fast or slow to walk it back to the cushion, which
        // cannot be heard, where running dry or overflowing every few minutes could.
        if (!g_ring_filling) g_stat_min_fill = std::min(g_stat_min_fill, g_ring_count);
        g_ring_avg += ((double)g_ring_count - g_ring_avg) * 0.02;
        double trim = std::clamp((g_ring_avg - ring_cushion()) / ring_cushion() * 0.01, -0.005, 0.005);
        const double step = (double)DMA_RATE / OUT_RATE * (1.0 + trim);
        static const bool stats = getenv("GCN_AXSTATS") != nullptr;
        static int calls;
        if (stats && ++calls % 400 == 0)
            fprintf(stderr, "[ring] fill=%zu avg=%.0f trim=%+.3f%% underruns=%d\n", g_ring_count, g_ring_avg, trim * 100, g_stat_underruns);
        for (int i = 0; i < frames; i++) {
            int32_t l = 0, r = 0;
            // Out of samples: stay silent until the cushion is back. Playing each block as
            // it lands would run dry again at once, and a stream of short gaps is a buzz.
            if (!g_ring_filling && g_ring_count < 2) { g_ring_filling = true; g_stat_underruns++; }
            if (!g_ring_filling) {
                size_t a = g_ring_r, b = (g_ring_r + 1) % cap;
                double f = g_dma_pos;
                l = (int32_t)(g_ring[2 * a] * (1 - f) + g_ring[2 * b] * f);
                r = (int32_t)(g_ring[2 * a + 1] * (1 - f) + g_ring[2 * b + 1] * f);
                g_dma_pos += step;
                while (g_dma_pos >= 1.0 && g_ring_count > 1) {
                    g_dma_pos -= 1.0;
                    g_ring_r = (g_ring_r + 1) % cap;
                    g_ring_count--;
                }
            }
            out[2 * i] = (int16_t)l;
            out[2 * i + 1] = (int16_t)r;
        }
    }
    // DTK streaming music
    if (ai_stream_playing()) {
        std::lock_guard<std::mutex> lk(g_dtk_mutex);
        const double step = (double)ai_stream_rate() / OUT_RATE;
        int32_t vl = (int32_t)ai_volume_left(), vr = (int32_t)ai_volume_right();
        if (g_music_muted) vl = vr = 0;
        static double counter_frac;
        counter_frac += frames * step;
        uint32_t elapsed = (uint32_t)counter_frac;
        counter_frac -= elapsed;
        for (int i = 0; i < frames; i++) {
            if (g_dtk_buf_pos + 2 > g_dtk_buf.size() && !dtk_decode_block()) break;
            int32_t l = g_dtk_buf[g_dtk_buf_pos], r = g_dtk_buf[g_dtk_buf_pos + 1];
            out[2 * i] = (int16_t)std::clamp(out[2 * i] + l * vl / 255, -32768, 32767);
            out[2 * i + 1] = (int16_t)std::clamp(out[2 * i + 1] + r * vr / 255, -32768, 32767);
            g_dtk_pos += step;
            while (g_dtk_pos >= 1.0) {
                g_dtk_pos -= 1.0;
                g_dtk_buf_pos += 2;
                if (g_dtk_buf_pos + 2 > g_dtk_buf.size() && !dtk_decode_block()) break;
            }
        }
        ai_stream_advance(elapsed);
    }
}

// ---- Surround: a Pro Logic II style matrix decoder ----
//
// The console's output is two channels, which a game may have matrix-encoded; a receiver's
// decoder steers them to five speakers. Dolphin has one behind its DPL2 option (FreeSurround,
// a frequency-domain decoder; it runs only with the DSP emulated at a low level, not with its
// HLE), and played to a stereo device its 5.1 is mixed back down to two channels by its audio
// library (cubeb), which is what its players then hear. This is a time-domain active matrix decoder written from the published description of
// Pro Logic II (K. Gundry, "A New Active Matrix Decoder for Surround Sound", AES 19th
// International Conference, 2001): the passive matrix, steered by where the signal is
// dominant.
//
// Dominance comes from the powers of Lt, Rt, Lt+Rt and Lt-Rt, smoothed with two time
// constants (the fast one followed when the signal moves a long way, the slow one otherwise,
// as the paper's adaptive smoothing does). x = (Pl - Pr) / (Pl + Pr) is the left/right
// dominance and y = (Pc - Ps) / (Pc + Ps) the centre/surround one, with Pc and Ps the halved
// powers of the sum and difference; since Pl + Pr = Pc + Ps the point (x, y) lies in the
// unit circle, at its edge for one source alone and in the middle for a diffuse one. Its
// angle is the source's place on the matrix's circle (centre 0 degrees, left 90, the
// surround speakers at +-160.5 where the Pro Logic II encoder puts them, rear centre 180),
// and its radius how dominant it is. The signal along that direction is taken out of the
// passive matrix's outputs, by the square of how much it dominates, and panned at constant
// power between the speakers either side of it, each speaker keeping the polarity of its own
// side (a surround speaker in phase with its input channel, as the passive matrix has it), so
// that a source in the rear comes back out of phase when the 5.1 is mixed back to stereo.
// The passive matrix is scaled by sqrt(2/5) so that a diffuse input (equal, uncorrelated L
// and R) keeps its power across the five speakers, as a steered one does. Pro Logic II has no
// LFE output, nor does Dolphin's decoder as it sets it up: the LFE channel stays silent.
namespace {
enum { FL, FR, FC, LFE, SL, SR };
struct Surround {
    float fast[4], slow[4];   // smoothed powers: Lt, Rt, (Lt+Rt)/sqrt2, (Lt-Rt)/sqrt2
    float x, y;               // the steering point
};
Surround g_sur;
std::atomic<bool> g_surround_on{false};
bool g_surround_was_on;
// GCN_SURROUND_WAV=<file>: the decoder's six channels (FL FR FC LFE SL SR), raw 16-bit at
// 48 kHz, little endian, whatever the device takes.
FILE* const g_surround_wav = [] {
    const char* p = getenv("GCN_SURROUND_WAV");
    return p && *p ? fopen(p, "wb") : nullptr;
}();

constexpr float kPi = 3.14159265f;
constexpr float kRate = 48000.0f;
// One-pole coefficients, 1 / (tau * rate): power detection, then the steering itself.
constexpr float kFast = 1.0f / (0.005f * kRate), kSlow = 1.0f / (0.060f * kRate);
constexpr float kSteerFast = 1.0f / (0.010f * kRate), kSteerSlow = 1.0f / (0.120f * kRate);
constexpr float kPassive = 0.6325f;   // sqrt(2/5)
// The speakers round the matrix's circle in angle order from R, which comes again at the
// end, with their outputs.
constexpr float kSurroundAngle = 160.5f * kPi / 180;
const float kRing[6] = {-kPi / 2, 0, kPi / 2, kSurroundAngle, 2 * kPi - kSurroundAngle, 3 * kPi / 2};
const int kRingOut[6] = {FR, FC, FL, SL, SR, FR};

// The passive matrix, added to o.
void passive(float l, float r, float o[6], float g) {
    o[FL] += g * l;
    o[FR] += g * r;
    o[FC] += g * 0.7071f * (l + r);
    o[SL] += g * (0.8165f * l - 0.5774f * r);
    o[SR] += g * (0.8165f * r - 0.5774f * l);
}

// The sign a speaker gives the dominant signal: the left ones that of its Lt part, the right
// ones that of its Rt part (the centre is only ever between two positive ones).
float polarity(int speaker, float vl, float vr) {
    if (speaker == FL || speaker == SL) return vl < 0 ? -1.0f : 1.0f;
    if (speaker == FR || speaker == SR) return vr < 0 ? -1.0f : 1.0f;
    return 1.0f;
}

// One frame of stereo in (full scale 1), 5.1 out (FL FR FC LFE SL SR).
void decode(float l, float r, float o[6]) {
    Surround& s = g_sur;
    const float in[4] = {l * l, r * r, 0.5f * (l + r) * (l + r), 0.5f * (l - r) * (l - r)};
    for (int i = 0; i < 4; i++) {
        s.fast[i] += (in[i] - s.fast[i]) * kFast;
        s.slow[i] += (in[i] - s.slow[i]) * kSlow;
    }
    const float tf = s.fast[0] + s.fast[1] + 1e-12f, ts = s.slow[0] + s.slow[1] + 1e-12f;
    const float xf = (s.fast[0] - s.fast[1]) / tf, yf = (s.fast[2] - s.fast[3]) / tf;
    const float xs = (s.slow[0] - s.slow[1]) / ts, ys = (s.slow[2] - s.slow[3]) / ts;
    const bool moved = std::hypot(xf - xs, yf - ys) > 0.3f;
    const float k = moved ? kSteerFast : kSteerSlow;
    s.x += ((moved ? xf : xs) - s.x) * k;
    s.y += ((moved ? yf : ys) - s.y) * k;
    const float d = std::min(1.0f, std::hypot(s.x, s.y));
    for (int i = 0; i < 6; i++) o[i] = 0;
    passive(l, r, o, kPassive);
    if (d > 1e-3f) {
        // The dominant direction as the encoder's unit vector (cos b, sin b) in (Lt, Rt),
        // which sits at the matrix angle a = 90 degrees - 2b.
        const float b = 0.5f * std::atan2(s.y, s.x);
        const float vl = std::cos(b), vr = std::sin(b);
        const float dom = vl * l + vr * r;
        const float w = d * d;
        passive(dom * vl, dom * vr, o, -w * kPassive);
        const float a = kPi / 2 - 2 * b;   // in [-pi/2, 3pi/2)
        for (int j = 0; j < 5; j++) {
            if (a > kRing[j + 1]) continue;
            const float t = (a - kRing[j]) / (kRing[j + 1] - kRing[j]) * (kPi / 2);
            o[kRingOut[j]] += w * dom * polarity(kRingOut[j], vl, vr) * std::cos(t);
            o[kRingOut[j + 1]] += w * dom * polarity(kRingOut[j + 1], vl, vr) * std::sin(t);
            break;
        }
    }
}

// 5.1 mixed down for a two-channel device as cubeb does it for Dolphin's float 5.1: centre
// and each surround at -3 dB into their side (the LFE too, which is silent here), with no
// normalisation.
void downmix(const float o[6], float& l, float& r) {
    l = o[FL] + 0.7071f * o[FC] + 0.7071f * o[SL];
    r = o[FR] + 0.7071f * o[FC] + 0.7071f * o[SR];
}

int16_t to16(float v) { return (int16_t)std::clamp(std::lrint(v * 32768.0f), -32768L, 32767L); }
}  // namespace

void audio_set_surround(bool on) { g_surround_on = on; }
bool audio_surround() { return g_surround_on; }

// One buffer for a device with `channels` channels: 2, 6 (5.1: FL FR FC LFE BL BR) or 8 (7.1:
// FL FR FC LFE BL BR SL SR, where the surrounds go to the sides as Dolphin's 5.1 does and the
// backs are silent). Without the decoder a device with more than two gets the stereo on its
// front pair. The movie recorder and GCN_WAV take the stereo a two-channel device plays.
void audio_render_channels(int16_t* out, int frames, int channels) {
    const bool sur = g_surround_on;
    if (sur != g_surround_was_on) {
        g_sur = {};
        g_surround_was_on = sur;
    }
    if (!sur && channels == 2) {
        mix_stereo(out, frames);
        audio_wav_capture(out, frames);
        if (g_audio_tap) g_audio_tap(out, frames);
        return;
    }
    static std::vector<int16_t> st;   // only the device's callback thread renders
    st.resize((size_t)frames * 2);
    mix_stereo(st.data(), frames);
    for (int i = 0; i < frames; i++) {
        int16_t* f = out + (size_t)i * channels;
        if (!sur) {
            for (int c = 0; c < channels; c++) f[c] = c < 2 ? st[2 * i + c] : 0;
            continue;
        }
        float o[6], l, r;
        decode(st[2 * i] / 32768.0f, st[2 * i + 1] / 32768.0f, o);
        if (g_surround_wav) {
            int16_t six[6];
            for (int c = 0; c < 6; c++) six[c] = to16(o[c]);
            fwrite(six, sizeof(six), 1, g_surround_wav);
        }
        downmix(o, l, r);
        st[2 * i] = to16(l);
        st[2 * i + 1] = to16(r);
        if (channels == 2) {
            f[0] = st[2 * i];
            f[1] = st[2 * i + 1];
            continue;
        }
        for (int c = 0; c < channels; c++) f[c] = 0;
        for (int c = 0; c < 4; c++) f[c] = to16(o[c]);
        const int side = channels >= 8 ? 6 : 4;
        f[side] = to16(o[SL]);
        f[side + 1] = to16(o[SR]);
    }
    audio_wav_capture(st.data(), frames);
    if (g_audio_tap) g_audio_tap(st.data(), frames);
}

void audio_render(int16_t* out, int frames) { audio_render_channels(out, frames, 2); }

static FILE* g_wav;
static uint32_t g_wav_bytes;
static void wav_header(FILE* f, uint32_t data_bytes) {
    auto w32 = [&](uint32_t v) { fwrite(&v, 4, 1, f); };
    auto w16 = [&](uint16_t v) { fwrite(&v, 2, 1, f); };
    fseek(f, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, f); w32(36 + data_bytes); fwrite("WAVEfmt ", 1, 8, f);
    w32(16); w16(1); w16(2); w32(OUT_RATE); w32(OUT_RATE * 4); w16(4); w16(16);
    fwrite("data", 1, 4, f); w32(data_bytes);
    fseek(f, 0, SEEK_END);
}
void audio_wav_capture(const int16_t* s, int frames) {
    if (!g_wav) return;
    fwrite(s, 4, frames, g_wav);
    g_wav_bytes += frames * 4;
    wav_header(g_wav, g_wav_bytes);
}

// GCN_WAV=<path> records exactly what went to the device. Opened here rather than in a
// backend because it is the mix that is being captured, not the device.
void audio_open_wav() {
    if (const char* p = getenv("GCN_WAV")) { g_wav = fopen(p, "wb"); if (g_wav) wav_header(g_wav, 0); }
}
