# clipboard-helper — Linux

Qt 6 / C++17 implementation of the `clipboard-helper` agent for Linux. Sibling to `macos/` (Swift + AppKit) and `windows/` (C++17 + clang-cl).

Speaks the same length-prefixed `HelperMessage` protobuf wire protocol; runtime-selects between **Wayland** (`ext-data-control-v1` for KDE Plasma 6, `wlr-data-control-unstable-v1` for wlroots compositors), **X11** (Qt `xcb` QClipboard), and **GNOME XWayland** (force `QT_QPA_PLATFORM=xcb` because Mutter does not implement any data-control extension).

> **Status — TEXT + IMAGE + FILES in both directions**: IPC layer, dispatch, parent watchdog, backend detector all in. The Wayland (`wlr-data-control` + `ext-data-control`) and X11 backends serve all three content types to local pasters (remote → local, delayed rendering) and report all three when the user copies locally (local → remote, `CLIPBOARD_CHANGED`).

| Direction | TEXT | IMAGE | FILES |
|---|---|---|---|
| Remote → local (`SET_CLIPBOARD` / `ANNOUNCE_DELAYED`) | yes | yes (WebP in, PNG/BMP out) | yes (paths via `PROVIDE_DATA`) |
| Local → remote (`CLIPBOARD_CHANGED`) | yes (empty text is not reported) | yes (PNG payload) | yes (served via `FILE_CHUNK_REQUEST`) |

Remote → local IMAGE decodes the lossless WebP shen sends on the wire via **libwebp** directly (see `src/webp_decode.*`) and re-encodes per paste consumer's MIME (PNG / BMP / Qt-native QImage) using qtbase's built-in image writers. Decoding via libwebp avoids depending on the optional Qt WebP image-format plugin (`qt6-image-formats-plugins` / `qt6-qtimageformats`), which is trivially absent on a minimal install and silently breaks image paste.

Local → remote IMAGE (`src/image_encode.*`) reports the copied image as **PNG** with `content_hash` = SHA-256 of the PNG bytes, the same payload the macOS and Windows helpers report. Priority on a local change is files → image → text, as on macOS, because image sources (browsers, chat apps) also offer a text rendering. Accepted source MIMEs, in order: `image/png` (passed through), `image/webp` (libwebp), `image/bmp`, `image/x-bmp`, `image/jpeg`, `image/gif`; on X11, any other image Qt can read is taken via `QMimeData::imageData()`. A PNG larger than the 16 MiB frame cap minus 64 KiB is not reported (logged as a warning) and nothing else is reported for that change.

The FILES path mirrors the macOS helper's flow: shen downloads files locally and returns newline-joined absolute paths via PROVIDE_DATA; the helper formats those into `file://` URIs joined by CRLF per RFC 2483 and writes them to the paste consumer's fd as `text/uri-list`.

## Architecture

```
shen / leviathan (parent)
        │
        │ AF_UNIX SOCK_STREAM, length-prefixed protobuf
        ▼
clipboard-helper
  ├─ socket_server (worker thread, accept + frame I/O)
  ├─ dispatch (HelperMessage routing)
  ├─ clipboard_manager (Qt event loop, QClipboard + DelayedMimeData)
  │     ├─ Wayland backend  (ext-data-control / wlr-data-control)
  │     └─ X11 backend       (Qt xcb QClipboard)
  ├─ image_encode (local image → PNG payload)
  ├─ backend_detector (env vars → backend choice)
  └─ parent_watchdog (prctl PR_SET_PDEATHSIG + /proc/<pid> poll)
```

## Build prerequisites

| Dependency | Floor | Debian/Ubuntu | Fedora |
|---|---|---|---|
| CMake | 3.21 | `cmake` | `cmake` |
| clang or gcc | clang 16+ / gcc 12+ | `clang` | `clang` |
| Qt 6 (Core + Gui) | 6.4 (Debian 13 / Ubuntu 24.04 stock) | `qt6-base-dev` | `qt6-qtbase-devel` |
| libwebp (WebP image decode) | any | `libwebp-dev` | `libwebp-devel` |

### Runtime portability

