# Port status and handoff

This handoff covers the native Linux OpenGL, XNet/Direct IP, compiler, overlay, and launcher changes after `a7a3cda` (`Record preview validation and remaining release blockers`).

## Native Linux x64 OpenGL release candidate (`v0.1.0-preview.6`)

- **Portable archive:** `out/BF2classicRecomp-v0.1.0-preview.6-Linux-x64-OpenGL.tar.gz`
  - Archive SHA-256: `21f8f334d43be833cd8fbc40175344491e68080402e0249dea9321c309c0b5fa`
  - Unpacked staging directory: `out/preview6-native/stage/` (7 allowlisted files; verified via `sha256sum -c SHA256SUMS`)
  - Bundled `swbf2_recomp` binary (built inside clean `ubuntu:24.04` with `gcc 13.3.0`, `CMake 3.28.3`, `-O3 -DNDEBUG -std=gnu11 -fno-strict-aliasing -fwrapv`, `-DBF2_ENABLE_OPENGL=ON`):
    - SHA-256: `d90a4ba36a1853b0617e64ab4accb1077bb6a9c60a11a2a8c8143175664fa045`
    - `ldd` dynamic dependencies: `libSDL2-2.0.so.0`, `libm.so.6`, `libepoxy.so.0`, `libc.so.6` (`GLIBC_2.38` max symbol version; no OpenSSL runtime dependency on the compiled binary)
    - Ubuntu container tests (`logs/cachyos/preview6-native/ubuntu-24.04-build.log`): **5/5 CTest** (`check_cli_args`, `check_xnet_hle`, `check_overlay_config`, `check_overlay_draw`, `check_overlay_widgets`) and **14/14 Makefile test invocations** passed (`0` failures)
- **Extracted archive smoke check:** Untarred `out/BF2classicRecomp-v0.1.0-preview.6-Linux-x64-OpenGL.tar.gz` to a fresh directory, verified `sha256sum -c SHA256SUMS`, booted `-windowed` into Coruscant at 2× HD (`100.0 FPS`), and closed cleanly via `WM_DELETE_WINDOW` (`exit 0`).

## Verified CachyOS & Ubuntu 24.04 runtime matrix (`2026-11-29`)

1. **Compiler wraparound & UB fixes (`[NULL]` labels + Awards overlap resolved):**
   - Added `-fno-strict-aliasing -fwrapv` to both `bf2_recomp/CMakeLists.txt` and `bf2_recomp/Makefile`.
   - Verified on both CachyOS Clang (`out/build-cachyos-gl/swbf2_recomp`) and Ubuntu 24.04 GCC (`swbf2_recomp`):
     - Team Select displays `Rebels`, `Empire`, `Auto Assign` cleanly (no `[NULL]`).
     - Completed full clean-profile 2× HD Instant Action Coruscant Conquest match (`10%` reinforcements, `5` min timer) through combat, `DEFEAT`/`VICTORY`, and `Team Stats` / `Awards` (`60.0 FPS` capped). Award winner strings are cleanly right-aligned with zero overlap (`logs/cachyos/preview6-native/ubuntu-team-stats-awards.png`).
     - Saved `profiles.dat` (`1380` bytes) and confirmed reload on restart (`Pick a Profile` -> `Player 1`).
