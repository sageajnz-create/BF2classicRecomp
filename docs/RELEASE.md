# RecompLauncher release readiness

## Current evidence

| Target | Evidence | Release status |
| --- | --- | --- |
| Windows x64 | Local `v0.1.0-preview.4` adds the post-`preview.3` stereo audio fixes and restores render timing. The live overlay showed 59.4 FPS across a five-second window at the 60 FPS setting. All four tabs rendered and the test persisted input, volume, mute, and port offset. | Local release candidate. System Link joining, player listening, physical controller acceptance, and catalog installation are pending. |
| Native Linux x64 | The OpenGL fix restored visible output under Mesa in WSL. The native overlay rendered all four tabs and saved the tested settings. Coruscant combat, movement and firing worked on the RX 6650 XT through WSL's D3D12-backed OpenGL. Renderer component tests passed on both llvmpipe and the GPU-backed driver. | Experimental OpenGL build. Native hardware visual and performance acceptance is pending. |
| Proton and Wine | An older Wine/DXVK smoke test reached offline combat. The newer CachyOS log records flips during startup. | A complete hardware playthrough on the target configuration is pending. |

The historical CachyOS flip counters measure presentation activity. Use frame timings from a real match to assess gameplay performance. See the [port handoff](../HANDOFF.md) and [port history](history/port-log.md) for earlier results.

The Windows desktop hub was checked in Edge and in its native WebView2 window. The native hub launched an isolated test executable, received its exit event, captured more than 4 MiB of process output, and displayed the expected 40-line log tail. The live runtime smoke verified F1 and Home, Enter suppression while the overlay was open, and settings persistence across restart. The local runtime evidence is under `logs/overlay-smoke/run-klhejvq2/`.

## Windows setup and packaging

The [player quickstart](WINDOWS_QUICKSTART.md) ships in the ZIP. The setup executable has its own Python and Tk runtime. It verifies the known Xbox executable, imports the player's ISO or extracted disc folder, and opens the game. Subsequent launches reuse the imported files. Keep the live INI, disc files, and saves in the same directory when updating.

Build from the repository root on Windows with 64-bit Python 3.14 and Tkinter. Set `$vcRuntime` to the x64 `vcruntime140.dll` in your Visual Studio REDIST directory. [Microsoft app-local deployment guidance](https://learn.microsoft.com/en-us/cpp/windows/redistributing-visual-cpp-files)

```powershell
python -m venv out/windows-release/tools
& out/windows-release/tools/Scripts/python.exe -m pip install -r tools/windows_requirements.txt
& out/windows-release/tools/Scripts/python.exe tools/build_windows_release.py `
  --runtime bf2_recomp/build/Release/swbf2_recomp.exe `
  --vc-runtime $vcRuntime --version v0.1.0-preview.4
```

The builder accepts an existing Windows x64 game executable and creates an allowlisted ZIP in `out/windows-release/`. The ZIP contains the setup application, game runtime, a Visual C++ DLL, a configuration template, quickstart, manifest, and notices. The existing CMake install remains available for development and Wine packaging.

The [launcher manifest](../recomplauncher.json) points to the same graphical setup application and declares the save locations. The schema check passed. RecompLauncher Easy Setup and an install from the catalog still need testing through the actual launcher.

## Catalog submission

RecompLauncher installs packages from GitHub Releases. A catalog submission uses the developer account associated with the GitHub repository and goes through RecompLauncher review. Confirm the published catalog entry by opening its game page and installing the listed asset. [Developer guide](https://github.com/elripalda/RecompLauncher/blob/main/docs/DEVELOPERS.md) · [PC submission form](https://recomplauncher.com/submit?platform=pc)
