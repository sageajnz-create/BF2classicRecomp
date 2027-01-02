#!/bin/sh
set -eu

if [ "$#" -ne 2 ]; then
    printf 'Usage: %s <Linux OpenGL runtime> <output.tar.gz>\n' "$0" >&2
    exit 2
fi

repo_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
runtime=$1
output=$2
stage=$(mktemp -d)
trap 'rm -rf -- "$stage"' EXIT
mkdir "$stage/licenses"
install -m 755 "$runtime" "$stage/swbf2_recomp"
tr -d '\r' <"$repo_dir/bf2_recomp.ini" | sed \
    -e 's/^fps_limit=0$/fps_limit=60/' \
    -e 's/^audio_buffer_count=[0-9][0-9]*$/audio_buffer_count=8/' \
    >"$stage/bf2_recomp.ini"
install -m 644 "$repo_dir/docs/LINUX_QUICKSTART.txt" "$stage/START-HERE.txt"
install -m 644 "$repo_dir/recomplauncher.json" "$stage/recomplauncher.json"
install -m 644 "$repo_dir/tools/xboxrecomp/LICENSE" "$stage/licenses/xboxrecomp-MIT.txt"
install -m 644 "$repo_dir/tools/xboxrecomp/NOTICE" "$stage/licenses/xboxrecomp-NOTICE.txt"
install -m 644 "$repo_dir/tools/xboxrecomp/LICENSES/LGPL-2.1.txt" "$stage/licenses/LGPL-2.1.txt"

(
    cd "$stage"
    sha256sum START-HERE.txt recomplauncher.json bf2_recomp.ini licenses/*.txt swbf2_recomp >SHA256SUMS
)
tar -czf "$output" -C "$stage" START-HERE.txt SHA256SUMS recomplauncher.json bf2_recomp.ini \
    licenses/LGPL-2.1.txt licenses/xboxrecomp-MIT.txt licenses/xboxrecomp-NOTICE.txt swbf2_recomp
