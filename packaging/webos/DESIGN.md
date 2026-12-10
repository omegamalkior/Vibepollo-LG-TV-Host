# Vibepollo on LG webOS (C5, webOS 11.2): feasibility + design

## Measured on the TV (OLED65C5AUA, fw 43.21.96, screen off the whole time)

| Piece | Result |
|---|---|
| CPU / userland | 4x Cortex-A76, kernel aarch64, **userland 32-bit ARM EABI soft-float** (`/lib/ld-linux.so.3`), glibc 2.39, 2 GB RAM |
| Capture | `libvtcapture.so.1` (same C API hyperion-webos/PicCap use). 1920x1080 NV12 at **60 fps**, DISPLAY (2) and BLENDED (3) dumps. HDMI 1 picture captured fine. Needs an LS2 role + manifest in `/var/luna-service2-dev` (else `LSRegister FAILED` and abort). |
| HW encoder | GStreamer `lxvideoenc` (LG BSP, `/usr/lib/gstreamer-1.0/libgstlxvideoenc.so`): NV12 in, H.264 **High**, no B-frames, 1 ref, IDR every 30 frames, max 1920x1080, bitrate 10 kbps to 40 Mbps. |
| Encoder speed | 1280x720: **60 fps, ~11 ms** encode latency. 1920x1080: **~45 fps max**, ~33 ms. |
| Forced IDR | Upstream `force-key-unit` event works: IDR within ~1 frame, GOP restarts. |
| Audio | ALSA card 1 `LGSIC` has `MixerCapture` / `SoundEngineCapture` capture PCMs; PulseAudio runs. (to verify) |
| Input | `/dev/uinput` exists. |

## VNC / capture reference

- `DavidBuchanan314/webos-vncserver`: reads the GPU framebuffer directly (old SoCs only), unmaintained.
- `webosbrew/hyperion-webos` (maintained, Dec 2026): backends `libvtcapture` (video/blended), `libdile_vt`, `libgm`, `libhalgal` (UI). This is the reference used. `libvtcapture` BLENDED output = video + UI.

## Architecture

```
 Moonlight client  <== RTSP/ENet/RTP ==>  vibepollo (Sunshine core, aarch64, own glibc bundle)
                                             |  spawns, stdin: "I" = IDR, "Q" = quit
                                             v  stdout: framed H.264 AUs ("VPCF" hdr)
                                          vpcap (32-bit TV-native C helper, TV glibc + TV gstreamer)
                                             libvtcapture (NV12) -> appsrc -> lxvideoenc -> appsink
```

Why two processes:
- Vendor libs (`libvtcapture`, LG gstreamer) are C++ built against the TV's libstdc++/glib; keeping them out of the Vibepollo process avoids ABI clashes and a vendor crash cannot kill the server.
- Vibepollo is built for aarch64 against Debian trixie arm64 libs and shipped with its own loader/glibc (patchelf `--set-interpreter` + rpath). The TV kernel is aarch64 and runs 64-bit binaries; the TV's own userland is 32-bit, so the helper is 32-bit.

Vibepollo changes as built (`-DSUNSHINE_ENABLE_WEBOS=ON`, X11/Wayland/DRM/VAAPI/CUDA/Vulkan/tray off):
1. `platf::display()` -> `platf::webos::display_t`: starts `vpcap`; `capture()` only emits tick images (one per produced AU, or every 200 ms).
2. `encode_run_webos` in `src/video.cpp` (modelled on `encode_run_pyrowave`): pops AUs from the helper in order and sends them as `packet_raw_generic` with the helper's capture timestamp; IDR requests write `I` to vpcap. The encoder probe is short-circuited to H.264 only (no HEVC/AV1/HDR/444), max 1920x1080; the client resolution is passed to vtcapture, which scales.
3. Audio: the TV's `arecord` piped as PCM, Opus encoded by Vibepollo (experimental, see README).
4. Input: existing inputtino/uinput path, disabled by default and untested.

Packaging: IPK `com.omegamalkior.vibepollo` installed via Homebrew Channel; `/var/lib/webosbrew/init.d/60-vibepollo` (root at boot) calls `vibepollo.sh start`, which writes the LS2 role/manifest for `vpcap`, runs `ls-control scan-services`, starts the server. Config + state under `/media/developer/vibepollo`.

## Limits
- H.264 only, <= 1080p, 1080p ~45 fps (720p60 recommended).
- HDCP content (most streaming apps, some HDMI sources) captures black.
- No HDR; Moonlight HEVC/AV1 options must be off (server advertises H.264 only).
