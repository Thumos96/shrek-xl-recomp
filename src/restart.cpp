// The game starts a new game (and returns from its attract loop) by restarting the
// console. At every boot it calls OSSetSaveRegion(0x810FFE88, 0x81100000) (8000D620),
// then reads back what the previous run left there (800047B4, when OSGetResetCode says
// "restart") and clears it. Before restarting, it copies its state into that range
// (800048B4, then OSResetSystem).
//
// On the console a restart keeps main RAM, and the SDK's restart path tells the next
// boot's OSInit to spare the save region when it clears the arena. Ask the runtime for
// both: keep RAM, and copy the save region from where this game's SDK keeps it, the two
// small-data variables OSSetSaveRegion (80041AC4) stores into: -0x6C00 and -0x6BFC from
// r13, the small-data base 0x80487B00.
#include "runtime.h"

namespace {
struct RestartKeepsRam {
    RestartKeepsRam() {
        set_restart_keeps_ram(true);
        set_restart_save_region(0x80480F00, 0x80480F04);
    }
} g_restart_keeps_ram;
}
