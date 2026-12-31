# Build and run

Run these commands from the repository root unless a step gives another
directory. The checked-in C sources build without your disc files. The game
needs those files when it starts.

## Game files

If no disc files are found, the game asks for them on first launch. Pick a
disc image (`.iso` / `.xiso`), which is unpacked once into `game_files/`
beside the executable, or link a folder that already holds the extracted disc.
The choice is saved under `[Game]` in `bf2_recomp.ini` (`game_dir`, plus
`game_iso` for an image). Start with `-setup` to choose again, or skip the
dialog with `-game_dir <folder>` or `-iso <image>`. On Linux the file picker
uses `zenity` or `kdialog`, and falls back to a terminal prompt.

To extract by hand instead, put the disc in `bf2_recomp/game_files/`. Use the
included XISO tool with Python 3 if you have a disc image.

```sh
python -m tools.xboxrecomp.tools.xiso unpack "local/disc/StarWarsBattlefrontII.iso" -o bf2_recomp/game_files
```

Use your actual image path. The extracted directory must contain
`default.xbe`, `Data/`, and `media/` at the same level. Keep the full
extraction so the runtime can find the other files it needs. Use a writable
game directory for configuration and saves.

## Windows

Use a Visual Studio C++ toolchain, CMake 3.20 or newer, and a Windows SDK
with `fxc.exe`. The build embeds the fixed D3D11 shaders. If CMake cannot
locate FXC, pass `-DBF2_FXC=C:/path/to/fxc.exe` when configuring.
[Microsoft FXC documentation](https://learn.microsoft.com/en-us/windows/win32/direct3dtools/fxc)

```powershell
cmake -S bf2_recomp -B bf2_recomp/build -A x64
cmake --build bf2_recomp/build --config Release --parallel
.\run_swbf2.bat
```

The Windows build disables optimization for three oversized generated source
files to keep MSVC build times manageable.

The launcher runs the Release executable with `bf2_recomp/game_files/` as
the working directory. With `BF2_COPY_TO_GAME_FILES=ON`, the build also copies
the executable there and seeds an INI on first use. Edit the game directory's
`bf2_recomp.ini` for local settings. The repository-root INI is the default
template. Press F1 or Home for [in-game settings](CONTROLS.md#in-game-settings-overlay).

## Native Linux preview

Build on x86-64 Linux with a C compiler, CMake 3.20 or newer, and the SDL2
and OpenSSL development packages.

```sh
cmake -S bf2_recomp -B out/build-linux -DCMAKE_BUILD_TYPE=Release
cmake --build out/build-linux --parallel 4
ctest --test-dir out/build-linux --output-on-failure
cmake --install out/build-linux --prefix "$PWD/out/swbf2-linux"
```

Use a fresh staging directory for each version. Copy your extracted disc
files into `out/swbf2-linux/` beside the executable. Put an existing
`saves/` directory there if you want to reuse that installation's saves.

```sh
cd out/swbf2-linux
./swbf2_recomp -windowed
```

A prebuilt preview made on Ubuntu 24.04 requires SDL2 and glibc 2.38 or
newer. It uses SDL2 for display, audio, and input, and the CPU for rendering.
On Bazzite, use `swbf2_recomp` as the Steam shortcut target, set **Start In**
to its directory, and leave the compatibility override off.

### Native OpenGL preview

Install the libepoxy development package and use a driver with OpenGL 4.3
Core support. Enable the hardware renderer in a separate build directory.

```sh
cmake -S bf2_recomp -B out/build-linux-gl -DCMAKE_BUILD_TYPE=Release -DBF2_ENABLE_OPENGL=ON
cmake --build out/build-linux-gl --parallel 4
ctest --test-dir out/build-linux-gl --output-on-failure
cmake --install out/build-linux-gl --prefix "$PWD/out/swbf2-linux-gl"
```

Launch from the staged directory with your extracted disc files. F1 or Home
opens the in-game settings overlay. Set `RECOMP_GPU_WORLD=0` before launch to
use the SDL software presenter with the same build. On Ubuntu 24.04, install
`cmake build-essential pkg-config libsdl2-dev libepoxy-dev libssl-dev` before
configuring, and verify the standalone Makefile tests with `make -C bf2_recomp BUILD_DIR=../out/build-cachyos-gl test`.

For multiplayer on non-root Linux, default `net_port_base=0` automatically
falls back from `<1024` UDP sockets to Game UDP `16000` / Disc UDP `16001` with
the System Link beacon on `3658`. Set `net_port_base=1000` (in a second
instance's `bf2_recomp.ini` or `RECOMP_NET_PORT_BASE=1000`) when running two
instances on one machine, or pass `-connect <ip>` / `-connect <ip>:<port>`
(optionally `-name Callsign`) for Direct IP joins. The standalone renderer
tests require a display session and an OpenGL context. On a headless Linux
machine with Mesa, run them with `xvfb-run`.

```sh
cmake -S bf2_recomp/tests/gpu_world -B out/tests/gpu-world-gl -DCMAKE_BUILD_TYPE=Release
cmake --build out/tests/gpu-world-gl --parallel 4
ctest --test-dir out/tests/gpu-world-gl --output-on-failure
```

## Proton or Wine

Build the Windows Release target and install it to a fresh staging directory.
The package includes the executable, default INI, and Wine helper.

```powershell
cmake --install bf2_recomp/build --config Release --prefix ./out/swbf2-runtime
```

Copy the staging directory to Linux, then put the extracted disc files
beside `swbf2_recomp.exe`. To run on Bazzite, add that executable as a
non-Steam game in Desktop Mode. Set **Start In** to the directory containing
the executable and `default.xbe`. Under **Compatibility**, force an
installed Proton version. [Bazzite game launcher documentation](https://docs.bazzite.gg/Gaming/Game_Launchers/)

To launch from a terminal with 64-bit Wine or umu installed, run the helper
from the staging directory.

```sh
sh ./run_swbf2_linux.sh -windowed
```

The helper prefers `umu-run` when available. Set `SWBF2_LINUX_RUNNER` to
`wine` or `umu` to choose explicitly. It creates a prefix per runner under
`${XDG_DATA_HOME:-$HOME/.local/share}/swbf2-recomp` unless you set an
absolute `WINEPREFIX`. Set `SWBF2_GAME_DIR` to use another game directory.
[umu runner options](https://github.com/Open-Wine-Components/umu-launcher/blob/main/docs/umu.1.scd)

See [troubleshooting](TROUBLESHOOTING.md) for WebView2, startup crashes, and freezes.
