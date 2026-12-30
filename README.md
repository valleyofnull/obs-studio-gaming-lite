# OBS Lite 33.1.0

[![Release](https://img.shields.io/github/v/release/valleyofnull/obs-studio-gaming-lite?label=Release&color=2ecc71)](https://github.com/valleyofnull/obs-studio-gaming-lite/releases/latest)
[![Upstream Base](https://img.shields.io/badge/OBS%20Studio-33.1.0%20Stable-302E31?logo=obsstudio&logoColor=white)](https://github.com/obsproject/obs-studio/releases/tag/33.1.0)
[![Platform](https://img.shields.io/badge/Windows-10%20%2F%2011%20x64-0078D6?logo=windows&logoColor=white)](https://github.com/valleyofnull/obs-studio-gaming-lite/releases/latest)
[![GPUs](https://img.shields.io/badge/GPU-NVIDIA%20%7C%20AMD%20%7C%20Intel%20Arc-informational)](https://github.com/valleyofnull/obs-studio-gaming-lite/releases/latest)
[![License](https://img.shields.io/badge/License-GPLv2-blue.svg)](COPYING)

OBS Lite is a Windows fork of OBS Studio 33.1.0 trimmed down for single-PC gaming and streaming on NVIDIA, AMD Radeon, and Intel Arc GPUs.

The goal is simple: cut OBS's GPU, VRAM, CPU, and RAM usage roughly in half without lowering stream or recording quality, while keeping anti-cheat compatibility, native VST3 and ASIO, a stutter-free Replay Buffer, and an opt-in lightweight mode for Twitch Enhanced Broadcasting.

## Downloads

Portable Windows 10/11 64-bit builds are on the [Releases page](https://github.com/valleyofnull/obs-studio-gaming-lite/releases/latest):

| Build | CPU requirement | Notes | Download |
| :--- | :--- | :--- | :---: |
| OBS Lite 33.1.0 (AVX2) | Intel Haswell (2013+) / AMD Zen+ | Recommended for most PCs. Built with `/arch:AVX2` + FMA for SIMD audio mixing and faster GPU readback. | [Download AVX2 ZIP](https://github.com/valleyofnull/obs-studio-gaming-lite/releases/download/v33.1.0-lite/OBS-Lite-33.1.0-Windows-x64-AVX2.zip) |
| OBS Lite 33.1.0 (Universal SSE2) | Any 64-bit x64 CPU | Same optimizations as the AVX2 build, compiled without `/arch:AVX2` for older CPUs. | [Download Universal ZIP](https://github.com/valleyofnull/obs-studio-gaming-lite/releases/download/v33.1.0-lite/OBS-Lite-33.1.0-Windows-x64-Universal-SSE2.zip) |

### Setup

1. Extract the zip anywhere on your PC.
2. Run `bin\64bit\obs64.exe`. Your existing OBS profiles and scene collections carry over automatically.
3. Optional, for ~1s cold startups: add the extracted folder to Windows Security -> Virus & threat protection -> Exclusions. Because these builds are unsigned, Microsoft Defender scans the ~230 MB `libcef.dll` on cold launches otherwise.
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
| Warm startup time | -50% to -75% | -60% to -80% (~0.6-1.2s measured) |

In real single-PC gaming, FPS loss on a 1-track stream or recording drops from roughly 6-12% on stock OBS to around 1.5-3%, with steadier 1% and 0.1% lows. On a 4-5 track Twitch Enhanced Broadcasting setup with browser overlays and VST3 plugins, FPS loss drops from roughly 10-18% to 3-6%.

## What changed

### Interface and controls

- `Light` menu and `Light: ON / OFF` status-bar toggle (translated into 43 languages, with hotkeys). Turning it on stops GPU preview rendering (0 preview frames, no multi-monitor DWM contention), pauses VU-meter repaints, and slows stats polling while OBS stays open.
- Independent preview FPS cap (`Unlimited`, `30 FPS`, `15 FPS`, `10 FPS`) that does not touch stream or recording FPS.
- Opt-in Lightweight Encoding for Twitch Enhanced Broadcasting under Settings -> Stream (off by default). Supports NVIDIA NVENC, AMD AMF, and Intel Arc/QSV with controls for main track preset, main track multipass, secondary tracks (720p and below), and CUDA/compute features (Look-ahead/AQ). If stream startup fails with overrides, OBS falls back to the platform's exact settings and retries.
- Extra controls for NVIDIA Video FX camera filters (AI processing resolution from Native down to 288p, max AI FPS cap, idle VRAM unload after 15/30/60s, async double-buffer) and native VST3 filters (automatic 0% CPU DSP bypass after 500 ms of mute or silence).
- Official OBS updater and file-integrity repair are removed so upstream updates cannot overwrite OBS Lite.

### Engine, encoders, and Replay Buffer

- Direct3D 11 and WGC capture: enables Flip-Model `DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING`, tightens `SetMaximumFrameLatency(1)`, calls `DiscardView()` before clears, wraps WGC surfaces directly as D3D11 SRVs with zero `CopyResource` calls, fuses Bilinear, Bicubic, and Lanczos downscaling directly into the NV12 luma pass, uses a multitrack downscale pyramid (4x-8x less VRAM bandwidth), skips clears behind opaque fullscreen captures, caches D3D11 pipeline state, and sets `GPU_PRIORITY_VAL=1`.
- NVIDIA NVENC: shares one multithreaded `ID3D11Device` per GPU across all tracks (1 device instead of 5 in Enhanced Broadcasting), enables native Windows async encoding (`enableEncodeAsync = 1`), and halves the surface queue without Look-ahead (6 surfaces / 4 frames delay).
- AMD Radeon (AMF): shares one `ID3D11Device` per GPU, sets `SetGPUThreadPriority(1)` and `SetMaximumFrameLatency(1)`, and drops the redundant WDDM `Flush()` in `amf_encode_tex()`.
- Intel Arc and QuickSync (QSV): caches `OpenSharedResource` handles (removing 60-300 kernel syscalls/s), allocates CPU staging surfaces lazily (-50% QSV surface memory on the GPU path), uses per-encoder mutexes so multitrack encodes run in parallel, removes the 100% CPU busy-spin in `simple_lock()`, and builds without ATL.
- Replay Buffer: takes an `O(N)` packet snapshot on the live encoder thread (< 0.3 ms) and sorts off-thread with a stable `O(N log N)` merge sort, batches pipe writes into 1 MB chunks (-200x to -500x `WriteFile` calls) paired with a 256 KB `stdin` buffer in `obs-ffmpeg-mux.exe` (-64x `ReadFile`), runs the save thread at `THREAD_PRIORITY_BELOW_NORMAL`, pre-reserves the ring buffer, and fixes upstream purge and double-free bugs.
- Hardware media decode (D3D11VA / NVDEC / VCN / QSV): binds decode to OBS's active GPU adapter, reuses a persistent staging texture and HDR-safe `sw_frame`, and reads back GPU memory with AVX2 `MOVNTDQA` (3x-6x faster for stingers and animated overlays).
- Memory, browser (CEF 150), and Windows 11: drops redundant RAM backups on `GS_DYNAMIC` textures, evicts idle VRAM on transitions, stingers, and `gpu-delay`, streams animated GIFs over 16 MB, initializes CEF lazily with a 1 FPS hidden throttle and partial `dirty_rects` uploads, disables Windows 11 EcoQoS throttling (`#12982`) on both `obs64.exe` and `obs-browser-page.exe`, registers `obs_graphics_thread` with MMCSS `"Playback"`, uses Windows 11 high-resolution waitable timers, mixes audio 8-wide in AVX2, and includes 33 unmerged upstream OBS fixes.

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
