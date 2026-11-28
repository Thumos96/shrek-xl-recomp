// High-level emulation of the GameCube AX audio ucode: processes the command lists the
// AX library (or MusyX) sends, mixes voices from ARAM and writes the final 5ms stereo
// block that the AI DMA plays. Modelled on Dolphin's AX HLE, version for version.
#include "../runtime.h"
#include "ax.h"
#include <algorithm>
#include <initializer_list>
#include <map>
#include <string>

namespace {

constexpr int SPMS = 32;          // samples per millisecond (32 kHz)
constexpr int SPF = 5 * SPMS;     // samples per 5ms frame

int32_t g_left[SPF], g_right[SPF], g_surround[SPF];
int32_t g_auxa_l[SPF], g_auxa_r[SPF], g_auxa_s[SPF];
int32_t g_auxb_l[SPF], g_auxb_r[SPF], g_auxb_s[SPF];

// ---- parameter block (word indices into the big-endian u16 array) ----
enum {
    PB_NEXT_HI = 0, PB_NEXT_LO = 1, PB_SRC_TYPE = 4, PB_COEF_SELECT = 5, PB_MIXER_CONTROL = 6,
    PB_RUNNING = 7, PB_IS_STREAM = 8,
    PB_MIXER = 9,           // 18 words: (vol, delta) pairs for L, R, AuxA L/R, AuxB L/R, AuxB S, S, AuxA S
    PB_UPDATES = 34,        // num_updates[5], data_hi, data_lo
    PB_VOL = 50, PB_VOL_DELTA = 51,
    PB_LOOPING = 55, PB_FORMAT = 56, PB_LOOP_HI = 57, PB_LOOP_LO = 58, PB_END_HI = 59, PB_END_LO = 60,
    PB_CUR_HI = 61, PB_CUR_LO = 62,
    PB_COEFS = 63, PB_GAIN = 79, PB_PRED_SCALE = 80, PB_YN1 = 81, PB_YN2 = 82,
    PB_RATIO_HI = 83, PB_RATIO_LO = 84, PB_FRAC = 85, PB_LAST = 86,
    PB_LOOP_PRED_SCALE = 90, PB_LOOP_YN1 = 91, PB_LOOP_YN2 = 92,
    PB_ITD_ON = 27,
    PB_DPOP = 41,           // 9 words: the last sample mixed to main L, AuxA L, AuxB L, main R, ... AuxB S
    PB_LPF = 93,            // on, yn1, a0, b0 -- not in the 2001 version, whose loop counter is here
    PB_WORDS = 98,          // the most either version has before its padding
};

// Which version of AX this is, from the hash of the ucode the boot ROM loaded (dsp_hle.cpp;
// the same hash Dolphin's table uses). The 2001 version (4E8A8B21) has no low-pass filter
// in its parameter block and the first mixer-control layout; every later GameCube version
// has the filter, a mixer control with a bit per channel and the compressor command.
bool g_v2001;
int pb_words() { return g_v2001 ? 94 : 98; }
int pb_loop_counter() { return g_v2001 ? 93 : 97; }
uint32_t g_compressor_pos;  // frames of the compressor's release ramp still to apply
// Read on first use: the headset app sets its environment late.
bool axstats() { static const bool on = getenv("GCN_AXSTATS") != nullptr; return on; }
std::map<uint16_t, int> g_stat_mixer;  // GCN_AXSTATS: voice-frames run per mixer control word
uint32_t g_stat_cmds;                  // and which commands the lists used

struct PB {
    uint16_t w[PB_WORDS];
    uint32_t get32(int i) const { return ((uint32_t)w[i] << 16) | w[i + 1]; }
    void set32(int i, uint32_t v) { w[i] = (uint16_t)(v >> 16); w[i + 1] = (uint16_t)v; }
};

void read_pb(uint32_t addr, PB& pb) {
    for (int i = 0; i < pb_words(); i++) pb.w[i] = mem_r16(addr + 2 * i);
}
void write_pb(uint32_t addr, const PB& pb) {
    for (int i = 0; i < pb_words(); i++) mem_w16(addr + 2 * i, pb.w[i]);
}

inline uint8_t aram_byte(uint32_t a) { return g_aram[a & (ARAM_SIZE - 1)]; }

// The DSP "accelerator": fetches the next sample for a voice, handling ADPCM
// decoding, the end of the sample data and looping.
struct Accel {
    PB& pb;
    uint32_t cur, end, loop;
    uint16_t fmt;
    bool stopped = false;

