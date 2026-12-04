<h1 align="center"> WiVRnVFP </h1>

<div align="center">

[![License: GPL v3](images/License-GPLv3-blue.svg)](https://www.gnu.org/licenses/gpl-3.0)

</div>

A [WiVRn](https://github.com/WiVRn/WiVRn) fork whose client runs on the **HTC VIVE
Focus Plus**: a Wave VR 1 headset on Android 7.1.2 (API 25) - Snapdragon 835,
Adreno 540, 1440x1600 per eye at 75 Hz - that has no OpenXR loader on the device,
cannot run a Wave 4 runtime, and has no software HEVC decoder. Everything WiVRn
assumes about an Android headset holds here except the OpenXR runtime, so this
fork supplies one: `client/wave/` (about 4 400 lines) implements the OpenXR runtime
API on top of HTC's WaveVR SDK, resolved at runtime with `dlopen` against
`libwvr_client.so`, and is selected with `-DWIVRN_WAVE_RUNTIME=ON`.

The PC side is unchanged: same server, Monado driver, dashboard, encoders and
protocol. [Upstream's README](https://github.com/WiVRn/WiVRn#readme) documents the
project; this file documents what is different and what to expect from this
hardware.

> [!WARNING]
> This is a single-device development branch. There are no release APKs and no CI
> runs here (the workflows are inherited from upstream and have never run), the
> latency work is ongoing, and the focus of the code is the Focus Plus.

## Build both sides from this repository

The headset app and the PC server must come from the same checkout. The fork is
based on upstream `master` at `7e0bf5ef` (2026-10-01) and pins the protocol
headers, so a stock WiVRn package - distro, Flatpak, AUR or PPA - will not pair
with this client, and rebasing onto a newer upstream may break pairing until the
client is rebuilt too.

```bash
# PC server
cmake -B build-server -DCMAKE_BUILD_TYPE=Debug && cmake --build build-server -j8
build-server/server/wivrn-server --early-active-runtime --no-instructions
```

```bash
# Headset client - see docs/wave.md for the WaveVR SDK setup
export JAVA_HOME=/path/to/jdk-17
./gradlew assembleDebug --no-daemon -Pwave_sdk_dir=/path/to/wave-sdk
adb install -r -g build/outputs/apk/debug/WiVRnVFP-debug.apk
```

The WaveVR SDK is proprietary and is not redistributed with this repository; the
build consumes it from a local directory through `wave_sdk_dir`. The app id is
`org.meumeu.wivrn.local` for debug builds.

There is no store listing and no dashboard install flow for this fork: the APK
goes on the headset over `adb`.

## What to expect

| | |
|---|---|
| Video, audio, controllers | working; controller poses and buttons come from Wave through `client/wave/wave_input.cpp` |
| In-stream GUI (settings, hints) | composited client-side into the projection image, since Wave gives this fork no compositor layer to draw on |
| Decode | software H.264 (`OMX.google.h264.decoder`), surface-less: the CPU gets the YUV planes |
| Colour conversion | on the CPU, NEON: 39-41 ms per 512x576 frame |
| Latency, healthy session | 30-80 ms frame age at the eye |
| Sustained frame rate | roughly 20-25 fps before the network enters the picture, and less in a heavy scene |
| Presence | Wave will not focus a session while the headset is off-head or idle: no frames, and almost no logs |
| Hand tracking, eye tracking, passthrough | absent; this hardware has none of them |

Numbers are measured on a Focus Plus with a 512x576 coded stream (`resolution_scale`
0.5, `stream_scale` 0.7) served from a desktop Linux box.

## Tuning for this hardware

The knobs live on the headset in `files/client.json`; read and write them through
`adb shell run-as org.meumeu.wivrn.local sh -c 'cat files/client.json'`:

- **Bitrate is the packet-loss control, not the quality control.** A frame decodes
  only if *every* shard of it arrives, and a frame is a handful of datagrams, so
  frame loss grows with frame size. Start at 1-2 Mbit/s rather than the 6 Mbit/s
  default.
- `fps_divider` divides the server's encode rate (`preferred_refresh_rate /
  fps_divider`). Raising it helps when the headset cannot consume what is offered,
  but note it makes each frame larger at a fixed bitrate.
- `resolution_scale` and `stream_scale` cut the pixels that the CPU then converts,
  which is the single most effective lever on this device.
- The encoder must be H.264. HEVC has no software decoder on API 25, and the QCOM
  hardware component accepts all input while returning nothing surface-less, so a
  wrong codec choice looks like a dead stream rather than an error.
- Do not add `SCHED_FIFO` threads on the headset: `/proc/sys/kernel/sched_rt_runtime_us`
  leaves about 0.95 s of realtime per second for the *whole system*, and Wave's own
  render loop plus this fork's submit loop already spend most of it.

## Troubleshooting this fork

- **"OpenXR Runtime was not found" in a Steam game.** The server registers the
  runtime in `~/.config/openxr/1/active_runtime.json`; it has to be present *before*
  the game starts, which is what `--early-active-runtime` is for. Never run two
  server instances at once: a starting instance deletes a running one's registration
  as "stale" and the survivor does not restore it.
- **Picture frozen with no way out, headset still responsive.** Either the headset
  is off-head and unfocused, or the session was paused by the server
  (`Session paused` in its log) - check `grep -c "Session paused" <server log>` and
  the client's UDP counters (`/proc/net/snmp` on the headset, the `Udp:` line).
- **Client vanishes silently.** That is usually a native crash, not a hang:
  `adb logcat -b crash | grep "Fatal signal"`.
- **No frames and almost no logs.** Confirm presence: put it on. Wave does not
  focus a session for an idle or unworn headset, and there is no API on Wave 3.1.5's
  NDK layer to ask for the activity state.
- Server and client logs, wire counters, and the rest of the diagnostic ladder are
  in [docs/wave.md](docs/wave.md) and [docs/debugging.md](docs/debugging.md).

## Documentation

- [docs/wave.md](docs/wave.md) - the WaveVR backend: SDK setup, device setup, build
  notes, and the long list of observed limits and dead ends.
- [docs/building.md](docs/building.md) - dashboard, server and client builds.
- [docs/configuration.md](docs/configuration.md) - server configuration.
- [Upstream WiVRn](https://github.com/WiVRn/WiVRn) - everything about the PC side,
  including the dashboard, Flatpak packaging, SteamVR devices and audio routing.

Questions about this fork belong on [this repository's
issues](https://github.com/Lextsy/WiVRnVFP/issues); the LVRA Discord and Matrix
space are for upstream WiVRn.

## Credits

WiVRnVFP is WiVRn, so it uses everything upstream uses
([list](https://github.com/WiVRn/WiVRn#credits)), plus:

- **WaveVR SDK** (HTC) - proprietary, required to build the client for this device,
  and not redistributed here.
- [Monado](https://monado.freedesktop.org/), [spdlog](https://github.com/gabime/spdlog),
  [glm](http://glm.g-truc.net/), [Dear ImGui](https://github.com/ocornut/imgui),
  [FreeType](https://freetype.org/), [fastgltf](https://github.com/spnda/fastgltf),
  [x264](https://www.videolan.org/developers/x264.html) and
  [VulkanMemoryAllocator](https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator)
  are the pieces the headset client touches directly.

WiVRn is GPL-3.0; this fork is the same licence.