The GitHub Actions release build runs on `ubuntu-24.04`, which links
the binary against **glibc 2.39**. End users on older distributions
(Ubuntu 22.04 = glibc 2.35, Debian 12 bookworm = glibc 2.36) will hit
`GLIBC_2.XX not found` at startup. Build from source on the target
distro to work around it; a future CI improvement could move to an
`ubuntu-22.04` runner + `aqtinstall` for a wider compatibility floor
at the cost of more CI complexity.

Wayland backend dependencies (added in the next PR alongside the actual binding):

| Dependency | Purpose |
|---|---|
| `libwayland-client` | Wayland protocol I/O |
| `wayland-protocols ≥ 1.32` | provides `wlr-data-control-unstable-v1.xml` |
| `wayland-scanner` | code-gen for protocol XML → client stubs |

## Build

```bash
cd clipboard-helper/linux
mkdir -p build && cd build
cmake -DCMAKE_BUILD_TYPE=Release ..
cmake --build . -j
ctest --output-on-failure      # unit tests
```

Or via the wrapper:

```bash
./build.sh           # release build + tests
./build.sh debug     # debug build + tests
./build.sh notest    # skip tests
```

The binary lands at `build/clipboard-helper`.

## Benchmark

`helper_bench` measures the path between "the backend saw a copy" and the
parent's socket: file lists, `FILE_CHUNK_REQUEST` at several chunk sizes and
depths, many small files, text, and image conversion. The real executable needs
a display and another application that copies, so the benchmark starts itself as
a second process with the production `SocketServer`, `Dispatcher` and image code
and a scripted clipboard backend. The Wayland and X11 transfers themselves are
not covered. Every scenario checks the bytes it receives.

```bash
./build/helper_bench                      # all scenarios
./build/helper_bench --filter file-read   # some of them; --list names them
./build/helper_bench --smoke              # each once, only the checks (run by ctest)
```

To compare with older code, build the same benchmark against its sources. The
rounds alternate between the two processes:

```bash
git worktree add ../../helper-old <commit>
cmake -S . -B build-old -DCMAKE_BUILD_TYPE=Release -DCH_BUILD_TESTS=OFF \
      -DCH_BENCH_SOURCE_DIR="$(realpath ../../helper-old)/linux/src"
cmake --build build-old --target helper_bench -j
./build/helper_bench --baseline build-old/helper_bench --max-regression 25
```

`-DCH_BUILD_BENCH=OFF` leaves the benchmark out of the build.

## Run

```bash
./build/clipboard-helper --socket /tmp/clipboard-helper.sock [--mode server|client] [--parent-pid <pid>] [--verbose]
```

- `--socket` (required): AF_UNIX path the helper listens on
- `--mode` (default: `client`): matches the macOS helper convention
- `--parent-pid`: exit when the named PID dies (uses `prctl(PR_SET_PDEATHSIG, SIGTERM)` plus a `/proc/<pid>/stat` poll for the edge case where PDEATHSIG races on thread-leader changes)
- `--verbose`: enable DEBUG-level logs to stderr

## Backend selection

On startup the helper logs which backend it picked. Selection rules (`backend_detector.cpp`):

1. `XDG_CURRENT_DESKTOP` contains `GNOME` / `Unity` → force XWayland (set `QT_QPA_PLATFORM=xcb`), even in a Wayland session. **Why**: Mutter does not implement `wlr-data-control-unstable-v1` or `ext-data-control-v1`, so the native Wayland path is unusable for a background clipboard agent.
2. Else `WAYLAND_DISPLAY` is set → Wayland backend
3. Else `DISPLAY` is set → X11 backend
4. Otherwise exit non-zero with a clear error to stderr

## Cross-platform invariants

Inherited from `macos/` and `windows/` — these are NOT negotiable:

1. **Helper-side wait MUST ≥ parent-side wait**. Late `PROVIDE_DATA` would otherwise leak signals into the next render request.
2. **`content_hash` is strictly compared** on every `PROVIDE_DATA` against the current pending announcement. Mismatches are silently discarded.
3. **Drain wait conditions** when announcements get replaced or clipboard ownership is lost.

| Layer | text/image wait | files wait |
|---|---|---|
| Linux helper, Wayland | 10 s | 300 s |
| Linux helper, X11 | 10 s | 10 s (the wait blocks the Qt main thread; late data serves the next paste) |
| Shen (parent) | 10 s | 120 s |

