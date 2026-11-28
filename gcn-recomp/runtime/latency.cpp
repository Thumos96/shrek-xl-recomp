// GCN_LATENCY (latency.h).
#include "latency.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace lat {

static FILE* g_out;
static std::mutex g_mutex;   // the file

static bool init() {
    const char* e = getenv("GCN_LATENCY");
    if (!e || !*e || !strcmp(e, "0")) return false;
    g_out = fopen(!strcmp(e, "1") ? "latency.txt" : e, "w");
    if (!g_out) return false;
    fprintf(g_out, "# frame copy fe queued taken rendered gpu swap0 swap1 hash (us, steady clock)\n"
                   "# press event|sample|poll <us> <buttons> [guest frame]\n");
    return true;
}
bool on() {
    static const bool v = init();
    return v;
}

uint64_t now_us() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

static constexpr uint32_t kRing = 1024;
struct Row {
    std::atomic<uint32_t> n{0};
    std::atomic<uint64_t> t[kStages];
    std::atomic<uint64_t> hash{0};
};
static Row g_rows[kRing];
static uint32_t g_flushed;

static Row& row(uint32_t n) {
    Row& r = g_rows[n % kRing];
    // A stage of a frame the ring has not seen yet: the slot's old frame is long written.
    uint32_t old = r.n.load(std::memory_order_relaxed);
    if (old != n && r.n.compare_exchange_strong(old, n)) {
        for (auto& t : r.t) t.store(0, std::memory_order_relaxed);
        r.hash.store(0, std::memory_order_relaxed);
    }
    return r;
}

void frame(uint32_t n, Stage s, uint64_t t) {
    if (!on() || !n) return;
    row(n).t[s].store(t ? t : now_us(), std::memory_order_relaxed);
}
void frame_hash(uint32_t n, uint64_t h) {
    if (!on() || !n) return;
    row(n).hash.store(h, std::memory_order_relaxed);
}

void flush(uint32_t n) {
    if (!on()) return;
    std::lock_guard<std::mutex> lk(g_mutex);
    if (n > g_flushed + kRing / 2) g_flushed = n - kRing / 2;
    for (; g_flushed < n; g_flushed++) {
        const uint32_t f = g_flushed + 1;
        Row& r = g_rows[f % kRing];
        if (r.n.load() != f || !r.t[Swap1].load()) continue;   // not presented
        fprintf(g_out, "%u", f);
        for (auto& t : r.t) fprintf(g_out, " %llu", (unsigned long long)t.load());
        fprintf(g_out, " %016llx\n", (unsigned long long)r.hash.load());
    }
    fflush(g_out);
}

static void press(const char* what, uint16_t buttons, int64_t frame) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (frame >= 0) fprintf(g_out, "press %s %llu %04x %lld\n", what, (unsigned long long)now_us(), buttons, (long long)frame);
    else fprintf(g_out, "press %s %llu %04x\n", what, (unsigned long long)now_us(), buttons);
}
void press_event() {
    if (on()) press("event", 0, -1);
}
void sample_tick() {
    if (!on()) return;
    static uint64_t last, report;
    static double sum, sum2;
    static uint32_t n;
    const uint64_t t = now_us();
    if (last) {
        const double gap = (t - last) / 1000.0;
        sum += gap;
        sum2 += gap * gap;
        n++;
    }
    last = t;
    if (!report) report = t;
    if (t - report >= 5000000 && sum > 0) {
        // A press lands at a random moment, inside a gap with a chance in proportion to its
        // length, and waits on average half of it: sum(gap^2) / (2 sum(gap)).
        fprintf(stderr, "[latency] pad set %u times in %.1f s, every %.2f ms; a press waits %.2f ms for it on average\n",
                n, sum / 1000.0, sum / n, sum2 / (2.0 * sum));
        report = t;
        sum = sum2 = 0;
        n = 0;
    }
}

void press_sample(uint16_t buttons) {
    static uint16_t last;
    if (!on()) return;
    if (buttons & ~last) press("sample", buttons, -1);
    last = buttons;
}
void press_poll(uint16_t buttons, uint32_t guest_frame) {
    static uint16_t last;
    if (!on()) return;
    if (buttons & ~last) press("poll", buttons, guest_frame);
    last = buttons;
}

}  // namespace lat
