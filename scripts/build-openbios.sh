#!/usr/bin/env bash
set -euo pipefail
if [[ $# != 2 ]]; then
    echo "Usage: $0 /path/to/nugget /path/to/output.bin" >&2
    exit 2
fi

revision=c51f16e6ca6eb074be9f6a47de9a797da94701d0
patch_dir=$(dirname "$(realpath "$0")")
src=$(mktemp -d)
trap 'rm -rf -- "$src"' EXIT
git -C "$1" archive "$revision" | tar -xf - -C "$src"
patch --batch --fuzz=0 -d "$src" -p1 < "$patch_dir/openbios-card-directory.patch"
make -C "$src/openbios" -j"${JOBS:-4}" OPENBIOS_SHELL=shell ASFLAGS="-Wa,-I$src" all
rom="$src/openbios/openbios.bin"
[[ $(wc -c < "$rom") == 524288 ]]
install -m 644 "$rom" "$2"
