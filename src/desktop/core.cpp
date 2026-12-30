// Copyright (c) 2026 ITERFORM. SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-ITERFORM-Commercial

// DesktopCore — the §11 pipeline: pump → refresh → serialize → policy →
// verify → execute. Owns i3 connection, X clients, state, coordinator,
// verifier, policy. See core.hpp.

#include "desktop/core.hpp"

#include <sys/wait.h>
#include <unistd.h>
#include <spawn.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <thread>

extern char** environ;

namespace desktop {

namespace {

std::int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// Resolve a targeting pair (window_id wins, then unique-substring title).
const WindowInfo* resolveTarget(const DesktopState& s, WindowId id,
                                const std::string& title, std::string& err) {
    if (id != 0) {
        const WindowInfo* w = s.find(id);
        if (w == nullptr) {
            err = "window_id " + std::to_string(static_cast<long long>(id)) +
                  " not found";
            return nullptr;
        }
        return w;
    }
    if (!title.empty()) {
        const WindowInfo* w = s.findByTitle(title);
        if (w == nullptr) {
            err = "no window matching title '" + title + "'";
            return nullptr;
        }
        return w;
    }
    err = "target required: window_id or title";
    return nullptr;
}

const char* kindName(ActionKind k) {
    switch (k) {
        case ActionKind::Launch: return "launch";
        case ActionKind::Focus: return "focus";
        case ActionKind::Click: return "click";
        case ActionKind::Drag: return "drag";
        case ActionKind::Scroll: return "scroll";
        case ActionKind::Type: return "type";
        case ActionKind::Key: return "key";
        case ActionKind::Close: return "close";
        case ActionKind::Wait: return "wait";
        case ActionKind::Capture: return "capture";
        case ActionKind::Observe: return "observe";
    }
    return "?";
}

// Run tesseract via direct fork+execvp (no shell) feeding PNG bytes on stdin
// and reading bounded stdout up to `timeout_ms`. Returns Unavailable when
// tesseract is not installed.
DesktopResult<std::string> runTesseract(const std::vector<std::uint8_t>& png,
                                        int psm, bool tsv, int timeout_ms) {
    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    if (::pipe(in_pipe) != 0) {
        return DesktopResult<std::string>::makeError(ErrorCode::Unavailable, "pipe(in) failed");
    }
    if (::pipe(out_pipe) != 0) {
        ::close(in_pipe[0]); ::close(in_pipe[1]);
        return DesktopResult<std::string>::makeError(ErrorCode::Unavailable, "pipe(out) failed");
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(in_pipe[0]); ::close(in_pipe[1]);
        ::close(out_pipe[0]); ::close(out_pipe[1]);
        return DesktopResult<std::string>::makeError(ErrorCode::Unavailable, "fork failed for tesseract");
    }
    if (pid == 0) {
        ::dup2(in_pipe[0], STDIN_FILENO);
        ::dup2(out_pipe[1], STDOUT_FILENO);
        const int devnull = ::open("/dev/null", O_WRONLY);
        if (devnull >= 0) { ::dup2(devnull, STDERR_FILENO); if (devnull > 2) ::close(devnull); }
        ::close(in_pipe[0]); ::close(in_pipe[1]);
        ::close(out_pipe[0]); ::close(out_pipe[1]);
        std::string psm_str = std::to_string(std::clamp(psm, 3, 13));
        std::vector<char*> argv;
        std::string bin = "tesseract";
        std::string in_arg = "stdin";
        std::string out_arg = "stdout";
        std::string psm_flag = "--psm";
        std::string tsv_arg = "tsv";
        argv.push_back(bin.data());
        argv.push_back(in_arg.data());
        argv.push_back(out_arg.data());
        argv.push_back(psm_flag.data());
        argv.push_back(psm_str.data());
        if (tsv) argv.push_back(tsv_arg.data());
        argv.push_back(nullptr);
        ::execvp(bin.c_str(), argv.data());
        ::_exit(127);
    }

    ::close(in_pipe[0]);
    ::close(out_pipe[1]);
    ::fcntl(in_pipe[1], F_SETFL, O_NONBLOCK);
    ::fcntl(out_pipe[0], F_SETFL, O_NONBLOCK);

    const std::int64_t deadline = nowMs() + std::clamp(timeout_ms, 500, 15000);
    std::size_t write_off = 0;
    std::string stdout_buf;
    constexpr std::size_t kMaxOcrOut = 1u << 20;
    bool in_open = true;
    bool out_open = true;
    bool timed_out = false;

    while (in_open || out_open) {
        const std::int64_t rem = deadline - nowMs();
        if (rem <= 0) { timed_out = true; break; }
        struct pollfd pfds[2]{};
        int nfds = 0;
        int in_idx = -1, out_idx = -1;
        if (in_open) {
            in_idx = nfds;
            pfds[nfds].fd = in_pipe[1];
            pfds[nfds].events = POLLOUT;
            ++nfds;
        }
        if (out_open) {
            out_idx = nfds;
            pfds[nfds].fd = out_pipe[0];
            pfds[nfds].events = POLLIN;
            ++nfds;
        }
        const int pr = ::poll(pfds, static_cast<nfds_t>(nfds), static_cast<int>(rem));
        if (pr == 0) { timed_out = true; break; }
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (in_idx >= 0 && (pfds[in_idx].revents & (POLLOUT | POLLERR | POLLHUP))) {
            if (write_off < png.size()) {
                const ssize_t w = ::write(in_pipe[1], png.data() + write_off, png.size() - write_off);
                if (w > 0) write_off += static_cast<std::size_t>(w);
                else if (w < 0 && errno != EAGAIN && errno != EINTR) {
                    ::close(in_pipe[1]); in_pipe[1] = -1; in_open = false;
                }
            }
            if (write_off >= png.size() && in_open) {
                ::close(in_pipe[1]); in_pipe[1] = -1; in_open = false;
            }
        }
        if (out_idx >= 0 && (pfds[out_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            char tmp[8192];
            const ssize_t r = ::read(out_pipe[0], tmp, sizeof(tmp));
            if (r > 0) {
                const std::size_t take = std::min(static_cast<std::size_t>(r), kMaxOcrOut - stdout_buf.size());
                stdout_buf.append(tmp, take);
            } else if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) {
                ::close(out_pipe[0]); out_pipe[0] = -1; out_open = false;
            }
        }
    }

    if (in_pipe[1] >= 0) ::close(in_pipe[1]);
    if (out_pipe[0] >= 0) ::close(out_pipe[0]);
    if (timed_out) ::kill(pid, SIGKILL);
    int status = 0;
    ::waitpid(pid, &status, 0);

    if (timed_out) {
        return DesktopResult<std::string>::makeError(ErrorCode::Timeout, "tesseract OCR timed out");
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 127) {
        return DesktopResult<std::string>::makeError(
            ErrorCode::Unavailable, "tesseract binary not installed in desktop container");
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return DesktopResult<std::string>::makeError(
            ErrorCode::CommandFailed, "tesseract exited with non-zero status");
    }
    return DesktopResult<std::string>::makeOk(std::move(stdout_buf));
}

std::string toLowerCopy(const std::string& s) {
    std::string out = s;
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

const WindowInfo* windowContainingPoint(const DesktopState& s, int rx, int ry) {
    const WindowInfo* fallback = nullptr;
    for (const WindowInfo& w : s.windows()) {
        if (!w.visible) continue;
        const Rect& g = w.geometry;
        if (rx >= g.x && ry >= g.y && rx < g.x + g.width && ry < g.y + g.height) {
            if (w.focused) return &w;
            if (!fallback) fallback = &w;
        }
    }
    return fallback;
}

// Spawn a catalog entry: fixed argv, stdio to /dev/null, explicit envp.
// No shell anywhere (§17: the catalog is the only source of argv).
// DISPLAY/XAUTHORITY are injected from the core's config, NOT inherited:
// the daemon's own environment carries no X session (the supervisor owns
// the display, session.cpp), so a raw `environ` would launch apps with no
// display at all.

DesktopResult<int> spawnApp(const AppEntry& e, const std::string& x_display,
                            const std::string& xauthority) {
    std::vector<std::string> store;
    store.reserve(e.args.size() + 1);
    store.push_back(e.executable);
    for (const auto& a : e.args) store.push_back(a);

    std::vector<char*> argv;
    argv.reserve(store.size() + 1);
    for (auto& s : store) argv.push_back(const_cast<char*>(s.c_str()));
    argv.push_back(nullptr);

    posix_spawn_file_actions_t fa;
    int rc = posix_spawn_file_actions_init(&fa);
    if (rc != 0) {
        return DesktopResult<int>::makeError(ErrorCode::Unavailable,
                                             "posix_spawn_file_actions_init");
    }
    const int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0) {
        posix_spawn_file_actions_adddup2(&fa, devnull, 0);
        posix_spawn_file_actions_adddup2(&fa, devnull, 1);
        posix_spawn_file_actions_adddup2(&fa, devnull, 2);
    }
    pid_t pid = 0;
    std::vector<std::string> env_store;
    for (char** it = environ; *it != nullptr; ++it) env_store.push_back(*it);
    env_store.push_back("DISPLAY=" + x_display);
    if (!xauthority.empty() && ::access(xauthority.c_str(), R_OK) == 0) {
        env_store.push_back("XAUTHORITY=" + xauthority);
    }
    // Rootless-pod reality (2026-12-19, measured): the pod runs with
    // userns=keep-id + cap-drop=ALL, so Firefox's setuid sandboxes (content,
    // RDD, GPU) cannot initialize and the browser crash-loops on every start.
    // MOZ_DISABLE_*_SANDBOX=1 is injected HERE — the one spawn path — so a
    // catalog `launch browser`, the i3 autostart and any future caller all get
    // the same envelope. The catalog stays argv-only (§17); env is core's job,
    // exactly like DISPLAY. Trade-off: the browser runs with its content
    // sandbox disabled inside this trusted desktop pod (the pod's own isolation
    // envelope is the outer wall). Documented in deployment/README.md.
    env_store.push_back("MOZ_DISABLE_CONTENT_SANDBOX=1");
    env_store.push_back("MOZ_DISABLE_RDD_SANDBOX=1");
    env_store.push_back("MOZ_DISABLE_GPU_SANDBOX=1");
    std::vector<char*> envp;
    envp.reserve(env_store.size() + 1);
    for (auto& s : env_store) envp.push_back(const_cast<char*>(s.c_str()));
    envp.push_back(nullptr);
    rc = posix_spawn(&pid, e.executable.c_str(), &fa, nullptr, argv.data(), envp.data());
    posix_spawn_file_actions_destroy(&fa);
    // The dup2 actions are consumed by posix_spawn; only now may the parent's
    // copy of the fd go. Closing it earlier made every recorded dup2 fail
    // with EBADF inside posix_spawn.
    if (devnull >= 0) ::close(devnull);
    if (rc != 0) {
        return DesktopResult<int>::makeError(ErrorCode::Unavailable,
                                             std::string("spawn ") + e.executable +
                                                 ": " + strerror(rc));
    }
    return DesktopResult<int>::makeOk(static_cast<int>(pid));
}

}  // namespace

// ── Lifecycle ───────────────────────────────────────────────────────────────

DesktopCore::DesktopCore(const DesktopConfig& config) : config_(config) {}

DesktopCore::~DesktopCore() { close(); }

DesktopResult<void> DesktopCore::open(const std::string& i3_socket) {
    if (core_open_) return DesktopResult<void>::makeOk();
    i3_socket_ = i3_socket;

    std::string err;
    auto cat = AppCatalog::loadFile(config_.paths.app_catalog, err);
    if (!cat.isOk()) {
        return DesktopResult<void>::makeError(cat.code(), cat.message());
    }
    catalog_ = std::make_unique<AppCatalog>(std::move(cat.value()));
    policy_ = std::make_unique<DesktopPolicy>(config_, *catalog_);

    auto c = i3_.connect(i3_socket, 3000);
    if (!c.isOk()) return c;

    // GET_VERSION (type 7): liveness probe + version handshake. i3 has no
    // ping; a version reply proves the socket speaks real i3 IPC.
    auto ver = i3_.version(2000);
    if (!ver.isOk()) { i3_.disconnect(); return ver.errorAs<void>(); }

    // Sync-only mode: i3-ipc.hpp forbids mixing command() and the event
    // stream on one socket (events interleave with replies). The core never
    // subscribes; freshness comes from get_tree before every dispatch and
    // verification. Event-driven updates arrive when a dedicated second
    // connection is added.
    CaptureSettings cs;
    cs.max_bytes = config_.capture.max_png_bytes;
    cs.prefer_shm = config_.capture.prefer_shm;
    auto cap = capture_.open(config_.display.x_display,
                             config_.display.xauthority_path, cs);
    if (!cap.isOk()) {
        i3_.disconnect();
        return cap;
    }
    auto inp = input_.open(config_.display.x_display,
                           config_.display.xauthority_path);
    if (!inp.isOk()) {
        capture_.close();
        i3_.disconnect();
        return inp;
    }
    auto clip = clipboard_.open(config_.display.x_display,
                                config_.display.xauthority_path);
    if (!clip.isOk()) {
        input_.close();
        capture_.close();
        i3_.disconnect();
        return clip;
    }

    auto rs = refreshState();
    if (!rs.isOk()) {
        clipboard_.close();
        input_.close();
        capture_.close();
        i3_.disconnect();
        return rs;
    }
    core_open_ = true;
    return DesktopResult<void>::makeOk();
}

void DesktopCore::close() {
    if (!core_open_ && !i3_.connected()) {
        clipboard_.close();
        input_.close();
        capture_.close();
        return;
    }
    clipboard_.close();
    input_.close();
    capture_.close();
    i3_.disconnect();
    coordinator_.reset();
    core_open_ = false;
}

// ── Event pump / state refresh ─────────────────────────────────────────────

void DesktopCore::pumpEvents() {
    if (!core_open_) return;
    // Sync-only i3 mode: no events are subscribed, so the pump is purely a
    // liveness probe — a dead socket (EOF/EPIPE) is detected here and the
    // connection dropped; the next refreshState() reconnects.
    std::vector<I3Event> events;
    if (!i3_.pump(events, 0)) {
        i3_.disconnect();
    }
    clipboard_.pump();  // keeps CLIPBOARD_OWNER bookkeeping current
}

DesktopResult<void> DesktopCore::refreshState() {
    // Reconnect (bounded) when the connection died since the last pump.
    for (int attempt = 0; attempt < 3 && !i3_.connected(); ++attempt) {
        auto c = i3_.connect(i3_socket_, 1000);
        if (c.isOk()) break;
        if (attempt == 2) {
            return DesktopResult<void>::makeError(
                ErrorCode::NotReady,
                "i3 not connected and reconnect failed: " + c.message());
        }
        sleepMs(100);
    }
    auto tree = i3_.getTree(3000);
    if (!tree.isOk()) {
        return DesktopResult<void>::makeError(tree.code(), tree.message());
    }
    std::vector<std::string> names;
    auto ws = i3_.getWorkspaces(3000);
    if (ws.isOk() && ws.value().isArray()) {
        for (const Json& w : ws.value().asArray()) {
            if (w.isObject() && w.contains("name") && w["name"].isString()) {
                names.push_back(w["name"].asString());
            }
        }
    }
    std::string err;
    auto r = state_.applyTree(tree.value(), names, err);
    if (!r.isOk()) {
        return DesktopResult<void>::makeError(
            r.code(), err.empty() ? r.message() : err);
    }
    return DesktopResult<void>::makeOk();
}

DesktopResult<CapturedFrame> DesktopCore::captureNow() {
    if (!core_open_) {
        return DesktopResult<CapturedFrame>::makeError(ErrorCode::NotReady,
                                                       "core not open");
    }
    // The core owns the CaptureId counter; capture() stamps the id we pass.
    const CaptureId id = ++last_capture_id_;
    RawFrame raw;
    auto frame = capture_.capture(id, &raw);
    if (!frame.isOk()) return frame;
    if (config_.capture.max_png_bytes > 0 &&
        frame.value().png.size() >
            static_cast<std::size_t>(config_.capture.max_png_bytes)) {
        // §9: size the response can't carry — fail with the configured limit.
        return DesktopResult<CapturedFrame>::makeError(
            ErrorCode::ProtocolError,
            "PNG exceeds configured max_png_bytes");
    }
    last_raw_frame_ = std::move(raw);
    return frame;
}

DesktopResult<Rect> DesktopCore::resolveRoi(bool has_roi, Rect roi, WindowId wid,
                                            const std::string& title_hint,
                                            int screen_w, int screen_h) {
    if (has_roi) {
        if (roi.width <= 0 || roi.height <= 0) {
            return DesktopResult<Rect>::makeError(ErrorCode::InvalidRequest,
                                                  "ROI width and height must be positive");
        }
        return DesktopResult<Rect>::makeOk(roi);
    }
    if (wid != 0 || !title_hint.empty()) {
        std::string rerr;
        const WindowInfo* w = resolveTarget(state_, wid, title_hint, rerr);
        if (w == nullptr) return DesktopResult<Rect>::makeError(ErrorCode::NotFound, rerr);
        return DesktopResult<Rect>::makeOk(w->geometry);
    }
    return DesktopResult<Rect>::makeOk(Rect{0, 0, screen_w, screen_h});
}

// ── Read-only surface ───────────────────────────────────────────────────────

DesktopResult<Json> DesktopCore::status() {
    Json::Object o;
    o["revision"] = Json::integer(static_cast<long long>(state_.revision()));
    o["window_count"] = Json::integer(static_cast<long long>(state_.windows().size()));
    o["i3_connected"] = Json::boolean(i3_.connected());
    o["capture_backend"] = Json::string(capture_.backend());
    if (const WindowInfo* f = state_.focused()) {
        o["focused_window"] = Json::string(f->title);
    } else {
        o["focused_window"] = Json::string("");
    }
    o["focused_workspace"] = Json::string(state_.focusedWorkspace());
    o["catalog"] = Json::string(catalog_ != nullptr ? catalog_->describe() : "");
    o["config"] = Json::string(config_.describe());
    return DesktopResult<Json>::makeOk(Json::object(std::move(o)));
}

DesktopResult<Json> DesktopCore::snapshot(std::vector<std::uint8_t>* png_out) {
    if (!core_open_) {
        return DesktopResult<Json>::makeError(ErrorCode::NotReady, "core not open");
    }
    auto r = refreshState();
    if (!r.isOk()) return r.errorAs<Json>();
    auto frame = captureNow();
    if (!frame.isOk()) return frame.errorAs<Json>();
    if (png_out != nullptr) *png_out = std::move(frame.value().png);

    const DesktopSnapshot snap = state_.snapshot(frame.value().id, nowMs());

    Json::Object o;
    o["revision"] = Json::integer(static_cast<long long>(snap.revision));
    o["capture_id"] = Json::integer(static_cast<long long>(snap.capture_id));
    o["timestamp_ms"] = Json::integer(static_cast<long long>(snap.timestamp_ms));
    o["screen_width"] = Json::integer(frame.value().width);
    o["screen_height"] = Json::integer(frame.value().height);
    Json::Array windows;
    for (const WindowInfo& w : snap.windows) {
        Json::Object wo;
        wo["id"] = Json::integer(w.id);
        wo["title"] = Json::string(w.title);
        wo["workspace"] = Json::string(w.workspace);
        wo["x"] = Json::integer(w.geometry.x);
        wo["y"] = Json::integer(w.geometry.y);
        wo["width"] = Json::integer(w.geometry.width);
        wo["height"] = Json::integer(w.geometry.height);
        wo["focused"] = Json::boolean(w.focused);
        wo["floating"] = Json::boolean(w.floating);
        wo["visible"] = Json::boolean(w.visible);
        windows.push_back(Json::object(std::move(wo)));
    }
    o["windows"] = Json::array(std::move(windows));
    o["focused_window_title"] = Json::string(snap.focused_window_title);
    o["focused_workspace"] = Json::string(snap.focused_workspace);
    return DesktopResult<Json>::makeOk(Json::object(std::move(o)));
}

// ── Typed action entry points ───────────────────────────────────────────────

DesktopResult<Json> DesktopCore::launch(const std::string& app_id) {
    DesktopAction a;
    a.kind = ActionKind::Launch;
    a.app_id = app_id;
    a.id = next_action_id_++;
    return dispatch(a);
}

DesktopResult<Json> DesktopCore::focus(WindowId id) {
    DesktopAction a;
    a.kind = ActionKind::Focus;
    a.window_id = id;
    a.id = next_action_id_++;
    return dispatch(a);
}

DesktopResult<Json> DesktopCore::focusTitle(const std::string& title) {
    DesktopAction a;
    a.kind = ActionKind::Focus;
    a.title_hint = title;
    a.id = next_action_id_++;
    return dispatch(a);
}

DesktopResult<Json> DesktopCore::click(WindowId id, const std::string& title_hint,
                                       int dx, int dy, bool right,
                                       bool double_click,
                                       const Grounding& grounding,
                                       bool screen_coords) {
    DesktopAction a;
    a.kind = ActionKind::Click;
    a.window_id = id;
    a.title_hint = title_hint;
    a.screen_coords = screen_coords;
    a.offset = {dx, dy};
    a.button_right = right;
    a.double_click = double_click;
    a.capture_id = grounding.capture_id;
    a.grounding_revision = grounding.revision;
    a.id = next_action_id_++;
    return dispatch(a);
}

DesktopResult<Json> DesktopCore::drag(WindowId id, const std::string& title_hint,
                                      int x1, int y1, int x2, int y2,
                                      int steps, int duration_ms, bool right,
                                      const Grounding& grounding,
                                      bool screen_coords) {
    DesktopAction a;
    a.kind = ActionKind::Drag;
    a.window_id = id;
    a.title_hint = title_hint;
    a.screen_coords = screen_coords;
    a.offset = {x1, y1};
    a.offset2 = {x2, y2};
    a.drag_steps = steps;
    a.drag_duration_ms = duration_ms;
    a.button_right = right;
    a.capture_id = grounding.capture_id;
    a.grounding_revision = grounding.revision;
    a.id = next_action_id_++;
    return dispatch(a);
}

DesktopResult<Json> DesktopCore::type(const std::string& utf8, bool secret) {
    DesktopAction a;
    a.kind = ActionKind::Type;
    a.text = utf8;
    a.secret = secret;
    a.id = next_action_id_++;
    return dispatch(a);
}

DesktopResult<Json> DesktopCore::key(const std::vector<std::string>& keys) {
    DesktopAction a;
    a.kind = ActionKind::Key;
    a.keys = keys;
    a.id = next_action_id_++;
    return dispatch(a);
}

DesktopResult<Json> DesktopCore::scroll(WindowId id, const std::string& title_hint,
                                        int clicks, const Grounding& grounding,
                                        int dx, int dy, bool screen_coords) {
    DesktopAction a;
    a.kind = ActionKind::Scroll;
    a.window_id = id;
    a.title_hint = title_hint;
    a.screen_coords = screen_coords;
    a.offset = {dx, dy};
    a.scroll_clicks = clicks;
    a.capture_id = grounding.capture_id;
    a.grounding_revision = grounding.revision;
    a.id = next_action_id_++;
    return dispatch(a);
}

DesktopResult<Json> DesktopCore::closeWindow(WindowId id,
                                             const std::string& title_hint) {
    DesktopAction a;
    a.kind = ActionKind::Close;
    a.window_id = id;
    a.title_hint = title_hint;
    a.id = next_action_id_++;
    return dispatch(a);
}

DesktopResult<Json> DesktopCore::wait(const std::string& title, bool gone,
                                      int timeout_ms) {
    if (!core_open_) {
        return DesktopResult<Json>::makeError(ErrorCode::NotReady,
                                              "core not open");
    }
    if (title.empty()) {
        return DesktopResult<Json>::makeError(ErrorCode::InvalidRequest,
                                              "wait requires a title");
    }
    if (timeout_ms <= 0) timeout_ms = 5000;
    if (timeout_ms > 30000) timeout_ms = 30000;

    bool refresh_failed = false;
    const bool met = ActionVerifier::waitForCondition(
        title, gone, timeout_ms,
        [&]() {
            const auto r = refreshState();
            if (!r.isOk()) refresh_failed = true;
            return r.isOk();
        },
        [&](const std::string& t) { return state_.findByTitle(t); });

    Json::Object o;
    o["title"] = Json::string(title);
    o["gone"] = Json::boolean(gone);
    o["condition_met"] = Json::boolean(met);
    if (met) return DesktopResult<Json>::makeOk(Json::object(std::move(o)));
    if (refresh_failed) {
        return DesktopResult<Json>::makeError(
            ErrorCode::NotReady, "wait: state refresh failed during polling");
    }
    return DesktopResult<Json>::makeError(
        ErrorCode::Timeout,
        "wait: condition not met within " + std::to_string(timeout_ms) + " ms");
}

DesktopResult<Json> DesktopCore::clipboardSet(const std::string& text) {
    if (!core_open_) {
        return DesktopResult<Json>::makeError(ErrorCode::NotReady,
                                              "core not open");
    }
    auto r = clipboard_.setText(text);
    if (!r.isOk()) return r.errorAs<Json>();
    Json::Object o;
    o["set"] = Json::boolean(true);
    o["bytes"] = Json::integer(static_cast<long long>(text.size()));
    return DesktopResult<Json>::makeOk(Json::object(std::move(o)));
}

// ── Tier 2/3 observation & precision tools ──────────────────────────────────

DesktopResult<Json> DesktopCore::screenshot(const ScreenshotRequest& req,
                                            std::vector<std::uint8_t>* png_out) {
    if (!core_open_) {
        return DesktopResult<Json>::makeError(ErrorCode::NotReady, "core not open");
    }
    auto rr = refreshState();
    if (!rr.isOk()) return rr.errorAs<Json>();

    auto raw_res = capture_.captureRaw();
    if (!raw_res.isOk()) return raw_res.errorAs<Json>();
    RawFrame full = std::move(raw_res.value());
    const int sw = full.width;
    const int sh = full.height;

    auto roi_res = resolveRoi(req.has_roi, req.roi, req.window_id, req.title_hint, sw, sh);
    if (!roi_res.isOk()) return roi_res.errorAs<Json>();

    RawFrame cropped;
    Rect clamped{0, 0, 0, 0};
    if (!cropArgb(full, roi_res.value(), cropped, clamped)) {
        return DesktopResult<Json>::makeError(ErrorCode::InvalidRequest,
                                              "requested crop lies outside screen bounds");
    }

    // Cache full-screen baseline & bump capture_id so grounded clicks/drags work immediately.
    last_raw_frame_ = std::move(full);
    const CaptureId cid = ++last_capture_id_;

    if (req.grid) {
        overlayGridArgb(cropped, clamped.x, clamped.y, req.grid_step > 0 ? req.grid_step : 100);
    }

    std::vector<std::uint8_t> png;
    std::string err;
    if (!encodePng(cropped.argb.data(), cropped.width, cropped.height,
                   config_.capture.max_png_bytes, png, err)) {
        const ErrorCode code = (err.rfind("resource exhausted", 0) == 0)
                                   ? ErrorCode::ProtocolError
                                   : ErrorCode::Unavailable;
        return DesktopResult<Json>::makeError(code, err);
    }
    const std::string digest = sha256Hex(png.data(), png.size());
    if (png_out != nullptr) *png_out = std::move(png);

    Json::Object crop_obj;
    crop_obj["x"] = Json::integer(clamped.x);
    crop_obj["y"] = Json::integer(clamped.y);
    crop_obj["width"] = Json::integer(clamped.width);
    crop_obj["height"] = Json::integer(clamped.height);

    Json::Object o;
    o["revision"] = Json::integer(static_cast<long long>(state_.revision()));
    o["capture_id"] = Json::integer(static_cast<long long>(cid));
    o["screen_width"] = Json::integer(sw);
    o["screen_height"] = Json::integer(sh);
    o["crop"] = Json::object(std::move(crop_obj));
    o["grid"] = Json::boolean(req.grid);
    if (req.grid) o["grid_step"] = Json::integer(req.grid_step > 0 ? req.grid_step : 100);
    o["sha256"] = Json::string(digest);
    return DesktopResult<Json>::makeOk(Json::object(std::move(o)));
}

DesktopResult<Json> DesktopCore::detectChange(const ChangeRequest& req,
                                              std::vector<std::uint8_t>* png_out) {
    if (!core_open_) {
        return DesktopResult<Json>::makeError(ErrorCode::NotReady, "core not open");
    }
    auto rr = refreshState();
    if (!rr.isOk()) return rr.errorAs<Json>();

    // Establish baseline if none was cached yet.
    if (last_raw_frame_.argb.empty()) {
        auto base = capture_.captureRaw();
        if (!base.isOk()) return base.errorAs<Json>();
        last_raw_frame_ = std::move(base.value());
    }
    const RawFrame baseline = last_raw_frame_;
    auto roi_res = resolveRoi(req.has_roi, req.roi, req.window_id, req.title_hint,
                              baseline.width, baseline.height);
    if (!roi_res.isOk()) return roi_res.errorAs<Json>();
    const Rect roi = roi_res.value();

    const int timeout_ms = std::clamp(req.timeout_ms, 0, 30000);
    const int poll_ms = std::clamp(req.poll_ms > 0 ? req.poll_ms : 150, 30, 1000);
    const double threshold = std::clamp(req.threshold, 0.0, 1.0);
    const int pixel_delta = std::clamp(req.pixel_delta > 0 ? req.pixel_delta : 15, 1, 255);

    const std::int64_t t0 = nowMs();
    const std::int64_t deadline = t0 + timeout_ms;
    RawFrame latest;
    RegionDiff diff;
    bool changed = false;

    for (;;) {
        auto cur = capture_.captureRaw();
        if (!cur.isOk()) return cur.errorAs<Json>();
        latest = std::move(cur.value());
        diff = diffArgb(baseline, latest, roi, pixel_delta);
        changed = (diff.changed_pixels > 0 && diff.change_ratio >= threshold);
        if (changed || nowMs() >= deadline) break;
        sleepMs(poll_ms);
    }

    const std::int64_t elapsed = nowMs() - t0;
    (void)refreshState();
    last_raw_frame_ = latest;
    const CaptureId cid = ++last_capture_id_;

    if (req.include_png && png_out != nullptr) {
        RawFrame cropped;
        Rect clamped{0, 0, 0, 0};
        const RawFrame* target = &latest;
        if (req.has_roi || req.window_id != 0 || !req.title_hint.empty()) {
            if (cropArgb(latest, roi, cropped, clamped)) target = &cropped;
        }
        std::string err;
        std::vector<std::uint8_t> png;
        if (encodePng(target->argb.data(), target->width, target->height,
                      config_.capture.max_png_bytes, png, err)) {
            *png_out = std::move(png);
        }
    }

    Json::Object bbox;
    bbox["x"] = Json::integer(diff.bbox.x);
    bbox["y"] = Json::integer(diff.bbox.y);
    bbox["width"] = Json::integer(diff.bbox.width);
    bbox["height"] = Json::integer(diff.bbox.height);

    Json::Object o;
    o["changed"] = Json::boolean(changed);
    o["changed_pixels"] = Json::integer(diff.changed_pixels);
    o["total_pixels"] = Json::integer(diff.total_pixels);
    o["change_ratio"] = Json::number(diff.change_ratio);
    o["bbox"] = Json::object(std::move(bbox));
    o["elapsed_ms"] = Json::integer(static_cast<long long>(elapsed));
    o["capture_id"] = Json::integer(static_cast<long long>(cid));
    o["revision"] = Json::integer(static_cast<long long>(state_.revision()));
    o["screen_width"] = Json::integer(latest.width);
    o["screen_height"] = Json::integer(latest.height);
    return DesktopResult<Json>::makeOk(Json::object(std::move(o)));
}

DesktopResult<Json> DesktopCore::extract(const ExtractRequest& req) {
    if (!core_open_) {
        return DesktopResult<Json>::makeError(ErrorCode::NotReady, "core not open");
    }
    const bool want_roi = req.has_roi || req.window_id != 0 || !req.title_hint.empty();
    const std::string mode = req.mode.empty() ? (want_roi ? "ocr" : "clipboard") : req.mode;

    if (mode == "clipboard") {
        const int tmo = std::clamp(req.timeout_ms > 0 ? req.timeout_ms : 2000, 100, 10000);
        auto txt = clipboard_.getText(tmo);
        if (!txt.isOk()) return txt.errorAs<Json>();
        Json::Object o;
        o["mode"] = Json::string("clipboard");
        o["text"] = Json::string(txt.value());
        o["bytes"] = Json::integer(static_cast<long long>(txt.value().size()));
        o["revision"] = Json::integer(static_cast<long long>(state_.revision()));
        return DesktopResult<Json>::makeOk(Json::object(std::move(o)));
    }
    if (mode != "ocr") {
        return DesktopResult<Json>::makeError(ErrorCode::InvalidRequest,
                                              "extract mode must be 'ocr' or 'clipboard'");
    }

    auto rr = refreshState();
    if (!rr.isOk()) return rr.errorAs<Json>();
    auto raw_res = capture_.captureRaw();
    if (!raw_res.isOk()) return raw_res.errorAs<Json>();
    RawFrame full = std::move(raw_res.value());
    auto roi_res = resolveRoi(req.has_roi, req.roi, req.window_id, req.title_hint,
                              full.width, full.height);
    if (!roi_res.isOk()) return roi_res.errorAs<Json>();

    RawFrame cropped;
    Rect clamped{0, 0, 0, 0};
    if (!cropArgb(full, roi_res.value(), cropped, clamped)) {
        return DesktopResult<Json>::makeError(ErrorCode::InvalidRequest,
                                              "extract ROI lies outside screen bounds");
    }
    last_raw_frame_ = std::move(full);
    const CaptureId cid = ++last_capture_id_;

    std::vector<std::uint8_t> png;
    std::string err;
    if (!encodePng(cropped.argb.data(), cropped.width, cropped.height,
                   config_.capture.max_png_bytes, png, err)) {
        return DesktopResult<Json>::makeError(ErrorCode::Unavailable, err);
    }
    auto ocr = runTesseract(png, req.psm > 0 ? req.psm : 6, false,
                            req.timeout_ms > 0 ? req.timeout_ms : 10000);
    if (!ocr.isOk()) return ocr.errorAs<Json>();

    Json::Object crop_obj;
    crop_obj["x"] = Json::integer(clamped.x);
    crop_obj["y"] = Json::integer(clamped.y);
    crop_obj["width"] = Json::integer(clamped.width);
    crop_obj["height"] = Json::integer(clamped.height);

    Json::Object o;
    o["mode"] = Json::string("ocr");
    o["text"] = Json::string(ocr.value());
    o["crop"] = Json::object(std::move(crop_obj));
    o["capture_id"] = Json::integer(static_cast<long long>(cid));
    o["revision"] = Json::integer(static_cast<long long>(state_.revision()));
    return DesktopResult<Json>::makeOk(Json::object(std::move(o)));
}

DesktopResult<Json> DesktopCore::find(const FindRequest& req) {
    if (!core_open_) {
        return DesktopResult<Json>::makeError(ErrorCode::NotReady, "core not open");
    }
    if (req.query.empty() && req.color.empty()) {
        return DesktopResult<Json>::makeError(
            ErrorCode::InvalidRequest, "desktop_find requires 'query' (text) or 'color' (#RRGGBB)");
    }
    auto rr = refreshState();
    if (!rr.isOk()) return rr.errorAs<Json>();
    auto raw_res = capture_.captureRaw();
    if (!raw_res.isOk()) return raw_res.errorAs<Json>();
    RawFrame full = std::move(raw_res.value());
    const int sw = full.width;
    const int sh = full.height;

    auto roi_res = resolveRoi(req.has_roi, req.roi, req.window_id, req.title_hint, sw, sh);
    if (!roi_res.isOk()) return roi_res.errorAs<Json>();
    const Rect roi = roi_res.value();

    last_raw_frame_ = full;
    const CaptureId cid = ++last_capture_id_;

    Json::Array matches;
    std::string mode;

    if (!req.color.empty()) {
        mode = "color";
        std::uint8_t cr = 0, cg = 0, cb = 0;
        if (!parseHexColor(req.color, cr, cg, cb)) {
            return DesktopResult<Json>::makeError(
                ErrorCode::InvalidRequest, "color must be hex #RRGGBB");
        }
        const auto found = findColorRegionsArgb(
            full, roi, cr, cg, cb,
            req.tolerance >= 0 ? req.tolerance : 18,
            req.min_pixels > 0 ? req.min_pixels : 25,
            req.max_matches > 0 ? req.max_matches : 24);
        for (const ColorMatch& m : found) {
            Json::Object mo;
            mo["x"] = Json::integer(m.bbox.x);
            mo["y"] = Json::integer(m.bbox.y);
            mo["width"] = Json::integer(m.bbox.width);
            mo["height"] = Json::integer(m.bbox.height);
            mo["cx"] = Json::integer(m.cx);
            mo["cy"] = Json::integer(m.cy);
            mo["pixels"] = Json::integer(m.pixels);
            matches.push_back(Json::object(std::move(mo)));
        }
    } else {
        mode = "text";
        RawFrame cropped;
        Rect clamped{0, 0, 0, 0};
        if (!cropArgb(full, roi, cropped, clamped)) {
            return DesktopResult<Json>::makeError(ErrorCode::InvalidRequest,
                                                  "find ROI lies outside screen bounds");
        }
        std::vector<std::uint8_t> png;
        std::string err;
        if (!encodePng(cropped.argb.data(), cropped.width, cropped.height,
                       config_.capture.max_png_bytes, png, err)) {
            return DesktopResult<Json>::makeError(ErrorCode::Unavailable, err);
        }
        auto tsv_res = runTesseract(png, 6, true, 10000);
        if (!tsv_res.isOk()) return tsv_res.errorAs<Json>();

        const std::string needle = toLowerCopy(req.query);
        std::istringstream in(tsv_res.value());
        std::string line;
        bool header = true;
        int limit = std::clamp(req.max_matches > 0 ? req.max_matches : 24, 1, 64);
        while (std::getline(in, line)) {
            if (header) { header = false; continue; }
            if (line.empty()) continue;
            // Tesseract TSV columns: level page block par line word left top width height conf text
            std::vector<std::string> cols;
            std::size_t start = 0;
            for (int c = 0; c < 11; ++c) {
                const std::size_t tab = line.find('\t', start);
                if (tab == std::string::npos) break;
                cols.push_back(line.substr(start, tab - start));
                start = tab + 1;
            }
            if (cols.size() < 11) continue;
            std::string word = line.substr(start);
            while (!word.empty() && (word.back() == '\r' || word.back() == '\n')) word.pop_back();
            if (word.empty()) continue;
            if (toLowerCopy(word).find(needle) == std::string::npos) continue;

            const int lx = clamped.x + std::atoi(cols[6].c_str());
            const int ty = clamped.y + std::atoi(cols[7].c_str());
            const int ww = std::atoi(cols[8].c_str());
            const int hh = std::atoi(cols[9].c_str());
            const double conf = std::atof(cols[10].c_str());

            Json::Object mo;
            mo["text"] = Json::string(word);
            mo["x"] = Json::integer(lx);
            mo["y"] = Json::integer(ty);
            mo["width"] = Json::integer(ww);
            mo["height"] = Json::integer(hh);
            mo["cx"] = Json::integer(lx + ww / 2);
            mo["cy"] = Json::integer(ty + hh / 2);
            mo["confidence"] = Json::number(conf);
            matches.push_back(Json::object(std::move(mo)));
            if (static_cast<int>(matches.size()) >= limit) break;
        }
    }

    Json::Object o;
    o["mode"] = Json::string(mode);
    o["found"] = Json::boolean(!matches.empty());
    o["count"] = Json::integer(static_cast<long long>(matches.size()));
    o["matches"] = Json::array(std::move(matches));
    o["capture_id"] = Json::integer(static_cast<long long>(cid));
    o["revision"] = Json::integer(static_cast<long long>(state_.revision()));
    o["screen_width"] = Json::integer(sw);
    o["screen_height"] = Json::integer(sh);
    return DesktopResult<Json>::makeOk(Json::object(std::move(o)));
}

DesktopResult<Json> DesktopCore::waitForElement(const WaitElementRequest& req,
                                                std::vector<std::uint8_t>* png_out) {
    if (!core_open_) {
        return DesktopResult<Json>::makeError(ErrorCode::NotReady, "core not open");
    }
    const int timeout_ms = std::clamp(req.timeout_ms > 0 ? req.timeout_ms : 10000, 100, 30000);
    const int poll_ms = std::clamp(req.poll_ms > 0 ? req.poll_ms : 250, 50, 2000);
    const std::int64_t t0 = nowMs();
    const std::int64_t deadline = t0 + timeout_ms;

    for (;;) {
        auto r = find(req.find);
        if (!r.isOk()) return r;
        const bool found = r.value().contains("found") && r.value()["found"].isBool() &&
                           r.value()["found"].asBool();
        const bool satisfied = req.gone ? !found : found;
        if (satisfied) {
            if (req.include_png && png_out != nullptr && !last_raw_frame_.argb.empty()) {
                std::string err;
                std::vector<std::uint8_t> png;
                if (encodePng(last_raw_frame_.argb.data(), last_raw_frame_.width,
                              last_raw_frame_.height, config_.capture.max_png_bytes, png, err)) {
                    *png_out = std::move(png);
                }
            }
            Json::Object o = r.value().asObject();
            o["condition_met"] = Json::boolean(true);
            o["gone"] = Json::boolean(req.gone);
            o["elapsed_ms"] = Json::integer(static_cast<long long>(nowMs() - t0));
            return DesktopResult<Json>::makeOk(Json::object(std::move(o)));
        }
        if (nowMs() >= deadline) {
            return DesktopResult<Json>::makeError(
                ErrorCode::Timeout,
                "wait_for_element: condition not met within " + std::to_string(timeout_ms) + " ms");
        }
        sleepMs(poll_ms);
    }
}

// ── The pipeline ────────────────────────────────────────────────────────────

DesktopResult<Json> DesktopCore::dispatch(const DesktopAction& action) {
    if (!core_open_) {
        return DesktopResult<Json>::makeError(ErrorCode::NotReady,
                                              "core not open");
    }
    pumpEvents();
    auto rs = refreshState();
    if (!rs.isOk()) return rs.errorAs<Json>();

    // One mutating action at a time (§9.2).
    if (!coordinator_.tryBegin(action.id)) {
        return DesktopResult<Json>::makeError(
            ErrorCode::Busy, "another action is in flight");
    }
    struct Guard {
        ActionCoordinator* c;
        ActionId id;
        ~Guard() { c->end(id); }
    } guard{&coordinator_, action.id};

    DesktopAction a = action;

    // Target resolution against the freshly refreshed tree.
    // Screen-absolute actions (screen_coords=true) resolve window metadata
    // best-effort by containment instead of requiring a window target.
    if (a.kind == ActionKind::Focus || a.kind == ActionKind::Close ||
        ((a.kind == ActionKind::Click || a.kind == ActionKind::Scroll || a.kind == ActionKind::Drag) &&
         !a.screen_coords)) {
        std::string rerr;
        const WindowInfo* w = resolveTarget(state_, a.window_id, a.title_hint, rerr);
        if (w == nullptr) {
            ActionResult res;
            res.id = action.id;
            res.state = ActionState::Rejected;
            res.detail = rerr;
            res.error = ErrorCode::NotFound;
            res.revision_after = state_.revision();
            logAction(action, res);
            return DesktopResult<Json>::makeError(ErrorCode::NotFound, rerr);
        }
        a.window_id = w->id;
        if (a.title_hint.empty()) a.title_hint = w->title;
    } else if (a.screen_coords &&
               (a.kind == ActionKind::Click || a.kind == ActionKind::Scroll || a.kind == ActionKind::Drag)) {
        if (const WindowInfo* w = windowContainingPoint(state_, a.offset.x, a.offset.y)) {
            a.window_id = w->id;
            if (a.title_hint.empty()) a.title_hint = w->title;
        }
    }

    // Strict grounding gate for coordinate actions (§10): stale capture_id or
    // revision is the dedicated protocol-level StaleSession error, checked
    // before policy so it wins over a generic Rejected verdict. Policy rule 3
    // remains as defense-in-depth for direct evaluate() callers.
    {
        std::string gerr;
        auto g = verifier_.checkGrounding(a, state_, last_capture_id_, gerr);
        if (!g.isOk()) return g.errorAs<Json>();
    }

    // Policy gate (§10).
    bool grounding_current = true;
    if (a.kind == ActionKind::Click || a.kind == ActionKind::Scroll || a.kind == ActionKind::Drag) {
        grounding_current = (a.capture_id != 0 &&
                             a.capture_id == last_capture_id_ &&
                             a.grounding_revision == state_.revision());
    }
    const DesktopPolicy::Decision decision = policy_->evaluate(a, grounding_current);
    if (decision.verdict == DesktopPolicy::Verdict::Deny) {
        ActionResult res;
        res.id = a.id;
        res.state = ActionState::Rejected;
        res.detail = decision.reason;
        res.error = ErrorCode::Rejected;
        res.revision_after = state_.revision();
        logAction(a, res);
        return DesktopResult<Json>::makeError(ErrorCode::Rejected, decision.reason);
    }
    if (decision.verdict == DesktopPolicy::Verdict::NeedApproval) {
        // MVP has no approval channel yet: fail closed rather than act.
        const std::string why = decision.reason +
                                " (no approval channel in this build)";
        ActionResult res;
        res.id = a.id;
        res.state = ActionState::Rejected;
        res.detail = why;
        res.error = ErrorCode::Rejected;
        res.revision_after = state_.revision();
        logAction(a, res);
        return DesktopResult<Json>::makeError(ErrorCode::Rejected, why);
    }

    const DesktopState before = state_;
    last_has_coords_ = false;
    last_has_drag_coords_ = false;

    auto exec = executeAction(a);
    if (!exec.isOk()) {
        ActionResult res;
        res.id = a.id;
        res.state = ActionState::Failed;
        res.detail = exec.message();
        res.error = exec.code();
        res.revision_after = state_.revision();
        logAction(a, res);
        return DesktopResult<Json>::makeError(exec.code(), exec.message());
    }

    // Launch settles: bounded wait until a window not present in `before`
    // appears (xterm can take >250ms to map; §10: verified-or-unknown).
    if (a.kind == ActionKind::Launch) {
        const std::int64_t deadline = nowMs() + 2500;
        for (;;) {
            bool appeared = false;
            for (const WindowInfo& w : state_.windows()) {
                bool known = false;
                for (const WindowInfo& bw : before.windows()) {
                    if (bw.id == w.id) { known = true; break; }
                }
                if (!known) { appeared = true; break; }
            }
            if (appeared || nowMs() >= deadline) break;
            pumpEvents();
            if (!refreshState().isOk()) break;
            sleepMs(50);
        }
    }

    // Focus/Close settle: i3 replies to `focus`/`kill` before the transition
    // lands in the tree, so a single immediate refresh is a race (observed
    // flake: close verified or FAILED run-to-run). Bounded wait until the
    // postcondition holds; on deadline the verifier judges the final tree.
    if (a.kind == ActionKind::Focus || a.kind == ActionKind::Close) {
        const std::int64_t deadline = nowMs() + 2500;
        for (;;) {
            bool settled = false;
            const WindowInfo* w = state_.find(a.window_id);
            if (a.kind == ActionKind::Focus) {
                settled = (w != nullptr && w->focused);
            } else {
                settled = (w == nullptr);
            }
            if (settled || nowMs() >= deadline) break;
            pumpEvents();
            if (!refreshState().isOk()) break;
            sleepMs(50);
        }
    }

    const ActionResult res = verifyAction(a, before);
    logAction(a, res);

    Json::Object o;
    o["action_id"] = Json::integer(static_cast<long long>(a.id));
    o["state"] = Json::string(actionStateToString(res.state));
    o["ok"] = Json::boolean(res.ok);
    o["detail"] = Json::string(res.detail);
    o["revision"] = Json::integer(static_cast<long long>(res.revision_after));
    if (res.capture_after != 0) {
        o["capture_id"] = Json::integer(static_cast<long long>(res.capture_after));
    }
    if (last_has_coords_) {
        o["root_x"] = Json::integer(last_from_.x);
        o["root_y"] = Json::integer(last_from_.y);
        o["coord_mode"] = Json::string(a.screen_coords ? "screen" : "window");
        if (a.window_id != 0) o["window_id"] = Json::integer(a.window_id);
        if (!a.title_hint.empty()) o["window_title"] = Json::string(a.title_hint);
    }
    if (last_has_drag_coords_) {
        o["from_x"] = Json::integer(last_from_.x);
        o["from_y"] = Json::integer(last_from_.y);
        o["to_x"] = Json::integer(last_to_.x);
        o["to_y"] = Json::integer(last_to_.y);
        o["steps"] = Json::integer(a.drag_steps);
        o["duration_ms"] = Json::integer(a.drag_duration_ms);
    }
    if (res.ok) return DesktopResult<Json>::makeOk(Json::object(std::move(o)));
    return DesktopResult<Json>::makeError(
        res.error,
        std::string("state=") + actionStateToString(res.state) + ": " + res.detail);
}

// i3 criteria selecting a window by X window ID (hex form, as xwininfo
// prints it). Verified against i3 4.25.1: [id="0x..."] focus / kill succeed;
// bare "focus" without criteria fails. The id token in the criteria parser
// (src/commands_parser.c token list: 'class','instance',...,'id',...) matches
// the _NET_WM window, i.e. the tree's "window" field = our WindowId.
static std::string windowCriteria(WindowId id) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "[id=\"0x%x\"]", static_cast<unsigned>(id));
    return std::string(buf);
}

