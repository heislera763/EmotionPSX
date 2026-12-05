#!/usr/bin/env bash
# Build the selected HDD filesystem driver with the IOP compiler-rt builtins.
set -euo pipefail
out=$1
sdk_repo=$2
fatfs_repo=$3
sdk_rev=37a871c4b1def9489bea6bc16439095fa9edd355
fatfs_rev=18cc3d9e07473a6aa3d783a66224b243a7b4974c
mkdir -p "$out/sdk" "$out/iop-objects" "$out/modules"
git -C "$sdk_repo" archive "$sdk_rev" | tar -xC "$out/sdk"
export PS2SDKSRC="$out/sdk"
# Build the pinned host IRX converter in the C dialect used by this SDK.
make -C "$PS2SDKSRC/tools/srxfixup" CC="${HOST_CC:-cc} -std=gnu11" -j4
names=(udivdi3 umoddi3 udivmoddi4 clzdi2 clzsi2 ctzsi2 ashrdi3 lshrdi3 ashldi3)
(
    cd "$out/iop-objects"
    for name in "${names[@]}"; do
        mipsel-none-elf-gcc -Os -G0 -msoft-float -ffreestanding -fno-builtin \
            -c "$out/compiler-rt-20.1.8.src/lib/builtins/$name.c" -o "$name.o"
    done
    mipsel-none-elf-ar rcs "$out/iop-builtins.a" "${names[@]/%/.o}"
)
dir=hdd/pfs
module=ps2fs
if [[ ${PS2_EE_HDD_FS:-pfs} == exfat ]]; then
    mkdir -p "$PS2SDKSRC/common/external_deps/fatfs"
    git -C "$fatfs_repo" archive "$fatfs_rev" | tar -xC "$PS2SDKSRC/common/external_deps/fatfs"
    dir=fs/bdmfs_fatfs
    module=bdmfs_fatfs
fi
# A prior link using a different runtime may have the same object timestamps.
make -C "$PS2SDKSRC/iop/$dir" clean
IOP_LDFLAGS="-Wl,-Map,$out/modules/$module.map" make -j4 -C "$PS2SDKSRC/iop/$dir" IOP_LIBS="$out/iop-builtins.a" all
install -m644 "$PS2SDKSRC/iop/$dir/irx/$module.irx" "$out/modules/$module.irx"
