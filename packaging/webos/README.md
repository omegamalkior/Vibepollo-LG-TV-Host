# Vibepollo host for rooted LG webOS TVs

Runs Vibepollo (Sunshine/Apollo lineage) **on the TV itself**, so a Moonlight client can pair with the TV and watch what the TV shows (HDMI inputs, apps, UI).

Tested on: LG OLED65C5AUA, webOS 11.2 (firmware 43.21.96), rooted, Homebrew Channel.

## Install

1. Install `com.omegamalkior.vibepollo_<ver>_all.ipk` with Homebrew Channel (or `ares-install`, or the Dev Manager).
2. Open **Vibepollo Host** on the TV and press **Start + autostart at boot**, or over SSH as root:
   ```sh
   /media/developer/apps/usr/palm/applications/com.omegamalkior.vibepollo/vibepollo.sh start
   ```
3. On a PC, open `https://<TV IP>:47990`, create the web UI login, then in Moonlight choose **Add PC**, type the TV's IP, and enter the PIN in the web UI (PIN page).
4. Stream the **TV** app. Use **H.264**, 720p60 (or 1080p).

`vibepollo.sh stop | status | remove | creds <user> <pass>` are also available. Config and state live in `/media/developer/vibepollo/` (logs in `logs/`). The web UI assets path is compiled in, so the app must stay at its default install location.

## Measured (LAN; client = moonlight-embedded built headless, stream written to a file and decoded offline with ffmpeg; not Moonlight-qt)

| Mode requested | Delivered | Host latency (capture to send) | Dropped frames |
|---|---|---|---|
| 1280x720 @ 60 | 60 fps | 11 ms avg, 13 ms max | 0 |
| 1920x1080 @ 60 | 45 fps (encoder limit) | 33 ms avg, 42 ms max | 0 |
| 1920x1080 @ 30 | 30 fps | 25 ms avg | 0 |

Network receive time per frame was under 1 ms. Client decode and display time is not included.

## How it works

```
Moonlight  <==>  vibepollo (aarch64, bundled glibc + libs)
                    |  stdin: "I" = IDR, "Q" = quit
                    v  stdout: framed H.264 access units
                 vpcap (32-bit, TV's own libs)
                    libvtcapture (NV12) -> appsrc -> lxvideoenc (LG hardware H.264) -> appsink
```

- Capture: `libvtcapture`, the same API `hyperion-webos`/PicCap use (that project was the capture reference; `webos-vncserver` reads the GPU framebuffer and only works on old SoCs).
- Encode: LG's BSP GStreamer element `lxvideoenc` (H.264 High, no B-frames, forced IDR on request).
- Vibepollo changes: `SUNSHINE_ENABLE_WEBOS` build option, `src/platform/linux/webos/`, a passthrough encode loop (`encode_run_webos` in `src/video.cpp`), and a TV-native audio reader.
- `vibepollo.sh setup` writes a luna-bus role + manifest for `vpcap` into `/var/luna-service2-dev` (libvtcapture aborts without it) and a boot hook `/var/lib/webosbrew/init.d/60-vibepollo`.

## Limits

- **H.264 only**, SDR, 4:2:0, max 1920x1080. Turn HEVC/AV1/HDR off in Moonlight (the host only advertises H.264).
- 1080p tops out at about 45 fps (hardware encoder throughput). 720p60 is the smooth mode.
- **HDCP-protected content is black** (most streaming apps, protected HDMI sources).
- **Audio (experimental).** Automatic mode checks the LG mixer for the first two seconds. If fewer than 100 ms of frames clear the signal threshold, the host tries PulseAudio's named `pcm_output.monitor` once. Initial silence can occur during quiet content. Monitor audio depends on the TV output route and may omit HDMI. The reader makes at most three launches per stream, including retries after a stall. Set `VIBEPOLLO_WEBOS_AUDIO_DEV` in the host process environment to `monitor`, an explicit ALSA device, or `none` to override automatic selection. No mixer levels or output routes are set.
- **Mouse and gamepad (experimental).** New installs start in view-only mode. With the host stopped, choose **Enable clicks + controller**, then **Start**. Use a trusted paired Moonlight client with mouse and controller permissions. Use mouse or trackpad mode for tap-to-click. The host requests an Xbox One virtual controller for compatible TV apps. Keyboard input stays disabled. To revert, stop the host, choose **View only**, then start again. Requires writable `/dev/uinput`. Input can wake the panel and affects the TV, not a console connected by HDMI.
- **Failure limit.** After five unexpected capture helper failures, reconnecting cannot start another helper. Check the cause before manually stopping and starting the host. The counter lasts for the host process.
- **Compatibility.** The existing 32-bit capture binary needs GLIBC_2.38 symbols. The pipeline uses GStreamer appsrc properties introduced in 1.20 and the LG lxvideoenc plugin. An ARM64 kernel alone does not establish compatibility. Check those dependencies before trying older webOS versions. The new audio and control paths have only been tested offline.
- **The TV must be on.** In standby the capture delivers no frames, so Moonlight connects but shows no video.
- No mDNS on the TV: add the TV in Moonlight by IP address.
- Bitrate is fixed per stream start (runtime bitrate changes apply on the next stream).
- The in-app Start button (Homebrew Channel root exec) and autostart after a real reboot were not exercised; the script path they call was.
- Running next to PicCap/hyperion-webos (another vtcapture user) was not tested.
- Not tested with Moonlight-qt or a TV/phone Moonlight client. The stream's SPS declares no frame reordering and 1 reference frame, so hardware decoders should not add buffering.

## Build (Debian 13 / WSL, cross-compile)

```sh
# deps: gcc/g++-aarch64-linux-gnu, gcc-arm-linux-gnueabi, arm64 dev packages (openssl, curl, sqlite3,
# miniupnpc, opus, evdev, pulse, numa, cap, drm, glib2, udev, va, x11), armel gstreamer dev packages,
# cmake, ninja, nodejs, npm, patchelf, ffmpeg, python3-jinja2
packaging/webos/build-vpcap.sh        # 32-bit helper
packaging/webos/configure.sh          # cmake for aarch64 with -DSUNSHINE_ENABLE_WEBOS=ON
packaging/webos/build.sh              # ninja
packaging/webos/make-ipk.sh           # bundle libs + glibc, patchelf, build the IPK into packaging/webos/dist
```

`packaging/webos/test-client/dump.c` is the headless test decoder for moonlight-embedded (`-platform fake`) used for the numbers above.
