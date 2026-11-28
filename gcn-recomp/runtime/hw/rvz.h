// Dolphin's RVZ and WIA disc images, read in place (rvz.cpp). The build decodes them to
// an .iso for its own tools (recomp/rvz.py); this is for the runtime, so that an .rvz the
// player picks on the first-boot screen or names in settings.ini runs as it is.
#pragma once
#include <cstdint>
#include <string>

struct PlatFile;

// What keeps the runtime from reading an image whose first 0x60 bytes are `hdr` (an RVZ or
// WIA header), or "" when it can: a Wii disc, or a compression other than none or
// Zstandard (bzip2 and LZMA are left to the build's decoder).
std::string rvz_unsupported(const uint8_t* hdr);

// Opens `f` (an RVZ or WIA image) as the disc; false, with `err` set, when it cannot.
bool rvz_open(PlatFile* f, std::string& err);
// Reads the decoded disc, as iso_read does a plain image.
bool rvz_read(uint64_t offset, void* dst, uint32_t len);
