// kbm_glyphs - makes kbm_glyphs.bin: keyboard / mouse pictures for the game's button prompts (R61).
//
//   kbm_glyphs <game packfiles folder> <output kbm_glyphs.bin> [preview folder]
//
// rex_setup.ps1 builds and runs this on the player's PC. It reads the button textures from the player's own game
// files (HUD sprite sheets in interface-backend.peg, px_btn* textures in px_base / px_pause_menu_base, the button
// characters of the px_thin fonts), draws keycaps / mouse / arrow-key pictures over the controller buttons for each
// control context (menus, on foot, in a vehicle, character creator) - drawn here from scratch, with a built-in pixel
// font - re-encodes the changed DXT blocks and writes them. The output holds parts of the game's textures, so it is
// made on the player's PC and never committed. rex/src/kbm_glyphs.cpp swaps the pictures in at run time.
//
// The approach, the file formats it reads (packfile, peg, vf3, Xenos tiling) and where the controller buttons sit in
// the textures come from Saints Reborn by Whompay (Apache 2.0; tools/glyphgen, see THIRD_PARTY_NOTICES.md). This
// code, the pictures and the output format are ours.
//
// Output (little-endian): "SRKB", u32 version 1, u32 texture count, u32 versions (1 original + 4 contexts);
// per texture: char[48] label, u32 size, u32 block count, u32 flags (bit 0 = small: found by its first 64 bytes),
// 4096 bytes: the texture's first 4 KB as the game has it (to find it in memory), u32 block offsets[count],
// then per version 16 bytes per block.
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#include "stb_image.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

[[noreturn]] void Fail(const std::string& message) {
  std::fprintf(stderr, "kbm_glyphs: %s\n", message.c_str());
  std::exit(1);
}

uint32_t Be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint16_t Be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
std::string Lower(std::string s) {
  for (char& c : s) c = char(std::tolower((unsigned char)c));
  return s;
}

// The game's zlib streams aren't closed (all data, but no final block - an unfinished stream that zlib itself
// accepts); stb_image wants a proper end, so an empty final block (bits 1 01 + end code = bytes 03 00) and room for
// the checksum are added.
bool Inflate(const uint8_t* in, size_t in_size, uint8_t* out, size_t out_size) {
  std::vector<uint8_t> padded(in, in + in_size);
  padded.insert(padded.end(), {0x03, 0x00, 0, 0, 0, 0});
  return stbi_zlib_decode_buffer((char*)out, int(out_size), (const char*)padded.data(), int(padded.size())) ==
         int(out_size);
}

