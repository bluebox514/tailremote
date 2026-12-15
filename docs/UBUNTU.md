# TailRemote on Ubuntu (GNOME Wayland)

This fork extends [LewisOrton/tailremote](https://github.com/LewisOrton/tailremote) so the native Linux host runs out-of-the-box on **Ubuntu 22.04+ with GNOME Wayland**, alongside the original Omarchy / Arch Linux (Hyprland) support.

---

## Why Changes Were Needed

Upstream TailRemote's Linux host targeted Hyprland on Arch Linux (`zwlr_screencopy_manager_v1`, `zwlr_virtual_pointer_manager_v1`, `zwp_virtual_keyboard_manager_v1`, `hyprctl`, PipeWire audio, and Mbed TLS / OpenSSL 3.3+). Running on **Ubuntu 22.04 GNOME Wayland (Mutter)** hit several blockers:

1. **Compositor protocols:** GNOME Mutter does not implement wlroots `zwlr_screencopy`, `zwlr_virtual_pointer`, or `zwp_virtual_keyboard`. Screen capture, monitor enumeration, and input injection must go through `org.freedesktop.portal.RemoteDesktop`, `org.freedesktop.portal.ScreenCast`, `org.gnome.Mutter.DisplayConfig`, and PipeWire video streams.
2. **Audio stack:** Ubuntu 22.04 ships PipeWire `0.3.48` alongside `pulseaudio` for audio routing, so PipeWire audio capture alone has no audio sink monitors unless PulseAudio (`libpulse.so.0`) is used as a fallback.
3. **OpenSSL 3.0.2 SRTP HMAC reuse bug:** Ubuntu 22.04 ships OpenSSL `3.0.2`, where `EVP_MAC_init(ctx, NULL, 0, NULL)` does not reset the HMAC state after `EVP_MAC_final()`, corrupting every SRTP and SRTCP authentication tag after packet #1 so Chrome drops all video packets (`rxBytes=0`) despite ICE/DTLS reaching `connected`.
4. **H.264 profile negotiation & static-screen keyframes:** The Linux host hardcoded H.264 High Profile even when clients negotiated Constrained Baseline/Main, did not wake damage-driven capture on RTCP PLI/FIR keyframe requests, and advertised DOWN/virtual bridge IPs (`docker0`, `virbr0`, `lxcbr0`, `br-*`) in SDP ICE candidates.

---

## Architecture Overview

```mermaid
flowchart LR
    Browser["Web Viewer (Android / Desktop Chrome)"]
    HTTP["tailhttp (0.0.0.0:7442 --direct or 127.0.0.1)"]
    RTC["TailRTC (OpenSSL 3.0.2 SRTP + filtered LAN ICE)"]
    Host["tr_host (H.264 profile + PLI wakeup + session logs)"]
    Portal["tr_portal_gnome (XDG Portal + Mutter DisplayConfig)"]
    Cap["tr_capture_pipewire (PipeWire MemFd + target_fps pacing)"]
    Enc["tr_encoder (NVENC H264/HEVC or VA-API i965/iHD/radeonsi)"]
    In["tr_input_wayland (XDG Portal pointer/keyboard fallback)"]
    Aud["tr_audio_pipewire (PipeWire + dlopen libpulse.so.0)"]
    Clip["tr_clipboard_wayland (wl-clipboard or xclip/xsel)"]

    Browser <-->|"HTTP /api/offer + Cookie"| HTTP
    Browser <-->|"UDP ICE / DTLS / SRTP / SCTP"| RTC
    HTTP --> Host
    Host <--> RTC
    Host --> Cap --> Enc --> RTC
    Portal -->|"PipeWire FD + Node ID"| Cap
    Portal -->|"Mutter displays"| Host
    RTC -->|"Input events"| In -->|"NotifyPointer / NotifyKeyboard"| Portal
    Aud -->|"Opus 48kHz"| RTC
    Clip <--> Host
```

---

## Prerequisites

- **OS / Session:** Ubuntu 22.04+ running GNOME on Wayland (`XDG_SESSION_TYPE=wayland`, `XDG_CURRENT_DESKTOP=ubuntu:GNOME`).
- **Runtime packages (installed by default on Ubuntu Desktop):**
  - `xdg-desktop-portal` + `xdg-desktop-portal-gnome`
  - `pipewire`, `libpipewire-0.3-0`, `libwayland-client0`, `libglib2.0-0`
  - `libssl3`, `libpulse0` (PulseAudio fallback)
  - Optional clipboard utilities: `wl-clipboard` (recommended on Wayland) or `xclip`/`xsel`
- **Hardware video encoder:**
  - **NVIDIA:** Proprietary driver with CUDA + NVENC (`libcuda.so.1`, `libnvidia-encode.so.1`) — supports H.264 and HEVC (tested on RTX 2060 / `nvidia-driver-560`).
  - **Intel / AMD:** VA-API (`renderD128` read/write access; includes Intel `i965` fallback alongside `iHD` and `radeonsi`).
- **Build tools:** `cmake` (>= 3.20), `ninja-build`, `gcc`, `pkg-config`, `libssl-dev`, `libglib2.0-dev`, `python3`.

---

## Building from Source

### Option A: Unprivileged Build (No `sudo` Required for Dev Headers)

If system `-dev` packages (`libwayland-dev`, `libpipewire-0.3-dev`, `wayland-protocols`, etc.) are not installed globally, `./linux/scripts/build-ubuntu.sh` runs `./linux/scripts/ubuntu-deps.sh` to download and unpack them locally into `linux/.ubuntu-deps/` and link against the system runtime `.so` libraries:

```sh
./linux/scripts/build-ubuntu.sh
```

This configures, builds (`linux/build/tailremote`), and runs the CTest suite. Both `linux/.ubuntu-deps/` and `linux/build/` are gitignored.

### Option B: Standard CMake Build (With System Dev Packages)

```sh
sudo apt install cmake ninja-build gcc pkg-config \
  libssl-dev libglib2.0-dev libwayland-dev libwayland-bin wayland-protocols \
  libpipewire-0.3-dev libspa-0.2-dev

cmake -S linux -B linux/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build linux/build
ctest --test-dir linux/build --output-on-failure
```

To verify `tailrtc`'s OpenSSL 3 crypto/SRTP suite with sanitizers:

```sh
cmake -S tailrtc -B /tmp/build-tailrtc-asan \
  -DTAILRTC_CRYPTO_BACKEND=openssl -DTAILRTC_BUILD_TESTS=ON -DTAILRTC_ENABLE_SANITIZERS=ON
cmake --build /tmp/build-tailrtc-asan --parallel
ctest --test-dir /tmp/build-tailrtc-asan --output-on-failure
```

---

## Running & Networking

### Tailscale Mode (Recommended)

With Tailscale running and HTTPS certificates enabled (`tailscale serve`), run:

```sh
./linux/build/tailremote up
```

### Direct LAN Mode (`--direct`, No Tailscale Required)

Without Tailscale, bind to `0.0.0.0:7442` with a bearer token:

```sh
./linux/build/tailremote up --direct
```

When the first viewer connects, approve the GNOME **Share Screen / Remote Desktop** dialog on the Ubuntu host. (Pass `--no-portal-prompt` to defer opening the portal dialog until a viewer actually connects.)

#### UFW Firewall Rules for LAN Access

If UFW is enabled on Ubuntu, allow incoming TCP `7442` (HTTP signaling & web app) and UDP (WebRTC DTLS/SRTP/SCTP) from your local Wi-Fi/LAN subnet:

```sh
# Replace wlo1 and 192.168.2.0/24 with your active LAN interface and subnet
sudo ufw allow in on wlo1 from 192.168.2.0/24 to any port 7442 proto tcp
sudo ufw allow in on wlo1 from 192.168.2.0/24 proto udp
```

> [!NOTE]
> Open the exact `http://<host-ip>:7442/?token=...` URL in your phone/desktop browser. If Chrome has **"Always use secure connections"** (HTTPS-First Mode) enabled, it may silently rewrite `http://` to `https://` and fail in `--direct` mode.

### Systemd User Service

Copy the binary and install the Ubuntu unit file (`WantedBy=graphical-session.target`):

```sh
install -Dm755 linux/build/tailremote ~/.local/bin/tailremote
install -Dm644 linux/packaging/ubuntu/tailremote-host.service ~/.config/systemd/user/tailremote-host.service
# Optional: edit ExecStart in tailremote-host.service to add `--direct` if not using Tailscale
systemctl --user daemon-reload
systemctl --user enable --now tailremote-host.service
```

---

## Complete Technical Changelog

| Subsystem | Files Modified / Added | Summary of Changes |
| :--- | :--- | :--- |
| **1. OpenSSL 3.0.2 SRTP/SRTCP** | `tailrtc/src/srtp_wrap.c`, `tailrtc/tests/test_dtls_srtp.c` | Stored derived 20-byte `rtp_auth_key` / `rtcp_auth_key` on `srtp_dir_ctx_t` (zeroized on destroy) and passed them explicitly to `EVP_MAC_init()` inside `srtp_compute_rtp_tag()` and `srtp_compute_rtcp_tag()`. Fixes OpenSSL 3.0.2 corrupting HMAC-SHA1-80 tags after packet #1 when `EVP_MAC_init(ctx, NULL, 0, NULL)` was called. Added `test_srtp_multi_packet_fresh_rx()`. |
| **2. XDG Portal & Mutter Backend** | `linux/include/tr_portal.h`, `linux/src/tr_portal_gnome.c`, `linux/src/tr_portal_helpers.c` | Added persistent `org.freedesktop.portal.RemoteDesktop` + `ScreenCast` session (`CreateSession`, `SelectDevices`, `SelectSources`, `Start`, `OpenPipeWireRemote`) and `org.gnome.Mutter.DisplayConfig.GetCurrentState` monitor enumeration. Uses a dedicated refcounted GLib `GMainContext`/`GMainLoop` thread (`glib_loop_args_t`), cross-thread signal subscription (`portal_subscribe_signal_on_gctx()` fixing non-owning `g_main_context_push_thread_default` assertion failures), `persist_mode` restricted to `RemoteDesktop.SelectDevices` v2+ (`xdg-desktop-portal` 1.14 compliance), and async pointer/keyboard D-Bus injection. Includes no-op inline stubs when built without `gio-unix-2.0`. |
| **3. PipeWire Video Capture & Displays** | `linux/src/capture/tr_capture_pipewire.c`, `tr_capture_formats.c`, `tr_capture_displays.c`, `tr_capture_wayland.c`, `tr_capture_hypr.c`, `linux/include/tr_capture.h`, `tr_capture_internal.h` | Added PipeWire `MemFd`/`MemPtr` ScreenCast capture with `BGRx`/`BGRA`/`RGBx`/`RGBA` → DRM FourCC conversion, settle-frame re-emission, `360/1` max framerate ceiling for 144 Hz+ panels, and `target_fps` interval pacing in `pw_encode_worker_main()`. Extended display enumeration chain to Hyprland → Mutter `DisplayConfig` → Wayland `wl_output` v4 → active portal streams; added `tr_capture_supports_headless()` and `tr_capture_is_cursor_embedded()`. |
| **4. Input, Audio, VA-API & Desktop** | `linux/include/tr_input_keymap.h`, `linux/src/tr_input_keymap.c`, `tr_input_keyboard.c`, `tr_input_wayland.c`, `tr_input_wayland_internal.h`, `tr_audio_pipewire.c`, `tr_vaapi_device.c`, `tr_vaapi_internal.h`, `tr_clipboard_wayland.c`, `tr_omarchy.c` | Extracted DOM-code-to-evdev keymap (`tr_input_keymap.c`) and routed pointer/keyboard input through the XDG RemoteDesktop Portal when `zwlr_virtual_pointer`/`zwp_virtual_keyboard` are unavailable. Added `dlopen("libpulse.so.0")` `pa_threaded_mainloop` loopback capture fallback for PulseAudio hosts. Added Intel `i965` VA-API driver fallback (`vaSetDriverName`), `xclip`/`xsel` clipboard fallback, and GNOME terminal notification/launch fallback. |
| **5. Host Negotiation, ICE & CLI** | `linux/src/host/tr_capture_fit.h`, `tr_host.c`, `tr_host_internal.h`, `tr_host_media.c`, `tr_host_offer.c`, `tr_host_status.c`, `tr_tailscale.c`, `main.c` | Added `tr_capture_fit_h264_profile()` and wired negotiated H.264 `profile_idc`/`profile_iop` (Baseline / Main / High / Constrained High) to the encoder instead of hardcoded High Profile. Added `tr_capture_request_settle()` in `on_rtc_request_keyframe()` for static screens. Filtered DOWN (`!IFF_RUNNING`) and virtual bridge interfaces (`docker`, `br-`, `virbr`, `lxcbr`, `veth`, `cni`, `flannel`, `podman`) from `tr_tailscale_local_ipv4s()`. Added portal warmup/shutdown lifecycle, embedded-cursor signaling, accurate `virtualDisplays`/`displayModes` status flags, `--no-portal-prompt`, `linux/gnome-wayland` platform diagnostics, and `[session ...]` lifecycle stderr logs. |
| **6. Build, Packaging & Tests** | `linux/CMakeLists.txt`, `linux/scripts/ubuntu-deps.sh`, `linux/scripts/build-ubuntu.sh`, `linux/packaging/ubuntu/tailremote-host.service`, `linux/tests/test_ubuntu_compat.c`, `linux/tests/test_capture_fit.c`, `.gitignore` | Added optional `gio-unix-2.0` CMake target (`TAILREMOTE_HAS_PORTAL`), unprivileged `.deb` sysroot staging scripts, systemd user service for `graphical-session.target`, and unit tests (`test_ubuntu_compat` + H.264 profile parsing checks). |

---

## Known Limitations & Troubleshooting

- **One-time GNOME screen-share prompt per startup (Ubuntu 22.04):** `xdg-desktop-portal-gnome` 42.1 on Ubuntu 22.04 exposes `org.freedesktop.portal.RemoteDesktop` v1 (persistence via `restore_token` requires `RemoteDesktop` v2+ on Ubuntu 24.04+). The GNOME Share Screen dialog will appear once per host start and stay active across viewer reconnects.
- **No headless virtual display creation on GNOME Wayland:** `tr_capture_supports_headless()` returns `false` unless running under Hyprland (`virtualDisplays: false` in `/api/status`).
- **Diagnostics:**
  - Run `./linux/build/tailremote status` to verify GPU/encoder (`nvenc` or `vaapi`), `portal=ok`, `pipewire=ok`, and `pulse=ok`.
  - Check `[session ...]` lines on host `stderr` (or `journalctl --user -u tailremote-host.service`) to inspect negotiated H.264/HEVC profiles, frame counts, and WebRTC disconnect events.