4. **An empty `PROVIDE_DATA` or an `ERROR` answers a `DATA_REQUEST` that failed**: the waiting paste ends empty and the next one sends a new `DATA_REQUEST`. Neither says which request it belongs to, so while an older request is still unanswered the paste keeps waiting until all of them are accounted for. On X11 a failure is remembered for 1.5 s, because one paste asks for several targets and each would block again.

## Interrupted and changed file transfers

`FILE_CHUNK_REQUEST` is stateless apart from the check below: any offset can be asked for again, also from a new helper process after the same files were reported again. A receiver that asks for offset 0 again has to discard what it already has: the file may have changed, and offset 0 starts over with its new contents. An error other than `SOURCE_CHANGED` answers one chunk only.

A source file that changes during a transfer cancels it. The answer is an empty `FILE_CHUNK_DATA` with `is_last` and an `error` starting with `SOURCE_CHANGED`; the receiver must neither retry nor resume. "Changed" means a different device, inode, size or modification time than at the start of the transfer, checked before and after reading each chunk. A request at offset 0 starts a transfer with the file as it is then, so editing between copy and paste is fine as long as the announced size still holds. An id that now belongs to another file counts as changed too, and so does a file that was deleted or moved after its transfer began. While the clipboard holds text or an image there are no files to serve; the answer is then a plain "unknown file_id" error, and the same files copied again continue.

The version is kept per `transfer_id` and `file_id`, for the last 1024 of them. The parent derives a `transfer_id` from path, size and modification time, so two pastes of one copy share it, and an edited file that is copied again gets another one. That is why a request at offset 0 for a changed file is accepted only when the previous transfer is over: every byte was served and only one paste had begun, it was told `SOURCE_CHANGED` at an offset above 0, or it asked for nothing for 60 s. A chunk above 0 that is asked for again after everything was served counts as another paste. Before that the answer is `SOURCE_CHANGED`, and the running transfer is cancelled too. So after a cancelled transfer the user can paste again at once.

What this cannot notice:

- **Edits across a helper restart.** A new process only knows the file as it is reported to it. A receiver that resumes there has to compare size and time stamps itself, or start over at offset 0.
- **Writes that leave the modification time alone**: two within one clock tick of the file system, a time stamp set back on purpose, or `mmap` writes not flushed yet. `ctime` would show some of them, but `chmod` and extended attributes change it too and would cancel good transfers.

## Repo layout

```
linux/
├── CMakeLists.txt
├── README.md (this file)
├── build.sh
├── src/
│   ├── main.cpp                 # argparse, QCoreApplication, wiring
│   ├── log.cpp/.h               # stderr logger, level-gated
│   ├── proto_wire.cpp/.h        # hand-rolled varint + length-delim (copied from windows/)
│   ├── helper_proto.h           # HelperMessage enums + field numbers
│   ├── dispatch.cpp/.h          # HelperMessage routing
│   ├── dispatch_codec.cpp/.h    # encode/decode (independently testable)
│   ├── socket_server.cpp/.h     # AF_UNIX listener + framing + worker thread
│   ├── backend_detector.cpp/.h  # env var → backend choice
│   ├── provide_wait.h           # what ends a wait for PROVIDE_DATA
│   ├── parent_watchdog.cpp/.h   # prctl PR_SET_PDEATHSIG + /proc poll
│   └── clipboard_manager.cpp/.h # Qt QClipboard wrapper [stub in P1]
├── bench/
│   └── helper_bench.cpp         # see "Benchmark"
└── tests/
    ├── CMakeLists.txt
    ├── main.cpp
    ├── test_lite.h
    ├── proto_wire_test.cpp
    ├── dispatch_codec_test.cpp
    ├── dispatch_files_test.cpp  # serving, resuming and cancelling file chunks
    ├── socket_server_test.cpp
    ├── provide_wait_test.cpp
    ├── backend_detector_test.cpp
    └── log_test.cpp
```

## See also

- [`../macos/`](../macos/) — Swift + AppKit implementation
- [`../windows/`](../windows/) — C++17 + clang-cl implementation
- [`../Proto/`](../Proto/) — shared `.proto` schema (source of truth)
- Plan: `aethersea/clipboard-helper/linux-helper-plan.md` (local Obsidian vault)
- Tracking: [aethersea/clipboard-helper#1](https://git.reall.us/aethersea/clipboard-helper/-/issues/1)
