// Texture dumping and custom textures (texture packs), named as Dolphin names them so that
// a pack made for a game under Dolphin loads here as it is. See docs/graphics.md, "Texture
// packs". The front end (texture.cpp) names each texture it decodes and hands it here; the
// dumps are written, and the pack's PNGs read and their mips made, on worker threads, and
// a replacement reaches the renderer either with the texture (TexData::custom) or later
// (texpack_take_ready).
#pragma once
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace gx {

struct TexData;

// A replacement texture: RGBA8 levels, rows top first, each level half the last (at least
// 1). `lod_shift` is log2 of its width over the original's: what the sampler's LOD range is
// moved by, so that the game's LOD clamps still name the same detail.
struct CustomTex {
    uint32_t width = 0, height = 0;
    std::vector<std::vector<uint32_t>> levels;
    float lod_shift = 0.0f;
    // A DDS the GL samples as it is: its GL format (kGlBC*), its DdsFormat, and its levels'
    // blocks in place of `levels`. gl_format 0 otherwise.
    uint32_t gl_format = 0, dds_format = 0;
    std::vector<std::vector<uint8_t>> blocks;
};

// What Dolphin names a texture by: tex1_{w}x{h}[_m]_{tex}[_{tlut}]_{fmt}.
struct TexPackName {
    uint32_t width, height, fmt;
    bool mipmapped;     // TX_SETMODE0's mip filter is on (Dolphin's `_m`)
    uint64_t tex;       // XXH64 of level 0's bytes, block-padded, as they are in RAM
    bool has_tlut;      // CI4, CI8, CI14X2
    uint64_t tlut;      // XXH64 of the palette entries from the lowest index used to the highest
    std::string str(bool wildcard_tlut = false, bool flip_m = false) const;
};

// Turns dumping, loading and prefetching on or off; from any thread. A change to `load`
// (and dumping turned on) has the texture cache drop what it holds at its next lookup, so
// that every texture is named, and replaced or put back, again.
void texpack_set(bool dump, bool load, bool prefetch);
bool texpack_dump_on();
bool texpack_load_on();
// Either on: texture_lookup names what it decodes only then.
bool texpack_active();
// Changes whenever the texture cache must drop everything (texpack_set, a pack's index
// read). The front end compares it at each lookup.
uint32_t texpack_generation();

// The front end, for each texture it decodes while texpack_active(): dumps it (once per
// name) and, with loading on, sets td->custom when the pack has it decoded already, or
// asks for it to be decoded and hands it over through texpack_take_ready.
TexPackName texpack_name(const uint8_t* level0, uint32_t level0_bytes, const uint8_t* tlut, uint32_t tlut_entries,
                         uint32_t fmt, uint32_t w, uint32_t h, bool mipmapped);
void texpack_new_texture(const TexPackName& n, const std::shared_ptr<TexData>& td);
// Lets go of decoded replacements not asked for in a while (without prefetch). The front
// end calls it with its frame counter.
void texpack_trim(uint32_t frame);
// Once a frame, from the front end: GCN_TEXPACK_AT (diagnostics.md).
void texpack_tick(uint32_t frame);

// Replacements decoded since the last call, for textures already sent to the renderer: the
// renderer swaps each in for the texture of that id, if it still has it.
struct TexReady {
    uint32_t id;
    uint32_t orig_levels;   // the original's level count (1: the sampler takes no mips)
    std::shared_ptr<const CustomTex> tex;
};
void texpack_take_ready(std::vector<TexReady>& out);

// Waits (up to `ms`) for the dumps asked for to be written: before a normal exit.
void texpack_finish(int ms = 10000);

// For the options menu: what the pack folder holds and how far loading has got.
std::string texpack_status();

uint64_t xxh64(const void* data, size_t len, uint64_t seed);

// Which block formats the GL samples (GL_EXT_texture_compression_s3tc: BC1-BC3;
// GL_ARB/EXT_texture_compression_bptc: BC7); a DDS in another is decoded to RGBA8 on the
// worker threads. The renderer says once it has a GL.
void texpack_set_compressed_formats(bool s3tc, bool bptc);
// The GL's names for them (GL_COMPRESSED_RGBA_S3TC_DXT1/3/5_EXT, GL_COMPRESSED_RGBA_BPTC_UNORM).
constexpr uint32_t kGlBC1 = 0x83F1, kGlBC2 = 0x83F2, kGlBC3 = 0x83F3, kGlBC7 = 0x8E8C;

// DDS (dds.cpp): a file's levels as it holds them, biggest first, each either blocks or,
// for kDdsRGBA8, texels in R, G, B, A byte order.
enum DdsFormat : uint32_t { kDdsRGBA8 = 0, kDdsBC1, kDdsBC2, kDdsBC3, kDdsBC7 };
struct DdsImage {
    uint32_t width = 0, height = 0, format = kDdsRGBA8;
    std::vector<std::vector<uint8_t>> levels;
};
bool dds_read(const std::filesystem::path& path, DdsImage& img, std::string& err);
bool dds_decode(const uint8_t* data, size_t n, DdsImage& img, std::string& err);
size_t dds_level_size(uint32_t fmt, uint32_t w, uint32_t h);
// One level, w x h texels, to RGBA8.
void bc_decode_level(uint32_t fmt, const uint8_t* src, uint32_t w, uint32_t h, uint8_t* rgba);

// PNG, RGBA8 rows top first. The writer compresses (fixed-code deflate with LZ77 and the
// PNG filters); the reader takes greyscale, RGB, palette, and either with alpha, at every
// bit depth the format allows, interlaced (Adam7) or not. False, with `err` set, for
// anything it cannot read.
bool png_write_rgba(const std::filesystem::path& path, const uint8_t* rgba, uint32_t w, uint32_t h);
bool png_read_rgba(const std::filesystem::path& path, std::vector<uint8_t>& rgba, uint32_t& w, uint32_t& h, std::string& err);
bool png_decode_rgba(const uint8_t* data, size_t n, std::vector<uint8_t>& rgba, uint32_t& w, uint32_t& h, std::string& err);

}  // namespace gx