    explicit Accel(PB& p) : pb(p), cur(p.get32(PB_CUR_HI)), end(p.get32(PB_END_HI)), loop(p.get32(PB_LOOP_HI)), fmt(p.w[PB_FORMAT]) {}

    int16_t sample() {
        if (stopped) return 0;
        int32_t val = 0;
        switch (fmt) {
        case 0x00: {  // 4-bit DSP ADPCM, addresses in nibbles
            if ((cur & 15) == 0) {
                pb.w[PB_PRED_SCALE] = aram_byte(cur >> 1);
                cur += 2;
            }
            uint16_t ps = pb.w[PB_PRED_SCALE];
            int scale = 1 << (ps & 0xF);
            int ci = (ps >> 4) & 7;
            int32_t c1 = (int16_t)pb.w[PB_COEFS + ci * 2], c2 = (int16_t)pb.w[PB_COEFS + ci * 2 + 1];
            uint8_t b = aram_byte(cur >> 1);
            int t = (cur & 1) ? (b & 0xF) : (b >> 4);
            if (t >= 8) t -= 16;
            int32_t yn1 = (int16_t)pb.w[PB_YN1], yn2 = (int16_t)pb.w[PB_YN2];
            val = scale * t + ((0x400 + c1 * yn1 + c2 * yn2) >> 11);
            val = std::clamp(val, -0x7FFF, 0x7FFF);
            pb.w[PB_YN2] = pb.w[PB_YN1];
            pb.w[PB_YN1] = (uint16_t)val;
            cur++;
            break;
        }
        case 0x0A:  // PCM16, addresses in samples
            val = (int16_t)((aram_byte(cur * 2) << 8) | aram_byte(cur * 2 + 1));
            pb.w[PB_YN2] = pb.w[PB_YN1];
            pb.w[PB_YN1] = (uint16_t)val;
            cur++;
            break;
        case 0x19:  // PCM8
            val = (int16_t)(aram_byte(cur) << 8);
            pb.w[PB_YN2] = pb.w[PB_YN1];
            pb.w[PB_YN1] = (uint16_t)val;
            cur++;
            break;
        default:
            stopped = true;
            return 0;
        }
        if (cur > end) {
            if (pb.w[PB_LOOPING]) {
                cur = loop;
                pb.w[PB_PRED_SCALE] = pb.w[PB_LOOP_PRED_SCALE];
                if (pb.w[PB_IS_STREAM] != 1) {
                    pb.w[PB_YN1] = pb.w[PB_LOOP_YN1];
                    pb.w[PB_YN2] = pb.w[PB_LOOP_YN2];
                } else {
                    pb.w[pb_loop_counter()]++;  // a stream counts its loops
                }
            } else {
                pb.w[PB_RUNNING] = 0;
                stopped = true;
            }
        }
        return (int16_t)val;
    }

