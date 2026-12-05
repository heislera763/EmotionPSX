#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "$0")"
out="$1/vmc-fatfs"
: "${PS2SDKSRC:?Set PS2SDKSRC to the PS2SDK sources to build exFAT virtual card support}"
sdk=$(realpath "$PS2SDKSRC")
fatfs=${FATFS_SRC:-$sdk/common/external_deps/fatfs}
if [[ ! -f "$fatfs/source/ff.c" ]]; then
    echo "Set FATFS_SRC to the PS2SDK FatFs source tree (iop-r0.16)." >&2
    exit 2
fi
src="$sdk/iop/fs/bdmfs_fatfs"
mkdir -p "$out/src"
for file in "$src"/src/*; do
    [[ ${file##*/} == fs_driver.c ]] || ln -sfn "$file" "$out/src/"
done
patched=$(mktemp)
trap 'rm -f -- "$patched"' EXIT
patch --silent --output="$patched" "$src/src/fs_driver.c" "$PWD/ps2sdk-fatfs-open.patch"
if ! cmp -s "$patched" "$out/src/fs_driver.c"; then cp "$patched" "$out/src/fs_driver.c"; fi
link=()
if [[ -n ${EMOTION_HDD_MODULES:-} ]]; then
    link+=("IOP_LIBS=$EMOTION_EE_RUNTIME/iop-builtins.a")
    export IOP_LDFLAGS="-Wl,-Map,$out/vmc-fatfs.map"
fi
make "${link[@]}" -C "$out" -f "$src/Makefile" PS2SDKSRC="$sdk" FATFS="$(realpath "$fatfs")" IOP_BIN=vmc-fatfs.irx
