# WaveVR backend (HTC Vive Focus Plus)

`client/wave/` implements the OpenXR runtime API on top of HTC's WaveVR SDK, so the
WiVRn client runs on Wave 1 headsets (Vive Focus Plus, `Vive_Focus_Plus`, Android 7.1.2 /
API 25, Adreno 540). It is selected with `-DWIVRN_WAVE_RUNTIME=ON`.

# Build

The WaveVR SDK is proprietary and is consumed from a local checkout, not downloaded:

```properties
# gradle.properties
wave_sdk_dir=/path/to/wave-sdk
org.gradle.java.home=/path/to/jdk-17
```

Building OpenSSL from source in the Gradle/CMake graph needs a POSIX shell; on Windows,
point the build at an existing Android OpenSSL tree instead (its `./Configure android-arm64`
output laid out as `include/` + `lib/libcrypto.so`):

```properties
openssl_prebuilt_dir=/path/to/openssl-prebuilt
```

Without it the Gradle build configures and builds OpenSSL itself, which requires WSL or
Cygwin.

`wave_sdk_dir` must contain the SDK layout (`include/wvr/`, `jni/<abi>/*.so`, and
`wvr_client.aar`). The Gradle build copies the SDK native libraries into `jniLibs` and
compiles the shim against `include/wvr`.

Gradle must run on **Java 17**; newer JDKs fail the AGP configuration.

`generatePngs` renders the app icon with **`rsvg-convert`** (librsvg), which must be on the
PATH; on Windows install librsvg, or add `-x generatePngs` once the icons exist under
`build/generated_resources`.

# Device provisioning (required, once per headset)

Wave only puts an app into VR mode if its listener is in the `enabled_vr_listeners`
secure setting. Without it, `WVR_Init` reports `VrModeEnable failed` and the in-process
SVR compositor never starts, so no texture is ever composited. From adb:

```bash
adb shell settings put secure enabled_vr_listeners \
  "com.htc.vr.oem/com.htc.vr.core.server.WVRNotificationOverlayService:com.htc.vr.core.server/com.htc.vr.core.server.VRListenerService"
```

Verify:

```bash
adb shell settings get secure enabled_vr_listeners
```

The value must keep the `com.htc.vr.core.server/com.htc.vr.core.server.VRListenerService`
entry that `AndroidManifest.xml` declares through `android:enableVrMode`
(`@string/wvr_vr_mode_component`); the `com.htc.vr.oem/...WVRNotificationOverlayService`
entry is the launcher's own and must be preserved. Writing this setting requires
`WRITE_SECURE_SETTINGS`, which adb has.

A healthy start shows, from the app's own process:

```
svrInitialize
svrApi Version : 3.0.1
svrBeginVr
[CheckPoint_E] WarpThreadMain Entered
[CheckPoint_G] WVR_SubmitFrame firstTime.
```

# Connecting to a server

The server listens on **TCP and UDP 9757**. The headset pairs once, then reconnects
automatically:

```bash
# First pairing: the PIN is the URI *password*, so the colon before it is required...
adb shell am start -a android.intent.action.VIEW -c com.htc.intent.category.VRAPP \
  -d 'wivrn+tcp://:123456@192.168.1.10' \
  -n org.meumeu.wivrn.local/org.meumeu.wivrn.MainActivity

# ... or in a `pin=` query parameter (accepted by `application::set_server_uri`)
adb shell am start -a android.intent.action.VIEW -c com.htc.intent.category.VRAPP \
  -d 'wivrn+tcp://192.168.1.10?pin=123456' \
  -n org.meumeu.wivrn.local/org.meumeu.wivrn.MainActivity

# Every later session: plain URI, no PIN
adb shell am start -a android.intent.action.VIEW -c com.htc.intent.category.VRAPP \
  -d 'wivrn+tcp://192.168.1.10' \
  -n org.meumeu.wivrn.local/org.meumeu.wivrn.MainActivity
```

