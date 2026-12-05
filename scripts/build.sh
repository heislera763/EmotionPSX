#!/usr/bin/env bash
set -euo pipefail

if [[ $# == 1 && -d $1 ]]; then set -- "$(realpath "$1")"; fi
if [[ -n ${PS2_EE_BUILD_DIR:-} ]]; then export PS2_EE_BUILD_DIR=$(realpath -m "$PS2_EE_BUILD_DIR"); fi
if [[ -n ${OPENBIOS_BIN:-} ]]; then export OPENBIOS_BIN=$(realpath -m "$OPENBIOS_BIN"); fi
if [[ -n ${QR_LIB:-} ]]; then export QR_LIB=$(realpath -m "$QR_LIB"); fi
if [[ -n ${PS2SDKSRC:-} ]]; then export PS2SDKSRC=$(realpath -m "$PS2SDKSRC"); fi

cd -- "$(dirname -- "$0")"
source_path=$(dirname "$PWD")
out=$(realpath -m "${PS2_EE_BUILD_DIR:-$source_path/build}")
mkdir -p "$out"

if [[ $# == 1 && $1 == --check ]]; then
    mkdir -p "$out/checks"
    exec make -j4 -C "$out/checks" -f "$source_path/tests/checks.mk" ROOT_DIR="$source_path" check
fi

library=0
if [[ $# == 1 && $1 == --library ]]; then
    library=1
    export PS2_GAME_PLAY=1
    export PS2_EE_CLEAN_IOP="${PS2_EE_CLEAN_IOP:-1}"
    export PS2_EE_AUDIO="${PS2_EE_AUDIO:-1}"
    export PS2_EE_GAME_FIELDS="${PS2_EE_GAME_FIELDS:-0}"
    export PS2_EE_OSD="${PS2_EE_OSD:-1}"
    set -- --game /
fi

if [[ $# != 0 && ( $# != 2 || $1 != --game ) && ( $# != 1 || ( $1 != --card-service && ! -d $1 ) ) ]]; then
    echo "Usage: scripts/build.sh [--check | --card-service | CAPTURE_DIRECTORY | --game /TRACK.bin | --library]" >&2
    exit 2
fi

: "${PS2SDK:?Set PS2SDK to the installed PS2 SDK}"
if [[ -n ${QR_LIB:-} && ( ! -f "$QR_LIB/qrcodegen.c" || ! -f "$QR_LIB/qrcodegen.h" ) ]]; then
    echo "QR_LIB must contain qrcodegen.c and qrcodegen.h" >&2
    exit 2
fi

die() { printf '%s\n' "$*" >&2; exit 2; }

c_quote() {
    local s="$1"
    s="${s//\\/\\\\}"
    s="${s//\"/\\\"}"
    printf '"%s"' "$s"
}

norm_posix_path() {
    local p="$1"
    local is_abs=0
    [[ "$p" == /* ]] && is_abs=1
    local IFS='/'
    local -a parts out_parts=()
    read -ra parts <<< "$p"
    local seg
    for seg in "${parts[@]}"; do
        [[ -z "$seg" || "$seg" == "." ]] && continue
        [[ "$seg" == ".." ]] && return 1
        out_parts+=("$seg")
    done
    local joined=""
    if (( ${#out_parts[@]} > 0 )); then
        joined=$(IFS='/'; printf '%s' "${out_parts[*]}")
    fi
    if (( is_abs )); then
        printf '/%s' "$joined"
    else
        printf '%s' "$joined"
    fi
}

write_if_changed() {
    local target="$1" content="$2"
    if [[ ! -f "$target" ]] || ! cmp -s "$target" <(printf '%s' "$content"); then
        printf '%s' "$content" > "$target"
    fi
}

configure_reports() {
    local header="$1/report-config.h"
    local qr=0
    [[ -n ${QR_LIB:-} ]] && qr=1
    local text="#define BENCH_QR ${qr}"$'\n'
    if [[ "$1" == "$out/retail" ]]; then
        local vectors="${PS2_EE_GTE_VECTORS:-0}"
        [[ "$vectors" == [01] ]] || die "Expected 0 or 1 for PS2_EE_GTE_VECTORS"
        text+="#define BENCH_GTE_VECTORS ${vectors}"$'\n'
    fi
    write_if_changed "$header" "$text"
}

if [[ $# == 0 ]]; then
    configure_reports "$out"
    exec make -C "$out" -f "$PWD/Makefile" ROOT_DIR="$source_path" VPATH="$source_path/tests/ps2:$source_path/src/jit:$source_path/src/ps2"
fi

build_card_service() {
    mkdir -p "$out/card"
    make -C "$out/card" -f "$source_path/iop/card/Makefile" ROOT_DIR="$source_path" \
        IOP_SRC_DIR="$source_path/iop/card/" IOP_INC_DIR="$source_path/iop/card/"
}

if [[ $1 == --card-service ]]; then
    build_card_service
    exit
fi

mkdir -p "$out/pcm-iop"
make -C "$out/pcm-iop" -f "$source_path/iop/pcm/Makefile" ROOT_DIR="$source_path" IOP_SRC_DIR="$source_path/iop/pcm/" IOP_INC_DIR="$source_path/iop/pcm/"
pcm_irx="$out/pcm-iop/emotion-pcm.irx"

generate_launch_config() {
    local config="$1" arg="$2"
    local host=0 track_raw="$arg"
    if [[ "$arg" == host:* ]]; then
        host=1
        track_raw="${arg#host:}"
    fi
    local track
    track=$(norm_posix_path "$track_raw") || die "Path must not contain .."

    local fields="${PS2_EE_GAME_FIELDS:-900}"
    [[ "$fields" =~ ^[0-9]+$ ]] || die "PS2_EE_GAME_FIELDS must be a nonnegative integer"
    (( fields != 1 && fields <= 4294967295 )) || die "Expected an unsigned field limit of at least 2, or 0 for interactive play"

    local pad=0
    [[ "${PS2_GAME_PLAY:-0}" == "1" && "$host" == "0" ]] && pad=1
    local clean_iop=0
    [[ "${PS2_EE_CLEAN_IOP:-0}" == "1" && "$host" == "0" ]] && clean_iop=1
    local audio="${PS2_EE_AUDIO:-1}"
    [[ "$audio" == [01] ]] || die "Expected 0 or 1 for PS2_EE_AUDIO"
    local timing="${PS2_EE_TIMING:-0}"
    [[ "$timing" == [01] ]] || die "Expected 0 or 1 for PS2_EE_TIMING"

    local profile_after="${PS2_EE_PROFILE_AFTER:-0}"
    [[ "$profile_after" =~ ^[0-9]+$ ]] || die "PS2_EE_PROFILE_AFTER must be a nonnegative integer"
    local pacing_after="${PS2_EE_PACING_AFTER:-0}"
    [[ "$pacing_after" =~ ^[0-9]+$ ]] || die "PS2_EE_PACING_AFTER must be a nonnegative integer"
    local pacing_millihz="${PS2_EE_PACING_MILLIHZ:-59826}"
    case "$pacing_millihz" in
        59826|59940|49761|50000) ;;
        *) die "PS2_EE_PACING_MILLIHZ must name an NTSC or PAL field rate" ;;
    esac
    local chain_profile="${PS2_EE_CHAIN_PROFILE:-0}"
    [[ "$chain_profile" == [01] ]] || die "Expected 0 or 1 for PS2_EE_CHAIN_PROFILE"

    local output_mode="${PS2_EE_OUTPUT:-480i}"
    [[ "$output_mode" == "480i" || "$output_mode" == "480p" ]] || die "PS2_EE_OUTPUT must be 480i or 480p"
    local output_480p=0
    [[ "$output_mode" == "480p" ]] && output_480p=1

    local usb_trace="${PS2_EE_USB_TRACE:-0}"
    [[ "$usb_trace" == [01] ]] || die "Expected 0 or 1 for PS2_EE_USB_TRACE"
    (( usb_trace == 0 || clean_iop == 1 )) || die "PS2_EE_USB_TRACE requires a clean IOP retail build"

    local fps_hud="${PS2_EE_FPS_HUD:-0}"
    [[ "$fps_hud" == [01] ]] || die "Expected 0 or 1 for PS2_EE_FPS_HUD"
    local osd="${PS2_EE_OSD:-0}"
    [[ "$osd" == [01] ]] || die "Expected 0 or 1 for PS2_EE_OSD"

    local dither_mode="${PS2_EE_DITHER:-native}"
    local dither_off=0
    case "$dither_mode" in
        native|0) dither_off=0 ;;
        off|1)    dither_off=1 ;;
        *) die "PS2_EE_DITHER must be native or off" ;;
    esac

    local aspect_mode="${PS2_EE_ASPECT:-4:3}"
    local widescreen=0
    case "$aspect_mode" in
        4:3|native|0) widescreen=0 ;;
        16:9|wide|1)  widescreen=1 ;;
        *) die "PS2_EE_ASPECT must be 4:3 or 16:9" ;;
    esac

    local res_mode="${PS2_EE_RES:-1x}"
    local hires=0
    case "$res_mode" in
        1x|native|0) hires=0 ;;
        2x|hires|1)  hires=1 ;;
        *) die "PS2_EE_RES must be 1x or 2x" ;;
    esac

    local is_abs=0
    [[ "$track" == /* ]] && is_abs=1
    if (( is_abs == host || ${#track} > 500 )); then
        die "Expected a game path and an unsigned field limit of at least 2, or 0 for interactive play"
    fi
    if (( !library )) && [[ "$track" == "/" ]]; then
        die "Use --library to select a disc on the console"
    fi
    if (( fields == 0 && !pad )); then
        die "An interactive game run requires a bench controller"
    fi
    local limit_cap=$(( fields ? fields : 4294967295 ))
    if (( profile_after >= limit_cap )); then
        die "Expected a nonnegative profile start below the final field limit"
    fi
    if (( pacing_after > 0 )); then
        if (( !audio || pacing_after >= fields || fields - pacing_after > 72000 )); then
            die "Pacing needs queued audio and a finite window of 1 to 72000 fields"
        fi
    fi

    local field_costs="${PS2_EE_FIELD_COSTS:-0}"
    [[ "$field_costs" == [01] ]] || die "Expected 0 or 1 for PS2_EE_FIELD_COSTS"
    if (( field_costs )) && (( !pacing_after || pacing_after != profile_after || chain_profile )); then
        die "Field costs require matching positive pacing and profile starts, with chain profiling off"
    fi
    local pacing_target_ticks=$(( (294912000000 + pacing_millihz / 2) / pacing_millihz ))
    if (( chain_profile && !profile_after )); then
        die "Set PS2_EE_PROFILE_AFTER to start the chain profile"
    fi

    local storage="${PS2_EE_HDD_FS:-pfs}"
    [[ "$storage" == "pfs" || "$storage" == "exfat" ]] || die "Select pfs or exfat for PS2_EE_HDD_FS"
    if [[ "$storage" == "exfat" ]] && (( !clean_iop )); then
        die "Select pfs or use a clean IOP for exfat"
    fi
    local device="pfs0:" exfat=0
    if [[ "$storage" == "exfat" ]]; then
        device="mass0:"
        exfat=1
    fi

    local partition="${PS2_EE_PARTITION:-}"
    if (( !host && !exfat )); then
        if [[ ! "$partition" =~ ^[A-Za-z0-9_+.-]{1,32}$ || "$partition" == "." || "$partition" == ".." ]]; then
            die "Set PS2_EE_PARTITION to the name of the existing HDD partition"
        fi
    fi

    local guest_exit="${PS2_EE_GUEST_EXIT:-0}"
    [[ "$guest_exit" == [01] ]] || die "Expected 0 or 1 for PS2_EE_GUEST_EXIT"
    if (( guest_exit && !fields )); then
        die "Set PS2_EE_GUEST_EXIT to 0 or 1 and use a finite field limit for a guest test"
    fi

    local guest_presses=""
    if [[ -n "${PS2_EE_GUEST_BUTTONS:-}" ]]; then
        local IFS=',' entry at btn mask last_at=-999999
        local -a entries
        read -ra entries <<< "$PS2_EE_GUEST_BUTTONS"
        for entry in "${entries[@]}"; do
            [[ "$entry" == *=* ]] || die "Expected field=button entries in PS2_EE_GUEST_BUTTONS"
            at="${entry%%=*}"
            btn="${entry#*=}"
            [[ "$at" =~ ^[0-9]+$ ]] || die "Expected field=button entries in PS2_EE_GUEST_BUTTONS"
            case "$btn" in
                select) mask="0x0001" ;; start)  mask="0x0008" ;;
                up)     mask="0x0010" ;; right)  mask="0x0020" ;;
                down)   mask="0x0040" ;; left)   mask="0x0080" ;;
                circle) mask="0x2000" ;; cross)  mask="0x4000" ;;
                *) die "Expected field=button entries in PS2_EE_GUEST_BUTTONS" ;;
            esac
            if (( at + 8 > limit_cap || (last_at >= 0 && at < last_at + 8) )); then
                die "Guest button pulses must be eight fields apart and fit within the run"
            fi
            last_at=$at
            [[ -n "$guest_presses" ]] && guest_presses+=", "
            guest_presses+="{${at}u, ${mask}u}"
        done
    fi

    local path="${device}${track}"
    (( host )) && path="host:${track}"

    local next_path="" next_track=""
    if [[ -n "${PS2_EE_NEXT_TRACK:-}" ]]; then
        (( !library )) || die "Select the alternate disc on the console when using --library"
        next_track=$(norm_posix_path "$PS2_EE_NEXT_TRACK") || die "Expected a different alternate track path inside the HDD partition"
        if (( host )) || [[ "$next_track" != /* || ${#next_track} -gt 500 || "$next_track" == "$track" ]]; then
            die "Expected a different alternate track path inside the HDD partition"
        fi
        next_path="${device}${next_track}"
    fi

    local swap_field="${PS2_EE_SWAP_FIELD:-0}"
    [[ "$swap_field" =~ ^[0-9]+$ ]] || die "PS2_EE_SWAP_FIELD must be a nonnegative integer"
    if (( swap_field > 0 )) && ( [[ -z "$next_path" ]] || (( swap_field >= limit_cap )) ); then
        die "PS2_EE_SWAP_FIELD requires an alternate track and a field before the run ends"
    fi

    local text=""
    text+="#define GAME_PATH $(c_quote "$path")"$'\n'
    text+="#define GAME_FIELDS ${fields}"$'\n'
    text+="#define GAME_DISC_PICKER ${library}"$'\n'
    text+="#define GAME_PARTITION $(c_quote "hdd0:${partition}")"$'\n'
    text+="#define GAME_NEXT_PATH $(c_quote "$next_path")"$'\n'
    text+="#define GAME_GUEST_EXIT ${guest_exit}"$'\n'
    text+="#define GAME_SWAP_FIELD ${swap_field}u"$'\n'
    text+="#define GAME_HOST ${host}"$'\n'
    text+="#define GAME_PAD ${pad}"$'\n'
    text+="#define GAME_EXFAT ${exfat}"$'\n'
    text+="#define GAME_CLEAN_IOP ${clean_iop}"$'\n'
    text+="#define GAME_TIMING ${timing}"$'\n'
    text+="#define GAME_AUDIO ${audio}"$'\n'
    text+="#define GAME_PACING_AFTER ${pacing_after}"$'\n'
    text+="#define GAME_FIELD_COSTS ${field_costs}"$'\n'
    text+="#define GAME_PACING_TARGET_TICKS ${pacing_target_ticks}u"$'\n'
    text+="#define GAME_PROFILE_AFTER ${profile_after}"$'\n'
    text+="#define GAME_CHAIN_PROFILE ${chain_profile}"$'\n'
    text+="#define GAME_OUTPUT_480P ${output_480p}"$'\n'
    text+="#define GAME_USB_TRACE ${usb_trace}"$'\n'
    text+="#define GAME_FPS_HUD ${fps_hud}"$'\n'
    local version="${EMOTION_VERSION:-}"
    if [[ -z "$version" ]]; then
        version=$(git -C "$source_path" describe --tags --exact-match 2>/dev/null || true)
    fi
    if [[ -z "$version" && -f "$source_path/VERSION" ]]; then
        version="v$(tr -d '[:space:]' < "$source_path/VERSION")"
    fi
    if [[ -z "$version" ]]; then
        version="dev"
    fi
    text+="#define EMOTION_VERSION $(c_quote "$version")"$'\n'
    text+="#define GAME_OSD ${osd}"$'\n'
    text+="#define GAME_DITHER_OFF ${dither_off}"$'\n'
    text+="#define GAME_WIDESCREEN ${widescreen}"$'\n'
    text+="#define GAME_HIRES ${hires}"$'\n'
    if [[ -n "$guest_presses" ]]; then
        text+="#define GAME_GUEST_PRESSES ${guest_presses}"$'\n'
    fi

    local any_physical=0 any_virtual=0 vmc1=""
    local slot var opt mode vmc loc
    for slot in 1 2; do
        var="PS2_EE_CARD${slot}"
        opt="${!var:-none}"
        vmc=""
        case "$opt" in
            none)        mode=0 ;;
            physical-ro) mode=1 ;;
            physical)    mode=2 ;;
            *)
                loc=$(norm_posix_path "$opt") || die "PS2_EE_CARD${slot} requires none, physical, physical-ro, or an absolute card image path on the selected HDD filesystem"
                if (( host )) || [[ "$loc" != /* || "$loc" == "/" || "$loc" == "$track" || "$loc" == "$next_track" ]] || (( ${#opt} + ${#device} >= 512 )); then
                    die "PS2_EE_CARD${slot} requires none, physical, physical-ro, or an absolute card image path on the selected HDD filesystem"
                fi
                vmc="${device}${loc}"
                if [[ -n "$vmc1" && "$vmc" == "$vmc1" ]]; then
                    die "Select a different virtual card file for each slot"
                fi
                vmc1="$vmc"
                any_virtual=1
                mode=0
                ;;
        esac
        if (( host && mode )); then
            die "Physical card slots require the PS2 console"
        fi
        (( mode )) && any_physical=1
        text+="#define GAME_CARD${slot}_MODE ${mode}"$'\n'
        text+="#define GAME_CARD${slot}_PATH $(c_quote "$vmc")"$'\n'
    done
    local vmc_fatfs=0 writable_pfs=$any_virtual
    (( exfat && (any_virtual || osd) )) && vmc_fatfs=1
    (( !exfat && (any_virtual || osd) )) && writable_pfs=1
    text+="#define GAME_VMC_FATFS ${vmc_fatfs}"$'\n'
    text+="#define GAME_PHYSICAL_CARDS ${any_physical}"$'\n'
    text+="#define GAME_WRITABLE_PFS ${writable_pfs}"$'\n'

    local cd_watches_count=0
    if [[ -n "${PS2_EE_CD_TRACE:-}" ]]; then
        local IFS=',' val
        local -a vals
        read -ra vals <<< "$PS2_EE_CD_TRACE"
        (( ${#vals[@]} >= 1 && ${#vals[@]} <= 4 )) || die "Expected a starting LBA and up to three aligned guest addresses in PS2_EE_CD_TRACE"
        local start_lba=$(( vals[0] ))
        (( start_lba >= 0 && start_lba <= 4294967264 )) || die "Expected a starting LBA and up to three aligned guest addresses in PS2_EE_CD_TRACE"
        text+="#define GAME_CD_TRACE_BASE ${start_lba}u"$'\n'
        local words="" i addr
        for (( i = 1; i < ${#vals[@]}; ++i )); do
            addr=$(( vals[i] ))
            (( addr >= 0 && addr <= 4294967295 && addr % 4 == 0 )) || die "Expected a starting LBA and up to three aligned guest addresses in PS2_EE_CD_TRACE"
            [[ -n "$words" ]] && words+=", "
            words+=$(printf '0x%08xu' "$addr")
            (( ++cd_watches_count ))
        done
        text+="#define GAME_CD_TRACE_WORDS ${words}"$'\n'
    fi
    if [[ -n "${PS2_EE_CD_PCS:-}" ]]; then
        [[ -n "${PS2_EE_CD_TRACE:-}" && $cd_watches_count -eq 0 ]] || die "PS2_EE_CD_PCS requires a trace LBA and up to six distinct aligned PCs"
        local IFS=',' pc_str pcs="" pc
        local -a pc_arr seen=()
        read -ra pc_arr <<< "$PS2_EE_CD_PCS"
        (( ${#pc_arr[@]} >= 1 && ${#pc_arr[@]} <= 6 )) || die "PS2_EE_CD_PCS requires a trace LBA and up to six distinct aligned PCs"
        for pc_str in "${pc_arr[@]}"; do
            pc=$(( pc_str ))
            (( pc > 0 && pc <= 4294967295 && pc % 4 == 0 )) || die "PS2_EE_CD_PCS requires a trace LBA and up to six distinct aligned PCs"
            local s
            for s in "${seen[@]}"; do
                [[ "$s" == "$pc" ]] && die "PS2_EE_CD_PCS requires a trace LBA and up to six distinct aligned PCs"
            done
            seen+=("$pc")
            [[ -n "$pcs" ]] && pcs+=", "
            pcs+=$(printf '0x%08xu' "$pc")
        done
        text+="#define GAME_CD_TRACE_PCS ${pcs}"$'\n'
    fi

    write_if_changed "$config" "$text"
    printf '%s\n' "$profile_after"
}

if [[ $1 == --game ]]; then
    game="$out/game"
    if [[ $2 == host:* ]]; then game="$out/game-host"; fi
    if [[ $library == 1 ]]; then game="$out/library"; fi
    mkdir -p "$game"
    generate_launch_config "$game/launch-config.h" "$2" >/dev/null
    : "${OPENBIOS_BIN:?Set OPENBIOS_BIN to the path to the OpenBIOS ROM image}"
    if [[ ! -f "$OPENBIOS_BIN" ]] || [[ $(wc -c < "$OPENBIOS_BIN") != 524288 ]]; then
        die "OPENBIOS_BIN must be a readable 512 KiB OpenBIOS ROM image"
    fi
    if ! cmp -s "$OPENBIOS_BIN" "$game/openbios.bin"; then
        cp --remove-destination "$OPENBIOS_BIN" "$game/openbios.bin"
    fi
    configure_reports "$game"
    fatfs_irx=
    if grep -qx '#define GAME_VMC_FATFS 1' "$game/launch-config.h"; then
        ./build-fatfs.sh "$out"
        fatfs_irx="$out/vmc-fatfs/vmc-fatfs.irx"
    fi
    trace_irx=
    if grep -qx '#define GAME_USB_TRACE 1' "$game/launch-config.h"; then
        mkdir -p "$out/usb-trace"
        make -C "$out/usb-trace" -f "$source_path/iop/usb-trace/Makefile" ROOT_DIR="$source_path" \
            IOP_SRC_DIR="$source_path/iop/usb-trace/" IOP_INC_DIR="$source_path/iop/usb-trace/"
        trace_irx="$out/usb-trace/usb-trace.irx"
    fi
    card_irx=
    if [[ ${PS2_EE_CARD1:-none} =~ ^physical(-ro)?$ || ${PS2_EE_CARD2:-none} =~ ^physical(-ro)?$ ]]; then
        build_card_service
        card_irx="$out/card/ps1-card.irx"
    fi
    osd_flag=0
    grep -qx '#define GAME_OSD 1' "$game/launch-config.h" && osd_flag=1
    exec make -j4 -C "$game" -f "$PWD/Makefile" EE_BIN=RUNNER.ELF ROOT_DIR="$source_path" \
        DISC_PICKER="$library" OSD="$osd_flag" \
        PCM_IRX="$pcm_irx" FATFS_IRX="$fatfs_irx" CARD_IRX="$card_irx" TRACE_IRX="$trace_irx" \
        VPATH="$source_path/src/core:$source_path/src/jit:$source_path/src/gpu:$source_path/src/ps2"
fi

mkdir -p "$out/retail"
configure_reports "$out/retail"
if [[ ! -x "$out/pack-fixture" || "$source_path/tests/ps2/pack-fixture.c" -nt "$out/pack-fixture" ]]; then
    "${HOST_CC:-cc}" -std=c11 -O2 -Wall -Wextra "$source_path/tests/ps2/pack-fixture.c" -o "$out/pack-fixture"
fi
"$out/pack-fixture" "$1" "$out/retail/street.bin.next"
if ! cmp -s "$out/retail/street.bin.next" "$out/retail/street.bin"; then
    mv "$out/retail/street.bin.next" "$out/retail/street.bin"
else
    rm "$out/retail/street.bin.next"
fi
exec make -j4 -C "$out/retail" -f "$PWD/Makefile" EE_BIN=REPLAY.ELF PCM_IRX="$pcm_irx" ROOT_DIR="$source_path" \
    VPATH="$source_path/tests/ps2:$source_path/src/core:$source_path/src/jit:$source_path/src/ps2"
