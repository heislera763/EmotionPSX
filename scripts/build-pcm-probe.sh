#!/usr/bin/env bash
set -euo pipefail
scripts_dir=$(cd "$(dirname "$0")" && pwd)
root=$(dirname "$scripts_dir")
out=$(realpath -m "${PS2_EE_BUILD_DIR:-$root/build}/pcm-probe")
mkdir -p "$out/iop"
qr=0
if [[ -n ${QR_LIB:-} ]]; then qr=1; fi
header="#define BENCH_QR $qr"
if [[ ! -e "$out/report-config.h" || $(<"$out/report-config.h") != "$header" ]]; then
    printf '%s
' "$header" > "$out/report-config.h"
fi
make -C "$out/iop" -f "$root/iop/pcm/Makefile" ROOT_DIR="$root" IOP_SRC_DIR="$root/iop/pcm/" IOP_INC_DIR="$root/iop/pcm/"
make -C "$out" -f "$root/tests/ps2/pcm-probe.mk" ROOT_DIR="$root" VPATH="$root/tests/ps2:$root/src/ps2" PCM_IOP="$out/iop"
