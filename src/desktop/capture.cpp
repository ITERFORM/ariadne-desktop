// Copyright (c) 2026 ITERFORM. SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-ITERFORM-Commercial

// X11Capture implementation (PLAN.md §6): MIT-SHM / XGetImage screen grab,
// native SHA-256, libpng PNG encoding with a hard size bound (§9.1).
//
// Pixel convention (shared with tests/capture_test.cpp):
//   encodePng input  = ARGB rows, top-down, 4 bytes/px, byte order [A,R,G,B].
//   X11 z-priority / endianness handling happens in X11Capture::capture()
//   before the rows reach encodePng.

#include "desktop/capture.hpp"
#include "desktop/x_alive.hpp"

#include <png.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>

#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/stat.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <queue>

namespace desktop {

// ---------------------------------------------------------------------------
// SHA-256 (FIPS 180-4), native, no external crypto dependency.
// ---------------------------------------------------------------------------
namespace {

struct Sha256 {
    std::uint32_t h[8];
    std::uint64_t bitlen = 0;
    std::size_t buflen = 0;
    std::uint8_t buf[128];  // second block needed when rem >= 56
};

inline std::uint32_t rotr(std::uint32_t x, int n) {
    return (x >> n) | (x << (32 - n));
}

const std::uint32_t K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu,
    0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u,
    0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u,
    0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u,
    0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u,
    0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u, 0x1e376c08u,
    0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu,
    0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

void sha256Transform(Sha256& s, const std::uint8_t* p) {
    std::uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = (std::uint32_t(p[i * 4]) << 24) | (std::uint32_t(p[i * 4 + 1]) << 16) |
               (std::uint32_t(p[i * 4 + 2]) << 8) | std::uint32_t(p[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
        const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    std::uint32_t a = s.h[0], b = s.h[1], c = s.h[2], d = s.h[3];
    std::uint32_t e = s.h[4], f = s.h[5], g = s.h[6], hh = s.h[7];
    for (int i = 0; i < 64; ++i) {
        const std::uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
        const std::uint32_t ch = (e & f) ^ (~e & g);
        const std::uint32_t t1 = hh + S1 + ch + K[i] + w[i];
        const std::uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
        const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const std::uint32_t t2 = S0 + maj;
        hh = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    s.h[0] += a; s.h[1] += b; s.h[2] += c; s.h[3] += d;
    s.h[4] += e; s.h[5] += f; s.h[6] += g; s.h[7] += hh;
}

void sha256Update(Sha256& s, const std::uint8_t* data, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) {
        s.buf[s.buflen++] = data[i];
        if (s.buflen == 64) {
            sha256Transform(s, s.buf);
            s.buflen = 0;
        }
    }
    s.bitlen += std::uint64_t(n) * 8;
}

void sha256Final(Sha256& s, std::uint8_t out[32]) {
    const std::size_t rem = s.buflen;
    s.buf[rem] = 0x80;
    // Zero-fill from rem+1 up to the 56/120-byte boundary, then the 64-bit
    // big-endian bit length. The rem >= 56 case needs a second 64-byte block.
    const std::size_t boundary = (rem < 56) ? 56 : 120;
    for (std::size_t i = rem + 1; i < boundary; ++i) s.buf[i] = 0x00;
    for (int i = 0; i < 8; ++i) {
        s.buf[boundary + i] = std::uint8_t(s.bitlen >> (56 - 8 * i));
    }
    for (std::size_t off = 0; off < boundary; off += 64) {
        sha256Transform(s, s.buf + off);
    }
    for (int i = 0; i < 8; ++i) {
        out[i * 4 + 0] = std::uint8_t(s.h[i] >> 24);
        out[i * 4 + 1] = std::uint8_t(s.h[i] >> 16);
        out[i * 4 + 2] = std::uint8_t(s.h[i] >> 8);
        out[i * 4 + 3] = std::uint8_t(s.h[i]);
    }
}

}  // namespace

std::string sha256Hex(const std::uint8_t* data, std::size_t n) {
    Sha256 s = {
        {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
         0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u},
        0, 0, {}};
    sha256Update(s, data, n);
    std::uint8_t digest[32];
    sha256Final(s, digest);
    static const char* hex = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (int i = 0; i < 32; ++i) {
        out.push_back(hex[digest[i] >> 4]);
        out.push_back(hex[digest[i] & 0xf]);
    }
    return out;
}

// ---------------------------------------------------------------------------
// encodePng — ARGB top-down rows -> PNG via libpng, hard size bound.
// ---------------------------------------------------------------------------
namespace {

struct PngSink {
    std::string* bytes = nullptr;
    std::size_t max_bytes = 0;
    bool exceeded = false;
};

void pngSinkWriteCb(png_structp png, png_bytep data, png_size_t length) {
    auto* sink = static_cast<PngSink*>(png_get_io_ptr(png));
    if (sink->bytes->size() + length > sink->max_bytes) {
        sink->exceeded = true;
        png_error(png, "resource exhausted: encoded PNG exceeds max_bytes");
        return;  // not reached (png_error longjmps)
    }
    sink->bytes->append(reinterpret_cast<const char*>(data), length);
}

// Suppress libpng's default stderr printing; just unwind to encodePng's
// setjmp. The jmpbuf is armed before any png_* call that can error.
void pngErrCb(png_structp png, png_const_charp /*msg*/) {
    longjmp(png_jmpbuf(png), 1);
}

}  // namespace

bool encodePng(const std::uint8_t* argb_rows, int width, int height,
               int max_bytes, std::vector<std::uint8_t>& out, std::string& err) {
    out.clear();
    err.clear();
    if (argb_rows == nullptr || width <= 0 || height <= 0) {
        err = "encodePng: invalid dimensions or null pixel data";
        return false;
    }
    if (max_bytes <= 0) {
        err = "resource exhausted: max_bytes must be positive";
        return false;
    }

    // ARGB [A,R,G,B] -> PNG RGBA byte order.
    const std::size_t npix = std::size_t(width) * std::size_t(height);
    std::vector<std::uint8_t> rgba(npix * 4);
    for (std::size_t i = 0; i < npix; ++i) {
        const std::uint8_t a = argb_rows[i * 4 + 0];
        rgba[i * 4 + 0] = argb_rows[i * 4 + 1];  // R
        rgba[i * 4 + 1] = argb_rows[i * 4 + 2];  // G
        rgba[i * 4 + 2] = argb_rows[i * 4 + 3];  // B
        rgba[i * 4 + 3] = a;                     // A
    }

    png_structp png =
        png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, pngErrCb, nullptr);
    if (png == nullptr) {
        err = "encodePng: png_create_write_struct failed";
        return false;
    }
    png_infop info = png_create_info_struct(png);
    if (info == nullptr) {
        png_destroy_write_struct(&png, nullptr);
        err = "encodePng: png_create_info_struct failed";
        return false;
    }

    std::string buf;
    PngSink sink{&buf, std::size_t(max_bytes), false};
    // Declared before setjmp so longjmp paths cannot skip its destructor.
    std::vector<png_bytep> rows;
    if (setjmp(png_jmpbuf(png)) != 0) {
        png_destroy_write_struct(&png, &info);
        if (sink.exceeded) {
            err = "resource exhausted: encoded PNG would exceed max_bytes (" +
                  std::to_string(max_bytes) + "); frame rejected, not truncated";
        } else {
            err = "encodePng: libpng write error";
        }
        return false;
    }
    png_set_write_fn(png, &sink, pngSinkWriteCb, nullptr);
    png_set_IHDR(png, info, std::uint32_t(width), std::uint32_t(height), 8,
                 PNG_COLOR_TYPE_RGBA, PNG_COMPRESSION_TYPE_DEFAULT,
                 PNG_FILTER_TYPE_DEFAULT, PNG_INTERLACE_NONE);
    png_write_info(png, info);
    rows.resize(std::size_t(height));
    for (int y = 0; y < height; ++y) {
        rows[y] = reinterpret_cast<png_bytep>(&rgba[std::size_t(y) * width * 4]);
    }
    png_write_image(png, rows.data());
    png_write_end(png, nullptr);
    png_destroy_write_struct(&png, &info);

    // Verify the encoding decodes and matches: same dimensions, same pixels.
    png_image verify{};
    verify.version = PNG_IMAGE_VERSION;  // required by the png_image API
    if (png_image_begin_read_from_memory(&verify, buf.data(), buf.size()) == 0) {
        err = "encodePng: verification failed — encoded bytes do not decode as PNG";
        return false;
    }
    if (int(verify.width) != width || int(verify.height) != height ||
        verify.format != PNG_FORMAT_RGBA) {
        err = "encodePng: verification failed — decoded dimensions/format mismatch";
        return false;
    }
    std::vector<std::uint8_t> decoded(npix * 4);
    if (png_image_finish_read(&verify, nullptr, decoded.data(),
                              png_int_32(width * 4), nullptr) == 0) {
        err = "encodePng: verification failed — decoded pixels unreadable";
        return false;
    }
    if (std::memcmp(decoded.data(), rgba.data(), decoded.size()) != 0) {
        err = "encodePng: verification failed — decoded pixels differ from input";
        return false;
    }

    out.assign(buf.begin(), buf.end());
    return true;
}

// ---------------------------------------------------------------------------
// Pure ARGB helpers: ROI crop, coordinate grid overlay, pixel diff, color find.
// ---------------------------------------------------------------------------

bool cropArgb(const RawFrame& src, Rect roi, RawFrame& out, Rect& clamped_roi) {
    out = RawFrame{};
    clamped_roi = Rect{0, 0, 0, 0};
    if (src.width <= 0 || src.height <= 0 ||
        src.argb.size() < std::size_t(src.width) * std::size_t(src.height) * 4) {
        return false;
    }
    int x0 = std::clamp(roi.x, 0, src.width);
    int y0 = std::clamp(roi.y, 0, src.height);
    int x1 = std::clamp(roi.x + roi.width, 0, src.width);
    int y1 = std::clamp(roi.y + roi.height, 0, src.height);
    if (x1 <= x0 || y1 <= y0) return false;

    const int cw = x1 - x0;
    const int ch = y1 - y0;
    out.width = cw;
    out.height = ch;
    out.argb.resize(std::size_t(cw) * std::size_t(ch) * 4);
    for (int y = 0; y < ch; ++y) {
        const std::uint8_t* src_row =
            &src.argb[(std::size_t(y0 + y) * std::size_t(src.width) + std::size_t(x0)) * 4];
        std::uint8_t* dst_row = &out.argb[std::size_t(y) * std::size_t(cw) * 4];
        std::memcpy(dst_row, src_row, std::size_t(cw) * 4);
    }
    clamped_roi = Rect{x0, y0, cw, ch};
    return true;
}

namespace {

// Minimal 3x5 bitmap digits '0'..'9' (row-major 3 bits per row) for crisp
// coordinate ticks without external font dependencies.
constexpr std::uint8_t kDigit3x5[10][5] = {
    {0b111, 0b101, 0b101, 0b101, 0b111},  // 0
    {0b010, 0b110, 0b010, 0b010, 0b111},  // 1
    {0b111, 0b001, 0b111, 0b100, 0b111},  // 2
    {0b111, 0b001, 0b111, 0b001, 0b111},  // 3
    {0b101, 0b101, 0b111, 0b001, 0b001},  // 4
    {0b111, 0b100, 0b111, 0b001, 0b111},  // 5
    {0b111, 0b100, 0b111, 0b101, 0b111},  // 6
    {0b111, 0b001, 0b001, 0b010, 0b010},  // 7
    {0b111, 0b101, 0b111, 0b101, 0b111},  // 8
    {0b111, 0b101, 0b111, 0b001, 0b111},  // 9
};

void blendPixel(RawFrame& f, int x, int y, std::uint8_t r, std::uint8_t g,
                std::uint8_t b, int alpha_num, int alpha_den) {
    if (x < 0 || y < 0 || x >= f.width || y >= f.height) return;
    std::uint8_t* p = &f.argb[(std::size_t(y) * std::size_t(f.width) + std::size_t(x)) * 4];
    const int inv = alpha_den - alpha_num;
    p[0] = 0xffu;
    p[1] = static_cast<std::uint8_t>((int(p[1]) * inv + int(r) * alpha_num) / alpha_den);
    p[2] = static_cast<std::uint8_t>((int(p[2]) * inv + int(g) * alpha_num) / alpha_den);
    p[3] = static_cast<std::uint8_t>((int(p[3]) * inv + int(b) * alpha_num) / alpha_den);
}

void drawLabel(RawFrame& f, int x0, int y0, int value, int scale = 2) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%d", value);
    const int len = static_cast<int>(std::strlen(buf));
    scale = std::clamp(scale, 1, 3);
    const int pad = 2 * scale;
    const int gw = 3 * scale;
    const int gh = 5 * scale;
    const int adv = 4 * scale;
    const int bw = len * adv - scale + 2 * pad;
    const int bh = gh + 2 * pad;
    // Keep the label pill fully inside the frame when near the right/bottom edge.
    if (x0 + bw > f.width) x0 = std::max(0, f.width - bw);
    if (y0 + bh > f.height) y0 = std::max(0, f.height - bh);
    for (int dy = 0; dy < bh; ++dy) {
        for (int dx = 0; dx < bw; ++dx) {
            blendPixel(f, x0 + dx, y0 + dy, 8, 8, 16, 9, 10);
        }
    }
    int cx = x0 + pad;
    for (int i = 0; i < len; ++i) {
        if (buf[i] >= '0' && buf[i] <= '9') {
            const int d = buf[i] - '0';
            for (int row = 0; row < 5; ++row) {
                for (int col = 0; col < 3; ++col) {
                    if (kDigit3x5[d][row] & (1u << (2 - col))) {
                        for (int sy = 0; sy < scale; ++sy) {
                            for (int sx = 0; sx < scale; ++sx) {
                                blendPixel(f, cx + col * scale + sx, y0 + pad + row * scale + sy,
                                           255, 235, 60, 1, 1);
                            }
                        }
                    }
                }
            }
        }
        cx += adv;
    }
    (void)gw;
}

}  // namespace

void overlayGridArgb(RawFrame& frame, int origin_x, int origin_y, int step) {
    if (frame.width <= 0 || frame.height <= 0 ||
        frame.argb.size() < std::size_t(frame.width) * std::size_t(frame.height) * 4) {
        return;
    }
    step = std::clamp(step, 20, 500);
    // Use bold 2x labels on real screenshots; fall back to 1x on tiny synthetic frames.
    const int scale = (frame.width >= 200 && frame.height >= 200) ? 2 : 1;
    const int label_h = 5 * scale + 4 * scale;
    // Align lines to global screen multiples of `step` so labels match screen coords.
    const int first_x = ((origin_x + step - 1) / step) * step - origin_x;
    const int first_y = ((origin_y + step - 1) / step) * step - origin_y;

    for (int gx = first_x; gx < frame.width; gx += step) {
        for (int y = 0; y < frame.height; ++y) {
            blendPixel(frame, gx, y, 255, 215, 40, 3, 5);
        }
        drawLabel(frame, gx + 3, 2, origin_x + gx, scale);
        if (frame.height >= 200) {
            drawLabel(frame, gx + 3, frame.height - label_h - 2, origin_x + gx, scale);
        }
    }
    for (int gy = first_y; gy < frame.height; gy += step) {
        for (int x = 0; x < frame.width; ++x) {
            blendPixel(frame, x, gy, 255, 215, 40, 3, 5);
        }
        drawLabel(frame, 2, gy + 3, origin_y + gy, scale);
        if (frame.width >= 240) {
            drawLabel(frame, frame.width - 1, gy + 3, origin_y + gy, scale);
        }
    }
    // Crisp bright ticks at grid intersections so targets near the middle are easy to read.
    for (int gy = first_y; gy < frame.height; gy += step) {
        for (int gx = first_x; gx < frame.width; gx += step) {
            for (int d = -2; d <= 2; ++d) {
                blendPixel(frame, gx + d, gy, 255, 240, 80, 1, 1);
                blendPixel(frame, gx, gy + d, 255, 240, 80, 1, 1);
            }
        }
    }
}

RegionDiff diffArgb(const RawFrame& a, const RawFrame& b, Rect roi, int pixel_delta) {
    RegionDiff d;
    if (a.width <= 0 || a.height <= 0 || a.width != b.width || a.height != b.height) return d;
    const std::size_t need = std::size_t(a.width) * std::size_t(a.height) * 4;
    if (a.argb.size() < need || b.argb.size() < need) return d;

    const int x0 = std::clamp(roi.x, 0, a.width);
    const int y0 = std::clamp(roi.y, 0, a.height);
    const int x1 = std::clamp(roi.x + roi.width, 0, a.width);
    const int y1 = std::clamp(roi.y + roi.height, 0, a.height);
    if (x1 <= x0 || y1 <= y0) return d;

    pixel_delta = std::clamp(pixel_delta, 1, 255);
    int min_x = x1, min_y = y1, max_x = -1, max_y = -1;
    const int w = a.width;
    for (int y = y0; y < y1; ++y) {
        const std::uint8_t* ra = &a.argb[(std::size_t(y) * std::size_t(w) + std::size_t(x0)) * 4];
        const std::uint8_t* rb = &b.argb[(std::size_t(y) * std::size_t(w) + std::size_t(x0)) * 4];
        for (int x = x0; x < x1; ++x) {
            const int dr = std::abs(int(ra[1]) - int(rb[1]));
            const int dg = std::abs(int(ra[2]) - int(rb[2]));
            const int db = std::abs(int(ra[3]) - int(rb[3]));
            if (dr >= pixel_delta || dg >= pixel_delta || db >= pixel_delta) {
                ++d.changed_pixels;
                if (x < min_x) min_x = x;
                if (x > max_x) max_x = x;
                if (y < min_y) min_y = y;
                if (y > max_y) max_y = y;
            }
            ra += 4;
            rb += 4;
        }
    }
    d.total_pixels = (x1 - x0) * (y1 - y0);
    d.change_ratio = d.total_pixels > 0
                         ? static_cast<double>(d.changed_pixels) / static_cast<double>(d.total_pixels)
                         : 0.0;
    if (d.changed_pixels > 0) {
        d.bbox = Rect{min_x, min_y, max_x - min_x + 1, max_y - min_y + 1};
    }
    return d;
}

bool parseHexColor(const std::string& hex, std::uint8_t& r, std::uint8_t& g, std::uint8_t& b) {
    std::size_t off = (!hex.empty() && hex[0] == '#') ? 1 : 0;
    if (hex.size() - off != 6) return false;
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    int v[6];
    for (int i = 0; i < 6; ++i) {
        v[i] = nib(hex[off + std::size_t(i)]);
        if (v[i] < 0) return false;
    }
    r = static_cast<std::uint8_t>((v[0] << 4) | v[1]);
    g = static_cast<std::uint8_t>((v[2] << 4) | v[3]);
    b = static_cast<std::uint8_t>((v[4] << 4) | v[5]);
    return true;
}

std::vector<ColorMatch> findColorRegionsArgb(const RawFrame& frame, Rect roi,
                                             std::uint8_t r, std::uint8_t g, std::uint8_t b,
                                             int tolerance, int min_pixels, int max_matches) {
    std::vector<ColorMatch> out;
    if (frame.width <= 0 || frame.height <= 0 ||
        frame.argb.size() < std::size_t(frame.width) * std::size_t(frame.height) * 4) {
        return out;
    }
    const int x0 = std::clamp(roi.x, 0, frame.width);
    const int y0 = std::clamp(roi.y, 0, frame.height);
    const int x1 = std::clamp(roi.x + roi.width, 0, frame.width);
    const int y1 = std::clamp(roi.y + roi.height, 0, frame.height);
    if (x1 <= x0 || y1 <= y0) return out;

    tolerance = std::clamp(tolerance, 0, 255);
    min_pixels = std::max(1, min_pixels);
    max_matches = std::clamp(max_matches, 1, 64);

    const int rw = x1 - x0;
    const int rh = y1 - y0;
    std::vector<std::uint8_t> mask(std::size_t(rw) * std::size_t(rh), 0);
    for (int y = 0; y < rh; ++y) {
        const std::uint8_t* row =
            &frame.argb[(std::size_t(y0 + y) * std::size_t(frame.width) + std::size_t(x0)) * 4];
        for (int x = 0; x < rw; ++x) {
            if (std::abs(int(row[1]) - int(r)) <= tolerance &&
                std::abs(int(row[2]) - int(g)) <= tolerance &&
                std::abs(int(row[3]) - int(b)) <= tolerance) {
                mask[std::size_t(y) * std::size_t(rw) + std::size_t(x)] = 1;
            }
            row += 4;
        }
    }

    std::queue<std::pair<int, int>> q;
    for (int y = 0; y < rh; ++y) {
        for (int x = 0; x < rw; ++x) {
            const std::size_t idx = std::size_t(y) * std::size_t(rw) + std::size_t(x);
            if (mask[idx] != 1) continue;
            mask[idx] = 2;
            q.push({x, y});
            int minx = x, maxx = x, miny = y, maxy = y, cnt = 0;
            while (!q.empty()) {
                auto [cx, cy] = q.front();
                q.pop();
                ++cnt;
                if (cx < minx) minx = cx;
                if (cx > maxx) maxx = cx;
                if (cy < miny) miny = cy;
                if (cy > maxy) maxy = cy;
                const int dirs[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
                for (const auto& dir : dirs) {
                    const int nx = cx + dir[0], ny = cy + dir[1];
                    if (nx < 0 || ny < 0 || nx >= rw || ny >= rh) continue;
                    const std::size_t nidx = std::size_t(ny) * std::size_t(rw) + std::size_t(nx);
                    if (mask[nidx] == 1) {
                        mask[nidx] = 2;
                        q.push({nx, ny});
                    }
                }
            }
            if (cnt >= min_pixels) {
                ColorMatch m;
                m.bbox = Rect{x0 + minx, y0 + miny, maxx - minx + 1, maxy - miny + 1};
                m.cx = m.bbox.x + m.bbox.width / 2;
                m.cy = m.bbox.y + m.bbox.height / 2;
                m.pixels = cnt;
                out.push_back(m);
            }
        }
    }
    std::sort(out.begin(), out.end(), [](const ColorMatch& a, const ColorMatch& b) {
        return a.pixels > b.pixels;
    });
    if (static_cast<int>(out.size()) > max_matches) out.resize(std::size_t(max_matches));
    return out;
}

// ---------------------------------------------------------------------------
// X11Capture
// ---------------------------------------------------------------------------

struct X11Capture::Display {
    ::Display* xdisplay = nullptr;
    int screen = 0;
};

X11Capture::~X11Capture() { close(); }

DesktopResult<void> X11Capture::open(const std::string& display_str,
                                     const std::string& xauthority,
                                     const CaptureSettings& settings) {
    close();
    settings_ = settings;
    has_shm_ = false;
    backend_ = "none";

    // Honour an explicit xauthority only when it points at a real file;
    // otherwise leave the environment as-is.
    if (!xauthority.empty()) {
        struct stat st{};
        if (stat(xauthority.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
            setenv("XAUTHORITY", xauthority.c_str(), 1);
        }
    }

    ::Display* xdisplay = XOpenDisplay(display_str.empty() ? nullptr : display_str.c_str());
    if (xdisplay == nullptr) {
        return DesktopResult<void>::makeError(
            ErrorCode::Unavailable, "cannot open display '" + display_str + "'");
    }

    auto* impl = new Display{xdisplay, DefaultScreen(xdisplay)};
    display_ = impl;

    // MIT-SHM backend selection (§6): prefer SHM when the extension is
    // present AND a shared-memory segment can actually be allocated here;
    // otherwise record the XGetImage fallback. No mid-session fallback.
    if (settings_.prefer_shm && XShmQueryExtension(xdisplay)) {
        int shmid = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600);
        if (shmid >= 0) {
            char* p = static_cast<char*>(shmat(shmid, nullptr, 0));
            const bool shm_usable = (p != reinterpret_cast<char*>(-1));
            if (shm_usable) shmdt(p);
            shmctl(shmid, IPC_RMID, nullptr);
            if (shm_usable) has_shm_ = true;
        }
    }
    backend_ = has_shm_ ? "shm" : "xgetimage";
    return DesktopResult<void>::makeOk();
}

void X11Capture::close() {
    if (display_ != nullptr) {
        xCloseDisplayMaybeDead(display_->xdisplay);
        delete display_;
        display_ = nullptr;
    }
    has_shm_ = false;
    backend_ = "none";
}

DesktopResult<RawFrame> X11Capture::captureRaw() {
    if (display_ == nullptr) {
        return DesktopResult<RawFrame>::makeError(
            ErrorCode::NotReady, "capture requested while X11Capture is closed");
    }
    if (!xConnAlive(display_->xdisplay)) {
        return DesktopResult<RawFrame>::makeError(
            ErrorCode::Unavailable, "X connection lost: display died");
    }
    ::Display* xdisplay = display_->xdisplay;
    const int screen = display_->screen;

    // Re-query geometry every capture: handles screen-size changes (§6).
    const int width = WidthOfScreen(ScreenOfDisplay(xdisplay, screen));
    const int height = HeightOfScreen(ScreenOfDisplay(xdisplay, screen));
    if (width <= 0 || height <= 0) {
        return DesktopResult<RawFrame>::makeError(
            ErrorCode::Unavailable, "display reports non-positive screen geometry");
    }
    const Window root = RootWindow(xdisplay, screen);
    Visual* visual = DefaultVisual(xdisplay, screen);
    const int depth = DefaultDepth(xdisplay, screen);

    RawFrame raw;
    raw.width = width;
    raw.height = height;
    raw.argb.resize(std::size_t(width) * std::size_t(height) * 4);
    XImage* image = nullptr;
    bool shm_active = false;
    XShmSegmentInfo shminfo{};
    int shmid = -1;

    if (has_shm_) {
        image = XShmCreateImage(xdisplay, visual, std::uint32_t(depth), ZPixmap,
                                nullptr, &shminfo,
                                std::uint32_t(width), std::uint32_t(height));
        if (image == nullptr) {
            return DesktopResult<RawFrame>::makeError(
                ErrorCode::Unavailable, "XShmCreateImage failed");
        }
        const std::size_t nbytes = std::size_t(height) * image->bytes_per_line;
        shmid = shmget(IPC_PRIVATE, nbytes, IPC_CREAT | 0600);
        if (shmid < 0) {
            XDestroyImage(image);
            return DesktopResult<RawFrame>::makeError(
                ErrorCode::Unavailable, "shmget failed for MIT-SHM capture buffer");
        }
        shminfo.shmaddr = static_cast<char*>(shmat(shmid, nullptr, 0));
        if (shminfo.shmaddr == reinterpret_cast<char*>(-1)) {
            shmctl(shmid, IPC_RMID, nullptr);
            XDestroyImage(image);
            return DesktopResult<RawFrame>::makeError(
                ErrorCode::Unavailable, "shmat failed for MIT-SHM capture buffer");
        }
        shminfo.shmid = shmid;
        shminfo.readOnly = False;
        image->data = shminfo.shmaddr;
        shm_active = true;
        XShmAttach(xdisplay, &shminfo);
        XSync(xdisplay, False);
    } else {
        image = XGetImage(xdisplay, root, 0, 0, std::uint32_t(width),
                          std::uint32_t(height), AllPlanes, ZPixmap);
        if (image == nullptr) {
            return DesktopResult<RawFrame>::makeError(
                ErrorCode::Unavailable, "XGetImage failed");
        }
    }

    if (image->bytes_per_line != width * 4 || image->bits_per_pixel != 32) {
        const std::string msg = "unexpected root-window image format (bpp=" +
                                std::to_string(image->bits_per_pixel) +
                                ", bpl=" + std::to_string(image->bytes_per_line) + ")";
        if (shm_active) {
            XShmDetach(xdisplay, &shminfo);
            shmdt(shminfo.shmaddr);
            shmctl(shmid, IPC_RMID, nullptr);
        }
        XDestroyImage(image);
        return DesktopResult<RawFrame>::makeError(ErrorCode::Unavailable, msg);
    }

    bool grabbed = true;
    if (shm_active) {
        grabbed = XShmGetImage(xdisplay, root, image, 0, 0, AllPlanes) != 0;
    }
    if (!grabbed || image->data == nullptr) {
        if (shm_active) {
            XShmDetach(xdisplay, &shminfo);
            shmdt(shminfo.shmaddr);
            shmctl(shmid, IPC_RMID, nullptr);
        }
        XDestroyImage(image);
        return DesktopResult<RawFrame>::makeError(
            ErrorCode::Unavailable, "screen grab failed");
    }

    // Convert X11 ZPixmap pixels (little-endian memory order B,G,R,X) into
    // the [A,R,G,B] convention encodePng expects.
    for (int y = 0; y < height; ++y) {
        const std::uint8_t* row =
            reinterpret_cast<const std::uint8_t*>(image->data) +
            std::size_t(y) * image->bytes_per_line;
        for (int x = 0; x < width; ++x) {
            std::uint32_t px = 0;
            std::memcpy(&px, row + std::size_t(x) * 4, 4);
            std::uint8_t* dst = &raw.argb[(std::size_t(y) * width + x) * 4];
            dst[0] = 0xffu;
            dst[1] = std::uint8_t(px >> 16);
            dst[2] = std::uint8_t(px >> 8);
            dst[3] = std::uint8_t(px);
        }
    }

    if (shm_active) {
        XShmDetach(xdisplay, &shminfo);
        shmdt(shminfo.shmaddr);
        shmctl(shmid, IPC_RMID, nullptr);
    }
    XDestroyImage(image);
    return DesktopResult<RawFrame>::makeOk(std::move(raw));
}

DesktopResult<CapturedFrame> X11Capture::capture(CaptureId id, RawFrame* raw_out) {
    auto raw_res = captureRaw();
    if (!raw_res.isOk()) return raw_res.errorAs<CapturedFrame>();
    RawFrame& raw = raw_res.value();

    CapturedFrame frame;
    std::string err;
    if (!encodePng(raw.argb.data(), raw.width, raw.height, settings_.max_bytes, frame.png, err)) {
        const ErrorCode code = (err.rfind("resource exhausted", 0) == 0)
                                   ? ErrorCode::ProtocolError
                                   : ErrorCode::Unavailable;
        return DesktopResult<CapturedFrame>::makeError(code, err);
    }
    frame.id = id;
    frame.width = raw.width;
    frame.height = raw.height;
    frame.timestamp_ms = std::uint64_t(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    frame.sha256 = sha256Hex(frame.png.data(), frame.png.size());
    if (raw_out != nullptr) *raw_out = std::move(raw);
    return DesktopResult<CapturedFrame>::makeOk(std::move(frame));
}

}  // namespace desktop