`wivrn+tcp://123456@host` (userinfo without the colon) puts the PIN in the URI **username**,
while `application::set_server_uri` reads `password()`: the PIN arrives empty, the client
sits in the `pin_enter` wait with the control socket ESTABLISHED, and the server logs
nothing - indistinguishable from a firewalled port until you check `netstat -tn` on the
headset. The PC dashboard builds `wivrn+tcp://:123456@…` with the leading colon for exactly
this reason (`dashboard/adb.cpp`).

A cold start **without** a URI opens the lobby and never dials: the URI is the only
trigger the launch path has. A URI connect is **not** written to the client config
(`application::set_server_uri` keeps it in memory), so only the lobby's "Add server" GUI
persists a server. Manual entries are always listed `reachable` and connect without
mDNS; autoconnect needs mDNS discovery.

The PIN is consumed by the lobby's `pin_enter` scene, which exits immediately when the URI
supplies it. Pairing keys are stored on the **server** in `~/.config/wivrn/known_keys.json`;
deleting an entry there forces a re-pair. A session is established when the app logs
`Session state changed ... XR_SESSION_STATE_FOCUSED` and `Created MediaCodec decoder for
video/hevc` for each stream.

The Wave launcher hands the display over asynchronously. Launching the VIEW intent before
VR mode and a surface are ready leaves the app in a paused state that never renders; gate
the intent on the session reaching `FOCUSED`.

# API 25 decoder constraints

The API-25 MediaCodec/Vulkan stack has no API-28 features, and each gap needs a
workaround in `client/decoder/android/`:

- **Codec probing**: `AMediaCodec_getDecoderNameForType`/`getCodecInfoForType` are
  API 29+. Enumerate `MediaCodecList.getCodecInfos()`, skip `isEncoder`, match
  `getSupportedTypes()`, and reject software codecs by name prefix (`OMX.google`,
  `c2.android`) — the only API-21 way to get a hardware decoder.
- **No AHB → Vulkan import**: `vkGetAndroidHardwareBufferPropertiesANDROID` fails on the
  Adreno 540 driver. Decoded `AImage`s go through the CPU path: `AImage_getPlaneData`
  planes, BT.601 YUV→RGBA, written into a linear `B8G8R8A8_UNORM` image.
- **No async MediaCodec callbacks** (API 28+): a pump thread dequeues input buffers and
  releases output buffers synchronously.
- **The decoder must hand out a real Vulkan sampler.** `stream_defoveator::ensure_pipeline`
  passes `decoder::sampler()` as an *immutable sampler* in the descriptor set layout, and
  the Adreno driver dereferences immutable samplers while assigning pipeline-layout
  bindings. A null sampler (the Ycbcr sampler is only created by the AHB path) crashes
  inside `vkCreatePipelineLayout` with a SIGSEGV. The CPU path therefore creates a plain
  linear/clamp-to-edge sampler.

# The server: no fork changes

`server/` is untouched upstream code and stays that way: the whole VFP contract is
satisfied by advertising the right values from the client.

**Protocol version is the one hard constraint.** `common/protocol_version.h` is a hash of
the packet definitions (`protocol_revision` in `common/wivrn_packets.h`); a server built
from a source tree with a different revision rejects the headset in the crypto handshake
with `Incompatible protocol version` (`server/driver/wivrn_connection.cpp`). Build the
server from this fork's upstream base commit, not from a newer upstream master.

Everything else is stock negotiation:

- Encoder pacing follows `from_headset::refresh_rate_changed`
  (`server/driver/wivrn_session.cpp`); the shim's measured-rate events steer it.
- Stream size comes from `resolution_scale` / `stream_scale`, framerate from
  `fps_divider` - existing client settings the stock server already honours.
- The codec is picked from the client's advertised `supported_codecs`; the Focus Plus
  lists h265/h264 (no AV1 decoder) and the server encodes HEVC.
- No HMD database entry is needed: the server never inspects the device model.

The stock server rejects reconnecting headsets whose `headset_info` differs in the
fields `validate_headset_info` compares (`supported_codecs`, `bit_depth`, `system_name`,
`available_refresh_rates`, palm pose / user presence / passthrough / body tracking). That
is why the shim's advertised refresh-rate list and its codec probe must be deterministic
across runs.

Host-side requirements this device depends on:

