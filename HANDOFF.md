# Port status and handoff

This handoff covers the native Linux x64 OpenGL preview (`v0.1.0-preview.7`), the post-preview.7 troop selector depth fix (`fba6536`), the recovered and live-verified BF2 buffered ADPCM audio fix (`121f044`), workspace cleanup, and remaining release work.

## Current state (`main` and `codex/linux-preview-7`, post-`121f044`)

### 1. BF2 buffered ADPCM memory-mapping fix (`121f044`, live-verified)

- **Root cause & recovery:** Buffered, non-stream ADPCM effect reads used the generic APU physical-memory resolver. Where BF2's XBE image overlaps contiguous GPU allocations, that resolver selected the contiguous window, decoding texture-like bytes as audio and causing battle screeching while some menu effects decoded as silence. The original local commit `715eb9a` fixed this and received user confirmation, but was not present on the release branch; its exact five-file patch was recovered from the prior Codex session and committed as `121f044`.
  - [`bf2_recomp/src/main.c`](bf2_recomp/src/main.c) defaults `RECOMP_APU_ADPCM_IMAGE_RAM=1`. [`apu_core.c`](tools/xboxrecomp/src/apu/apu_core.c) adds the BF2-specific buffered-ADPCM resolver, [`apu_shim.h`](tools/xboxrecomp/src/apu/apu_shim.h) declares it, and [`apu_vp.c`](tools/xboxrecomp/src/apu/apu_vp.c) uses it only for buffered ADPCM sample words; stream and ordinary APU mappings are unchanged.
  - [`tools/xboxrecomp/tests/apu_phys/test_main.c`](tools/xboxrecomp/tests/apu_phys/test_main.c) covers an XBE image address with a simultaneous live contiguous-window allocation, default behavior, and addresses outside the image.
- **Linux Ubuntu 24.04 build & tests:** Rebuilt `out/build-linux-gl/swbf2_recomp` inside `localhost/bf2-ubuntu-build:24.04`; main **5/5 CTest** passed and the dedicated **1/1 `apu_phys` CTest** passed. Runtime SHA-256: `27126a928132b82e45d815de08333e9ec53d4b88323d6cb3570023363560bb67`.
- **Live game verification:** User confirmed the screeching was fixed in the rebuilt runtime with the ADPCM fix, troop selector fix, eight 512-sample SDL buffers, and 60 FPS pacing. The 70-second session exited normally with no SDL underruns (`logs/live-monitor/run-20261130-154120-audio-dma-troopfix/`). Earlier measurements for the recovered fix reduced full-scale battle-voice samples from approximately **18% to 0.01%** and restored missing menu sounds.
- **Windows status:** The APU changes are shared with Windows but have not yet been compiled or tested with MSVC/XAudio2 from this Linux host.

### 2. Troop selector depth-write fix (`fba6536`, post-`v0.1.0-preview.7`)

- **Root cause & fix:** NV2A/D3D8 `ZWRITEENABLE` has no effect when `ZENABLE` (`depth_test_enable`) is disabled. Post-process passes (such as bloom composite) leave `depth_write=1` with `depth_test_enable=0`, which previously overwrote the scene Z buffer at `z=0` and occluded subsequent 3D character draws in the troop selector.
  - Updated D3D11 ([`bf2_recomp/src/gpu_world.c`](bf2_recomp/src/gpu_world.c)), OpenGL ([`bf2_recomp/src/gpu_world_gl.c`](bf2_recomp/src/gpu_world_gl.c)), and the software rasterizer / NV2A executor ([`tools/xboxrecomp/src/kernel/nv2a_pb_exec.c`](tools/xboxrecomp/src/kernel/nv2a_pb_exec.c)) so `depth_write` / `depth_mask` is ignored and `depth->dirty` / depth allocation is not triggered solely by `depth_write` when `depth_test_enable` is 0.
  - Added regression coverage in [`bf2_recomp/tests/gpu_world/check.c`](bf2_recomp/tests/gpu_world/check.c) (fixed-function and vertex-program paths) and [`tools/xboxrecomp/tests/nv2a_raster_batch/nv2a_raster_batch_test.c`](tools/xboxrecomp/tests/nv2a_raster_batch/nv2a_raster_batch_test.c) (`nv2a-depth-write-mask` in [`CMakeLists.txt`](tools/xboxrecomp/tests/nv2a_raster_batch/CMakeLists.txt)).