2. **Overlay, resolution latching, MKB input, SDL2 audio & software fallback:**
   - Fixed `bf2_recomp/src/gpu_world_gl.c` (`world_res_scale()`) to latch `RECOMP_RES_SCALE` at boot matching Windows D3D11 `gpu_world.c`. This fixed a live `2x -> 3x/4x` sub-quadrant clipping regression in the overlay and enables the `[RESTART]` indicator (`logs/cachyos/preview6-native/cachyos-overlay-3x-restart.png`). Verified 1×, 2×, and 4× at boot cleanly.
   - Fixed `bf2_recomp/src/overlay_menu.c` Network tab ports readout to report `Game UDP | Disc UDP | Beacon` accurately (`3658 + port_offset` for Beacon instead of `bound_disc_port` `1001`/`16001`).
   - Verified `F1`/`Home` overlay open, `Tab` tab switching across all 4 tabs, `Down`/`Right` navigation & live `16:9 -> 16:10` aspect change, MKB input suppression while overlay is open, `Space` (`A`) MKB menu selection, `Esc` overlay close, `RECOMP_GPU_WORLD=0` software fallback (clean boot + `WM_DELETE_WINDOW` exit `0`), and SDL2 `apu_sdl2` audio mixing via `SDL_AUDIODRIVER=disk` (`407,572 / 1,503,232` non-zero 16-bit PCM samples, peak `366`, no host audio device touched).
   - Note on automated startup scripts: on clean or saved boot, SWBF2 ignores controller `Start` until the initial splash/profile scan finishes (~27–28s from first `PAD` poll); `RECOMP_PAD_LIVE` `start:350` at `t=28.1s` dismissed `"Press START to begin."` on try 0. Note also `<exe_dir>/bf2_recomp.ini` takes precedence over CWD `bf2_recomp.ini` per `bf2_recomp/src/main.c`.
3. **Multiplayer — System Link LAN & Direct IP end-to-end:**
   - **Host (`PortOffset=0`, non-root Linux):** Unprivileged `<1024` UDP fallback deterministically bound `Game UDP: 16000 | Disc UDP: 16001 | Beacon: 3658`, hosted Coruscant Conquest, and exited cleanly (`0`).
   - **System Link client (`PortOffset=1000`, `2000/2001` & Beacon `4658`):** Discovered `PLAYER 1 | 1/32 | CORUSCANT | 5 bars | MODE: CONQUEST` (`logs/cachyos/preview6-native/cachyos-sl-browser.png`), joined, spawned, moved onto Coruscant (`LAN P:1`, `Peers: 1`, `TX: 587 pkts / RX: 314 pkts`), and exited cleanly (`0`).
   - **Direct IP implicit (`-connect 127.0.0.1`) & explicit (`-connect 127.0.0.1:16000`):** Both bypassed Xbox Live cleanly, resolved Host's unprivileged sockets via `xnet_hle.c` / `xnet_hle_guest.c` (`xnet_guest_sub_002292C0`) / `recomp_manual.c`, spawned into Coruscant (`Peers: 1`, `TX: 634 pkts / RX: 329–331 pkts`), and exited cleanly (`0`). Verified captures under `logs/cachyos/preview6-native/`.
4. **Wine compatibility check:**
   - Existing `bf2_recomp/build/Release/swbf2_recomp.exe` booted under `wine 11.23` (`-windowed`, `RECOMP_CMDLINE=cor1g_con`, `RECOMP_AUDIO_NO_OUTPUT=1`), reaching D3D11 3D Coruscant (`draw #938400`, BMP screenshots generated).

## Key source & build changes since `a7a3cda` (`git diff -w --stat`)