- Start the server with `DISPLAY` unset on headless NVIDIA hosts: `vkCreateInstance`
  blocks forever against a headless Xorg, the compositor is never created, and the
  headset stays in the lobby.
- TCP **and** UDP 9757 reachable. Pairing keys live in `~/.config/wivrn/known_keys.json`;
  deleting an entry forces a re-pair.
- A host firewall with a default-deny input policy drops the headset's SYNs while still
  answering ping: the client logs `Connection to <host>` and then nothing, the server logs
  nothing at all, and `nc -z` from the headset times out. On ufw:
  `sudo ufw allow from 192.168.1.0/24 to any port 9757 proto tcp` (and `proto udp`).
- mDNS may be dead on the LAN (UDP 5353 firewalled, an AP that does not flood multicast
  between Ethernet and Wi-Fi) while direct TCP works; test with `avahi-browse _wivrn._tcp`
  from a wireless device.
- The server exits when no client is connected and can linger with no listener after a
  session: check `ss -tlnp | grep 9757` before restarting, or the new instance fails with
  `Address already in use`. A surviving Monado child ignores SIGTERM and blocks
  `wivrnctl pair` - `kill -9` it and restart the attached app, whose IPC connection dies
  with Monado.

# The server needs an OpenXR application attached

WiVRn's server composites frames for an OpenXR application; the encoder only encodes
composited frames. With no application attached, Monado's main loop runs, the compositor
renders nothing, and the wire to the headset carries only control traffic (tens of
kilobytes per minute, not the megabytes a video stream needs).

`xrapp` (`tools/xrapp.cpp`) is a minimal raw-Vulkan OpenXR app that renders red (left) /
green (right) eye views. Build it on the server host against the system OpenXR loader
(Arch: `openxr`, `vulkan-headers`, `vulkan-icd-loader`):

```bash
g++ -std=c++20 -O1 -DXR_USE_GRAPHICS_API_VULKAN -DXR_EXTENSION_PROTOTYPES \
    tools/xrapp.cpp -o xrapp -lopenxr_loader -lvulkan
```

The loader exports only core entry points, so the app pulls the Vulkan binding and
`XR_FB_display_refresh_rate` functions from `xrGetInstanceProcAddr`; requesting a link
against `xrGetVulkanGraphicsDevice2KHR` fails at link time by design.

Driving the Vulkan binding through this Monado rev needs the calls in this order, and a
missing one is not obvious from the error:

- `xrGetVulkanGraphicsRequirements2KHR(instance, system, &requirements)` first: Monado
  records the system's `vkGetInstanceProcAddr` there, so without it
  `xrGetVulkanGraphicsDevice2KHR` fails with
  `XR_ERROR_VALIDATION_FAILURE: sys->vk_get_instance_proc_addr == NULL`.
- The `VkInstance` must come from `xrCreateVulkanInstanceKHR`. A `vkCreateInstance` the
  runtime never sees leaves the same call failing the same way.
- `xrEndFrame(session, NULL)` to skip a frame is rejected here (`xrEndFrame(frameEndInfo ==
  NULL)`); end the frame with a zero-length layer list instead. `XrViewLocateInfo::space`
  has to be a real reference space, `xrLocateViews` does not default it.

Run it with the runtime json exported — the loader's `active_runtime.json` lookup does not
find the WiVRn driver:

```bash
XR_RUNTIME_JSON=~/wivrn-src/build-server/openxr_wivrn-dev.json ./xrapp
```

Start the server **first**, then `xrapp`, then connect the headset. The WiVRn driver is a
Monado IPC client, and the server spawns that compositor only when a headset connects:
`xrCreateInstance` (not just `xrGetSystem`) blocks until then, so a silent `xrapp` before
the headset is up is the expected state, not a failure. The app enables
`XR_FB_display_refresh_rate` and calls `xrRequestDisplayRefreshRateFB(session, 75.0f)` —
the server drives the display from the **application's** requested rate.

