#!/usr/bin/env bash
# Build a game or replay using the SDK entry point and LLVM compiler builtins.
set -euo pipefail
src=$(cd "$(dirname -- "$0")" && pwd)
if [[ ! ( $# == 2 && $1 == --game || $# == 1 && ( $1 == --library || -d $1 ) ) ]]; then
    echo "Usage: scripts/build-compiler-rt.sh CAPTURE_DIRECTORY | --game /path/to/disc | --library" >&2
    exit 2
fi
archive=$(realpath "${COMPILER_RT_TARBALL:?Set COMPILER_RT_TARBALL to compiler-rt-20.1.8.src.tar.xz}")
expected=15277402f6fd63397c0917a5c7171cda82d16d226094b828c1ed0f58f73b9c69
digest=$(sha256sum < "$archive")
if [[ ${digest%% *} != "$expected" ]]; then
    echo "Expected the LLVM 20.1.8 compiler-rt source archive" >&2
    exit 2
fi
out=$(realpath -m "${PS2_EE_BUILD_DIR:-$src/../build}/compiler-rt")
export PS2_EE_BUILD_DIR="$out" EMOTION_EE_RUNTIME="$out/runtime"
mkdir -p "$EMOTION_EE_RUNTIME"
(
    cd "$EMOTION_EE_RUNTIME"
    tar -xf "$archive" compiler-rt-20.1.8.src/{lib/builtins,LICENSE.TXT}
    patch -s -d compiler-rt-20.1.8.src -p1 < "$src/../src/ps2/ee-runtime/n32-compare.patch"
    routines=(adddf3 subdf3 muldf3 divdf3 extendsfdf2 truncdfsf2
              fixdfdi fixdfsi fixunsdfsi fixunsdfdi floatdidf floatsidf floatunsidf floatundidf
              comparedf2 ctzsi2 ctzdi2 clzsi2 clzdi2 muldi3 divdi3 moddi3 udivdi3 umoddi3 udivmoddi4 fp_mode)
    for name in "${routines[@]}"; do
        mips64r5900el-ps2-elf-gcc -G0 -O2 -ffreestanding -ffunction-sections -fdata-sections -fno-builtin \
            -c "compiler-rt-20.1.8.src/lib/builtins/$name.c" -o "$name.o"
    done
    mips64r5900el-ps2-elf-ar rcs libemotion-builtins.a "${routines[@]/%/.o}"
    mips64r5900el-ps2-elf-gcc -G0 -O2 -c "$src/../src/ps2/ee-runtime/init.c" -o ee-init.o
)
if [[ $1 == --game || $1 == --library ]]; then
    sdk_repo=${PS2SDKSRC:?Set PS2SDKSRC to a PS2SDK Git checkout for the HDD module}
    "$src/../src/ps2/ee-runtime/storage.sh" "$EMOTION_EE_RUNTIME" "$sdk_repo" "${FATFS_SRC:-$sdk_repo/common/external_deps/fatfs}"
    export PS2SDKSRC="$EMOTION_EE_RUNTIME/sdk" FATFS_SRC="$EMOTION_EE_RUNTIME/sdk/common/external_deps/fatfs"
    export EMOTION_HDD_MODULES="$EMOTION_EE_RUNTIME/modules"
fi
exec "$src/build.sh" "$@"