- **Linux Ubuntu 24.04 build & tests (verified on `fba6536`):**
  - Built inside `localhost/bf2-ubuntu-build:24.04` (`gcc 13.3.0`, `CMake 3.28.3`, `-O3 -DNDEBUG -std=gnu11 -fno-strict-aliasing -fwrapv`, `-DBF2_ENABLE_OPENGL=ON`):
    - `out/build-linux-gl/swbf2_recomp` SHA-256: `be8dd33d22ed9c5cc6fdd19c387122b37f8e46202078c92334a03c0b902793d2` (bit-identical to `out/preview7-troopfix/live/swbf2_recomp` and the runtime inside `out/preview7-troopfix/BF2classicRecomp-troopfix-Linux-x64-OpenGL.tar.gz`, archive SHA-256 `ba68faf378c8e944a7f9c86c0cd6c6dfcf6f798ab216e713f380`).
    - `out/build-linux-gl`: **5/5 CTest** passed (`check_cli_args`, `check_xnet_hle`, `check_overlay_config`, `check_overlay_draw`, `check_overlay_widgets`).
    - `out/build-nv2a-raster-test`: **3/3 CTest** passed (`nv2a-raster-batch`, `nv2a-clear-channels`, `nv2a-depth-write-mask`).
    - `out/build-nv2a-ffp-test`: **3/3 CTest** passed (`nv2a-ffp-backend`, `nv2a-present-sync`, `nv2a-ffp-backend-strip-winding`).
    - `out/build-gpu-world-test/world-component` on host Bazzite RX 6650 XT (OpenGL 4.6 radeonsi): passed all **4 modes** (`snapshot`, `RECOMP_VISIBILITY_UAV=1`, `RECOMP_RES_SCALE=2`, `RECOMP_VSH_JIT=0 RECOMP_PS_JIT=0`), including `depth_write without depth_test` and `indexed vertex program`.
  - **Live game verification:** User verified the troop selector fix interactively in `out/preview7-troopfix/live/swbf2_recomp`.
- **Windows status:** `bf2_recomp/src/gpu_world.c` was updated for D3D11 parity and code-reviewed, but has **not** yet been compiled or tested on Windows MSVC (`fxc.exe` / D3D11) from this Linux host.

### 3. Native Linux x64 OpenGL preview (`v0.1.0-preview.7`, commit `08bd5f0`)

- Added `audio_buffer_count` (`RECOMP_AUDIO_BUF_COUNT`) in [`bf2_recomp.ini`](bf2_recomp.ini) and [`bf2_recomp/src/main.c`](bf2_recomp/src/main.c), gated high-frequency `draw_primitive` stderr logging behind `RECOMP_PB_EXEC_VERBOSE`, and added [`tools/build_linux_release.sh`](tools/build_linux_release.sh) + [`docs/LINUX_QUICKSTART.txt`](docs/LINUX_QUICKSTART.txt) (packaging `fps_limit=60`, `audio_buffer_count=8`, `SHA256SUMS`, and license notices).
- Tag `v0.1.0-preview.7` and the published GitHub pre-release point to `08bd5f0` (local copy at `out/preview7-native/BF2classicRecomp-v0.1.0-preview.7-Linux-x64-OpenGL.tar.gz`, SHA-256 `264aeb57f758238431bb205c82d7e5ec183fb55176fbf899bf7f139e21e09adb`), which predates both `fba6536` and `121f044`.

### 4. Earlier Preview 6 baseline (`main`, commit `820d97f` / tag `v0.1.0-preview.6`)