DesktopResult<void> DesktopCore::executeAction(const DesktopAction& a) {
    switch (a.kind) {
        case ActionKind::Launch: {
            const AppEntry* e = catalog_->find(a.app_id);
            if (e == nullptr || !e->enabled) {
                return DesktopResult<void>::makeError(
                    ErrorCode::NotFound, "app not launchable: " + a.app_id);
            }
            auto sp = spawnApp(*e, config_.display.x_display,
                               config_.display.xauthority_path);
            if (!sp.isOk()) {
                return DesktopResult<void>::makeError(sp.code(), sp.message());
            }
            return DesktopResult<void>::makeOk();
        }
        case ActionKind::Focus: {
            auto r = i3_.command(windowCriteria(a.window_id) + " focus", 3000);
            if (!r.isOk()) {
                return DesktopResult<void>::makeError(r.code(), r.message());
            }
            return DesktopResult<void>::makeOk();
        }
        case ActionKind::Close: {
            auto r = i3_.command(windowCriteria(a.window_id) + " kill", 3000);
            if (!r.isOk()) {
                return DesktopResult<void>::makeError(r.code(), r.message());
            }
            return DesktopResult<void>::makeOk();
        }
        case ActionKind::Click: {
            Point p{a.offset.x, a.offset.y};
            if (!a.screen_coords) {
                const WindowInfo* w = state_.find(a.window_id);
                if (w == nullptr) {
                    return DesktopResult<void>::makeError(
                        ErrorCode::NotFound, "window vanished before dispatch");
                }
                p = X11Input::resolveTarget(*w, a.offset.x, a.offset.y);
            } else {
                p.x = std::max(0, p.x);
                p.y = std::max(0, p.y);
            }
            last_from_ = p;
            last_has_coords_ = true;
            return input_.click(p.x, p.y, a.button_right, a.double_click);
        }
        case ActionKind::Drag: {
            Point p1{a.offset.x, a.offset.y};
            Point p2{a.offset2.x, a.offset2.y};
            if (!a.screen_coords) {
                const WindowInfo* w = state_.find(a.window_id);
                if (w == nullptr) {
                    return DesktopResult<void>::makeError(
                        ErrorCode::NotFound, "window vanished before dispatch");
                }
                p1 = X11Input::resolveTarget(*w, a.offset.x, a.offset.y);
                p2 = X11Input::resolveTarget(*w, a.offset2.x, a.offset2.y);
            } else {
                p1.x = std::max(0, p1.x); p1.y = std::max(0, p1.y);
                p2.x = std::max(0, p2.x); p2.y = std::max(0, p2.y);
            }
            last_from_ = p1;
            last_to_ = p2;
            last_has_coords_ = true;
            last_has_drag_coords_ = true;
            return input_.drag(p1.x, p1.y, p2.x, p2.y, a.drag_steps,
                               a.drag_duration_ms, a.button_right);
        }
        case ActionKind::Scroll: {
            Point p{a.offset.x, a.offset.y};
            if (!a.screen_coords) {
                const WindowInfo* w = state_.find(a.window_id);
                if (w == nullptr) {
                    return DesktopResult<void>::makeError(
                        ErrorCode::NotFound, "window vanished before dispatch");
                }
                p = X11Input::resolveTarget(*w, a.offset.x, a.offset.y);
            } else {
                p.x = std::max(0, p.x);
                p.y = std::max(0, p.y);
            }
            last_from_ = p;
            last_has_coords_ = true;
            return input_.scroll(p.x, p.y, a.scroll_clicks);
        }
        case ActionKind::Type:
            return input_.typeText(clipboard_, a.text);
        case ActionKind::Key:
            return input_.keyCombo(a.keys);
        default:
            return DesktopResult<void>::makeError(
                ErrorCode::InvalidRequest,
                std::string("kind not executable: ") + kindName(a.kind));
    }
}

