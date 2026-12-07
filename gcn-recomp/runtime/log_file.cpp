// Debug > Save logs (log_file.h). The copying itself is the platform's (plat_tee_output):
// stdout and stderr are pointed at a pipe that a thread drains into the console and the file,
// so every message reaches the file without each one being changed. A crash report printed
// by the fault handler goes the same way, and plat_exit_now waits for it to land.
#include "log_file.h"
#include "platform.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <system_error>
#include <vector>

namespace {
std::string g_path;

// The newest `keep` .txt files in `dir` stay; older ones go. Named by date and time, so the
// names sort by age.
void prune(const std::string& dir, int keep) {
    std::error_code ec;
    std::vector<std::filesystem::path> logs;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec))
        if (e.is_regular_file(ec) && e.path().extension() == ".txt") logs.push_back(e.path());
    if ((int)logs.size() <= keep) return;
    std::sort(logs.begin(), logs.end());
    for (size_t i = 0; i + (size_t)keep < logs.size(); i++) std::filesystem::remove(logs[i], ec);
}
}  // namespace

bool log_file_start(const char* dir, int keep) {
    if (!g_path.empty()) return true;
    plat_make_dirs(dir);
    char stamp[32];
    const time_t now = time(nullptr);
    strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", localtime(&now));
    const std::string path = std::string(dir) + "/" + stamp + ".txt";
    if (!plat_tee_output(path.c_str())) {
        fprintf(stderr, "[log] could not write %s\n", path.c_str());
        return false;
    }
    g_path = path;
    // An ordinary exit (return from main, exit()) waits for the copy too.
    atexit([] { plat_tee_flush(1000); });
    prune(dir, keep);
    return true;
}

const std::string& log_file_path() { return g_path; }