**After the headset reconnects, restart the application too.** The driver registers its
HMD device when a client connects, and a session created against an earlier connection's
device keeps that (stale) one: `xrLocateViews` then hands back invalid views forever, even
while the live connection's poses are valid. The signature is a driver that answers
`get_view_poses` exactly once (with relation flags `0`) while its `view_list` keeps
receiving tracking - the app and the client are wired to different device instances. A
`view flags 0` reading is also what the client's own `XrViewState` bug used to produce (see
[Runtime behaviour and known limits](#runtime-behaviour-and-known-limits)), so check both.

`xrapp` takes its reference space from `XRAPP_SPACE=stage|local` (default STAGE, like a
room-scale app) and recreates it as LOCAL after 60 frames without a valid view, because a
session with no stage transform reports invalid views, which is otherwise
indistinguishable from a dead stream. With the pipeline healthy on this rig `xrapp`
submits at 65.9 Hz, the shim measures 63.8 Hz, and the session holds indefinitely with
zero `Stream stalled` lines.

# Frame-rate control

The server paces and encodes at the refresh rate the headset advertises
(`from_headset::refresh_rate_changed` → `compositor::set_framerate`). Wave composites only
as fast as the app submits frames, and on the Focus Plus the decode+render loop sustains
well below the panel's 75 Hz. Encoding at 75 Hz makes decoded frames age past the stream
scene's 1 s stall guard (`stream.cpp`, `blitted - received_from_decoder > 1 s`), which pops
the stream scene and closes the connection.

The shim therefore measures its achieved `xrEndFrame` rate (EMA-filtered in `end_frame`)
and announces it through `XR_TYPE_EVENT_DATA_DISPLAY_REFRESH_RATE_CHANGED_FB`; the client
forwards it to the server, so the server encodes at the rate the headset sustains.
`xrEnumerateDisplayRefreshRatesFB` must report **only the stable panel rate**
(`WVR_GetRenderProps().refreshRate`): the client puts that list into its headset-info
packet and `validate_headset_info` refuses a reconnecting headset whose advertised list
differs from the live session's, so returning the measured rate breaks every second
connection. `xrGetDisplayRefreshRateFB` returns the last announced (measured) rate, and
`xrRequestDisplayRefreshRateFB` is accepted without changing the shim's pacing (Wave owns
the panel). Frame pacing stays on the panel rate; only the server's encoder follows the
announced rate.

