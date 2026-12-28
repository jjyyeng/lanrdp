**English** | [简体中文](README.md)

# lanrdp — Remote Desktop for Windows LANs

A Windows remote desktop tool for **local networks only**. A single `lanrdp.exe` is both a host and a viewer (at the same time if you like):

- **Host**: shares this machine's desktop and accepts remote mouse, keyboard, clipboard and files
- **Viewer**: shows and controls remote desktops, up to 4 cells (2×2 grid) in one window

Built with Qt 6 + Win32 (DXGI Desktop Duplication · Media Foundation H.264 · SendInput · WASAPI) over raw TCP with a custom binary framing. Intended for a handful of your own machines at home or in the office — **not for public deployment**, so there is no TLS (see [Known limitations](#known-limitations)).

```
Host    DXGI capture → NV12 → MF H.264 encode ─┐
                                                ├─ raw TCP frames ─→ Viewer  decode → view + floating bar
Host    SendInput injection ←──────────────────┘         ←── Viewer  mouse / keyboard / files / clipboard
```

## Features

**Display and control**
- One viewer controls several hosts (2×2 grid, any cell can be maximized) and one host accepts up to 4 viewers
- Input token: only one viewer can drive a host at a time; request, yield, or have the host revoke and lock it; released automatically after 5 minutes idle
- H.264 compression (default, bitrate cap 4 / 8 / 12 / 16 Mbps, default 12) or raw frames; adaptive bitrate / frame rate driven by send-queue backlog
- Monitor switching: when the host has several displays, pick which one to stream from the floating bar (one at a time; requires the input token)
- Remote cursor: shows the host's pointer shape and position
- Send text: delivers a block of text straight into the focused field on the host (up to 4096 UTF-16 code units), for when an IME cannot type remotely
- Win keys (left / right) are captured on the viewer and sent to the host without opening the local Start menu (toggle under Settings, on by default; no key repeat)
- Automatic reconnect with backoff, heartbeat dead-peer detection, and automatic recovery when DXGI capture fails (UAC, lock screen, resolution change)

**Files and clipboard**
- File transfer in both directions: drag a file onto the view; or copy files (Ctrl+C) and click **Send file** on that cell's bar (copying alone sends nothing). On the host side, copy files inside the remote view and paste them on your own machine (Ctrl+V)
- Receiver picks the folder; default limits are 4 GiB per file and 8 GiB successfully received per control connection, checked before the file is created
- Files travel on a dedicated channel (a second TCP connection per control session, bound by ticket) so large transfers do not slow the picture; supports a send-rate limit (unlimited / 10 / 5 / 2 / 1 MB/s / 512 KB/s) and cancel; the sender reports the receiver's result (accepted, or failed with the host's reason; 10 s timeout)
- Two-way clipboard text sync (≤ 1 MiB, can be switched off); images / HTML are not synced

**Audio**
- Hear the host's system sound (downlink only, raw PCM, ~0.13 s latency); can be turned off under Settings; with several cells only the selected one plays

**Privacy and security**
- Privacy curtain (`Ctrl+Alt+F11`, global hotkey): the host window goes black, every viewer's picture turns pure black with the notice "The other side turned on privacy curtain", audio stops and input rights are revoked and locked; press again to restore
- Panic stop (`Ctrl+Alt+F12`): stop listening and drop every viewer at once, without relying on the network
- Challenge-response authentication with a password KDF (PBKDF2-HMAC-SHA256, salt = nonce, 100 000 iterations, then HMAC-SHA256(nonce)) and per-source-IP failure backoff
- Only loopback and addresses inside the host's own subnets are accepted; remote input, monitor switching, clipboard writes and file transfer all share the input-token gate
- Threat model and explicit non-goals are in [`SECURITY.md`](SECURITY.md)

**UI and conveniences**
- Floating action bar at the top of the picture (`Ctrl+L` toggles it; can be set to stay visible or appear when the pointer enters a top hot zone); a disconnected cell keeps its last frame with **Reconnect** / **Close**
- LAN auto-discovery (UDP 9001): the New Connection dialog lists machines waiting for viewers
- Tray residency, single instance and auto-start after login (all off by default); instant Chinese / English switch and dark / light themes
- Logs go to `lanrdp.log` next to the executable (5 MB rotation)

## Getting started

Build from source (see [Build](#build)); the runnable folder is `dist/lanrdp/`.

### Single-machine test

1. Launch `lanrdp.exe` → menu **Host → Start Listening…** (`Ctrl+1`) → port `9000`, pick a password (at least 6 ASCII characters) → OK
2. Launch a second `lanrdp.exe` → click **Connect to Remote Computer** → `127.0.0.1`, port `9000`, same password → OK
3. A live desktop appears — the link works

### Two machines

1. Copy the whole `lanrdp/` folder to both machines (**do not copy the exe alone** — it needs the Qt DLLs)
2. **Host**: **Host → Start Listening…** → set port and password (**Copy invitation** puts address, port and password on the clipboard as three lines)
3. **Viewer**: **Connect to Remote Computer** → enter the host's IP, port and password (or click a row from auto-discovery)

If it won't connect, check in this order:

- **Windows Firewall**: allowing a TCP port range is simplest (admin PowerShell):
  `New-NetFirewallRule -DisplayName "lanrdp" -Direction Inbound -Protocol TCP -LocalPort 9000-9010 -Action Allow`
- **Same build on both ends**: a version mismatch is refused outright; compare the md5 of both executables first
- **Lock screen / UAC secure desktop**: capture and input injection stop working there (a Windows security boundary, not a bug)
- **System proxy**: the viewer forces no-proxy; older builds need proxy software turned off

## Command line

`lanrdp.exe` is a GUI executable, but stdout / stderr work normally when started from a terminal.

```bash
# Host
lanrdp.exe --host 9000 --password-stdin            # listen, password read from stdin (recommended)
lanrdp.exe --host 9000 <pw> --quiet                # no window
lanrdp.exe --host 9000 <pw> --raw                  # raw frames (A/B testing)
lanrdp.exe --host 9000 <pw> --bitrate 4000000      # target bitrate (bit/s)
lanrdp.exe --host 9000 <pw> --recv-dir D:\recv     # receive folder

# Viewer
lanrdp.exe --connect IP:9000 <pw> --quit-on-result       # just check connectivity
lanrdp.exe --connect IP:9000 --password-stdin --quit-on-result
lanrdp.exe --connect IP:9000 <pw> --expect-frame         # wait for the first frame
lanrdp.exe --connect IP:9000 <pw> --measure-seconds 8    # measure bandwidth for 8 s
lanrdp.exe --connect IP:9000 <pw> --send-file D:\f.bin   # send a file
lanrdp.exe --connect IP:9000 <pw> --send-input 32768 32768  # request the token and move the mouse once
lanrdp.exe --connect IP:9000 <pw> --hold-token 8000      # hold the token for 8 s
```

> A password given as a positional argument stays in the process command line (visible to other local processes) — use `--password-stdin` in scripts and auto-start entries.
> Unknown options, missing values or conflicting modes print usage and exit with code 2.

## Build

Requirements: Qt 6 (MinGW kit, with Core / Gui / Widgets / Network / Test / LinguistTools), MinGW-w64 (C++17), CMake ≥ 3.21, Ninja.

```bash
cmake -S . -B build -G Ninja -DCMAKE_PREFIX_PATH=<Qt install>/mingw_64 -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

- Output is `build/lanrdp.exe`; to run it in place, add Qt's `bin` directory to `PATH`
- To make a portable folder: `windeployqt --release --no-translations build/lanrdp.exe`, then add the MinGW runtime `libgcc_s_seh-1.dll` / `libstdc++-6.dll` / `libwinpthread-1.dll`

## Protocol and version

```
Frame = Magic[2]='LR'(0x4C52) | Version[1]=11 | Type[1] | PayloadLen[4 LE] | Payload[N]
```

- Frame types 1–28 are taken (handshake / video / input / files / token / clipboard / audio / screens / cursor / file-channel ticket / file result 27 / curtain state 28); see `protocol/Frame.h` and the codecs under `protocol/`; all payloads are little-endian
- Authentication: server sends a 32-byte nonce → client replies `HMAC-SHA256(key = PBKDF2-HMAC-SHA256(password UTF-8, salt = nonce, 100000), msg = nonce)`; replays do not work
- Since v9 files use a dedicated channel; since v10 the password KDF; since v11 `FILE_RESULT` (file receipt) and `SCREEN_CURTAIN` (curtain state)
- **Both ends must run the same version**; a mismatch fails the handshake (it looks like "cannot connect", not a firewall problem)

## Known limitations

| Limitation | Notes |
|---|---|
| No transport encryption | No TLS: video, input, clipboard, files and audio travel in plaintext. Challenge-response + KDF prevent replay and raise offline guessing cost, but do not stop sniffing or MITM; 6-character passwords remain weak. **Trusted LAN use only — never expose it to the internet** |
| LAN sources only | Only loopback and addresses inside the host's own subnets are accepted; other subnets / VPN peers are dropped |
| Unavailable while locked | DXGI capture and SendInput injection stop working on the lock screen / secure desktop (Windows security) |
| One capture program at a time | DXGI Desktop Duplication is exclusive; ToDesk / AnyDesk etc. on the host will take it |
| Elevated windows cannot be controlled | UIPI; run lanrdp elevated if you need that |
| Multiple monitors | Switching is supported (one monitor encoded at a time, no stitching or parallel streams); switching requires the input token |
| One-way audio | Hear the host's system sound only; no microphone / two-way / per-stream volume |
| Clipboard | Text and file lists sync; images and HTML are not synced |
| Input methods | Key events do not compose through an IME — use **Send text** for Chinese and the like. `Ctrl+Alt+Del` and mouse side buttons are unsupported; `Alt+Tab` is not sent to the host (Win-key capture only swallows left / right Win). Win keys are captured on the viewer by default and sent to the host without opening the local Start menu (toggle "Capture the Win key (do not open the local Start menu)" under Settings; active only while the window is in front with focus on the picture and remote input enabled; switching to another program restores local behaviour; falls back to local behaviour with a one-time log and status-bar notice when an elevated / UAC window is in front or the hook fails to install). `Win+L` still locks the local machine (a Windows secure key the hook cannot block), but L pressed while Win is captured is not forwarded, so the host is not locked |
| Token and input switch | Both are needed: hold the input token and enable "Remote mouse and keyboard" under Settings |
| Receive limits | 4 GiB per file and 8 GiB successfully received per control connection by default (compile-time constants, 0 = unlimited); over-limit or low-disk files are rejected before creation |
| Same version required | Update both ends together; equal version numbers do not imply equal builds — compare exe md5 first |
| Tray / single instance | With either option on, closing the window may only hide it to the tray or bring back the existing window; to really quit use tray menu **Stop Sharing**, then close |

## License

Source code is [MIT](LICENSE).

The build depends on Qt 6 (LGPL-3). This project links Qt dynamically only: it does not include, distribute, or modify Qt sources, and therefore carries no Qt distribution obligations.
