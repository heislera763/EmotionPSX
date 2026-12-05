#!/usr/bin/env bash
set -euo pipefail

script_dir=$(dirname "$(realpath "$0")")
root=$(dirname "$script_dir")

version="${1:-${EMOTION_VERSION:-}}"
if [[ -z "$version" ]]; then
    version=$(git -C "$root" describe --tags --exact-match 2>/dev/null || true)
fi
if [[ -z "$version" && -f "$root/VERSION" ]]; then
    version="v$(tr -d '[:space:]' < "$root/VERSION")"
fi
if [[ -z "$version" ]]; then
    version="dev"
fi
if [[ "$version" != v* && "$version" != "dev" ]]; then
    version="v$version"
fi

out_dir=$(realpath -m "${2:-$root/dist/$version}")
build_tmp=$(mktemp -d)
trap 'rm -rf -- "$build_tmp"' EXIT

echo "=== EmotionPSX Release Build ($version) ==="
if [[ "${SKIP_CHECKS:-0}" != "1" ]]; then "$script_dir/build.sh" --check; fi

mkdir -p "$out_dir"
elf_name="EMOTIONPSX-${version}.ELF"
zip_name="APP_EMOTIONPSX-${version}.zip"

EMOTION_VERSION="$version" \
PS2_EE_BUILD_DIR="$build_tmp" \
PS2_EE_HDD_FS=exfat \
PS2_EE_OUTPUT=480p \
PS2_EE_ASYNC_READAHEAD=1 \
PS2_EE_FPS_HUD=0 \
QR_LIB="" \
    "$script_dir/build.sh" --library

install -m 755 "$build_tmp/library/RUNNER.ELF" "$out_dir/$elf_name"

cat > "$out_dir/title.cfg" <<CFG
title=EmotionPSX
boot=${elf_name}
CFG

stage_dir="$build_tmp/stage/APP_EMOTIONPSX"
mkdir -p "$stage_dir"
cp "$out_dir/$elf_name" "$stage_dir/$elf_name"
cp "$out_dir/title.cfg" "$stage_dir/title.cfg"

rm -f "$out_dir/$zip_name"
if command -v zip >/dev/null 2>&1; then
    (cd "$build_tmp/stage" && zip -q -r "$out_dir/$zip_name" APP_EMOTIONPSX)
elif command -v python3 >/dev/null 2>&1; then
    python3 - "$build_tmp/stage" "$out_dir/$zip_name" <<'PY'
import os, sys, zipfile
src, dst = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(dst, "w", compression=zipfile.ZIP_DEFLATED) as zf:
    for root_dir, _, files in os.walk(src):
        for fn in sorted(files):
            full = os.path.join(root_dir, fn)
            zf.write(full, os.path.relpath(full, src))
PY
fi

(
    cd "$out_dir"
    if [[ -f "$zip_name" ]]; then
        sha256sum "$elf_name" "$zip_name" title.cfg > SHA256SUMS.txt
    else
        sha256sum "$elf_name" title.cfg > SHA256SUMS.txt
    fi
)

echo "=== Release artifacts ready in $out_dir ==="
cat "$out_dir/SHA256SUMS.txt"
