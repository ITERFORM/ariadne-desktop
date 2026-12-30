// Copyright (c) 2026 ITERFORM. SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-ITERFORM-Commercial

#pragma once
// X11Capture — full-desktop screenshot via Xlib (PLAN.md §6).
//
// Contract:
//  - Backend: MIT-SHM (XShmGetImage) when the extension is present, plain
//    XGetImage otherwise. Both validated at open(); the chosen backend is
//    reported. Never falls back silently mid-session.
//  - Output is always a complete PNG <= max_bytes. Oversize is an ERROR
//    (ResourceExhausted-style message), never silent truncation (§9.1).
//  - Every frame gets a caller-supplied CaptureId, timestamp, dimensions and
//    sha256 (hex) of the PNG bytes (§6.2, §10).
//  - Single-threaded; open/close from the daemon thread only.

#include <cstdint>
#include <string>
#include <vector>

#include "desktop/errors.hpp"
#include "desktop/types.hpp"

namespace desktop {

struct CaptureSettings {
    int max_bytes = 8 << 20;   // hard PNG size bound (§9.1)
    bool prefer_shm = true;    // MIT-SHM when available
};

struct CapturedFrame {
    CaptureId id = 0;
    std::uint64_t timestamp_ms = 0;
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> png;  // encoded PNG, never truncated
    std::string sha256;             // hex digest of png bytes
};

// Raw uncompressed top-down ARGB frame (4 bytes/px: [A,R,G,B]). Used for fast
// MIT-SHM pixel-diff polling, ROI cropping, coordinate-grid overlays, and color
// region searches without paying libpng encode cost on every poll.
struct RawFrame {
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> argb;
};

struct RegionDiff {
    int changed_pixels = 0;
    int total_pixels = 0;
    double change_ratio = 0.0;
    Rect bbox{0, 0, 0, 0};  // tight screen-space bounding box of changed pixels
};

struct ColorMatch {
    Rect bbox{0, 0, 0, 0};
    int cx = 0;
    int cy = 0;
    int pixels = 0;
};

// Pure helpers (no X connection; unit-testable anywhere):
//  - encodePng: ARGB rows (top-down, 4 bytes/px) -> PNG.
//  - sha256Hex: native SHA-256, no external crypto dependency.
//  - cropArgb / overlayGridArgb / diffArgb / findColorRegionsArgb / parseHexColor.
bool encodePng(const std::uint8_t* argb_rows, int width, int height,
               int max_bytes, std::vector<std::uint8_t>& out, std::string& err);
std::string sha256Hex(const std::uint8_t* data, std::size_t n);
bool cropArgb(const RawFrame& src, Rect roi, RawFrame& out, Rect& clamped_roi);
void overlayGridArgb(RawFrame& frame, int origin_x, int origin_y, int step = 100);
RegionDiff diffArgb(const RawFrame& a, const RawFrame& b, Rect roi, int pixel_delta = 15);
bool parseHexColor(const std::string& hex, std::uint8_t& r, std::uint8_t& g, std::uint8_t& b);
std::vector<ColorMatch> findColorRegionsArgb(const RawFrame& frame, Rect roi,
                                             std::uint8_t r, std::uint8_t g, std::uint8_t b,
                                             int tolerance = 18, int min_pixels = 25,
                                             int max_matches = 24);

class X11Capture {
public:
    X11Capture() = default;
    ~X11Capture();
    X11Capture(const X11Capture&) = delete;
    X11Capture& operator=(const X11Capture&) = delete;

    // Open the X connection (display like ":0", xauthority path). Validates
    // MIT-SHM presence when prefer_shm; records the active backend.
    DesktopResult<void> open(const std::string& display,
                             const std::string& xauthority,
                             const CaptureSettings& settings = {});
    void close();
    bool isOpen() const { return display_ != nullptr; }
    const char* backend() const { return backend_; }

    // Grab uncompressed full-root ARGB pixels without PNG encoding.
    DesktopResult<RawFrame> captureRaw();

    // Capture the full root window as PNG. `id` is assigned by the caller.
    // Optionally copies the raw ARGB frame into `raw_out` so callers can cache
    // a diff baseline without capturing twice.
    DesktopResult<CapturedFrame> capture(CaptureId id, RawFrame* raw_out = nullptr);

private:
    struct Display;  // Xlib handles (XDisplay*, window, visuals)
    Display* display_ = nullptr;
    const char* backend_ = "none";
    CaptureSettings settings_;
    bool has_shm_ = false;
};

}  // namespace desktop
