// Copyright (c) 2026 ITERFORM. SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-ITERFORM-Commercial

// precision_tools_test — verifies Priority 1-5 desktop toolchain primitives:
// ROI crop, coordinate grid overlay, pixel diff + tight bbox, color-cluster
// finding, drag policy/grounding, and schema validation for all 17 verbs.

#include <cstdint>
#include <string>
#include <vector>

#include "desktop/action.hpp"
#include "desktop/app_catalog.hpp"
#include "desktop/capture.hpp"
#include "desktop/config.hpp"
#include "desktop/policy.hpp"
#include "desktop/tool_schema.hpp"
#include "desktop/verifier.hpp"
#include "test_common.hpp"

using namespace desktop;

namespace {

RawFrame makeSolid(int w, int h, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    RawFrame f;
    f.width = w;
    f.height = h;
    f.argb.resize(std::size_t(w) * std::size_t(h) * 4);
    for (int i = 0; i < w * h; ++i) {
        f.argb[std::size_t(i) * 4 + 0] = 0xffu;
        f.argb[std::size_t(i) * 4 + 1] = r;
        f.argb[std::size_t(i) * 4 + 2] = g;
        f.argb[std::size_t(i) * 4 + 3] = b;
    }
    return f;
}

void paintRect(RawFrame& f, Rect rc, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    for (int y = rc.y; y < rc.y + rc.height && y < f.height; ++y) {
        if (y < 0) continue;
        for (int x = rc.x; x < rc.x + rc.width && x < f.width; ++x) {
            if (x < 0) continue;
            std::uint8_t* p = &f.argb[(std::size_t(y) * std::size_t(f.width) + std::size_t(x)) * 4];
            p[0] = 0xffu; p[1] = r; p[2] = g; p[3] = b;
        }
    }
}

void testCropAndGrid() {
    RawFrame src = makeSolid(120, 80, 10, 20, 30);
    paintRect(src, Rect{40, 20, 30, 25}, 200, 100, 50);

    RawFrame out;
    Rect clamped{};
    CHECK(cropArgb(src, Rect{40, 20, 30, 25}, out, clamped));
    CHECK_EQ(out.width, 30);
    CHECK_EQ(out.height, 25);
    CHECK_EQ(clamped.x, 40);
    CHECK_EQ(clamped.y, 20);
    CHECK_EQ(out.argb[1], 200);
    CHECK_EQ(out.argb[2], 100);
    CHECK_EQ(out.argb[3], 50);

    // Out-of-bounds crop fails cleanly
    CHECK(!cropArgb(src, Rect{200, 200, 10, 10}, out, clamped));

    // Grid overlay modifies pixels on grid lines and still encodes as valid PNG
    RawFrame grid_frame = makeSolid(120, 80, 10, 20, 30);
    overlayGridArgb(grid_frame, 100, 200, 50);
    std::vector<std::uint8_t> png;
    std::string err;
    CHECK(encodePng(grid_frame.argb.data(), grid_frame.width, grid_frame.height,
                    1 << 20, png, err));
    CHECK(!png.empty());
}

void testDiffArgb() {
    RawFrame a = makeSolid(100, 100, 40, 40, 40);
    RawFrame b = a;
    RegionDiff same = diffArgb(a, b, Rect{0, 0, 100, 100}, 15);
    CHECK_EQ(same.changed_pixels, 0);
    CHECK_EQ(same.total_pixels, 10000);

    // Paint a 10x12 chess square move at (30, 40)
    paintRect(b, Rect{30, 40, 10, 12}, 220, 220, 40);
    RegionDiff d = diffArgb(a, b, Rect{0, 0, 100, 100}, 15);
    CHECK_EQ(d.changed_pixels, 120);
    CHECK_EQ(d.bbox.x, 30);
    CHECK_EQ(d.bbox.y, 40);
    CHECK_EQ(d.bbox.width, 10);
    CHECK_EQ(d.bbox.height, 12);
    CHECK(d.change_ratio > 0.011 && d.change_ratio < 0.013);
}

void testColorFind() {
    std::uint8_t r = 0, g = 0, b = 0;
    CHECK(parseHexColor("#ff8800", r, g, b));
    CHECK_EQ(r, 255); CHECK_EQ(g, 136); CHECK_EQ(b, 0);
    CHECK(!parseHexColor("xyz", r, g, b));

    RawFrame f = makeSolid(120, 100, 15, 15, 15);
    paintRect(f, Rect{10, 10, 10, 10}, 255, 136, 0);   // 100 px
    paintRect(f, Rect{60, 50, 20, 15}, 250, 140, 4);   // 300 px (within tolerance)
    paintRect(f, Rect{95, 95, 2, 2}, 255, 136, 0);     // 4 px (below min_pixels)

    auto matches = findColorRegionsArgb(f, Rect{0, 0, 120, 100}, 255, 136, 0, 18, 25, 10);
    CHECK_EQ(matches.size(), 2u);
    if (matches.size() == 2) {
        // Largest cluster first
        CHECK_EQ(matches[0].pixels, 300);
        CHECK_EQ(matches[0].cx, 70);
        CHECK_EQ(matches[0].cy, 57);
        CHECK_EQ(matches[1].pixels, 100);
        CHECK_EQ(matches[1].cx, 15);
        CHECK_EQ(matches[1].cy, 15);
    }
}

void testSchemasAndDragGrounding() {
    CHECK_EQ(nativeToolDefinitions().size(), 17u);

    std::string err;
    // Screen-absolute click validates
    CHECK(validateParams("desktop_click",
                         Json::object({{"x", Json::integer(400)},
                                       {"y", Json::integer(300)},
                                       {"capture_id", Json::integer(1)},
                                       {"revision", Json::integer(0)}}),
                         err).isOk());

    // Drag validates
    CHECK(validateParams("desktop_drag",
                         Json::object({{"x1", Json::integer(100)},
                                       {"y1", Json::integer(200)},
                                       {"x2", Json::integer(300)},
                                       {"y2", Json::integer(400)},
                                       {"steps", Json::integer(15)},
                                       {"duration_ms", Json::integer(250)},
                                       {"capture_id", Json::integer(2)},
                                       {"revision", Json::integer(1)}}),
                         err).isOk());

    // Detect change with float threshold validates
    CHECK(validateParams("desktop_detect_change",
                         Json::object({{"x", Json::integer(100)},
                                       {"y", Json::integer(100)},
                                       {"width", Json::integer(500)},
                                       {"height", Json::integer(500)},
                                       {"threshold", Json::number(0.005)},
                                       {"timeout_ms", Json::integer(5000)},
                                       {"include_png", Json::boolean(true)}}),
                         err).isOk());

    // Screenshot, extract, find, wait_for_element validate
    CHECK(validateParams("desktop_screenshot",
                         Json::object({{"grid", Json::boolean(true)},
                                       {"grid_step", Json::integer(100)}}),
                         err).isOk());
    CHECK(validateParams("desktop_extract",
                         Json::object({{"mode", Json::string("ocr")}}),
                         err).isOk());
    CHECK(validateParams("desktop_find",
                         Json::object({{"color", Json::string("#f6f669")}}),
                         err).isOk());
    CHECK(validateParams("desktop_wait_for_element",
                         Json::object({{"query", Json::string("Checkmate")},
                                       {"timeout_ms", Json::integer(5000)}}),
                         err).isOk());

    // Drag grounding enforced by verifier and policy
    DesktopState state;
    ActionVerifier verifier;
    DesktopAction drag;
    drag.kind = ActionKind::Drag;
    drag.capture_id = 1;
    drag.grounding_revision = 0;
    CHECK(!verifier.checkGrounding(drag, state, 2, err).isOk());

    DesktopConfig cfg;
    AppCatalog cat;
    DesktopPolicy policy(cfg, cat);
    CHECK(policy.evaluate(drag, false).verdict == DesktopPolicy::Verdict::Deny);
    CHECK(policy.evaluate(drag, true).verdict == DesktopPolicy::Verdict::Allow);
}

}  // namespace

int main() {
    testCropAndGrid();
    testDiffArgb();
    testColorFind();
    testSchemasAndDragGrounding();
    return ddtest::finish("precision_tools_test");
}
