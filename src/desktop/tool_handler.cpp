// Copyright (c) 2026 ITERFORM. SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-ITERFORM-Commercial

// ToolHandler — wire request -> DesktopCore dispatch (§11).
//
// Flow per request:
//   1. core open?            no -> NotReady
//   2. validateParams()      fail -> InvalidRequest (strict, §9.1)
//   3. either-or targeting   window_id XOR title enforced here (the schema
//                            cannot express it in our minimal validator)
//   4. DesktopCore call      policy/freshness/verification inside the core
//   5. desktop_snapshot      PNG bytes ride along as the frame's binary

#include "desktop/tool_handler.hpp"

#include "desktop/tool_schema.hpp"

namespace desktop {

namespace {

bool hasInt(const Json& params, const char* key, std::int64_t& out) {
    if (!params.contains(key)) return false;
    const Json& v = params[key];
    if (!v.isNumber() || !v.isInteger()) return false;
    out = v.asInteger();
    return true;
}

std::int64_t intOr(const Json& params, const char* key, std::int64_t def) {
    std::int64_t v = 0;
    if (hasInt(params, key, v)) return v;
    return def;
}

bool boolOr(const Json& params, const char* key, bool def) {
    if (params.contains(key) && params[key].isBool()) return params[key].asBool();
    return def;
}

double numOr(const Json& params, const char* key, double def) {
    if (params.contains(key) && params[key].isNumber()) return params[key].asNumber();
    return def;
}

std::string strOr(const Json& params, const char* key) {
    if (params.contains(key) && params[key].isString()) return params[key].asString();
    return "";
}

bool parseOptionalRoi(const Json& p, bool& has_roi, Rect& roi,
                      WindowId& wid, std::string& title, std::string& err) {
    has_roi = p.contains("x") || p.contains("y") || p.contains("width") || p.contains("height");
    if (has_roi) {
        std::int64_t x = 0, y = 0, w = 0, h = 0;
        if (!hasInt(p, "x", x) || !hasInt(p, "y", y) ||
            !hasInt(p, "width", w) || !hasInt(p, "height", h)) {
            err = "ROI requires all four integers: x, y, width, height";
            return false;
        }
        roi = Rect{static_cast<int>(x), static_cast<int>(y),
                   static_cast<int>(w), static_cast<int>(h)};
    }
    wid = 0;
    title.clear();
    if (p.contains("window_id")) {
        std::int64_t raw = 0;
        if (!hasInt(p, "window_id", raw) || raw < 1 || raw > 0x7FFFFFFFLL) {
            err = "window_id out of range";
            return false;
        }
        wid = static_cast<WindowId>(raw);
    }
    if (p.contains("title") && p["title"].isString()) {
        title = p["title"].asString();
    }
    return true;
}

// Resolve window targeting: exactly one of window_id / title. Returns false
// and fills err when the pair is absent or both present.
bool resolveTarget(const Json& params, WindowId& id, std::string& title_hint,
                   std::string& err) {
    bool has_id = params.contains("window_id");
    bool has_title = params.contains("title") && params["title"].isString();
    if (has_id == has_title) {
        err = "provide exactly one of window_id / title";
        return false;
    }
    id = 0;
    title_hint.clear();
    if (has_id) {
        std::int64_t raw = 0;
        if (!hasInt(params, "window_id", raw) || raw < 1 ||
            raw > 0x7FFFFFFFLL) {
            err = "window_id out of range";
            return false;
        }
        id = static_cast<WindowId>(raw);
    } else {
        title_hint = params["title"].asString();
    }
    return true;
}

}  // namespace

DesktopServer::FrameHandler makeToolHandler(DesktopCore& core) {
    return [&core](const RequestEnvelope& req, WireFrame& out_frame)
        -> DesktopResult<Json> {
        if (!core.isOpen()) {
            return DesktopResult<Json>::makeError(
                ErrorCode::NotReady, "desktop core not open");
        }

        std::string err;
        const DesktopResult<void> v = validateParams(req.method, req.params, err);
        if (!v.isOk()) {
            return DesktopResult<Json>::makeError(ErrorCode::InvalidRequest, err);
        }

        const Json& p = req.params;

        if (req.method == "desktop_status") {
            return core.status();
        }
        if (req.method == "desktop_snapshot") {
            std::vector<std::uint8_t> png;
            auto r = core.snapshot(&png);
            if (r.isOk()) out_frame.binary = std::move(png);
            return r;
        }
        if (req.method == "desktop_launch") {
            return core.launch(p["app_id"].asString());
        }
        if (req.method == "desktop_focus") {
            WindowId id = 0;
            std::string title;
            if (!resolveTarget(p, id, title, err)) {
                return DesktopResult<Json>::makeError(ErrorCode::InvalidRequest, err);
            }
            return id != 0 ? core.focus(id) : core.focusTitle(title);
        }
        if (req.method == "desktop_click") {
            DesktopCore::Grounding g;
            g.capture_id = static_cast<CaptureId>(intOr(p, "capture_id", 0));
            g.revision = static_cast<Revision>(intOr(p, "revision", 0));
            const bool has_screen = p.contains("x") || p.contains("y");
            const bool has_rel = p.contains("dx") || p.contains("dy");
            if (has_screen && has_rel) {
                return DesktopResult<Json>::makeError(
                    ErrorCode::InvalidRequest,
                    "provide either screen (x, y) OR window-relative (dx, dy), not both");
            }
            if (has_screen) {
                std::int64_t sx = 0, sy = 0;
                if (!hasInt(p, "x", sx) || !hasInt(p, "y", sy)) {
                    return DesktopResult<Json>::makeError(
                        ErrorCode::InvalidRequest, "screen click requires both x and y");
                }
                return core.click(0, "", static_cast<int>(sx), static_cast<int>(sy),
                                  boolOr(p, "right", false),
                                  boolOr(p, "double_click", false), g, true);
            }
            if (!p.contains("dx") || !p.contains("dy")) {
                return DesktopResult<Json>::makeError(
                    ErrorCode::InvalidRequest,
                    "desktop_click requires screen (x, y) or window-relative (window_id|title + dx, dy)");
            }
            WindowId id = 0;
            std::string title;
            if (!resolveTarget(p, id, title, err)) {
                return DesktopResult<Json>::makeError(ErrorCode::InvalidRequest, err);
            }
            const int dx = static_cast<int>(intOr(p, "dx", 0));
            const int dy = static_cast<int>(intOr(p, "dy", 0));
            return core.click(id, title, dx, dy,
                              boolOr(p, "right", false),
                              boolOr(p, "double_click", false), g, false);
        }
        if (req.method == "desktop_drag") {
            DesktopCore::Grounding g;
            g.capture_id = static_cast<CaptureId>(intOr(p, "capture_id", 0));
            g.revision = static_cast<Revision>(intOr(p, "revision", 0));
            const int steps = static_cast<int>(intOr(p, "steps", 12));
            const int duration_ms = static_cast<int>(intOr(p, "duration_ms", 220));
            const bool right = boolOr(p, "right", false);
            const bool has_screen = p.contains("x1") || p.contains("y1") ||
                                    p.contains("x2") || p.contains("y2");
            const bool has_rel = p.contains("dx1") || p.contains("dy1") ||
                                 p.contains("dx2") || p.contains("dy2");
            if (has_screen == has_rel) {
                return DesktopResult<Json>::makeError(
                    ErrorCode::InvalidRequest,
                    "desktop_drag requires either screen (x1,y1,x2,y2) OR window-relative (dx1,dy1,dx2,dy2)");
            }
            if (has_screen) {
                std::int64_t x1 = 0, y1 = 0, x2 = 0, y2 = 0;
                if (!hasInt(p, "x1", x1) || !hasInt(p, "y1", y1) ||
                    !hasInt(p, "x2", x2) || !hasInt(p, "y2", y2)) {
                    return DesktopResult<Json>::makeError(
                        ErrorCode::InvalidRequest, "screen drag requires x1, y1, x2, y2");
                }
                return core.drag(0, "", static_cast<int>(x1), static_cast<int>(y1),
                                 static_cast<int>(x2), static_cast<int>(y2),
                                 steps, duration_ms, right, g, true);
            }
            WindowId id = 0;
            std::string title;
            if (!resolveTarget(p, id, title, err)) {
                return DesktopResult<Json>::makeError(ErrorCode::InvalidRequest, err);
            }
            std::int64_t dx1 = 0, dy1 = 0, dx2 = 0, dy2 = 0;
            if (!hasInt(p, "dx1", dx1) || !hasInt(p, "dy1", dy1) ||
                !hasInt(p, "dx2", dx2) || !hasInt(p, "dy2", dy2)) {
                return DesktopResult<Json>::makeError(
                    ErrorCode::InvalidRequest, "window drag requires dx1, dy1, dx2, dy2");
            }
            return core.drag(id, title, static_cast<int>(dx1), static_cast<int>(dy1),
                             static_cast<int>(dx2), static_cast<int>(dy2),
                             steps, duration_ms, right, g, false);
        }
        if (req.method == "desktop_type") {
            return core.type(p["text"].asString(), boolOr(p, "secret", false));
        }
        if (req.method == "desktop_key") {
            std::vector<std::string> keys;
            for (const Json& k : p["keys"].asArray()) keys.push_back(k.asString());
            if (keys.empty()) {
                return DesktopResult<Json>::makeError(
                    ErrorCode::InvalidRequest, "keys must not be empty");
            }
            return core.key(keys);
        }
        if (req.method == "desktop_scroll") {
            DesktopCore::Grounding g;
            g.capture_id = static_cast<CaptureId>(intOr(p, "capture_id", 0));
            g.revision = static_cast<Revision>(intOr(p, "revision", 0));
            const int clicks = static_cast<int>(intOr(p, "clicks", 0));
            if (p.contains("x") || p.contains("y")) {
                std::int64_t sx = 0, sy = 0;
                if (!hasInt(p, "x", sx) || !hasInt(p, "y", sy)) {
                    return DesktopResult<Json>::makeError(
                        ErrorCode::InvalidRequest, "screen scroll requires both x and y");
                }
                return core.scroll(0, "", clicks, g, static_cast<int>(sx), static_cast<int>(sy), true);
            }
            WindowId id = 0;
            std::string title;
            if (!resolveTarget(p, id, title, err)) {
                return DesktopResult<Json>::makeError(ErrorCode::InvalidRequest, err);
            }
            return core.scroll(id, title, clicks, g,
                               static_cast<int>(intOr(p, "dx", 0)),
                               static_cast<int>(intOr(p, "dy", 0)), false);
        }
        if (req.method == "desktop_wait") {
            const int timeout = static_cast<int>(intOr(p, "timeout_ms", 5000));
            return core.wait(p["title"].asString(), boolOr(p, "gone", false),
                             timeout);
        }
        if (req.method == "desktop_close") {
            WindowId id = 0;
            std::string title;
            if (!resolveTarget(p, id, title, err)) {
                return DesktopResult<Json>::makeError(ErrorCode::InvalidRequest, err);
            }
            return core.closeWindow(id, title);
        }
        if (req.method == "desktop_clipboard_set") {
            return core.clipboardSet(p["text"].asString());
        }
        if (req.method == "desktop_screenshot") {
            DesktopCore::ScreenshotRequest sr;
            if (!parseOptionalRoi(p, sr.has_roi, sr.roi, sr.window_id, sr.title_hint, err)) {
                return DesktopResult<Json>::makeError(ErrorCode::InvalidRequest, err);
            }
            sr.grid = boolOr(p, "grid", false);
            sr.grid_step = static_cast<int>(intOr(p, "grid_step", 100));
            std::vector<std::uint8_t> png;
            auto r = core.screenshot(sr, &png);
            if (r.isOk()) out_frame.binary = std::move(png);
            return r;
        }
        if (req.method == "desktop_detect_change") {
            DesktopCore::ChangeRequest cr;
            if (!parseOptionalRoi(p, cr.has_roi, cr.roi, cr.window_id, cr.title_hint, err)) {
                return DesktopResult<Json>::makeError(ErrorCode::InvalidRequest, err);
            }
            cr.threshold = numOr(p, "threshold", 0.001);
            cr.pixel_delta = static_cast<int>(intOr(p, "pixel_delta", 15));
            cr.timeout_ms = static_cast<int>(intOr(p, "timeout_ms", 0));
            cr.poll_ms = static_cast<int>(intOr(p, "poll_ms", 150));
            cr.include_png = boolOr(p, "include_png", false);
            std::vector<std::uint8_t> png;
            auto r = core.detectChange(cr, cr.include_png ? &png : nullptr);
            if (r.isOk() && !png.empty()) out_frame.binary = std::move(png);
            return r;
        }
        if (req.method == "desktop_extract") {
            DesktopCore::ExtractRequest er;
            if (!parseOptionalRoi(p, er.has_roi, er.roi, er.window_id, er.title_hint, err)) {
                return DesktopResult<Json>::makeError(ErrorCode::InvalidRequest, err);
            }
            er.mode = strOr(p, "mode");
            er.psm = static_cast<int>(intOr(p, "psm", 6));
            er.timeout_ms = static_cast<int>(intOr(p, "timeout_ms", 5000));
            return core.extract(er);
        }
        if (req.method == "desktop_find") {
            DesktopCore::FindRequest fr;
            if (!parseOptionalRoi(p, fr.has_roi, fr.roi, fr.window_id, fr.title_hint, err)) {
                return DesktopResult<Json>::makeError(ErrorCode::InvalidRequest, err);
            }
            fr.query = strOr(p, "query");
            fr.color = strOr(p, "color");
            fr.tolerance = static_cast<int>(intOr(p, "tolerance", 18));
            fr.min_pixels = static_cast<int>(intOr(p, "min_pixels", 25));
            fr.max_matches = static_cast<int>(intOr(p, "max_matches", 24));
            return core.find(fr);
        }
        if (req.method == "desktop_wait_for_element") {
            DesktopCore::WaitElementRequest wr;
            if (!parseOptionalRoi(p, wr.find.has_roi, wr.find.roi, wr.find.window_id,
                                  wr.find.title_hint, err)) {
                return DesktopResult<Json>::makeError(ErrorCode::InvalidRequest, err);
            }
            wr.find.query = strOr(p, "query");
            wr.find.color = strOr(p, "color");
            wr.find.tolerance = static_cast<int>(intOr(p, "tolerance", 18));
            wr.find.min_pixels = static_cast<int>(intOr(p, "min_pixels", 25));
            wr.find.max_matches = static_cast<int>(intOr(p, "max_matches", 24));
            wr.gone = boolOr(p, "gone", false);
            wr.timeout_ms = static_cast<int>(intOr(p, "timeout_ms", 10000));
            wr.poll_ms = static_cast<int>(intOr(p, "poll_ms", 250));
            wr.include_png = boolOr(p, "include_png", false);
            std::vector<std::uint8_t> png;
            auto r = core.waitForElement(wr, wr.include_png ? &png : nullptr);
            if (r.isOk() && !png.empty()) out_frame.binary = std::move(png);
            return r;
        }

        // Unreachable: validateParams rejected unknown methods already.
        return DesktopResult<Json>::makeError(
            ErrorCode::InvalidRequest, "unhandled method: " + req.method);
    };
}

}  // namespace desktop