- `-fno-strict-aliasing -fwrapv` resolved `[NULL]` team labels and Awards screen text overlap; full 2x HD Coruscant Conquest match, profile reload, 1x-4x OpenGL, `F1`/`Home` overlay (`[RESTART]` latch, MKB suppression), `RECOMP_GPU_WORLD=0` software fallback, System Link LAN, and Direct IP (`-connect 127.0.0.1` implicit and `:16000` explicit) were validated on CachyOS / Ubuntu 24.04 (evidence retained in `logs/cachyos/preview6-native/`).
- Windows x64 package `out/windows-release/BF2classicRecomp-v0.1.0-preview.6-Windows-x64.zip` (SHA-256 `28372c5c5d080913090762c6f9ab47b887139671b42167a1eff7d86c21cbfe6c`) was built from `baa2ca8` and passed 5/5 CTest, live overlay smoke (`logs/overlay-smoke/run-klhejvq2/`), and Direct IP loopback packet send (Windows join against a running host and Windows builds of `fba6536` and `121f044` remain pending).

## Environment & workflow notes for the next agent

- **Podman / Ubuntu 24.04 builds on Bazzite:** The workspace lives on an NTFS mount, so rootless Podman requires `--security-opt label=disable`:
  ```sh
  podman run --rm --security-opt label=disable -v "$PWD:/src" -w /src localhost/bf2-ubuntu-build:24.04 \
    bash -lc 'cmake --build out/build-linux-gl && ctest --test-dir out/build-linux-gl --output-on-failure'
  ```
  Running `out/build-gpu-world-test/world-component` directly on the Bazzite host needs `XDG_RUNTIME_DIR=/run/user/1000`.
- **Line-ending note:** Windows NTFS checkout left CRLF in ~764 unmodified tracked files while `HEAD` stores LF. Always check real diffs with `git diff -w --stat`, ensure any edited files are LF (or `core.autocrlf=true` on Windows), and stage only explicit paths so spurious CRLF diffs on generated `recomp_*.c` files are never committed.
- **Workspace state after cleanup:** Purged ~14 GB of disposable `Partition*.img` files from `out/preview7-troopfix/live/saves/`, `logs/linux-compat/wsl/ext4.vhdx`, stale `logs/` captures (`map-diag`, `lan-verify`, `directip-verify`, `lan-preview5`, `audio-verify`, `linux-gl-resume`, `windows-release`, `workspace`, and non-cited `overlay-smoke` runs), and superseded Preview 5/6 `out/` builds/archives. Retained `local/disc/`, `bf2_recomp/game_files/`, `bf2_recomp/build/`, `out/build-{linux-gl,gpu-world-test,nv2a-raster-test,nv2a-ffp-test}/`, `out/preview7-native/`, `out/preview7-troopfix/`, `out/swbf2-hub/`, `out/windows-release/`, `logs/cachyos/`, `logs/linux-compat/`, and `logs/overlay-smoke/run-klhejvq2/`.

## Next steps & remaining release checks

1. **Windows MSVC build & verification (`fba6536` + `121f044`):** Rebuild `bf2_recomp/build` (`Release`), run Windows CTest (`5/5`), `bf2_recomp/tests/gpu_world` (D3D11), `nv2a_raster_batch` (`--depth-write-mask`), and `apu_phys`, verify D3D11 depth behavior and XAudio2 playback, then repackage the Windows ZIP with `tools/build_windows_release.py`.
2. **GitHub Release alignment:** `main` and `codex/linux-preview-7` now include the troop selector and recovered ADPCM fixes. Publish a matching Linux + Windows pre-release (e.g. `v0.1.0-preview.8`) after Windows verification; tagged `v0.1.0-preview.7` predates both fixes and its current assets must not be presented as containing them.
3. **Hardware QA & catalog:**
   - Cross-machine System Link / Direct IP across two separate physical PCs on a LAN.
   - Live speaker audio check on Windows target hardware. Linux Bazzite/PipeWire playback of the recovered ADPCM fix is user-verified; longer gameplay acceptance remains useful.
   - Physical controller input and Bazzite/SteamOS handheld acceptance.
   - RecompLauncher catalog submission and end-to-end install verification. See [release documentation](docs/RELEASE.md).

See [docs/BUILD.md](docs/BUILD.md), [docs/CONTROLS.md](docs/CONTROLS.md), [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md), [docs/RELEASE.md](docs/RELEASE.md), and [docs/history/port-log.md](docs/history/port-log.md).
