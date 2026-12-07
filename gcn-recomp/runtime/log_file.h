// Debug > Save logs: everything the runtime prints, also written to a file a player can send
// with a bug report. See docs/diagnostics.md, "Logs".
#pragma once
#include <string>

// Starts copying stdout and stderr into <dir>/<date>-<time>.txt (the console still shows
// them) and removes all but the newest `keep` logs there. True when copying, already or now.
bool log_file_start(const char* dir, int keep);
// The file being written, or "" when none is.
const std::string& log_file_path();