// ---- packfile (.vpp_xbox2, version 3, big-endian, sections 2048-aligned) ----------------------------------------
// Header: magic 0x51890ACE, version 3; 0x14C flags (bit 0 compressed, bit 1 condensed = one zlib stream), 0x154 file
// count, 0x15C directory size, 0x160 names size, 0x164 condensed size, 0x168 condensed stored size. Directory at
// 0x800, 28 bytes per file: name offset, -, offset (uncompressed, aligned), hash, size, compressed size, -.
std::string ReadPackfileEntry(const fs::path& path, const std::string& want) {
  std::ifstream in(path, std::ios::binary);
  if (!in) Fail("cannot open " + path.string());
  std::vector<uint8_t> d((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (d.size() < 0x800 || Be32(&d[0]) != 0x51890ACE || Be32(&d[4]) != 3) Fail(path.string() + " is not a packfile");
  auto align = [](uint64_t x) { return (x + 2047) & ~uint64_t(2047); };
  const uint32_t flags = Be32(&d[0x14C]), count = Be32(&d[0x154]);
  const bool compressed = flags & 1, condensed = flags & 2;
  const uint64_t names = align(0x800 + uint64_t(Be32(&d[0x15C])));
  const uint64_t data = align(names + Be32(&d[0x160]));
  uint64_t stored = data;
  std::vector<uint8_t> blob;
  if (condensed) {
    const uint32_t size = Be32(&d[0x164]), stored_size = compressed ? Be32(&d[0x168]) : size;
    if (data + stored_size > d.size()) Fail(path.string() + " is truncated");
    blob.resize(size);
    if (!compressed) {
      std::memcpy(blob.data(), &d[data], size);
    } else if (!Inflate(&d[data], stored_size, blob.data(), size)) {
      Fail("cannot decompress " + path.string());
    }
  }
  for (uint32_t i = 0; i < count; ++i) {
    const uint8_t* e = &d[0x800 + size_t(i) * 28];
    const uint64_t name_at = names + Be32(e);
    if (name_at >= d.size()) Fail(path.string() + ": damaged name table");
    const std::string name((const char*)&d[name_at], strnlen((const char*)&d[name_at], d.size() - name_at));
    const uint32_t offset = Be32(e + 8), size = Be32(e + 16), csize = Be32(e + 20);
    const uint64_t at = compressed && !condensed ? stored : data + offset;
    if (compressed && !condensed) stored = align(stored + csize);
    if (Lower(name) != Lower(want)) continue;
    std::string out(size, '\0');
    if (condensed) {
      if (uint64_t(offset) + size > blob.size()) Fail(want + ": outside the packfile");
      std::memcpy(out.data(), &blob[offset], size);
    } else if (!compressed) {
      if (at + size > d.size()) Fail(want + ": outside the packfile");
      std::memcpy(out.data(), &d[at], size);
    } else {
      if (at + csize > d.size()) Fail(want + ": outside the packfile");
      if (!Inflate(&d[at], csize, (uint8_t*)out.data(), size))
        Fail("cannot decompress " + want);
    }
    return out;
  }
  Fail(want + " not found in " + path.string());
}

// ---- peg (texture pack): u16 count at 0x10, 0x48-byte entries from 0x18: u32 data offset, u16 width, height,
// format (0x191 DXT3, 0x192 DXT5), ..., name at +0x16 (48 bytes). ------------------------------------------------
struct PegTex {
  std::string name;
  uint32_t offset;
  int w, h, fmt;
};
std::vector<PegTex> PegTextures(const std::string& peg) {
  const auto* d = (const uint8_t*)peg.data();
  if (peg.size() < 0x18) Fail("peg file too small");
  std::vector<PegTex> out;
  const unsigned count = Be16(d + 0x10);
  for (unsigned j = 0; j < count; ++j) {
    const size_t e = 0x18 + size_t(j) * 0x48;
    if (e + 0x48 > peg.size()) break;
    std::string nm((const char*)d + e + 0x16, 0x30);
    nm = nm.substr(0, nm.find('\0'));
    while (!nm.empty() && nm.front() >= 1 && nm.front() < 32) nm.erase(nm.begin());
    while (!nm.empty() && nm.back() >= 1 && nm.back() < 32) nm.pop_back();
    out.push_back({nm, Be32(d + e), Be16(d + e + 4), Be16(d + e + 6), Be16(d + e + 8)});
  }
  return out;
}

// ---- vf3 font: cells of characters (x, y, width). -----------------------------------------------------------------
std::map<int, std::array<int, 3>> FontCells(const std::string& f) {
  const auto* d = (const uint8_t*)f.data();
  const uint32_t n = Be32(d + 8), first = Be32(d + 12), nk = Be32(d + 0x20);
  const size_t rec = 0xBC + size_t(nk) * 4, xo = rec + size_t(n) * 16, yo = xo + size_t(n) * 4;
  if (yo + size_t(n) * 4 > f.size()) Fail("damaged font file");
  std::map<int, std::array<int, 3>> cells;
  for (uint32_t i = 0; i < n; ++i)
    cells[int(first + i)] = {int(Be32(d + xo + i * 4)), int(Be32(d + yo + i * 4)), int(Be32(d + rec + i * 16 + 4))};
  return cells;
}

// ---- Xenos tiling (4x4 blocks of 16 bytes) and DXT3 / DXT5 ----------------------------------------------------------
uint64_t Tiled(uint64_t x, uint64_t y, uint64_t w, unsigned lb) {
  const uint64_t aw = (w + 31) & ~uint64_t(31);
  const uint64_t macro = ((x >> 5) + (y >> 5) * (aw >> 5)) << (lb + 7);
  const uint64_t micro = ((x & 7) + ((y & 6) << 2)) << lb;
  const uint64_t off = macro + ((micro & ~uint64_t(15)) << 1) + (micro & 15) + ((y & 8) << (3 + lb)) + ((y & 1) << 4);
  return (((off & ~uint64_t(511)) << 3) + ((off & 448) << 2) + (off & 63) + ((y & 16) << 7) +
          (((((y & 8) >> 2) + (x >> 3)) & 3) << 6)) >> lb;
}
void Swap16(uint8_t* b) {
  for (int i = 0; i < 16; i += 2) std::swap(b[i], b[i + 1]);
}

struct Image {
  int w = 0, h = 0;
  std::vector<uint8_t> px;  // RGBA
  uint8_t* At(int x, int y) { return &px[(size_t(y) * w + x) * 4]; }
};

std::array<int, 3> Rgb565(unsigned c) {
  return {int(((c >> 11) & 31) * 255 / 31), int(((c >> 5) & 63) * 255 / 63), int((c & 31) * 255 / 31)};
}

void DecodeBlock(const uint8_t* src, int fmt, uint8_t out[16][4]) {
  uint8_t b[16];
  std::memcpy(b, src, 16);
  Swap16(b);
  const unsigned c0 = b[8] | b[9] << 8, c1 = b[10] | b[11] << 8;
  const uint32_t idx = b[12] | b[13] << 8 | b[14] << 16 | uint32_t(b[15]) << 24;
  std::array<std::array<int, 3>, 4> p{Rgb565(c0), Rgb565(c1)};
  for (int k = 0; k < 3; ++k) {
    p[2][k] = (2 * p[0][k] + p[1][k]) / 3;
    p[3][k] = (p[0][k] + 2 * p[1][k]) / 3;
  }
  int alpha[16];
  if (fmt == 0x191) {
    for (int i = 0; i < 16; ++i) alpha[i] = ((b[i / 2] >> (4 * (i & 1))) & 15) * 17;
  } else {
    const int a0 = b[0], a1 = b[1];
    uint64_t bits = 0;
    for (int i = 0; i < 6; ++i) bits |= uint64_t(b[2 + i]) << (8 * i);
    int pal[8] = {a0, a1};
    if (a0 > a1) {
      for (int i = 0; i < 6; ++i) pal[2 + i] = ((6 - i) * a0 + (i + 1) * a1) / 7;
    } else {
      for (int i = 0; i < 4; ++i) pal[2 + i] = ((4 - i) * a0 + (i + 1) * a1) / 5;
      pal[6] = 0;
      pal[7] = 255;
    }
    for (int i = 0; i < 16; ++i) alpha[i] = pal[(bits >> (3 * i)) & 7];
  }
  for (int i = 0; i < 16; ++i) {
    const auto& c = p[(idx >> (2 * i)) & 3];
    out[i][0] = uint8_t(c[0]);
    out[i][1] = uint8_t(c[1]);
    out[i][2] = uint8_t(c[2]);
    out[i][3] = uint8_t(alpha[i]);
  }
}

unsigned To565(double r, double g, double b) {
  auto q = [](double v, int max) { return int(std::clamp(v, 0.0, 255.0) * max / 255.0 + 0.5); };
  return unsigned(q(r, 31) << 11 | q(g, 63) << 5 | q(b, 31));
}

// Colour half: endpoints at the ends of the colours' principal axis (power iteration), visible pixels only.
void EncodeColour(const uint8_t px[16][4], uint8_t out[8]) {
  int sel[16], n = 0;
  for (int i = 0; i < 16; ++i)
    if (px[i][3] > 8) sel[n++] = i;
  if (n == 0)
    for (int i = 0; i < 16; ++i) sel[n++] = i;
  double mean[3] = {0, 0, 0};
  for (int i = 0; i < n; ++i)
    for (int k = 0; k < 3; ++k) mean[k] += px[sel[i]][k] / double(n);
  double cov[3][3] = {};
  for (int i = 0; i < n; ++i)
    for (int r = 0; r < 3; ++r)
      for (int c = 0; c < 3; ++c) cov[r][c] += (px[sel[i]][r] - mean[r]) * (px[sel[i]][c] - mean[c]);
  double axis[3] = {1, 1, 1};
  for (int it = 0; it < 16; ++it) {
    double v[3];
    for (int r = 0; r < 3; ++r) v[r] = cov[r][0] * axis[0] + cov[r][1] * axis[1] + cov[r][2] * axis[2];
    const double len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (len < 1e-9) break;
    for (int r = 0; r < 3; ++r) axis[r] = v[r] / len;
  }
  double lo = 1e9, hi = -1e9;
  for (int i = 0; i < n; ++i) {
    const double t = (px[sel[i]][0] - mean[0]) * axis[0] + (px[sel[i]][1] - mean[1]) * axis[1] +
                     (px[sel[i]][2] - mean[2]) * axis[2];
    lo = std::min(lo, t);
    hi = std::max(hi, t);
  }
  unsigned c0 = To565(mean[0] + axis[0] * hi, mean[1] + axis[1] * hi, mean[2] + axis[2] * hi);
  unsigned c1 = To565(mean[0] + axis[0] * lo, mean[1] + axis[1] * lo, mean[2] + axis[2] * lo);
  if (c0 < c1) std::swap(c0, c1);
  if (c0 == c1 && c0 > 0) --c1;  // keep the 4-colour mode (c0 > c1)
  std::array<std::array<int, 3>, 4> pal{Rgb565(c0), Rgb565(c1)};
  for (int k = 0; k < 3; ++k) {
    pal[2][k] = (2 * pal[0][k] + pal[1][k]) / 3;
    pal[3][k] = (pal[0][k] + 2 * pal[1][k]) / 3;
  }
  uint32_t idx = 0;
  for (int i = 0; i < 16; ++i) {
    int best = 0, best_d = 1 << 30;
    for (int j = 0; j < 4; ++j) {
      int d = 0;
      for (int k = 0; k < 3; ++k) d += (px[i][k] - pal[j][k]) * (px[i][k] - pal[j][k]);
      if (d < best_d) best = j, best_d = d;
    }
    idx |= uint32_t(best) << (2 * i);
  }
  out[0] = uint8_t(c0);
  out[1] = uint8_t(c0 >> 8);
  out[2] = uint8_t(c1);
  out[3] = uint8_t(c1 >> 8);
  for (int i = 0; i < 4; ++i) out[4 + i] = uint8_t(idx >> (8 * i));
}

void EncodeBlock(const uint8_t px[16][4], int fmt, uint8_t out[16]) {
  if (fmt == 0x191) {
    for (int i = 0; i < 8; ++i)
      out[i] = uint8_t((px[2 * i][3] + 8) / 17 | ((px[2 * i + 1][3] + 8) / 17) << 4);
  } else {
    int a0 = 0, a1 = 255;
    for (int i = 0; i < 16; ++i) a0 = std::max<int>(a0, px[i][3]), a1 = std::min<int>(a1, px[i][3]);
    if (a0 == a1) a0 == 255 ? --a1 : ++a0;
    int pal[8] = {a0, a1};
    for (int i = 1; i < 7; ++i) pal[1 + i] = ((7 - i) * a0 + i * a1) / 7;
    uint64_t bits = 0;
    for (int i = 0; i < 16; ++i) {
      int best = 0;
      for (int j = 1; j < 8; ++j)
        if (std::abs(pal[j] - px[i][3]) < std::abs(pal[best] - px[i][3])) best = j;
      bits |= uint64_t(best) << (3 * i);
    }
    out[0] = uint8_t(a0);
    out[1] = uint8_t(a1);
    for (int i = 0; i < 6; ++i) out[2 + i] = uint8_t(bits >> (8 * i));
  }
  EncodeColour(px, out + 8);
  Swap16(out);
}

Image Decode(const std::string& data, int w, int h, int fmt) {
  Image img{w, h, std::vector<uint8_t>(size_t(w) * h * 4)};
  for (int by = 0; by < h / 4; ++by)
    for (int bx = 0; bx < w / 4; ++bx) {
      const uint64_t o = Tiled(bx, by, w / 4, 4) * 16;
      if (o + 16 > data.size()) Fail("texture data too short");
      uint8_t px[16][4];
      DecodeBlock((const uint8_t*)data.data() + o, fmt, px);
      for (int i = 0; i < 16; ++i) std::memcpy(img.At(bx * 4 + i % 4, by * 4 + i / 4), px[i], 4);
    }
  return img;
}

// ---- pictures (drawn here; 4x supersampled, then averaged) --------------------------------------------------------
// 5 x 7 pixel font: one row per value, bit 4 = left column.
const std::map<char, std::array<uint8_t, 7>> kFont = {
    {'A', {14, 17, 17, 31, 17, 17, 17}}, {'B', {30, 17, 17, 30, 17, 17, 30}}, {'C', {14, 17, 16, 16, 16, 17, 14}},
    {'D', {28, 18, 17, 17, 17, 18, 28}}, {'E', {31, 16, 16, 30, 16, 16, 31}}, {'F', {31, 16, 16, 30, 16, 16, 16}},
    {'G', {14, 17, 16, 23, 17, 17, 15}}, {'H', {17, 17, 17, 31, 17, 17, 17}}, {'I', {14, 4, 4, 4, 4, 4, 14}},
    {'J', {7, 2, 2, 2, 2, 18, 12}},      {'K', {17, 18, 20, 24, 20, 18, 17}}, {'L', {16, 16, 16, 16, 16, 16, 31}},
    {'M', {17, 27, 21, 21, 17, 17, 17}}, {'N', {17, 17, 25, 21, 19, 17, 17}}, {'O', {14, 17, 17, 17, 17, 17, 14}},
    {'P', {30, 17, 17, 30, 16, 16, 16}}, {'Q', {14, 17, 17, 17, 21, 18, 13}}, {'R', {30, 17, 17, 30, 20, 18, 17}},
    {'S', {15, 16, 16, 14, 1, 1, 30}},   {'T', {31, 4, 4, 4, 4, 4, 4}},       {'U', {17, 17, 17, 17, 17, 17, 14}},
    {'V', {17, 17, 17, 17, 17, 10, 4}},  {'W', {17, 17, 17, 21, 21, 21, 10}}, {'X', {17, 17, 10, 4, 10, 17, 17}},
    {'Y', {17, 17, 10, 4, 4, 4, 4}},     {'Z', {31, 1, 2, 4, 8, 16, 31}},     {'/', {1, 2, 2, 4, 8, 8, 16}},
};

constexpr int kSS = 4;  // supersampling

struct Canvas {
  int w, h;  // in supersampled pixels
  std::vector<float> px;  // premultiplied RGBA, 0..1
  Canvas(int fw, int fh) : w(fw * kSS), h(fh * kSS), px(size_t(w) * h * 4, 0.0f) {}
  void Put(int x, int y, const float c[4]) {
    if (x < 0 || y < 0 || x >= w || y >= h) return;
    float* d = &px[(size_t(y) * w + x) * 4];  // premultiplied "over"
    for (int k = 0; k < 3; ++k) d[k] = c[k] * c[3] + d[k] * (1 - c[3]);
    d[3] = c[3] + d[3] * (1 - c[3]);
  }
  // Rounded rectangle (supersampled units), filled.
  void RoundRect(double x0, double y0, double x1, double y1, double r, const float c[4]) {
    for (int y = int(y0); y < int(std::ceil(y1)); ++y)
      for (int x = int(x0); x < int(std::ceil(x1)); ++x) {
        const double cx = std::clamp(x + 0.5, x0 + r, x1 - r), cy = std::clamp(y + 0.5, y0 + r, y1 - r);
        if ((x + 0.5 - cx) * (x + 0.5 - cx) + (y + 0.5 - cy) * (y + 0.5 - cy) <= r * r) Put(x, y, c);
      }
  }
  void Ellipse(double cx, double cy, double rx, double ry, const float c[4]) {
    for (int y = int(cy - ry); y <= int(cy + ry); ++y)
      for (int x = int(cx - rx); x <= int(cx + rx); ++x) {
        const double dx = (x + 0.5 - cx) / rx, dy = (y + 0.5 - cy) / ry;
        if (dx * dx + dy * dy <= 1) Put(x, y, c);
      }
  }
  void Triangle(double ax, double ay, double bx, double by, double cx, double cy, const float c[4]) {
    for (int y = int(std::min({ay, by, cy})); y <= int(std::max({ay, by, cy})); ++y)
      for (int x = int(std::min({ax, bx, cx})); x <= int(std::max({ax, bx, cx})); ++x) {
        const double px_ = x + 0.5, py = y + 0.5;
        const double d1 = (px_ - bx) * (ay - by) - (ax - bx) * (py - by);
        const double d2 = (px_ - cx) * (by - cy) - (bx - cx) * (py - cy);
        const double d3 = (px_ - ax) * (cy - ay) - (cx - ax) * (py - ay);
        const bool neg = d1 < 0 || d2 < 0 || d3 < 0, pos = d1 > 0 || d2 > 0 || d3 > 0;
        if (!(neg && pos)) Put(x, y, c);
      }
  }
  // Text centred in a box, as large as fits (pixel font, cell = 6 x 8 font pixels).
  void Text(const std::string& s, double x0, double y0, double x1, double y1, const float c[4]) {
    const double cols = 6.0 * s.size() - 1, scale = std::min((x1 - x0) / cols, (y1 - y0) / 7.0);
    const double tx = (x0 + x1 - cols * scale) / 2, ty = (y0 + y1 - 7 * scale) / 2;
    for (size_t i = 0; i < s.size(); ++i) {
      auto it = kFont.find(s[i]);
      if (it == kFont.end()) continue;
      for (int r = 0; r < 7; ++r)
        for (int b = 0; b < 5; ++b)
          if (it->second[r] & (16 >> b)) {
            const double gx = tx + (6 * i + b) * scale, gy = ty + r * scale;
            for (int y = int(gy); y < int(std::ceil(gy + scale)); ++y)
              for (int x = int(gx); x < int(std::ceil(gx + scale)); ++x) Put(x, y, c);
          }
    }
  }
  Image Down() const {
    Image img{w / kSS, h / kSS, std::vector<uint8_t>(size_t(w / kSS) * (h / kSS) * 4)};
    for (int y = 0; y < img.h; ++y)
      for (int x = 0; x < img.w; ++x) {
        float s[4] = {0, 0, 0, 0};
        for (int sy = 0; sy < kSS; ++sy)
          for (int sx = 0; sx < kSS; ++sx)
            for (int k = 0; k < 4; ++k) s[k] += px[((size_t(y * kSS + sy)) * w + x * kSS + sx) * 4 + k];
        const float a = s[3] / (kSS * kSS);
        uint8_t* d = img.At(x, y);
        for (int k = 0; k < 3; ++k) d[k] = uint8_t(std::clamp(a > 0 ? s[k] / s[3] : 0.0f, 0.0f, 1.0f) * 255 + 0.5f);
        d[3] = uint8_t(std::clamp(a, 0.0f, 1.0f) * 255 + 0.5f);
      }
    return img;
  }
};

const float kInk[4] = {0.10f, 0.10f, 0.11f, 1}, kCap[4] = {0.93f, 0.93f, 0.92f, 1},
            kEdge[4] = {0.18f, 0.18f, 0.20f, 1}, kHot[4] = {1.0f, 0.62f, 0.10f, 1}, kWhite[4] = {1, 1, 1, 1};

// A key cap with a label (or an arrow), filling the box (supersampled units).
void KeyCap(Canvas& cv, double x0, double y0, double x1, double y1, const std::string& label, int arrow = -1) {
  const double s = std::min(x1 - x0, y1 - y0), edge = std::max(1.0 * kSS, s * 0.07), r = s * 0.2;
  cv.RoundRect(x0, y0, x1, y1, r, kEdge);
  cv.RoundRect(x0 + edge, y0 + edge, x1 - edge, y1 - edge * 1.8, std::max(0.0, r - edge), kCap);
  const double ix0 = x0 + edge * 2, iy0 = y0 + edge * 2, ix1 = x1 - edge * 2, iy1 = y1 - edge * 2.6;
  if (arrow >= 0) {  // 0 up, 1 down, 2 left, 3 right
    const double cx = (ix0 + ix1) / 2, cy = (iy0 + iy1) / 2, a = std::min(ix1 - ix0, iy1 - iy0) * 0.38;
    if (arrow == 0) cv.Triangle(cx, cy - a, cx - a, cy + a * 0.7, cx + a, cy + a * 0.7, kInk);
    if (arrow == 1) cv.Triangle(cx, cy + a, cx - a, cy - a * 0.7, cx + a, cy - a * 0.7, kInk);
    if (arrow == 2) cv.Triangle(cx - a, cy, cx + a * 0.7, cy - a, cx + a * 0.7, cy + a, kInk);
    if (arrow == 3) cv.Triangle(cx + a, cy, cx - a * 0.7, cy - a, cx - a * 0.7, cy + a, kInk);
  } else {
    // Short labels get a sensible size, long ones use the width.
    const double pad = label.size() <= 1 ? (iy1 - iy0) * 0.12 : 0;
    cv.Text(label, ix0, iy0 + pad, ix1, iy1 - pad, kInk);
  }
}

// What a controller button is shown as, per context.
struct Spec {
  std::string kind;   // key, plate, mouse, arrows
  std::string label;  // key / plate text; mouse: left, right, move; arrows: up / down / left / right letters
  bool off = false;   // the "not available" version of a button
};

Image Draw(const Spec& sp, int w, int h) {
  Canvas cv(w, h);
  const double W = cv.w, H = cv.h, m = kSS * 1.0;
  if (sp.kind == "key") {
    // Wide keys (labels) use the whole box; single letters a square key.
    double kw = sp.label.size() > 1 ? W - 2 * m : std::min(W, H) - 2 * m, kh = std::min(H - 2 * m, kw * 1.05);
    if (sp.label.size() > 1) kh = std::min(H - 2 * m, std::max(kh, H * 0.7));
    KeyCap(cv, (W - kw) / 2, (H - kh) / 2, (W + kw) / 2, (H + kh) / 2, sp.label);
  } else if (sp.kind == "plate") {
    const double pw = W - 2 * m, ph = std::min(H - 2 * m, pw * 0.75);
    cv.RoundRect(m, (H - ph) / 2, m + pw, (H + ph) / 2, ph * 0.3, kEdge);
    cv.RoundRect(m + kSS, (H - ph) / 2 + kSS, m + pw - kSS, (H + ph) / 2 - kSS, ph * 0.25, kInk);
    cv.Text(sp.label, m + pw * 0.2, (H - ph) / 2 + ph * 0.2, m + pw * 0.8, (H + ph) / 2 - ph * 0.2, kWhite);
  } else if (sp.kind == "mouse") {
    const double rx = std::min(W * 0.36, H * 0.3), ry = H * 0.44, cx = W / 2, cy = H / 2;
    const double e = std::max(1.0 * kSS, rx * 0.16);
    cv.Ellipse(cx, cy, rx, ry, kEdge);
    cv.Ellipse(cx, cy, rx - e, ry - e, kCap);
    const double split = cy - ry * 0.12;  // buttons above, body below
    if (sp.label == "left" || sp.label == "right") {
      Canvas hot(w, h);  // the pressed button: the top-left / top-right quarter of the body
      hot.Ellipse(cx, cy, rx - e, ry - e, kHot);
      for (int y = 0; y < cv.h; ++y)
        for (int x = 0; x < cv.w; ++x) {
          const bool in = y < split && (sp.label == "left" ? x < cx : x >= cx);
          const float* s = &hot.px[(size_t(y) * cv.w + x) * 4];
          if (in && s[3] > 0) cv.Put(x, y, kHot);
        }
    }
    for (int y = int(cy - ry); y < int(split); ++y)
      for (int x = int(cx - e / 2); x < int(cx + e / 2); ++x) cv.Put(x, y, kEdge);
    for (int x = int(cx - rx); x < int(cx + rx); ++x)
      for (int y = int(split - e / 2); y < int(split + e / 2); ++y) {
        const double dx = (x + 0.5 - cx) / rx, dy = (y + 0.5 - cy) / ry;
        if (dx * dx + dy * dy <= 1) cv.Put(x, y, kEdge);
      }
    if (sp.label == "move") {  // four small arrows on the body
      const double bx = cx, by = cy + ry * 0.42, a = rx * 0.28;
      cv.Triangle(bx, by - a * 1.6, bx - a * 0.6, by - a * 0.7, bx + a * 0.6, by - a * 0.7, kInk);
      cv.Triangle(bx, by + a * 1.6, bx - a * 0.6, by + a * 0.7, bx + a * 0.6, by + a * 0.7, kInk);
      cv.Triangle(bx - a * 1.6, by, bx - a * 0.7, by - a * 0.6, bx - a * 0.7, by + a * 0.6, kInk);
      cv.Triangle(bx + a * 1.6, by, bx + a * 0.7, by - a * 0.6, bx + a * 0.7, by + a * 0.6, kInk);
    }
  } else if (sp.kind == "arrows") {
    std::vector<int> dirs;
    for (char c : sp.label) dirs.push_back(c == 'u' ? 0 : c == 'd' ? 1 : c == 'l' ? 2 : 3);
    if (dirs.size() == 4) {  // inverted T
      const double kw = (W - 2 * m) / 3, kh = std::min((H - 2 * m) / 2, kw * 1.1), top = (H - 2 * kh) / 2;
      KeyCap(cv, m + kw, top, m + 2 * kw, top + kh, "", 0);
      KeyCap(cv, m, top + kh, m + kw, top + 2 * kh, "", 2);
      KeyCap(cv, m + kw, top + kh, m + 2 * kw, top + 2 * kh, "", 1);
      KeyCap(cv, m + 2 * kw, top + kh, m + 3 * kw, top + 2 * kh, "", 3);
    } else if (dirs.size() == 2 && dirs[0] <= 1) {  // up / down stacked
      const double kh = (H - 2 * m) / 2, kw = std::min(W - 2 * m, kh * 1.1), left = (W - kw) / 2;
      KeyCap(cv, left, m, left + kw, m + kh, "", dirs[0]);
      KeyCap(cv, left, m + kh, left + kw, m + 2 * kh, "", dirs[1]);
    } else if (dirs.size() == 2) {  // left / right side by side
      const double kw = (W - 2 * m) / 2, kh = std::min(H - 2 * m, kw * 1.1), top = (H - kh) / 2;
      KeyCap(cv, m, top, m + kw, top + kh, "", dirs[0]);
      KeyCap(cv, m + kw, top, m + 2 * kw, top + kh, "", dirs[1]);
    } else if (dirs.size() == 1) {
      const double k = std::min(W, H) - 2 * m;
      KeyCap(cv, (W - k) / 2, (H - k) / 2, (W + k) / 2, (H + k) / 2, "", dirs[0]);
    }
  }
  Image img = cv.Down();
  if (sp.off)
    for (size_t i = 0; i < img.px.size(); i += 4) {
      const uint8_t g = uint8_t((img.px[i] + img.px[i + 1] + img.px[i + 2]) / 3);
      img.px[i] = img.px[i + 1] = img.px[i + 2] = g;
      img.px[i + 3] = uint8_t(img.px[i + 3] / 2);
    }
  return img;
}

// ---- what goes where (contexts in the order rex/src/kbm_glyphs.cpp numbers them) ---------------------------------
// The keys match rex/src/kbm_layout.cpp (Saints Reborn's layout).
const char* const kContexts[] = {"menu", "foot", "vehicle", "creator"};
using Map = std::map<std::string, Spec>;
const Spec kArrows4{"arrows", "uldr"};
const std::map<std::string, Map> kMaps = {
    {"menu",
     {{"a", {"key", "ENTER"}}, {"b", {"key", "ESC"}}, {"select", {"key", "TAB"}}, {"x", {"key", "X"}},
      {"y", {"key", "Y"}}, {"lt", {"plate", "Q"}}, {"rt", {"plate", "E"}}, {"lt_tab", {"plate", "Q"}},
      {"rt_tab", {"plate", "E"}}, {"ls", {"mouse", "move"}}, {"rs", {"mouse", "move"}}, {"dpad", kArrows4}}},
    {"foot",
     {{"a", {"key", "R"}}, {"b", {"key", "Q"}}, {"x", {"key", "SPACE"}}, {"y", {"key", "E"}}, {"lb", {"key", "F"}},
      {"rb", {"key", "SHIFT"}}, {"lt", {"mouse", "right"}}, {"rt", {"mouse", "left"}}, {"ls", {"mouse", "move"}},
      {"rs", {"mouse", "move"}}, {"dpad", kArrows4}, {"select", {"key", "TAB"}},
      {"lt_tab", {"plate", "Q"}}, {"rt_tab", {"plate", "E"}}}},  // tab pictures only show in menus
    {"vehicle",
     {{"a", {"key", "W"}}, {"b", {"key", "Q"}}, {"x", {"key", "S"}}, {"y", {"key", "E"}}, {"lb", {"key", "Z"}},
      {"rb", {"key", "C"}}, {"lt", {"key", "SPACE"}}, {"rt", {"mouse", "left"}}, {"ls", {"mouse", "move"}},
      {"rs", {"mouse", "move"}}, {"dpad", kArrows4}, {"select", {"key", "TAB"}},
      {"lt_tab", {"plate", "Q"}}, {"rt_tab", {"plate", "E"}}}},  // tab pictures only show in menus
    {"creator",
     {{"a", {"mouse", "left"}}, {"b", {"mouse", "right"}}, {"y", {"key", "Y"}}, {"x", {"key", "X"}},
      {"lt", {"plate", "Q"}}, {"rt", {"plate", "E"}}, {"lt_tab", {"plate", "Q"}}, {"rt_tab", {"plate", "E"}},
      {"ls", {"key", "W/S"}}, {"rs", {"mouse", "move"}}, {"dpad", {"arrows", "ud"}}}},
};
// D-pad pictures that show particular directions keep showing those.
const std::map<std::string, std::string> kDpadDirs = {{"dpad_up", "u"},       {"dpad_down", "d"},
                                                      {"dpad_left", "l"},     {"dpad_right", "r"},
                                                      {"dpad_updown", "ud"},  {"dpad_leftright", "lr"}};

bool SpecFor(const std::string& ctx, const std::string& name, Spec& out) {
  const Map& m = kMaps.at(ctx);
  const bool off = name.size() > 4 && name.compare(name.size() - 4, 4, "_off") == 0;
  const std::string base = off ? name.substr(0, name.size() - 4) : name;
  if (base.rfind("dpad", 0) == 0) {
    auto it = m.find("dpad");
    if (it == m.end()) return false;
    auto d = kDpadDirs.find(base);
    out = d == kDpadDirs.end() ? it->second : Spec{"arrows", d->second};
  } else {
    auto it = m.find(base);
    if (it == m.end()) return false;
    out = it->second;
  }
  out.off = off;
  return true;
}

// HUD sprites in interface-backend.peg_xbox2: sheet, button, x, y, w, h.
struct Sprite {
  const char* sheet;
  const char* name;
  int x, y, w, h;
};
const Sprite kSprites[] = {
    {"hud_sheet_15", "ls", 4, 386, 39, 39},       {"hud_sheet_15", "rs", 49, 386, 39, 39},
    {"hud_sheet_15", "lb", 93, 386, 39, 29},      {"hud_sheet_15", "rb", 137, 386, 39, 29},
    {"hud_sheet_15", "lt", 94, 420, 37, 29},      {"hud_sheet_15", "rt", 137, 420, 37, 29},
    {"hud_sheet_15", "lt_tab", 22, 438, 39, 26},  {"hud_sheet_15", "rt_tab", 2, 477, 40, 26},
    {"hud_sheet_15", "a", 68, 457, 28, 27},       {"hud_sheet_15", "a_off", 102, 457, 28, 27},
    {"hud_sheet_15", "b", 136, 457, 28, 27},      {"hud_sheet_15", "b_off", 170, 459, 28, 27},
    {"hud_sheet_15", "x", 204, 459, 28, 27},      {"hud_sheet_15", "x_off", 238, 459, 28, 27},
    {"hud_sheet_02", "y", 476, 391, 28, 27},      {"hud_sheet_02", "y_off", 480, 427, 28, 27},
    {"hud_sheet_02", "dpad_updown", 387, 387, 39, 41}, {"hud_sheet_02", "dpad_leftright", 430, 388, 40, 39},
    {"hud_sheet_02", "dpad_down", 391, 432, 39, 39},   {"hud_sheet_02", "dpad_right", 435, 432, 39, 39},
    {"hud_sheet_02", "dpad", 259, 452, 39, 39},        {"hud_sheet_02", "dpad_up", 303, 451, 39, 40},
    {"hud_sheet_02", "dpad_left", 346, 452, 40, 39},   {"hud_sheet_01", "ls", 300, 396, 43, 44},
    {"hud_sheet_01", "rs", 460, 460, 43, 44},          {"hud_sheet_01", "dpad", 112, 400, 31, 31},
    {"hud_sheet_10", "a", 106, 107, 48, 48},           {"hud_sheet_10", "b", 166, 107, 48, 48},
    {"hud_sheet_10", "x", 106, 167, 48, 48},           {"hud_sheet_10", "y", 166, 167, 48, 48},
    {"hud_sheet_10", "ls", 437, 106, 56, 56},          {"hud_sheet_10", "ls", 137, 324, 25, 26},
    {"hud_sheet_10", "ls", 178, 324, 26, 26},          {"hud_sheet_10", "x", 215, 324, 24, 26},
};
// Button textures in px_base / px_pause_menu_base.
const std::map<std::string, std::string> kPxButtons = {
    {"px_btna.tga", "a"},          {"px_btnb.tga", "b"},           {"px_btnx.tga", "x"},
    {"px_btny.tga", "y"},          {"px_btnl1.tga", "lb"},         {"px_btnr1.tga", "rb"},
    {"px_btnl1b.tga", "lb"},       {"px_btnr1b.tga", "rb"},        {"px_btnl2.tga", "lt"},
    {"px_btnr2.tga", "rt"},        {"px_btnthumbl.tga", "ls"},     {"px_btnthumbr.tga", "rs"},
    {"px_btnselect.tga", "select"}, {"px_btnaroall4.tga", "dpad"}, {"px_btnaroup.tga", "dpad_up"},
    {"px_btnarodown.tga", "dpad_down"}, {"px_btnaroleft.tga", "dpad_left"}, {"px_btnaroright.tga", "dpad_right"},
    {"px_btnaroupdwn.tga", "dpad_updown"}, {"px_btnarolftrght.tga", "dpad_leftright"}};
// Button characters in the px_thin fonts.
const std::map<int, std::string> kFontIcons = {{0x7F, "a"},  {0x81, "b"},  {0x82, "y"},  {0x83, "x"},
                                               {0x84, "lt"}, {0x86, "rt"}, {0x87, "lb"}, {0x88, "rb"},
                                               {0x89, "ls"}, {0x8B, "rs"}, {0x9B, "dpad"}};

struct Rect {
  std::string name;
  int x, y, w, h;
};
struct Texture {
  std::string label;
  std::string data;  // as in the game (tiled, big-endian 16-bit)
  int w, h, fmt;
  bool small, dark;  // dark: font outline / shadow layer (keep only the shape)
  std::vector<Rect> rects;
};

void Put32(std::string& out, uint32_t v) {
  for (int i = 0; i < 4; ++i) out.push_back(char(v >> (8 * i)));
}

void WritePam(const fs::path& path, const Image& img) {
  std::ofstream f(path, std::ios::binary);
  f << "P7\nWIDTH " << img.w << "\nHEIGHT " << img.h << "\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n";
  f.write((const char*)img.px.data(), std::streamsize(img.px.size()));
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 3 && argc != 4) {
    std::fprintf(stderr, "usage: kbm_glyphs <game packfiles folder> <output kbm_glyphs.bin> [preview folder]\n");
    return 2;
  }
  const fs::path packs = argv[1], out_path = argv[2];
  const fs::path preview = argc == 4 ? fs::path(argv[3]) : fs::path();
  const fs::path pegs = packs / "pegfiles.vpp_xbox2", fonts = packs / "misc.vpp_xbox2";

  std::vector<Texture> list;
  {  // HUD sprite sheets
    const std::string backend = ReadPackfileEntry(pegs, "interface-backend.peg_xbox2");
    const auto texs = PegTextures(backend);
    std::set<std::string> sheets;
    for (const Sprite& s : kSprites) sheets.insert(s.sheet);
    for (const std::string& sheet : sheets) {
      const PegTex* t = nullptr;
      for (const PegTex& p : texs)
        if (p.name == sheet + ".tga") t = &p;
      if (!t) Fail(sheet + " not found (unsupported game version?)");
      const size_t size = size_t((t->w + 127) / 128 * 128 / 4) * ((t->h + 127) / 128 * 128 / 4) * 16;
      if (t->offset + size > backend.size()) Fail(sheet + ": data missing");
      Texture tex{sheet, backend.substr(t->offset, size), t->w, t->h, t->fmt, false, false, {}};
      for (const Sprite& s : kSprites)
        if (sheet == s.sheet) tex.rects.push_back({s.name, s.x, s.y, s.w, s.h});
      list.push_back(std::move(tex));
    }
  }
  {  // px_btn* textures (each its own small texture)
    std::set<std::string> seen;
    for (const char* pegname : {"px_base", "px_pause_menu_base"}) {
      const std::string peg = ReadPackfileEntry(pegs, std::string(pegname) + ".peg_xbox2");
      for (const PegTex& t : PegTextures(peg)) {
        auto it = kPxButtons.find(t.name);
        if (it == kPxButtons.end() || t.fmt != 0x191 || t.offset + 0x4000 > peg.size()) continue;
        std::string data = peg.substr(t.offset, 0x4000);
        if (!seen.insert(data).second) continue;
        list.push_back({std::string(pegname) + ":" + t.name.substr(0, t.name.size() - 4), data, t.w, t.h, t.fmt,
                        true, false, {{it->second, 0, 0, t.w, t.h}}});
      }
    }
  }
  for (const char* base : {"px_thin", "px_thinoutline", "px_thinvar"}) {  // button characters in the fonts
    const auto cells = FontCells(ReadPackfileEntry(fonts, std::string(base) + ".vf3_xbox2"));
    std::vector<int> ys;
    for (auto& [c, v] : cells)
      if (v[0] != 0xFFFF) ys.push_back(v[1]);
    std::sort(ys.begin(), ys.end());
    ys.erase(std::unique(ys.begin(), ys.end()), ys.end());
    int row_h = 1 << 30;
    for (size_t i = 1; i < ys.size(); ++i) row_h = std::min(row_h, ys[i] - ys[i - 1] - 1);
    const std::string peg = ReadPackfileEntry(fonts, std::string(base) + ".peg_xbox2");
    const PegTex t = PegTextures(peg).at(0);
    const size_t size = size_t(t.w / 4) * (t.h / 4) * 16;
    if (t.offset + size > peg.size()) Fail(std::string(base) + ": data missing");
    Texture tex{base, peg.substr(t.offset, size), t.w, t.h, t.fmt, false, std::string(base) != "px_thin", {}};
    for (auto& [c, name] : kFontIcons) {
      auto it = cells.find(c);
      if (it == cells.end() || it->second[2] < 12 || it->second[0] == 0xFFFF) continue;
      tex.rects.push_back({name, it->second[0], it->second[1], it->second[2], row_h});
    }
    list.push_back(std::move(tex));
  }

  constexpr int kContextCount = 4;
  std::string out = "SRKB";
  Put32(out, 1);
  Put32(out, uint32_t(list.size()));
  Put32(out, kContextCount + 1);
  std::map<std::string, Image> drawn;
  if (!preview.empty()) fs::create_directories(preview);
  for (const Texture& t : list) {
    if (t.fmt != 0x191 && t.fmt != 0x192) Fail(t.label + ": unsupported texture format");
    if (t.data.size() < 4096) Fail(t.label + ": texture too small");
    const Image orig = Decode(t.data, t.w, t.h, t.fmt);
    std::vector<Image> versions;
    std::set<std::pair<int, int>> blocks;  // (by, bx)
    for (int c = 0; c < kContextCount; ++c) {
      Image v = orig;
      for (const Rect& r : t.rects) {
        Spec sp;
        if (!SpecFor(kContexts[c], r.name, sp)) continue;
        if (r.x < 0 || r.y < 0 || r.x + r.w > t.w || r.y + r.h > t.h) Fail(t.label + ": button outside the texture");
        const std::string key = sp.kind + "|" + sp.label + "|" + std::to_string(sp.off) + "|" +
                                std::to_string(r.w) + "x" + std::to_string(r.h);
        auto it = drawn.find(key);
        if (it == drawn.end()) it = drawn.emplace(key, Draw(sp, r.w, r.h)).first;
        for (int y = 0; y < r.h; ++y)
          for (int x = 0; x < r.w; ++x) {
            uint8_t* d = v.At(r.x + x, r.y + y);
            std::memcpy(d, it->second.At(x, y), 4);
            if (t.dark) d[0] = d[1] = d[2] = 0;  // outline / shadow layer: shape only
          }
        for (int by = r.y / 4; by <= (r.y + r.h - 1) / 4; ++by)
          for (int bx = r.x / 4; bx <= (r.x + r.w - 1) / 4; ++bx) blocks.insert({by, bx});
      }
      if (!preview.empty()) {
        std::string name = t.label + "_" + kContexts[c] + ".pam";
        std::replace(name.begin(), name.end(), ':', '_');
        WritePam(preview / name, v);
      }
      versions.push_back(std::move(v));
    }
    std::vector<uint32_t> offsets;
    for (auto [by, bx] : blocks) offsets.push_back(uint32_t(Tiled(bx, by, t.w / 4, 4) * 16));
    for (uint32_t o : offsets)
      if (o + 16 > t.data.size()) Fail(t.label + ": block outside the texture");
    const uint32_t size = t.small ? *std::max_element(offsets.begin(), offsets.end()) + 16 : uint32_t(t.data.size());
    std::string label = t.label;
    label.resize(48, '\0');
    out += label;
    Put32(out, size);
    Put32(out, uint32_t(offsets.size()));
    Put32(out, t.small ? 1 : 0);
    out.append(t.data, 0, 4096);
    for (uint32_t o : offsets) Put32(out, o);
    for (size_t i = 0; i < offsets.size(); ++i) out.append(t.data, offsets[i], 16);  // version 0: the original
    for (int c = 0; c < kContextCount; ++c)
      for (auto [by, bx] : blocks) {
        uint8_t px[16][4], enc[16];
        for (int i = 0; i < 16; ++i) std::memcpy(px[i], versions[c].At(bx * 4 + i % 4, by * 4 + i / 4), 4);
        EncodeBlock(px, t.fmt, enc);
        out.append((const char*)enc, 16);
      }
    std::printf("%-32s %4dx%-4d %3zu buttons, %4zu blocks\n", t.label.c_str(), t.w, t.h, t.rects.size(),
                blocks.size());
  }
  std::ofstream f(out_path, std::ios::binary);
  if (!f.write(out.data(), std::streamsize(out.size()))) Fail("cannot write " + out_path.string());
  std::printf("kbm_glyphs: %zu textures -> %s (%zu KB)\n", list.size(), out_path.string().c_str(), out.size() / 1024);
  return 0;
}
