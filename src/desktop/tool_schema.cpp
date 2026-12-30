// Copyright (c) 2026 ITERFORM. SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-ITERFORM-Commercial

// NativeToolSet — tool definitions + strict param validation (§11, §9.1).
//
// The schemas below are the single source of truth for both server-side
// dispatch validation and any future tool advertisement. Validation is
// strict (§9.1): params must be an object, every required key must be
// present with the declared type, and unknown keys are rejected.

#include <limits>  // std::numeric_limits (GCC 14 does not pull it in transitively)

#include "desktop/tool_schema.hpp"

namespace desktop {

namespace {

Json strProp() {
    return Json::object(Json::Object{{"type", Json::string("string")}});
}

Json intProp(std::int64_t minimum, std::int64_t maximum) {
    return Json::object(Json::Object{
        {"type", Json::string("integer")},
        {"minimum", Json::integer(minimum)},
        {"maximum", Json::integer(maximum)},
    });
}

Json numProp(double minimum, double maximum) {
    return Json::object(Json::Object{
        {"type", Json::string("number")},
        {"minimum", Json::number(minimum)},
        {"maximum", Json::number(maximum)},
    });
}

Json boolProp() {
    return Json::object(Json::Object{{"type", Json::string("boolean")}});
}

Json strArrayProp() {
    return Json::object(Json::Object{
        {"type", Json::string("array")},
        {"items", Json::string("string")},
    });
}

Json objSchema(Json::Object properties, Json::Array required) {
    return Json::object(Json::Object{
        {"type", Json::string("object")},
        {"properties", Json::object(std::move(properties))},
        {"required", Json::array(std::move(required))},
        {"additionalProperties", Json::boolean(false)},
    });
}

// Targeting pair shared by window-addressed tools: window_id (integer) or
// title (string). At least one must be present; the either-or is enforced by
// the dispatch layer (a JSON-Schema oneOf would not survive our minimal
// validator, and the error message is better here).
Json::Object targetProps() {
    return Json::Object{
        {"window_id", intProp(1, 0x7FFFFFFF)},
        {"title", strProp()},
    };
}

}  // namespace

const std::vector<ToolDefinition>& nativeToolDefinitions() {
    static const std::vector<ToolDefinition> defs = {
        {"desktop_status",
         "Read-only daemon/desktop status: revision, window count, focused "
         "window, capture backend, catalog summary. No params.",
         objSchema(Json::Object{}, Json::Array{})},
        {"desktop_snapshot",
         "Observe: refresh the window tree from i3 and return a full snapshot "
         "(revision, capture_id, windows, focus) with the screenshot attached "
         "as the frame's binary payload. No params.",
         objSchema(Json::Object{}, Json::Array{})},
        {"desktop_launch",
         "Launch an application by catalog id (only enabled entries). The "
         "daemon spawns the fixed argv; no shell, no paths from the caller.",
         objSchema(Json::Object{{"app_id", strProp()}},
                   Json::Array{Json::string("app_id")})},
        {"desktop_focus",
         "Focus a window. Provide window_id (from a snapshot) or title "
         "(unique-substring). Exactly one.",
         objSchema(targetProps(), Json::Array{})},
        {"desktop_click",
         "Click at window-relative offsets (window_id|title + dx, dy) OR "
         "screen-absolute coordinates (x, y from screenshot). Grounded on the "
         "latest observation (capture_id + revision).",
         objSchema(
             Json::Object{
                 {"window_id", intProp(1, 0x7FFFFFFF)},
                 {"title", strProp()},
                 {"dx", intProp(-100000, 100000)},
                 {"dy", intProp(-100000, 100000)},
                 {"x", intProp(0, 100000)},
                 {"y", intProp(0, 100000)},
                 {"right", boolProp()},
                 {"double_click", boolProp()},
                 {"capture_id", intProp(1, std::numeric_limits<std::int64_t>::max())},
                 {"revision", intProp(0, std::numeric_limits<std::int64_t>::max())},
             },
             Json::Array{Json::string("capture_id"), Json::string("revision")})},
        {"desktop_drag",
         "Drag-and-drop via smooth interpolated XTEST motion. Provide either "
         "screen coordinates (x1, y1, x2, y2) OR window-relative offsets "
         "(window_id|title + dx1, dy1, dx2, dy2). Grounded on capture_id + revision.",
         objSchema(
             Json::Object{
                 {"window_id", intProp(1, 0x7FFFFFFF)},
                 {"title", strProp()},
                 {"x1", intProp(0, 100000)},
                 {"y1", intProp(0, 100000)},
                 {"x2", intProp(0, 100000)},
                 {"y2", intProp(0, 100000)},
                 {"dx1", intProp(-100000, 100000)},
                 {"dy1", intProp(-100000, 100000)},
                 {"dx2", intProp(-100000, 100000)},
                 {"dy2", intProp(-100000, 100000)},
                 {"steps", intProp(2, 60)},
                 {"duration_ms", intProp(40, 3000)},
                 {"right", boolProp()},
                 {"capture_id", intProp(1, std::numeric_limits<std::int64_t>::max())},
                 {"revision", intProp(0, std::numeric_limits<std::int64_t>::max())},
             },
             Json::Array{Json::string("capture_id"), Json::string("revision")})},
        {"desktop_type",
         "Type UTF-8 text into the focused window via clipboard paste. "
         "secret=true marks the payload for approval/redaction (the text is "
         "never logged).",
         objSchema(Json::Object{{"text", strProp()}, {"secret", boolProp()}},
                   Json::Array{Json::string("text")})},
        {"desktop_key",
         "Send a key chord (keysym names, e.g. [\"ctrl\",\"s\"]). Press order "
         "as given; all keys released before returning.",
         objSchema(Json::Object{{"keys", strArrayProp()}},
                   Json::Array{Json::string("keys")})},
        {"desktop_scroll",
         "Scroll at window-relative offsets (window_id|title + dx, dy) OR "
         "screen-absolute (x, y). clicks > 0 down, < 0 up. Grounding required.",
         objSchema(
             Json::Object{
                 {"window_id", intProp(1, 0x7FFFFFFF)},
                 {"title", strProp()},
                 {"dx", intProp(-100000, 100000)},
                 {"dy", intProp(-100000, 100000)},
                 {"x", intProp(0, 100000)},
                 {"y", intProp(0, 100000)},
                 {"clicks", intProp(-100, 100)},
                 {"capture_id", intProp(1, std::numeric_limits<std::int64_t>::max())},
                 {"revision", intProp(0, std::numeric_limits<std::int64_t>::max())},
             },
             Json::Array{Json::string("clicks"), Json::string("capture_id"),
                         Json::string("revision")})},
        {"desktop_wait",
         "Bounded wait for a window condition: gone=false waits until a window "
         "with the given title exists, gone=true until it disappears. "
         "timeout_ms capped at 30000.",
         objSchema(Json::Object{
                       {"title", strProp()},
                       {"gone", boolProp()},
                       {"timeout_ms", intProp(1, 30000)},
                   },
                   Json::Array{Json::string("title")})},
        {"desktop_close",
         "Close a window politely (WM close request via i3). Windows matching "
         "protected title patterns are refused.",
         objSchema(targetProps(), Json::Array{})},
        {"desktop_clipboard_set",
         "Own CLIPBOARD/PRIMARY with the given UTF-8 text (used before pasting "
         "into apps that need pre-set clipboard content).",
         objSchema(Json::Object{{"text", strProp()}},
                   Json::Array{Json::string("text")})},
        {"desktop_screenshot",
         "High-precision screenshot of a screen region (x, y, width, height), "
         "a single window (window_id|title), or full screen, with optional "
         "labeled coordinate grid overlay (grid=true, grid_step=100). Bumps capture_id.",
         objSchema(
             Json::Object{
                 {"x", intProp(0, 100000)},
                 {"y", intProp(0, 100000)},
                 {"width", intProp(1, 100000)},
                 {"height", intProp(1, 100000)},
                 {"window_id", intProp(1, 0x7FFFFFFF)},
                 {"title", strProp()},
                 {"grid", boolProp()},
                 {"grid_step", intProp(20, 500)},
             },
             Json::Array{})},
        {"desktop_detect_change",
         "Detect pixel changes vs the last captured frame (instant when timeout_ms=0, "
         "or poll up to timeout_ms <= 30000). Optional ROI (x,y,width,height) or "
         "window target, optional include_png=true to attach the new screenshot.",
         objSchema(
             Json::Object{
                 {"x", intProp(0, 100000)},
                 {"y", intProp(0, 100000)},
                 {"width", intProp(1, 100000)},
                 {"height", intProp(1, 100000)},
                 {"window_id", intProp(1, 0x7FFFFFFF)},
                 {"title", strProp()},
                 {"threshold", numProp(0.0, 1.0)},
                 {"pixel_delta", intProp(1, 255)},
                 {"timeout_ms", intProp(0, 30000)},
                 {"poll_ms", intProp(30, 1000)},
                 {"include_png", boolProp()},
             },
             Json::Array{})},
        {"desktop_extract",
         "Extract text from the X11 clipboard (mode='clipboard') or from a "
         "screen region / window via OCR (mode='ocr' + optional x,y,width,height).",
         objSchema(
             Json::Object{
                 {"mode", strProp()},
                 {"x", intProp(0, 100000)},
                 {"y", intProp(0, 100000)},
                 {"width", intProp(1, 100000)},
                 {"height", intProp(1, 100000)},
                 {"window_id", intProp(1, 0x7FFFFFFF)},
                 {"title", strProp()},
                 {"psm", intProp(3, 13)},
                 {"timeout_ms", intProp(100, 15000)},
             },
             Json::Array{})},
        {"desktop_find",
         "Find elements on screen by OCR text substring (query) or native ARGB "
         "hex color cluster (color='#RRGGBB'). Returns screen bounding boxes and centers.",
         objSchema(
             Json::Object{
                 {"query", strProp()},
                 {"color", strProp()},
                 {"tolerance", intProp(0, 255)},
                 {"min_pixels", intProp(1, 1000000)},
                 {"max_matches", intProp(1, 64)},
                 {"x", intProp(0, 100000)},
                 {"y", intProp(0, 100000)},
                 {"width", intProp(1, 100000)},
                 {"height", intProp(1, 100000)},
                 {"window_id", intProp(1, 0x7FFFFFFF)},
                 {"title", strProp()},
             },
             Json::Array{})},
        {"desktop_wait_for_element",
         "Poll desktop_find (text query or hex color) up to timeout_ms <= 30000 "
         "until a match appears (gone=false) or disappears (gone=true). Optional include_png.",
         objSchema(
             Json::Object{
                 {"query", strProp()},
                 {"color", strProp()},
                 {"tolerance", intProp(0, 255)},
                 {"min_pixels", intProp(1, 1000000)},
                 {"max_matches", intProp(1, 64)},
                 {"x", intProp(0, 100000)},
                 {"y", intProp(0, 100000)},
                 {"width", intProp(1, 100000)},
                 {"height", intProp(1, 100000)},
                 {"window_id", intProp(1, 0x7FFFFFFF)},
                 {"title", strProp()},
                 {"gone", boolProp()},
                 {"timeout_ms", intProp(100, 30000)},
                 {"poll_ms", intProp(50, 2000)},
                 {"include_png", boolProp()},
             },
             Json::Array{})},
    };
    return defs;
}

DesktopResult<void> validateParams(const std::string& method,
                                   const Json& params, std::string& err) {
    const ToolDefinition* tool = nullptr;
    for (const ToolDefinition& t : nativeToolDefinitions()) {
        if (t.method == method) { tool = &t; break; }
    }
    if (tool == nullptr) {
        err = "unknown method: " + method;
        return DesktopResult<void>::makeError(ErrorCode::InvalidRequest, err);
    }
    if (!params.isObject()) {
        err = method + ": params must be a JSON object";
        return DesktopResult<void>::makeError(ErrorCode::InvalidRequest, err);
    }

    const Json& schema = tool->parameters_schema;
    const Json::Object* props = nullptr;
    if (schema.contains("properties") && schema["properties"].isObject()) {
        props = &schema["properties"].asObject();
    }

    // Required keys first (clearer error than the unknown-key walk).
    if (schema.contains("required") && schema["required"].isArray()) {
        for (const Json& r : schema["required"].asArray()) {
            if (!r.isString()) continue;
            if (!params.contains(r.asString())) {
                err = method + ": missing required parameter '" + r.asString() + "'";
                return DesktopResult<void>::makeError(ErrorCode::InvalidRequest, err);
            }
        }
    }

    for (const auto& kv : params.asObject()) {
        const std::string& key = kv.first;
        const Json& val = kv.second;
        if (props == nullptr || props->find(key) == props->end()) {
            err = method + ": unknown parameter '" + key + "'";
            return DesktopResult<void>::makeError(ErrorCode::InvalidRequest, err);
        }
        const Json& ps = props->at(key);
        const std::string type =
            ps.contains("type") && ps["type"].isString() ? ps["type"].asString() : "";
        if (type == "string") {
            if (!val.isString()) {
                err = method + ": parameter '" + key + "' must be a string";
                return DesktopResult<void>::makeError(ErrorCode::InvalidRequest, err);
            }
        } else if (type == "integer") {
            if (!val.isNumber() || !val.isInteger()) {
                err = method + ": parameter '" + key + "' must be an integer";
                return DesktopResult<void>::makeError(ErrorCode::InvalidRequest, err);
            }
            if (ps.contains("minimum") && val.asNumber() < ps["minimum"].asNumber()) {
                err = method + ": parameter '" + key + "' below minimum";
                return DesktopResult<void>::makeError(ErrorCode::InvalidRequest, err);
            }
            if (ps.contains("maximum") && val.asNumber() > ps["maximum"].asNumber()) {
                err = method + ": parameter '" + key + "' above maximum";
                return DesktopResult<void>::makeError(ErrorCode::InvalidRequest, err);
            }
        } else if (type == "number") {
            if (!val.isNumber()) {
                err = method + ": parameter '" + key + "' must be a number";
                return DesktopResult<void>::makeError(ErrorCode::InvalidRequest, err);
            }
            if (ps.contains("minimum") && val.asNumber() < ps["minimum"].asNumber()) {
                err = method + ": parameter '" + key + "' below minimum";
                return DesktopResult<void>::makeError(ErrorCode::InvalidRequest, err);
            }
            if (ps.contains("maximum") && val.asNumber() > ps["maximum"].asNumber()) {
                err = method + ": parameter '" + key + "' above maximum";
                return DesktopResult<void>::makeError(ErrorCode::InvalidRequest, err);
            }
        } else if (type == "boolean") {
            if (!val.isBool()) {
                err = method + ": parameter '" + key + "' must be a boolean";
                return DesktopResult<void>::makeError(ErrorCode::InvalidRequest, err);
            }
        } else if (type == "array") {
            if (!val.isArray()) {
                err = method + ": parameter '" + key + "' must be an array";
                return DesktopResult<void>::makeError(ErrorCode::InvalidRequest, err);
            }
            if (ps.contains("items") && ps["items"].isString() &&
                ps["items"].asString() == "string") {
                for (const Json& item : val.asArray()) {
                    if (!item.isString()) {
                        err = method + ": parameter '" + key +
                              "' must contain only strings";
                        return DesktopResult<void>::makeError(ErrorCode::InvalidRequest, err);
                    }
                }
            }
        } else {
            // Schema authoring bug; fail closed.
            err = method + ": internal schema error for parameter '" + key + "'";
            return DesktopResult<void>::makeError(ErrorCode::InvalidRequest, err);
        }
    }

    return DesktopResult<void>::makeOk();
}

}  // namespace desktop