    void finish() { pb.set32(PB_CUR_HI, cur); }
};

// The nine buses a voice can be mixed to, in the parameter block's order of (volume, delta)
// pairs, with where each keeps its depop value (the last sample mixed to it, which the AX
// library reads back to ramp out a voice that stopped).
enum Bus { MAIN_L, MAIN_R, AUXA_L, AUXA_R, AUXB_L, AUXB_R, AUXB_S, MAIN_S, AUXA_S, BUSES };
int32_t* const kBus[BUSES] = {g_left, g_right, g_auxa_l, g_auxa_r, g_auxb_l, g_auxb_r, g_auxb_s, g_surround, g_auxa_s};
constexpr int kDpop[BUSES] = {0, 3, 1, 4, 2, 5, 8, 6, 7};

// The mixer control word, as a bit per bus (on) and a bit per bus at 16 up (ramped).
constexpr uint32_t on(Bus b) { return 1u << b; }
constexpr uint32_t ramp(Bus b) { return 1u << (16 + b); }
uint32_t mixer_buses(uint16_t mc) {
    uint32_t m = 0;
    if (g_v2001) {
        // Main L/R always; bit0 AuxA, bit1 AuxB, bit2 surround (with the aux buses' too), bit3
        // every ramp. Bit4 selects Dolby Pro Logic II mixing, where the low bits mean
        // something else.
        m = on(MAIN_L) | on(MAIN_R);
        if (mc & 0x10) {
            if ((mc & 6) == 0) m |= on(AUXB_L) | on(AUXB_R);
            if ((mc & 7) == 1) m |= on(AUXA_L) | on(AUXA_R) | on(AUXA_S);
        } else {
            if (mc & 1) m |= on(AUXA_L) | on(AUXA_R);
            if (mc & 2) m |= on(AUXB_L) | on(AUXB_R);
            if (mc & 4) {
                m |= on(MAIN_S);
                if (mc & 1) m |= on(AUXA_S);
                if (mc & 2) m |= on(AUXB_S);
            }
        }
        if (mc & 8) m |= 0x1FFu << 16;
    } else {
        // A bit per bus, and the ramps by group. 0x4000 (Dolby Pro Logic II: AuxB's buses
        // take the surround input) is not modelled, as in Dolphin.
        if (mc & 0x0001) m |= on(MAIN_L);
        if (mc & 0x0002) m |= on(MAIN_R);
        if (mc & 0x0004) m |= on(MAIN_S);
        if (mc & 0x0008) m |= ramp(MAIN_L) | ramp(MAIN_R) | ramp(MAIN_S);
        if (mc & 0x0010) m |= on(AUXA_L);
        if (mc & 0x0020) m |= on(AUXA_R);
        if (mc & 0x0040) m |= ramp(AUXA_L) | ramp(AUXA_R);
        if (mc & 0x0080) m |= on(AUXA_S);
        if (mc & 0x0100) m |= ramp(AUXA_S);
        if (mc & 0x0200) m |= on(AUXB_L);
        if (mc & 0x0400) m |= on(AUXB_R);
        if (mc & 0x0800) m |= ramp(AUXB_L) | ramp(AUXB_R);
        if (mc & 0x1000) m |= on(AUXB_S);
        if (mc & 0x2000) m |= ramp(AUXB_S);
    }
    return m;
}

int16_t clamp16(int64_t v) { return (int16_t)std::clamp<int64_t>(v, -0x8000, 0x7FFF); }

void mix_add(int32_t* out, const int16_t* in, int n, PB& pb, Bus bus, bool ramp) {
    const int vol_idx = PB_MIXER + 2 * bus;
    uint16_t vol = pb.w[vol_idx];
    uint16_t delta = ramp ? pb.w[vol_idx + 1] : 0;
    int16_t s = 0;
    for (int i = 0; i < n; i++) {
        s = clamp16(((int64_t)in[i] * vol) >> 15);
        out[i] += s;
        vol += delta;
    }
    pb.w[vol_idx] = vol;
    if (n) pb.w[PB_DPOP + kDpop[bus]] = (uint16_t)s;
}

extern int g_stat_voices;
void process_voice(PB& pb, int offset) {
    if (pb.w[PB_RUNNING] != 1) return;
    if (offset == 0) { g_stat_voices++; if (axstats()) g_stat_mixer[pb.w[PB_MIXER_CONTROL]]++; }
    int16_t samples[SPMS];
    Accel acc(pb);
    // Sample rate conversion: linear interpolation, for the linear and polyphase modes alike.
    uint32_t ratio = pb.get32(PB_RATIO_HI);
    uint32_t pos = pb.w[PB_FRAC];
    int16_t* last = (int16_t*)&pb.w[PB_LAST];
    uint16_t src_type = pb.w[PB_SRC_TYPE];
    for (int i = 0; i < SPMS; i++) {
        int32_t frac = pos & 0xFFFF;
        if (src_type == 2) samples[i] = last[3];
        else samples[i] = (int16_t)(last[2] + (((last[3] - last[2]) * frac) >> 16));
        pos += ratio;
        while (pos >= 0x10000) {
            last[0] = last[1]; last[1] = last[2]; last[2] = last[3];
            last[3] = acc.sample();
            pos -= 0x10000;
        }
    }
    pb.w[PB_FRAC] = (uint16_t)pos;
    acc.finish();
    // Volume envelope: a signed volume on the GameCube.
    for (int i = 0; i < SPMS; i++) {
        const int16_t v = (int16_t)pb.w[PB_VOL];
        samples[i] = clamp16(((int32_t)samples[i] * v) >> 15);
        pb.w[PB_VOL] = (uint16_t)(v + (int16_t)pb.w[PB_VOL_DELTA]);
    }
    // One-pole low-pass filter, in the versions that have one.
    if (!g_v2001 && pb.w[PB_LPF]) {
        int16_t yn1 = (int16_t)pb.w[PB_LPF + 1];
        const int32_t a0 = pb.w[PB_LPF + 2], b0 = (int16_t)pb.w[PB_LPF + 3];
        for (int i = 0; i < SPMS; i++) yn1 = samples[i] = clamp16((a0 * samples[i] + b0 * yn1) >> 15);
        pb.w[PB_LPF + 1] = (uint16_t)yn1;
    }
    // The initial time delay (PB_ITD_ON) is not modelled, as in Dolphin.
    const uint32_t buses = mixer_buses(pb.w[PB_MIXER_CONTROL]);
    for (int b = 0; b < BUSES; b++)
        if (buses & on((Bus)b)) mix_add(kBus[b] + offset, samples, SPMS, pb, (Bus)b, buses & ramp((Bus)b));
}

void process_pb_list(uint32_t pb_addr) {
    PB pb;
    int guard = 0;
    while (pb_addr && guard++ < 256) {
        read_pb(pb_addr, pb);
        // Per-millisecond parameter updates: (word index, value) pairs.
        uint32_t upd = pb.get32(PB_UPDATES + 5);
        for (int ms = 0; ms < 5; ms++) {
            uint16_t n = pb.w[PB_UPDATES + ms];
            for (int k = 0; k < n; k++) {
                uint16_t idx = mem_r16(upd), val = mem_r16(upd + 2);
                upd += 4;
                if (idx < pb_words()) pb.w[idx] = val;
            }
            process_voice(pb, ms * SPMS);
        }
        write_pb(pb_addr, pb);
        pb_addr = pb.get32(PB_NEXT_HI);
    }
}

void write_bufs(uint32_t addr, std::initializer_list<int32_t*> bufs) {
    for (int32_t* b : bufs)
        for (int i = 0; i < SPF; i++, addr += 4) mem_w32(addr, (uint32_t)b[i]);
}
void add_bufs(uint32_t addr, std::initializer_list<int32_t*> bufs) {
    for (int32_t* b : bufs)
        for (int i = 0; i < SPF; i++, addr += 4) b[i] += (int32_t)mem_r32(addr);
}
void set_bufs(uint32_t addr, std::initializer_list<int32_t*> bufs) {
    for (int32_t* b : bufs)
        for (int i = 0; i < SPF; i++, addr += 4) b[i] = (int32_t)mem_r32(addr);
}

// Replace the main buffers with one downloaded mono buffer: L = R = in (0x07), or
// L = -in, R = in (0x11); surround cleared either way.
void set_main_from(uint32_t addr, bool opposite) {
    for (int i = 0; i < SPF; i++, addr += 4) {
        int32_t v = (int32_t)mem_r32(addr);
        g_left[i] = opposite ? -v : v;
        g_right[i] = v;
        g_surround[i] = 0;
    }
}

// 0x01: add nine downloaded buffers (main L/R/S, AuxA L/R/S, AuxB L/R/S, all read from
// the same address in turn) scaled by a volume per group.
void download_and_mix(uint32_t addr, uint16_t vol_main, uint16_t vol_auxa, uint16_t vol_auxb) {
    int32_t* groups[3][3] = {{g_left, g_right, g_surround}, {g_auxa_l, g_auxa_r, g_auxa_s}, {g_auxb_l, g_auxb_r, g_auxb_s}};
    uint16_t vols[3] = {vol_main, vol_auxa, vol_auxb};
    for (int g = 0; g < 3; g++) {
        uint32_t p = addr;
        for (int b = 0; b < 3; b++)
            for (int i = 0; i < SPF; i++, p += 4) groups[g][b][i] += (int32_t)(((int64_t)(int32_t)mem_r32(p) * vols[g]) >> 15);
    }
}

void setup(uint32_t addr) {
    int32_t* bufs[9] = {g_left, g_right, g_surround, g_auxa_l, g_auxa_r, g_auxa_s, g_auxb_l, g_auxb_r, g_auxb_s};
    for (int b = 0; b < 9; b++) {
        int32_t init = (int32_t)(((uint32_t)mem_r16(addr) << 16) | mem_r16(addr + 2));
        int16_t delta = (int16_t)mem_r16(addr + 4);
        addr += 6;
        for (int i = 0; i < SPF; i++) { bufs[b][i] = init; init += delta; }
    }
}

// 0x12: if main L or R passes the threshold anywhere in the frame, scale the frame by an
// attack ramp (a 5 ms table of 1.15 gains in main RAM, chosen by how far the last release
// had got) and start the release; otherwise keep stepping back through the release ramps,
// which follow the eleven attack ramps in the table.
void compressor(uint16_t threshold, uint16_t release_frames, uint32_t table) {
    bool triggered = false;
    for (int i = 0; i < SPF && !triggered; i++)
        triggered = std::abs(g_left[i]) > (int)threshold || std::abs(g_right[i]) > (int)threshold;
    constexpr uint32_t kFrameBytes = SPF * 2, kAttackRamps = 11;
    uint32_t offset;
    if (triggered) {
        offset = g_compressor_pos * kFrameBytes;
        g_compressor_pos = release_frames;
    } else if (g_compressor_pos) {
        --g_compressor_pos;
        offset = (kAttackRamps + g_compressor_pos) * kFrameBytes;
    } else {
        return;
    }
    for (int i = 0; i < SPF; i++) {
        const uint16_t gain = mem_r16(table + offset + 2 * i);
        g_left[i] = (int32_t)(((int64_t)g_left[i] * gain) >> 15);
        g_right[i] = (int32_t)(((int64_t)g_right[i] * gain) >> 15);
    }
}

int g_stat_voices, g_stat_frames, g_stat_peak;

void output(uint32_t surround_addr, uint32_t lr_addr) {
    for (int i = 0; i < SPF; i++) g_stat_peak = std::max(g_stat_peak, std::abs(g_left[i]));
    if (++g_stat_frames % 400 == 0 && axstats()) {
        std::string mixers, cmds;
        char b[24];
        for (auto& [mc, n] : g_stat_mixer) { snprintf(b, sizeof b, " %04X:%d", mc, n); mixers += b; }
        for (int c = 0; c < 32; c++) if (g_stat_cmds & (1u << c)) { snprintf(b, sizeof b, " %02X", c); cmds += b; }
        fprintf(stderr, "[ax] frames=%d voices(running, last frame)=%d peak=%d out=%08X v2001=%d\n", g_stat_frames, g_stat_voices, g_stat_peak, lr_addr, g_v2001 ? 1 : 0);
        fprintf(stderr, "[ax]   commands%s; mixer controls (voice-frames)%s\n", cmds.c_str(), mixers.c_str());
        g_stat_peak = 0;
        g_stat_mixer.clear();
        g_stat_cmds = 0;
    }
    for (int i = 0; i < SPF; i++) mem_w32(surround_addr + 4 * i, (uint32_t)g_surround[i]);
    for (int i = 0; i < SPF; i++) {
        int32_t l = clamp16(g_left[i]), r = clamp16(g_right[i]);
        mem_w16(lr_addr + 4 * i, (uint16_t)r);       // interleaved R, L
        mem_w16(lr_addr + 4 * i + 2, (uint16_t)l);
    }
}

}  // namespace