Run `git diff -w --stat` to review the 20 non-whitespace modified tracked files:
- **Compiler flags:** `bf2_recomp/CMakeLists.txt`, `bf2_recomp/Makefile` (added `-fno-strict-aliasing -fwrapv`).
- **XNet & Direct IP HLE:** `bf2_recomp/src/xnet_hle.c`, `bf2_recomp/src/xnet_hle.h`, `bf2_recomp/src/xnet_hle_guest.c`, `bf2_recomp/src/recomp_manual.c`, `bf2_recomp/src/recomp/gen/recomp_0029.c`, `bf2_recomp/tests/check_xnet_hle.c` (added `xnet_guest_sub_002292C0`, Direct IP hooks, non-root `<1024` UDP `+15000` offset, explicit `:port` handling, tests 6–8).
- **Linux OpenGL & Overlay:** `bf2_recomp/src/gpu_world_gl.c` (SSBO `glBindBufferBase` in `update_ssbo_ring`, latched `world_res_scale()`, `world.bound_vp`/`sc` handling), `bf2_recomp/src/overlay_menu.c` (`Game UDP | Disc UDP | Beacon` label fix), `bf2_recomp/src/main.c`, `tools/xboxrecomp/src/input/xinput_device.c`, `tools/xboxrecomp/src/kernel/xbox_memory_layout.c`, `tools/xboxrecomp/src/video/fb_present_sdl.c`.
- **Launcher & Docs:** `launcher/src/components/PlayTab.ts`, `launcher/src/components/SettingsTab.ts`, `README.md`, `docs/BUILD.md`, `docs/RELEASE.md`, `HANDOFF.md`.
- **Line-ending note:** Windows NTFS checkout left CRLF in unmodified tracked files while `HEAD` stores LF; use `git diff -w --stat` and ensure `core.autocrlf=true` on Windows before staging/committing so spurious CRLF diffs on generated `recomp_*.c` files are not committed.

## Workspace tidying completed

- Purged ~75 GB of disposable sparse `Partition*.img`, `.bmp`, and duplicate `.exe` copies from `logs/lan-preview5/`, `logs/directip-verify/`, `logs/lan-verify/`, `logs/map-diag/`, removed stale `out/` scratch directories and superseded preview.1–5 installers/archives, cleaned `bf2_recomp/game_files/xbox_kernel.log`, and removed temporary `/tmp/bf2-*` run directories.
- Kept concise `logs/cachyos/preview6-native/` evidence, `out/BF2classicRecomp-v0.1.0-preview.6-Linux-x64-OpenGL.tar.gz`, `out/preview6-native/stage/`, `out/build-cachyos-gl/`, `out/swbf2-hub/`, and `out/windows-release/{tools,build,BF2classicRecomp-v0.1.0-preview.5-Windows-x64.zip}`.

## Source review and Windows rebuild

- The review aligned launcher mouse slider values with the stored settings and guarded guest memory teardown against an NV2A worker shutdown timeout.
- Windows MSVC Release and the WSL OpenGL Release build each passed 5/5 CTest checks. The Linux Makefile ran 14 test invocations successfully. The launcher production build, four Windows setup unit tests, and Markdown link check passed.
- Windows live overlay smoke on the secondary 1080p monitor verified the 60 FPS cap, overlay input suppression, setting persistence, and clean restart.
- Windows Direct IP smoke on the secondary monitor confirmed that `-connect 127.0.0.1` reached guest launch data and sent a 9-byte datagram from UDP port 2000 to the loopback receiver on port 1000. The process exited cleanly. A Windows join against a running game host still needs verification.
- Rebuilt and verified the 12-entry Windows package at `out/windows-release/BF2classicRecomp-v0.1.0-preview.6-Windows-x64.zip`. Its SHA-256 is `28372c5c5d080913090762c6f9ab47b887139671b42167a1eff7d86c21cbfe6c`.

## Remaining release checks

1. Rebuild the Ubuntu 24.04 Linux archive from the final source before publishing. The archive described above predates the NV2A teardown guard.
2. Hardware QA:
   - Cross-machine System Link / Direct IP across two separate physical PCs on a LAN.
   - Live speaker audio check on Windows & Linux target hardware (automated Linux tests avoided touching host audio per workspace rules and used `SDL_AUDIODRIVER=disk` + `RECOMP_AUDIO_NO_OUTPUT=1`).
   - Physical controller input and Bazzite/SteamOS handheld acceptance.
3. Publish the matching release archives and `SHA256SUMS` to GitHub Releases after release validation. Catalog installation remains pending. See [release documentation](docs/RELEASE.md).

See [docs/BUILD.md](docs/BUILD.md), [docs/CONTROLS.md](docs/CONTROLS.md), [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md), [docs/RELEASE.md](docs/RELEASE.md), and [docs/history/port-log.md](docs/history/port-log.md).
