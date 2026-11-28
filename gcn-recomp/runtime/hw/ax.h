#pragma once
#include <cstdint>

// The hash is the one dsp_hle.cpp logs at boot (the same as Dolphin's); it picks the version.
void ax_init(uint32_t ucode_hash);
void ax_process_cmdlist(uint32_t addr, uint16_t size);
