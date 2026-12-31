# OBS Lite 33.1.0

[![Release](https://img.shields.io/github/v/release/valleyofnull/obs-studio-gaming-lite?label=Release&color=2ecc71)](https://github.com/valleyofnull/obs-studio-gaming-lite/releases/latest)
[![Upstream Base](https://img.shields.io/badge/OBS%20Studio-33.1.0%20Stable-302E31?logo=obsstudio&logoColor=white)](https://github.com/obsproject/obs-studio/releases/tag/33.1.0)
[![Platform](https://img.shields.io/badge/Windows-10%20%2F%2011%20x64-0078D6?logo=windows&logoColor=white)](https://github.com/valleyofnull/obs-studio-gaming-lite/releases/latest)
[![GPUs](https://img.shields.io/badge/GPU-NVIDIA%20%7C%20AMD%20%7C%20Intel%20Arc-informational)](https://github.com/valleyofnull/obs-studio-gaming-lite/releases/latest)
[![License](https://img.shields.io/badge/License-GPLv2-blue.svg)](COPYING)

OBS Lite is a Windows fork of OBS Studio 33.1.0 trimmed down for single-PC gaming and streaming on NVIDIA, AMD Radeon, and Intel Arc GPUs.

The goal is simple: cut OBS's GPU, VRAM, CPU, and RAM usage roughly in half without lowering stream or recording quality, while keeping anti-cheat compatibility, native VST3 and ASIO, a stutter-free Replay Buffer, and an opt-in lightweight mode for Twitch Enhanced Broadcasting.

## Downloads

Windows 10/11 64-bit `.exe` installers and portable `.zip` builds are on the [Releases page](https://github.com/valleyofnull/obs-studio-gaming-lite/releases/latest):

| Build | CPU requirement | Notes | Installer (.exe) | Portable (.zip) |
| :--- | :--- | :--- | :---: | :---: |
| OBS Lite 33.1.0 (AVX2) | Intel Haswell (2013+) / AMD Zen+ | Recommended for most PCs. Built with `/arch:AVX2` + FMA for SIMD audio mixing and faster GPU readback. | [Download Setup.exe](https://github.com/valleyofnull/obs-studio-gaming-lite/releases/download/v33.1.0-lite/OBS-Lite-33.1.0-Windows-x64-AVX2-Setup.exe) | [Download ZIP](https://github.com/valleyofnull/obs-studio-gaming-lite/releases/download/v33.1.0-lite/OBS-Lite-33.1.0-Windows-x64-AVX2.zip) |
| OBS Lite 33.1.0 (Universal SSE2) | Any 64-bit x64 CPU | Same optimizations as the AVX2 build, compiled without `/arch:AVX2` for older CPUs. | [Download Setup.exe](https://github.com/valleyofnull/obs-studio-gaming-lite/releases/download/v33.1.0-lite/OBS-Lite-33.1.0-Windows-x64-Universal-SSE2-Setup.exe) | [Download ZIP](https://github.com/valleyofnull/obs-studio-gaming-lite/releases/download/v33.1.0-lite/OBS-Lite-33.1.0-Windows-x64-Universal-SSE2.zip) |

### Setup

1. Run the `Setup.exe` installer (supports system-wide or per-user install and creates Start Menu / Desktop shortcuts), or extract the portable `.zip` and launch `bin\64bit\obs64.exe`. Your existing OBS profiles and scene collections carry over automatically.
2. OBS Lite checks this GitHub repository for new releases automatically at startup, verifies SHA-256, and updates in place without touching your settings. You can also check manually under Help -> Check for Updates or toggle startup checks in the `Light` menu.
3. Optional, if you use Browser Sources or Browser Docks: add the install folder to Windows Security -> Virus & threat protection -> Exclusions so Microsoft Defender doesn't scan the unsigned ~230 MB `libcef.dll` the first time a browser source loads. Without browser sources, `libcef.dll` is delay-loaded and never mapped into memory at all (~0.7s startup, ~125-165 MB RAM).
4. Hit `Light: ON` in the bottom status bar (or bind a hotkey) when you go in game.

## Performance

Compared against stock OBS Studio 33.1.0 at the same resolution, bitrate, AQ setting, and Bicubic/Lanczos filtering:

| OBS resource footprint | 1-track stream or record | Heavy setup (Enhanced Broadcasting 4-5 tracks + Browser + VST3 + AI Cam) |
| :--- | :---: | :---: |
| Frame rendering speed | +35% to +55% faster | +50% to +65% faster (up to +85% with NVIDIA AI Cam) |
| GPU 3D (render engine) | -35% to -55% | -45% to -65% |
| VRAM allocation | -35% to -50% | -50% to -70% |
| CPU usage | -35% to -55% | -50% to -70% |
| RAM usage | -30% to -50% | -50% to -75% (up to -600 MB with `--no-browser`) |
| NVENC pipeline latency | -50% to -60% | -50% to -60% |
| Replay Buffer save time | -60% to -85% (0 in-game stutter) | -70% to -90% (0 in-game stutter) |
| Warm startup time | -50% to -75% | -60% to -80% (~0.6-0.7s measured, 0.4 ms `obs-browser.dll`) |

In real single-PC gaming, FPS loss on a 1-track stream or recording drops from roughly 6-12% on stock OBS to around 1.5-3%, with steadier 1% and 0.1% lows. On a 4-5 track Twitch Enhanced Broadcasting setup with browser overlays and VST3 plugins, FPS loss drops from roughly 10-18% to 3-6%.

## What changed

### Interface and controls

- `Light` menu and `Light: ON / OFF` status-bar toggle (translated into 43 languages, with hotkeys). Turning it on stops GPU preview rendering (0 preview frames, no multi-monitor DWM contention), pauses VU-meter repaints, and slows stats polling while OBS stays open.
- Independent preview FPS cap (`Unlimited`, `30 FPS`, `15 FPS`, `10 FPS`) that does not touch stream or recording FPS.
- Opt-in Lightweight Encoding for Twitch Enhanced Broadcasting under Settings -> Stream (off by default). Supports NVIDIA NVENC, AMD AMF, and Intel Arc/QSV with controls for main track preset, main track multipass, secondary tracks (720p and below), and CUDA/compute features (Look-ahead/AQ). If stream startup fails with overrides, OBS falls back to the platform's exact settings and retries.
- Extra controls for NVIDIA Video FX camera filters (AI processing resolution from Native down to 288p, max AI FPS cap, idle VRAM unload after 15/30/60s, async double-buffer) and native VST3 filters (automatic 0% CPU DSP bypass after 500 ms of mute or silence).
- GitHub auto-updater and Windows `.exe` installer: official OBS `obsproject.com` updates and file-integrity repairs remain disabled so upstream updates cannot overwrite OBS Lite. Instead, OBS Lite checks `valleyofnull/obs-studio-gaming-lite` asynchronously on startup (0 ms boot impact), matches your edition (`AVX2` or `Universal-SSE2`) and install type (`.exe` installer or portable `.zip`), verifies SHA-256, updates automatically, and relaunches OBS without touching profiles, scenes, or active streams.

### Engine, encoders, and Replay Buffer

- Direct3D 11, DXGI, and WGC capture: enables Flip-Model `DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING`, tightens `SetMaximumFrameLatency(1)`, calls `DiscardView()` before clears, wraps WGC surfaces directly as D3D11 SRVs with zero `CopyResource` calls (including borderless fullscreen games even with `client_area` enabled), skips DXGI cursor-only desktop frames and copies only dirty rectangles when under a third of the screen changed, fuses Bilinear, Bicubic, and 5x5 `16 Load + 9 Sample` Lanczos downscaling directly into the NV12 luma pass, uses a multitrack downscale pyramid (4x-8x less VRAM bandwidth), skips preview rendering when OBS is fully covered by a borderless/fullscreen game, caches D3D11 pipeline and vertex buffer bindings, eliminates synchronous CPU-GPU stalls when GPU and raw outputs run together, and sets `GPU_PRIORITY_VAL=1`.
- NVIDIA NVENC: shares one multithreaded `ID3D11Device` per GPU across all tracks (1 device instead of 5 in Enhanced Broadcasting), caches the texture surface format so `gpu_encode_thread` never stalls on `obs_graphics_thread`'s mutex every frame, enables native Windows async encoding (`enableEncodeAsync = 1`), and halves the surface queue without Look-ahead (6 surfaces / 4 frames delay).
- AMD Radeon (AMF): shares one `ID3D11Device` per GPU, sets `SetGPUThreadPriority(1)` and `SetMaximumFrameLatency(1)`, drains ready output packets before sleeping on `AMF_INPUT_FULL`, fixes 4x/2.67x staging buffer over-allocation, and drops the redundant WDDM `Flush()` in `amf_encode_tex()`.
- Intel Arc and QuickSync (QSV): caches `OpenSharedResource` handles (removing 60-300 kernel syscalls/s), uses zero-copy bitstream packet pointers, allocates CPU staging surfaces lazily (-50% QSV surface memory on the GPU path), uses per-encoder mutexes so multitrack encodes run in parallel, removes the 100% CPU busy-spin in `simple_lock()`, and builds without ATL.
- Streaming (RTMP/FLV), Hybrid MP4, and Replay Buffer: coalesces multi-chunk RTMP packets into a reusable send buffer (1 `WriteN()` per video frame instead of ~25 4 KB chunk syscalls), replaces `memmove` in the Windows socket loop with a zero-copy circular ring buffer, throttles `FIONREAD` polling to 20 Hz, pre-reserves AVC/HEVC/AV1/FLV/MP4 serialization buffers, increases mux pipes from 4 KB to 512 KB, coalesces Hybrid MP4 I/O into 256 KB unbuffered writes with `THREAD_PRIORITY_BELOW_NORMAL` and single-event wakeups, and runs Replay Buffer clip saves off-thread with an `O(N)` snapshot, stable `O(N log N)` merge sort, and 1 MB batched writes.
- Webcams (`win-dshow`), media decode, and audio filters: builds `win-dshow.dll` natively without ATL, fixes the MJPEG + hardware-decode 4-thread-per-frame respawn bug, skips decoding hidden webcams, adds persistent staging + AVX2 `MOVNTDQA` D3D11VA readback, limits Elgato 4K60 S+ per-frame kernel IOCTL polling to that card only, runs RNNoise/Speex once on dual-mono mics (-50% CPU) and bypasses DSP when muted or silent, removes `log10f`/`powf` transcendentals from the Limiter, Compressor, and Expander, and adds direct 48 kHz mono WASAPI upmixing without `libswresample`.
- Browser (`/DELAYLOAD:libcef.dll`), compatibility, and UI: delay-loads `libcef.dll` via a custom Windows hook so OBS boots with `obs-browser.dll` enabled in 0.4 ms without touching the ~230 MB Chromium DLL until a Browser Source or Dock is opened, keeps legacy third-party plugins like StreamElements (`SE.Live`) loadable under OBS 33.1, fixes Windows 11 Qt 6 menu bar blanking when dragging the window, fixes animated GIF runaway CPU ticks and VU-meter decay freezes, pauses idle UI timers (thumbnails, media controls, stats, status bar), disables Windows 11 EcoQoS throttling (`#12982`), registers `obs_graphics_thread` with MMCSS `"Playback"`, and includes 33 unmerged upstream OBS fixes.

## Anti-cheat and launch flags

For Vanguard, FACEIT AC, EAC, BattlEye, and CS2 Trusted Mode, use Window Capture -> Windows 10/11 (WGC) with the game in Borderless Windowed and Windows 11 "Optimizations for windowed games" enabled. That path uses zero-copy WGC with no DLL injection.

Optional launch flags:
- `--esport-minimal`: skips 13 legacy/studio plugins on startup (`aja`, `decklink`, `vlc-video`, `obs-x264`, `obs-vst`, `obs-websocket`, `obs-webrtc`, `frontend-tools`, `text-freetype2`, `obs-libfdk`, and related modules).
- `--no-browser`: starts OBS without `obs-browser` / Chromium (-300 to -700 MB RAM).
- `--enable-profiler`: turns the continuous runtime profiler back on for diagnostics.

## Branches

| Branch | Contents |
| :--- | :--- |
| `fork/obs-esport-avx2` (default) | OBS Lite 33.1.0 (AVX2 edition, built with `/arch:AVX2`) |
| `fork/obs-esport-phase3` | OBS Lite 33.1.0 (Universal SSE2 edition, no `/arch:AVX2`) |
| `fork/obs-esport-vst3` | OBS Lite 33.1.0 (base branch, synced with Universal SSE2) |
| `master` | Upstream OBS Studio reference branch |

## Contributors

- [valleyofnull](https://github.com/valleyofnull): creator, testing, and maintenance.
- Antigravity (Google DeepMind): engine optimizations (D3D11, NVENC, AMF, QSV, Replay Buffer, CEF, Windows 11), VST3/ASIO work, code audits, and releases.
- [OBS Project & Contributors](https://github.com/obsproject/obs-studio): upstream OBS Studio 33.1.0.

## License

OBS Lite is a fork of [OBS Studio](https://obsproject.com), distributed under the GNU General Public License v2 (or any later version). See [COPYING](COPYING).
