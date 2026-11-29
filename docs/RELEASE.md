# RecompLauncher release readiness

## Current evidence

| Target | Evidence | Release status |
| --- | --- | --- |
| Windows x64 | Local `v0.1.0-preview.6` was rebuilt with the Direct IP, Network overlay, and NV2A shutdown changes. Windows Release passed 5/5 CTest checks, and the 12-entry package passed its integrity check. | Cross-machine physical LAN, live speaker check, physical controller, and catalog install remain pending. |
| Native Linux x64 | Portable Ubuntu 24.04 OpenGL `v0.1.0-preview.6` tarball (`out/BF2classicRecomp-v0.1.0-preview.6-Linux-x64-OpenGL.tar.gz`) was rebuilt from `baa2ca8`. It passed 5/5 CTest and 14/14 Makefile checks, archive checksums, and a fresh-extraction Coruscant smoke test. It requires glibc 2.38+, SDL2, and libepoxy. The earlier candidate was verified on CachyOS (RX 6650 XT): clean-profile 2× Coruscant match through Defeat, crisp right-aligned Awards/Team Stats and team labels (`-fno-strict-aliasing -fwrapv`), profile reload, 1×–4× OpenGL, `RECOMP_GPU_WORLD=0` software fallback, SDL2 disk audio PCM, `F1`/`Home` overlay (`[RESTART]` resolution latch + MKB suppression), MKB input, clean `WM_DELETE_WINDOW` exit (`0`), System Link LAN, and Direct IP (`-connect 127.0.0.1` implicit & `:16000` explicit). | Release candidate ready on Linux x64 OpenGL. Cross-machine physical LAN, live speaker listening, physical controller, and Bazzite hardware acceptance remain pending. |
| Proton and Wine | Preview.5 Windows runtime reached Coruscant combat through Proton CachyOS 11.0 SLR and DXVK (43.9 FPS at 1× / 43.3 FPS at 2×) and booted cleanly to 3D Coruscant (`draw #938400`) under Wine 11.23 with `RECOMP_AUDIO_NO_OUTPUT=1`. | Secondary compatibility path; Bazzite and full-match acceptance are pending. |

The CachyOS readings are from the renderer HUD during a scripted Coruscant combat sequence. The [port handoff](../HANDOFF.md) records frame times, window sizes, and run settings. See the [port history](history/port-log.md) for earlier results.

The Windows desktop hub was checked in Edge and in its native WebView2 window. The native hub launched an isolated test executable, received its exit event, captured more than 4 MiB of process output, and displayed the expected 40-line log tail. The live runtime smoke verified F1 and Home, Enter suppression while the overlay was open, and settings persistence across restart. The local runtime evidence is under `logs/overlay-smoke/run-klhejvq2/`.

## Native Linux packaging

Build on Ubuntu 24.04 (x86-64) for the glibc 2.38 compatibility floor.
Configure a CMake Release build with `-DBF2_ENABLE_OPENGL=ON`, build it, and
run CTest. To stage the runtime, package defaults, quickstart and notices, run
`sh tools/build_linux_release.sh <path-to-swbf2_recomp> <output.tar.gz>`.
Extract the archive into a fresh directory and use `sha256sum -c SHA256SUMS`
to verify its contents before testing it with local disc files.

## Windows setup and packaging

The [player quickstart](WINDOWS_QUICKSTART.md) ships in the ZIP. The setup executable has its own Python and Tk runtime. It verifies the known Xbox executable, imports the player's ISO or extracted disc folder, and opens the game. Subsequent launches reuse the imported files. Keep the live INI, disc files, and saves in the same directory when updating.

Build from the repository root on Windows with 64-bit Python 3.14 and Tkinter. Set `$vcRuntime` to the x64 `vcruntime140.dll` in your Visual Studio REDIST directory. [Microsoft app-local deployment guidance](https://learn.microsoft.com/en-us/cpp/windows/redistributing-visual-cpp-files)

```powershell
python -m venv out/windows-release/tools
& out/windows-release/tools/Scripts/python.exe -m pip install -r tools/windows_requirements.txt
& out/windows-release/tools/Scripts/python.exe tools/build_windows_release.py `
  --runtime bf2_recomp/build/Release/swbf2_recomp.exe `
  --vc-runtime $vcRuntime --version v0.1.0-preview.6
```

The builder accepts an existing Windows x64 game executable and creates an allowlisted ZIP in `out/windows-release/`. The ZIP contains the setup application, game runtime, a Visual C++ DLL, a configuration template, quickstart, manifest, and notices. The existing CMake install remains available for development and Wine packaging.

The [launcher manifest](../recomplauncher.json) points to the same graphical setup application and declares the save locations. The schema check passed. RecompLauncher Easy Setup and an install from the catalog still need testing through the actual launcher.

## Catalog submission

RecompLauncher installs packages from GitHub Releases. A catalog submission uses the developer account associated with the GitHub repository and goes through RecompLauncher review. Confirm the published catalog entry by opening its game page and installing the listed asset. [Developer guide](https://github.com/elripalda/RecompLauncher/blob/main/docs/DEVELOPERS.md) · [PC submission form](https://recomplauncher.com/submit?platform=pc)