ActionResult DesktopCore::verifyAction(const DesktopAction& action,
                                       const DesktopState& before) {
    ActionResult r;
    r.id = action.id;
    pumpEvents();
    const auto rr = refreshState();
    if (!rr.isOk()) {
        r.state = ActionState::Unknown;
        r.detail = "post-action state refresh failed: " + rr.message();
        r.error = ErrorCode::Unavailable;
        return r;
    }
    bool capture_valid = false;
    if (action.kind == ActionKind::Launch) {
        // Evidence for "did the window actually appear": a fresh capture.
        auto f = captureNow();
        capture_valid = f.isOk();
        if (f.isOk()) r.capture_after = f.value().id;
    }
    const ActionVerifier::Evidence ev =
        verifier_.verify(action, before, state_, capture_valid);
    r.state = ev.state;
    r.detail = ev.detail;
    // Dispatched counts as ok: the event was injected and nothing
    // contradicts it. §10 verified-or-unknown governs postcondition claims,
    // not dispatch success; the response still carries state=DISPATCHED so
    // callers can tell injection from verification.
    r.ok = (ev.state == ActionState::Verified ||
            ev.state == ActionState::Executed ||
            ev.state == ActionState::Dispatched);
    r.revision_after = state_.revision();
    if (!r.ok && r.error == ErrorCode::Unavailable) {
        r.error = ErrorCode::VerificationFailed;
    }
    return r;
}

void DesktopCore::logAction(const DesktopAction& action,
                            const ActionResult& result) {
    std::string target = action.title_hint.empty()
                             ? std::to_string(static_cast<long long>(action.window_id))
                             : action.title_hint;
    const char* extra = (action.kind == ActionKind::Type) ? " text=<redacted>" : "";
    std::fprintf(stderr,
                 "desktopd: action id=%lld kind=%s target='%s' state=%s "
                 "detail='%s'%s\n",
                 static_cast<long long>(action.id), kindName(action.kind),
                 target.c_str(), actionStateToString(result.state),
                 result.detail.c_str(), extra);
}

}  // namespace desktop