void ax_init(uint32_t ucode_hash) {
    g_v2001 = ucode_hash == 0x4E8A8B21;
    g_compressor_pos = 0;
}

void ax_process_cmdlist(uint32_t addr, uint16_t size) {
    uint32_t pb_addr = 0;
    uint32_t p = addr, end = addr + size + 64;
    auto rd = [&]() { uint16_t v = mem_r16(p); p += 2; return v; };
    auto rd32 = [&]() { uint32_t hi = rd(); return (hi << 16) | rd(); };
    for (int guard = 0; guard < 256 && p < end; guard++) {
        uint16_t cmd = rd();
        if (cmd < 32) g_stat_cmds |= 1u << cmd;
        switch (cmd) {
        case 0x00: setup(rd32()); break;
        case 0x01: { uint32_t a = rd32(); uint16_t vm = rd(), va = rd(), vb = rd(); download_and_mix(a, vm, va, vb); break; }
        case 0x02: pb_addr = rd32(); break;
        case 0x03: g_stat_voices = 0; process_pb_list(pb_addr); break;
        case 0x04: { uint32_t w = rd32(), r = rd32(); write_bufs(w, {g_auxa_l, g_auxa_r, g_auxa_s});
                     add_bufs(r, {g_left, g_right, g_surround}); break; }
        case 0x05: { uint32_t w = rd32(), r = rd32(); write_bufs(w, {g_auxb_l, g_auxb_r, g_auxb_s});
                     add_bufs(r, {g_left, g_right, g_surround}); break; }
        case 0x06: write_bufs(rd32(), {g_left, g_right, g_surround}); break;
        case 0x07: set_main_from(rd32(), false); break;
        case 0x08: p += 20; break;
        case 0x09: add_bufs(rd32(), {g_left, g_right, g_surround}); break;  // mix AuxB back in, nothing uploaded
        case 0x0A: case 0x0B: case 0x0C: break;
        case 0x0D: {  // continue in another command buffer: address, size
            uint32_t a = rd32();
            uint16_t sz = rd();
            p = a;
            end = a + sz + 64;
            break;
        }
        case 0x0E: { uint32_t s = rd32(), lr = rd32(); output(s, lr); break; }
        case 0x0F: return;
        case 0x10: {  // upload AuxB L/R, then download the CPU's version of them: add to main, keep as AuxB
            uint32_t up = rd32(), dl = rd32();
            write_bufs(up, {g_auxb_l, g_auxb_r});
            set_bufs(dl, {g_auxb_l, g_auxb_r});
            for (int i = 0; i < SPF; i++) { g_left[i] += g_auxb_l[i]; g_right[i] += g_auxb_r[i]; }
            break;
        }
        case 0x11: set_main_from(rd32(), true); break;
        case 0x12: {  // compressor: threshold, release frames, ramp table (not in the 2001 version)
            uint16_t threshold = rd(), frames = rd();
            uint32_t table = rd32();
            if (!g_v2001) compressor(threshold, frames, table);
            break;
        }
        case 0x13: {  // upload AuxA L/R/S and AuxB S; download and add main L, main R, AuxB L, AuxB R
            uint32_t auxa_up = rd32(), auxb_s_up = rd32(), main_l = rd32(), main_r = rd32(), auxb_l = rd32(), auxb_r = rd32();
            write_bufs(auxa_up, {g_auxa_l, g_auxa_r, g_auxa_s});
            write_bufs(auxb_s_up, {g_auxb_s});
            add_bufs(main_l, {g_left});
            add_bufs(main_r, {g_right});
            add_bufs(auxb_l, {g_auxb_l});
            add_bufs(auxb_r, {g_auxb_r});
            break;
        }
        default: {
            // Say so once, with the list itself, so a command this parser does not know
            // (or whose length it has wrong) can be identified.
            static int reported;
            if (reported++ < 2) {
                std::string words;
                for (uint32_t q = addr; q < addr + 2 * size && q < addr + 128; q += 2) {
                    char b[8]; snprintf(b, sizeof b, "%04X ", mem_r16(q)); words += b;
                }
                LOG(LOG_DSP, "AX: unknown command %04X at +%X in list %08X (%u words): %s", cmd, (unsigned)(p - 2 - addr), addr, size, words.c_str());
            }
            return;
        }
        }
    }
}
