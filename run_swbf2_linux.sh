#!/bin/sh
set -eu

fail() {
    printf '%s\n' "$1" >&2
    exit 1
}

# Runs the Windows build through umu/Wine, or a native Linux build when no
# Windows build is present. Either one asks for the Xbox disc files (image or
# extracted folder) on first launch, so they need not be in place beforehand.

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd -P)
game_exe=
if [ -n "${SWBF2_GAME_DIR:-}" ]; then
    game_dir=$(CDPATH= cd -- "$SWBF2_GAME_DIR" && pwd -P) || fail "SWBF2_GAME_DIR does not exist: $SWBF2_GAME_DIR"
    [ -f "$game_dir/swbf2_recomp.exe" ] && game_exe=$game_dir/swbf2_recomp.exe
    [ -z "$game_exe" ] && [ -x "$game_dir/swbf2_recomp" ] && native=$game_dir/swbf2_recomp
    [ -n "$game_exe" ] || [ -n "${native:-}" ] || fail "No swbf2_recomp.exe or swbf2_recomp in $game_dir."
else
    for dir in "$script_dir" "$script_dir/bf2_recomp/game_files"; do
        if [ -f "$dir/swbf2_recomp.exe" ]; then
            game_dir=$dir
            game_exe=$dir/swbf2_recomp.exe
            break
        fi
    done
fi

if [ -z "$game_exe" ]; then
    if [ -z "${native:-}" ]; then
        for candidate in \
            "$script_dir/swbf2_recomp" \
            "$script_dir/out/swbf2-linux-gl/swbf2_recomp" \
            "$script_dir/out/swbf2-linux/swbf2_recomp" \
            "$script_dir/out/build-linux-gl/swbf2_recomp" \
            "$script_dir/out/build-linux/swbf2_recomp"; do
            if [ -x "$candidate" ]; then
                native=$candidate
                break
            fi
        done
    fi
    [ -n "${native:-}" ] || fail 'No game build found. Build the native Linux target (docs/BUILD.md) or copy the x64 Windows build here.'

    # The documented development location for extracted disc files.
    if [ -z "${RECOMP_GAME_DIR:-}" ] && [ -f "$script_dir/bf2_recomp/game_files/default.xbe" ]; then
        RECOMP_GAME_DIR=$script_dir/bf2_recomp/game_files
        export RECOMP_GAME_DIR
    fi
    # Run beside the binary so its bf2_recomp.ini (and the saved disc link) is used.
    cd -- "$(dirname -- "$native")"
    exec "$native" "$@"
fi

runner=${SWBF2_LINUX_RUNNER:-auto}
if [ "$runner" = auto ]; then
    if command -v umu-run >/dev/null 2>&1; then
        runner=umu
    else
        runner=wine
    fi
fi

case "$runner" in
    umu) command_name=umu-run ;;
    wine) command_name=wine ;;
    *) fail 'SWBF2_LINUX_RUNNER must be auto, umu, or wine.' ;;
esac
command -v "$command_name" >/dev/null 2>&1 || fail "Could not find $command_name. Use Steam with Proton or install $command_name."

# Give each runner a separate default prefix and respect an explicit prefix.
if [ -z "${WINEPREFIX:-}" ]; then
    data_dir=${XDG_DATA_HOME:-$HOME/.local/share}
    WINEPREFIX=$data_dir/swbf2-recomp/$runner
fi
case "$WINEPREFIX" in
    /*) ;;
    *) fail 'WINEPREFIX must be an absolute path.' ;;
esac
mkdir -p -- "$(dirname -- "$WINEPREFIX")"
export WINEPREFIX

cd -- "$game_dir"
exec "$command_name" "$game_exe" "$@"