The other levers on the sustained rate live in the client's settings page, which is usable
on Wave (the GUI is composited into the projection image, see
[Runtime behaviour and known limits](#runtime-behaviour-and-known-limits)); the file can
also be edited directly:

```sh
adb shell run-as org.meumeu.wivrn.local cat files/client.json
```

The app reads `<files>/client.json` at startup and keeps defaults for keys it does not
find, so a one-key file is valid.

- `resolution_scale` (default 1.2) multiplies the recommended eye size, and the server
  sizes the three streams from it. `1.0` renders 1440x1600 per eye instead of 1728x1920:
  31 % less decode, copy and fill work per frame.
- `stream_scale` (default 1.0) scales the encoded streams on top of that.
- `fps_divider` (default 1, `2` is what the GUI offers) divides the framerate the server
  paces and encodes at, independently of what the headset advertises.

The app rewrites `client.json` when it exits, so stop it before editing the file:

```sh
adb shell am force-stop org.meumeu.wivrn.local
adb shell run-as org.meumeu.wivrn.local sh -c \
  'printf %s "{\"resolution_scale\": 1.0, \"fps_divider\": 2}" > files/client.json'
```

# Diagnostics

- Monado's debug logging is off by default: start the server with `XRT_LOG=D` for
  compositor detail (`u_logging.c` reads it as `XRT_LOG`).

- The Wave build mirrors its log into the app's external files dir, because HTC's mlogger
  suppresses app-side logcat output:
  `adb shell "cat /storage/emulated/0/Android/data/org.meumeu.wivrn.local/files/wivrn.log"`.
  The throttled markers that prove video is arriving: `Stream blit #`, `scene gpu time`,
  `render_overlay: mask`, `lobby head`; a session that stalls logs `Stream stalled`.
- Whether video is flowing is measured **on the wire**, not in the headset log. The socket
  counters need no privileges and answer per direction:

  ```sh
  grab() { ss -tin sport = :9757 | grep -oE "bytes_acked:[0-9]+|bytes_received:[0-9]+"; }
  a=$(grab); sleep 6; b=$(grab); # diff over 6 s: bytes_acked is server -> headset
  ```

  A healthy session moves megabytes per second downstream (`bytes_acked`); the configured
  bitrate divided by eight is the target. Tens of kilobytes per second out and ~80 KiB/s in
  means the server is compositing nothing while poses flow fine. `tcpdump` works too but
  needs `CAP_NET_RAW`, so it silently yields nothing when unprivileged.
- Do **not** read the headset's `OMX-VDEC-1080P: [Vidc_PNP]video playback fps:66` logcat
  lines as proof that WiVRn's stream is decoding: the Wave launcher
  (`com.htc.mobilevr.launcher`) decodes its own video at panel rate, on two instances,
  exactly like a stereo WiVRn pair would. WiVRn's own markers are only in the app's file
  log (`Stream blit #`, `Failed to find a common frame`, `Stream stalled`), and HTC's
  mlogger suppresses app-side logcat, so `adb logcat | grep blit` is always empty.
- With `XRT_LOG=D` the server does log composition and encoder health, and these three
  lines appearing together mean "the compositor is dropping every frame":
  `Frame late by 11.30ms!` (comp_multi's `log_frame_time_diff`), `Dropping old missed frame
  in favour for completed new frame` (`wait_for_scheduled_free`), and `[reset] IDR handler
  reset` / `IDR frame needed` / `IDR frame received, stream N` churn (~150 IDR events in
  35 s). The stream then never gets past keyframes and the wire drops to a fraction of the
  configured bitrate. The cause is the frame cadence, not the encoder; see the pacing entry
  in [Runtime behaviour and known limits](#runtime-behaviour-and-known-limits).
- A debuggable build runs under CheckJNI, so a leaked JNI local reference is fatal rather
  than merely wasteful: `JNI ERROR (app bug): local reference table overflow (max=512)` in
  the `WVR_Render` thread aborts about a second after the first frames, and because the
  client log simply stops it reads as a dropped connection or a Wave teardown. Any
  per-frame JNI call leaks (a thread that never returns to Java never unwinds its local
  frame), which the lobby top bar did through `check_permission`. `jni::local_frame`
  (`client/android/jnipp.h`) scopes one JNI local frame per call and `klass` releases the
  class reference it globalises; the permission cache is keyed by string content so the
  GUI stops calling into Java every frame.
- **Any early return from `map_hardware_buffer` must still release the MediaCodec output
  buffer**, or the decoder stops forever after its format change: the API-25 path holds a
  small fixed set of output buffers, and one that is never handed back is one the codec
  will not refill. The signature is `Created MediaCodec decoder for video/hevc` ×3 and
  `Mediacodec format changed` ×2 in the app log, then nothing at all - no `Stream blit #`,
  no `Failed to find a common frame`, no error, no crash - while the server's compositor
  keeps completing frames and falls back to timeout reclamation. Because both client
  markers are throttled to one line per 60 events, "silence" here means zero events, not
  too few; confirm with the socket counters.
- **The alpha decoder is idle unless the application asks for alpha blending.** The client
  always creates three decoders (left, right, alpha), but the server only encodes stream 2
  when the composed frame's environment blend mode is `XRT_BLEND_MODE_ALPHA_BLEND`
  (`server/compositor/compositor.cpp`). Against an opaque application the third decoder never
  receives a frame, and the encoder table prints `bitrate: 0Mbit/s` for the half-height
  stream because the alpha weight is 5 % of the configured bitrate
  (`passthrough_bitrate_factor` in `server/encoder/encoder_settings.cpp`). Neither is a
  fault; do not debug them as a missing stream.
- `Failed to find a common frame for all decoders` is the throughput signal for the API-25
  CPU blit path, not a protocol error: the two **eye** decoders hold no frame index in
  common, so decoded video is arriving much slower than the server encodes it. Measured
  68 misses/s against a 65-75 Hz render loop - essentially every frame misses. At that rate
  four log lines per frame on the render thread cost more than the frame they describe, so
  it is logged once per 60 misses with the running count
  (`scenes::stream::common_frame_misses`). Both that and `Stream blit #` are throttled to
  one line per 60 events, so a session that logs neither has simply produced fewer than 60
  events - read a zero count as a throughput verdict only after the socket counters show the
  stream actually moving. Do not read those counters as a *frame rate*: with a static test
  scene the encoder's P-frames are about a kilobyte, so 60 decoded frames per second measured
  0.49 Mbit/s summed over every interface on the PC. The frame rate is the `Decoded frame
  profile` gap, never the bitrate.
- Measured baselines, same rig, after the JNI fixes with `xrapp` attached: pairing through
  `wivrn+tcp://:PIN@host` reaches `XR_SESSION_STATE_FOCUSED` and logs `Using pin`, then
  `Created MediaCodec decoder for video/hevc` three times (832x896, 832x896, 832x448 at
  24 Mbit/s). The lobby sustains 66-75 Hz `xrEndFrame` and `Stream blit #` runs continuously
  with frame ages of 60-245 ms; `Stream stalled` marks a frame older than 1 s. What the
  throttled common-frame counter shows is the real ceiling: a few decoded frames per second
  per eye at that stream size.
- **The CPU colour conversion was reading the codec's planes byte by byte.** On API < 26 the
  client converts YUV to RGBA itself, and `AImage_getPlaneData` hands out MediaCodec's own
  buffers, which are **not cached**: the conversion touched every pixel three times and each
  of those byte loads is a bus transaction. Measured at 832x896 on this device a frame spent
  **640-770 ms** inside `decoder::map_hardware_buffer`, while allocating the image cost
  **0 ms** and the fixed-point BT.601 arithmetic under a millisecond - essentially all of it
  was uncached reads, which is why no amount of pooling moved the throughput. One `memcpy` per
  plane into cached scratch (`yuv_staging`) pays that bus cost once for about 20 ms and the
  conversion then reads ordinary cached memory. Skipping the copy and converting straight out
  of the planes is *worse* even when the loads are 16-byte NEON vectors - 87-117 ms a frame -
  so the copy is not an optimisation to revisit later, it is what makes the source affordable.
- **The conversion is vectorised, and this codec's chroma is neither planar nor NV12.**
  `AImage` reports chroma with a **pixel stride of three** and V in its own plane, a layout no
  standard YUV routine handles. `convert_yuv420_neon_row` gathers the four samples that eight
  luma pixels need with a single `vtbl2` table lookup, and the client logs the geometry it was
  actually handed (`Decoded YUV planes: ...`) because that geometry decides whether the vector
  path runs at all - the first two attempts silently did nothing. Since nobody can look at the
  pixels over adb, the first frame on each decoder thread is converted twice and the outputs
  compared byte for byte; one differing byte logs a warning and pins that thread to the scalar
  path for the rest of the session. It reports `NEON colour conversion matches scalar on
  745472 pixels`. A frame now costs ~20 ms to copy plus **4-12 ms** to convert, each eye
  decodes at **~31 frames/s** instead of ~1.7, and the frame age at blit has a **22 ms** median
  (p90 57 ms, maximum 91) against a 356 ms median before. What is left per frame is the
  uncached copy, not the arithmetic; only moving colour conversion to the GPU goes past that.
  That copy is itself a floor: CPU reads of the codec's buffer run at about **100 MB/s** no
  matter the volume - copying 1.86 MB (just the used span of each padded row) measured the
  same 19-20 ms as copying 2.29 MB - so it is a per-access limit, not something to shave by
  being cleverer about the copy. It shrinks only with a smaller decoded picture or by not
  reading it on the CPU.
- **Decoder image pooling is worth keeping but was not the throughput fix.**
  `map_hardware_buffer` keeps a bounded pool (`linear_pool`, capped at `linear_pool_max`) of
  keep-mapped linear staging images and recycles one once nothing refers to it
  (`use_count() == 1`) and it is two epochs stale; a miss allocates as before. It removes the
  per-frame `vkCreateImage` / `vkAllocateMemory` / `vkMapMemory`, which measures 0 ms once the
  plane reads are fixed, so here it only saves allocation churn. Reusing an image the display
  may still be scanning out is what it trades away, so eyes-on confirmation that frames are
  neither torn nor smeared is part of evaluating it.
- **`map_hardware_buffer` holds `hbm_mutex` from entry to return.** Locking it again anywhere
  inside that function self-deadlocks the image reader thread on the first decoded frame.
  The signature is a session that looks healthy and shows no video at all: decoders created,
  `Mediacodec format changed` twice, then complete silence - no blit counter, no miss counter,
  no exception, because the codec's output queue fills with buffers nobody recycles. Any new
  state that the pool touches is already guarded by that outer lock.
- **Read the throttled counters as counters, and pick the right one.** `Stream blit #` counts
  *presents* on the render path, not decoded frames: with a 74 Hz render loop over two eyes it
  climbs around 150/s even when the decoders deliver a twentieth of that. Both it and
  `Failed to find a common frame` print once per 60 events, so counting matching log lines
  understates them by 60x; use the printed value and its timestamp. The honest decoded rate is
  the gap in `Decoded frame profile`, and `map_hardware_buffer #` splits a frame into
  allocate-versus-convert (once per 60 and per 20 frames on each decoder thread respectively).
- Measured baselines on a Vive Focus Plus against a GTX 1050 Ti server, static OpenXR
  scene, 3 streams at 896x960, 60 s capture window: server to headset 60-100 KB,
  headset to server 250 KB (pose and IMU), client `xrEndFrame` rate 19 Hz, Wave
  compositor rate 39 Hz, session lifetime 2.8 s when the server encodes at 75 Hz. A
  session that survives keeps the first number proportional to the announced rate for
  the whole window; dying at ~2.8 s means the announced rate is still the panel rate.

# Runtime behaviour and known limits

- **Layer types.** Wave composites eye textures only, so `xrEndFrame` drops every
  non-projection layer and logs `dropping composition layer of type 36` once. Under
  `WIVRN_WAVE_RUNTIME` the GUI is not one of them: the lobby and stream scenes draw the
  imgui canvas into the projection image themselves (`scene::render_gui` with
  `shaders/imgui_gui.glsl`), and the controller rays with it (`scene::render_overlay`), so
  the settings page is reachable in the headset. Any quad layer that still reaches
  `xrEndFrame` is dropped.
- **Swapchains Wave never composites.** A Wave texture queue only rotates for the queues
  Wave composites, so a quad-layer swapchain's queue stops yielding textures after the
  first one. `xrAcquireSwapchainImage` detects this (`submitted_to_wave` is set only for
  swapchains that `xrEndFrame` submits) and renders the swapchain locally, handing out
  images round-robin, instead of stalling the frame loop on a queue that never rotates.
  Presentation resumes automatically if Wave starts yielding again.
- **The two eye queues drift out of phase, so acquire waits for them to agree.** An OpenXR
  array swapchain has one acquired index, so the client renders both eyes into the same slot,
  while Wave rotates the eye queues at slightly different times (`SubmitFrame` is a per-eye
  IPC a few milliseconds apart): `WVR_GetAvailableTextureIndex` disagreed between the two
  queues on roughly half of all acquires (~35/s). Handing out eye 0's slot then writes into a
  texture Wave may still be presenting for eye 1. `acquire_swapchain_image` now polls in 1 ms
  steps, bounded to 4 ms, until every queue offers the same index. Over 60 s of streaming that
  wait always succeeded - zero out-of-phase frames, zero `Stream stalled`, and the frame loop
  still measures 65-75 Hz, so the wait costs nothing.
- **Frame pacing** comes from polling `WVR_GetAvailableTextureIndex` in
  `xrAcquireSwapchainImage`; it is the only pacing source the shim has.
- **The pace interval must equal the announced rate, and the rate estimate must not
  average itself.** `xrWaitFrame` used to pace on `WVR_GetRenderProps().refreshRate`
  (75 Hz) while Wave gates the loop near 64 Hz, so predicted display times advanced
  13.3 ms per frame while frames actually arrived every 15.6 ms. Each frame drifted
  further behind its own `predictedDisplayTime`, the PC compositor dropped it, and the
  encoder requested an IDR per drop: a 24 Mbit/s configuration delivered 0.22 Mbit/s
  and the client never had enough video to blit, while every tracking path looked
  healthy. Pacing now follows `advertised_refresh_rate()`, the value the
  `XR_TYPE_EVENT_DATA_DISPLAY_REFRESH_RATE_CHANGED_FB` announcement reports, so shim,
  Monado's schedule and the encoder share one cadence.
  That estimate (`capability_rate`) has to be a leaky high-water mark, not an average:
  the pace it announces is what produces the next sample, so an EMA is self-referential
  and one slow stretch (session setup, a decode hitch, a launcher overlay popping)
  walks it down to the announcement's 10 Hz clamp and it cannot climb back - measured
  on device as a session locked at 10.7Hz with the application submitting 10.6Hz. With
  a best-rate-so-far estimate that leaks ~3Hz/s, the rate climbs 13.6→74.3Hz within a
  second of frames, the application submits 74.3Hz, and the compositor's drop/IDR churn
  stays at 4 events per 35 s instead of 152.
  Note this fixes the *drops and keyframe churn*, not throughput: sustained new frames
  are still a few per second because the API-25 CPU `YUV_420_888`→RGBA conversion costs
  roughly 300 ms per frame, which is a client-side problem, not a pacing one.
- **Client/server library versions.** The bundled `wvr_client.aar` is Wave **3.1.5**
  (`com.htc.vr.BuildConfig.VERSION_CODE=3001005`) while the headset's VR service may be
  **3.2.0** (`versionCode 3002000`). The runtime logs
  `version is not compatible. client:3.1.5 server: 3.2.0`; registration still succeeds
  and the session runs.
- **`WVR_ReleaseTextureQueue` must not be called** on Wave 3.1.5: its trampoline resolves
  to a null runtime entry point and the process faults at `pc=0`. `destroy_swapchain`
  deliberately skips it; Wave reclaims the queues at process exit.
- `WVR_ObtainTextureQueue`'s last argument is **level**, not length.
- `WVR_GetAvailableTextureIndex` is non-blocking (`-1` = nothing available) and does not
  check the texture out; every freshly created queue reports an available index.

# Noise that is not an error

These appear at startup or teardown and do not affect the session:

- Controller-sleep nag: the "reconnect your controllers" overlay is drawn by
  `vive.wave.vr.oem` (`/system/app/oem_service`, layout
  `res/layout/controller_disconnect_layout.xml`), not by the launcher, and its gate is
  the native `htc::renderer::OverlayManager::needShowController()` in
  `lib/armeabi-v7a/liboverlay_api.so`, driven by `WVR_EventType_DeviceDisconnected`.
  There is no supported switch: Wave SDK exposes no notification/sleep API, and the
  runtime's config table (`wo_sleep_duration` next to `wo_see_through_enable` and friends)
  lives in the Wave service's private data - it is not in `settings`, not on `/sdcard`,
  and not written by `com.htc.vive.kioskenabler`, which only handles controller focus and
  role. The only adb-level removal is
  `pm disable-user --user 0 vive.wave.vr.oem`, which also removes the low-battery and
  pairing overlays (`pm enable` restores them), so do it only inside a measurement run.
  When a VR application is in the foreground the nag was never on-screen across three
  sessions, so sustained-rate numbers taken during a session are not contaminated by it.
- `ClassNotFoundException: com.htc.vr.core.plugin.VRClientPlugin`
- `QVR_API_NOT_SUPPORTED` (eye tracking), `Loading config file from vendors has failed`,
  `Undefined variable -- gWaveNumOfVsyncToPredict_APP/_ATW`
- `Using default fonts (AFontMatcher requires API 29)` and `unknown family 17` — the
  headset is API 25, WiVRn's font matcher needs API 29
- At teardown: `Frame not displayed since not in VR mode`,
  `L_GetNextFrameToWarp overlaySync = 0xb is invalid`, `SetVrModeEnabled success :false`
  (it means it was enabled), and `GL_INVALID_OPERATION` spam from the Wave launcher
  (`com.htc.mobilevr.launcher`).
