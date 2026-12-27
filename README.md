<!-- Copyright (c) 2026 ITERFORM. SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-ITERFORM-Commercial -->

# Ariadne's desk — Native Computer Use Runtime

- Note from aLca :: Not even an *proof of concept* yet, but the first working prototype of a native Linux desktop runtime for Ariadne we hacked together in a few hours while bored. The goal is to provide a fully isolated, reproducible, and secure desktop environment that can be used for human-computer interaction in a controlled manner. This is an early-stage preview, and the implementation is still in progress. Feedback and contributions are welcome.

While every lab out there is busy larping about Electron "desktop apps" and shipping Android companion apps (we've already had ours 3×-sandboxed since May anyway) just to steer 08/15 agents, we went the other way and gave **Ariadne** her **own native Linux desktop**.

Not a browser wrapper. Not Playwright, Selenium, PyAutoGUI, or `xdotool`. Not a shell-script puppet hijacking the human's cursor.

**Ariadne's desk** is a persistent, isolated graphical computer built **for the agent herself**:
- **Rootless Podman runtime** housing Xvfb + i3 window manager + D-Bus + x11vnc + persistent application home and workspace, completely sealed off from the host's X11/Wayland sockets, SSH private keys, credentials, and home directory.
- **Native C++20 `desktopd` daemon (container PID 1)** driven over a Unix-domain socket via raw native interfaces: **i3 IPC**, **XTEST**, **MIT-SHM** frame capture, and POSIX process supervision.
- **Her own live video stream** — humans just open a read-only viewer window beside her and watch it happen.

**The model decides. Native C++ executes. The runtime verifies.**

**Contract:** [`PLAN.md`](PLAN.md) (imported from `ariadne/LabPlans/desktop.md`, 2026-12-18).

---

## Relationship to the other repos

This repo is deliberately **cut off from [`ariadne`](https://github.com/ITERFORM/ariadne) and [`limbo`](https://github.com/ITERFORM/Limbo)** for now: standalone build, standalone tests, no dependency on either codebase. The blueprint's ariadne-integration sections (`ToolRegistry`, `ToolGate`, ACP classification, harness config, image-marker transport) are implemented as a *deferred integration wave* — the subsystem boundary is the Unix socket protocol defined in `PLAN.md §9`, which is all `ariadne` will ever need.

## Layout (target, per PLAN.md §4/§13/§15)

```text
src/desktop/     daemon + host-client library (types, protocol, i3 IPC,
                 capture, input, coordinator, verifier, ...)
src/tools/       desktop_tools.cpp (tool factory — integration wave)
src/desktopd/    desktopd_main.cpp (container PID 1)
tests/           standalone CHECK-style test binaries
deployment/      Containerfile, i3 config, applications.yaml, pod scripts
docs/            ARCHITECTURE / PROTOCOL / SECURITY / OPERATIONS / ...
mk/              desktop.mk build fragment
```

## Status

- [x] Repo bootstrap on branch `private/desktop`.
- [x] P0 environment inventory — see `docs/ENVIRONMENT.md`.
- [x] Subsystem skeleton + build fragment.
- [x] P1: Podman desktop visible on host VNC viewer.

---

## Philosophy

> **Do not worship the frontier. Instrument it.**

A transcript is a representation, not a mind.

A context window is working capacity, not persistent memory.

A tool is not sandboxed because its command was inspected.

A desktop is not an agent's environment because a script hijacked the human's mouse.

A retry is not safe merely because a request failed.

A ported file is not a feature until the execution path reaches it.

A benchmark is a question, not a verdict.

> Part of [ITERFORM ƨdɒ⅃](https://github.com/ITERFORM).  
> *The system is never merely built. It participates in building what it becomes.*

---

## ITERFORM

| System | Owns |
|---|---|
| [ISOMORPH](https://github.com/ITERFORM/ISOMORPH) | Quantitative backtesting, forward, and live execution |
| [MazeMaker](https://github.com/ITERFORM/Mazemaker) | Semantic memory, knowledge graph, and consolidation |
| [Ariadne](https://github.com/ITERFORM/ariadne) | Native C++20 agent harness |
| **Ariadne's desk** | Isolated native Linux desktop runtime for the agent herself (`desktopd` + Xvfb + i3 + x11vnc in rootless Podman) |
| [Limbo](https://github.com/ITERFORM/Limbo) | Local model loading, quantized execution, placement, and serving |
| [Pulse](https://github.com/ITERFORM/Pulse) | Signal aggregation scored by verifiable metrics |

---

*Merry Christmas — dear roleplayers. After our desktop rant, people will understand who is meant.*
