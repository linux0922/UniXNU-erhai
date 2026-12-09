#!/usr/bin/env bash
set -euo pipefail
scripts=$(dirname "$(realpath "$0")")
recovery=${ERHAI_RECOVERY:-$HOME/erhai-ram-recovery-v2}
base=${ERHAI_BASE:-$recovery/recovery-local-ufs-touch-nt36536-hid-early-auto}
baseline_archive=${ERHAI_USB_COMPANION:-"$base/storage-build/build/pagani-usb/libErhaiUsbArmCpu.a"}
if [[ -n ${ERHAI_USB_COMPANION:-} ]]; then
    usb_link_inputs=(--usb-companion "$baseline_archive")
else
    usb_link_inputs=(--mux "$base/storage-build/build/pagani-usb/ErhaiMuxBlock.o")
fi
gpu=${ERHAI_A830_HOME:-$HOME/erhai-a830-s0}
tree=${ERHAI_TREE:-$HOME/unixnu-pinned/out/erhai/tree}
work_root=${ERHAI_WORK:-$PWD/work}
mkdir -p "$work_root"
candidate=${ERHAI_BUILD_DIR:-$work_root/build}
rm -rf "$candidate"
mkdir -p "$candidate"
echo "$candidate"
# Keep absolute paths out of the objects so two checkouts can produce the same kernel.
export ERHAI_REPRO_FLAGS="-ffile-prefix-map=$PWD=/erhai/src -ffile-prefix-map=$work_root=/erhai/work -ffile-prefix-map=$candidate=/erhai/work/build -ffile-prefix-map=$recovery=/erhai/recovery -ffile-prefix-map=$gpu=/erhai/a830 -ffile-prefix-map=$tree=/erhai/tree"
driver_source=${ERHAI_A830_SOURCE:-$PWD/drivers/Adreno830}
reference=${ERHAI_A830_REFERENCE:-$scripts/pagani-a830-reference}
gpu_archive="$candidate/libErhaiS9Metal639.a"
display_archive=${ERHAI_DISPLAY_ARCHIVE:-$gpu/libErhaiPresentDisplay.late.a}
link_options=()
triangle_options=()
if [[ ${1:-} == --rebuild-baseline ]]; then
    gpu_archive="$gpu/libErhaiGpuPresentLocal639.a"
else
    cp "$gpu/libErhaiS9Metal639.a" "$gpu_archive"
    # The S9 diagnostic can report a UFS checkpoint when the storage driver
    # exports one. The tested storage object does not, so report no sample.
    printf 'const char *erhai_ufs_checkpoint(void) { return 0; }\n' |
        /opt/unixnu-linux/llvm/bin/clang-24 --target=arm64-apple-ios17.0 \
            -O2 -x c -c -o "$candidate/UfsCheckpointUnavailable.o" -
    llvm-ar --format=darwin rcs "$gpu_archive" "$candidate/UfsCheckpointUnavailable.o"
fi
if [[ ${1:-} == --wait-for-smp || ${1:-} == --boot-handoff || ${1:-} == --auto-s9 || ${1:-} == --defer-usb ]]; then
    link_options+=(--wait-for-smp)
fi
if [[ ${1:-} == --boot-handoff || ${1:-} == --auto-s9 || ${1:-} == --defer-usb ]]; then
    link_options+=(--boot-handoff)
fi
if [[ ${1:-} == --auto-s9 || ${1:-} == --defer-usb ]]; then
    link_options+=(--auto-s9)
fi
if [[ ${1:-} == --defer-usb ]]; then
    link_options+=(--defer-usb)
fi
for option in "${@:2}"; do
    if [[ $option == --s9-triangle-header=* ]]; then
        triangle_options=(--s9-triangle-header "${option#*=}")
        link_options+=(--s9-triangle)
    elif [[ $option != --dpu-continuous && $option != --s9-color-readback ]]; then
        link_options+=("$option")
    fi
done
if (( ${#triangle_options[@]} )); then
    if [[ ${1:-} != --auto-s9 ]]; then
        echo "the triangle diagnostic requires --auto-s9" >&2
        exit 2
    fi
    mkdir "$candidate/tools"
    ln -s "$(command -v llvm-nm)" "$candidate/tools/nm"
    PATH="$candidate/tools:$PATH" python3 "$scripts/build-erhai-a830-probe.py" \
        --source "$driver_source" \
        --tree "$gpu/tree" --reference "$reference" \
        --inputs "$gpu/inputs" --driver "$gpu/driver" \
        --baseline "$base/source-kernel.macho" \
        --baseline-archive "$baseline_archive" \
        --output "$candidate/triangle-build.a" \
        --stop-after fence --present "${triangle_options[@]}"
    for object in ErhaiGpuInputsProbe.o Adreno830Start.o Sm8750Rpmh.platform.o; do
        llvm-ar p "$candidate/triangle-build.a" "$object" > "$candidate/$object"
        llvm-ar --format=darwin r "$gpu_archive" "$candidate/$object"
    done
fi
for option in "${@:2}"; do
    if [[ $option == --s9-readback ]]; then
        if [[ ${1:-} != --auto-s9 ]]; then
            echo "--s9-readback requires --auto-s9" >&2
            exit 2
        fi
        mkdir "$candidate/tools"
        ln -s "$(command -v llvm-nm)" "$candidate/tools/nm"
        probe_options=()
        if [[ ${ERHAI_DPU_PROBE:-0} == 1 ]]; then probe_options+=(--dpu-probe); fi
        probe_objects=(Adreno830Start.o NativeAdrenoPublish.o A830SelfTest.o Sm8750Rpmh.platform.o
                       ErhaiWifi.wifi.o ErhaiWifiMmio.wifi.o ErhaiPcie.wifi.o ErhaiPcieGcc.wifi.o ErhaiQmpV7.wifi.o)
        for option in "${@:2}"; do
            if [[ $option == --s9-color-readback ]]; then
                probe_options+=(--s9-color-readback)
                break
            fi
        done
        for option in "${@:2}"; do
            if [[ $option == --dpu-continuous ]]; then
                probe_options+=(--dpu-continuous)
                break
            fi
        done
        for option in "${@:2}"; do
            if [[ $option == --standard-gpu-permissions ]]; then
                probe_options+=(--standard-gpu-permissions)
                break
            fi
        done
        for option in "${@:2}"; do
            if [[ $option == --s9-dpu-frame ]]; then
                probe_options+=(--dpu-probe --dpu-identity-switch "$tree/kits/ArmSmmu4K" --dpu-real-surface)
                probe_objects+=(ErhaiDpuSurfaceProbe.o)
                break
            fi
        done
        for option in "${@:2}"; do
            if [[ $option == --s9-dpu-stream ]]; then
                probe_options+=(--dpu-stream)
                display_archive="$candidate/libErhaiDpuStreamDisplay.late.a"
                python3 "$scripts/build-erhai-vsync.py" --tree "$tree" \
                    --reference "$tree/drivers/NativeMobileDisplay" --output "$display_archive" --dpu-stream
                break
            fi
        done
        PATH="$candidate/tools:$PATH" python3 "$scripts/build-erhai-a830-probe.py" \
            --source "$driver_source" \
            --tree "$gpu/tree" --reference "$reference" \
            --inputs "$gpu/inputs" --driver "$gpu/driver" \
            --baseline "$base/source-kernel.macho" \
            --baseline-archive "$baseline_archive" \
            --output "$candidate/s9-readback-build.a" \
            --stop-after metal --present --s9-readback "${probe_options[@]}"
        # All nine, including the five Wi-Fi/PCIe objects: Adreno830Start.o calls into them from
        # readErhaiWifiVrm, so dropping them is an undefined-symbol link failure, not a smaller kernel.
        # That coupling is why a kernel built from today's sources carries Wi-Fi code and stops at
        # "RAM RECOVERY 2 - expanding verified kernel"; see docs/STATUS.md.
        for object in "${probe_objects[@]}"; do
            llvm-ar p "$candidate/s9-readback-build.a" "$object" > "$candidate/$object"
            llvm-ar --format=darwin r "$gpu_archive" "$candidate/$object"
        done
        break
    fi
done
# This workspace always relinks the accelerator grant with the list-aware XNU object: the pinned tree only
# carried the single-process compare, which never matches the A830 driver's comma-separated grant list.
if [[ " ${link_options[*]} " != *" --standard-gpu-permissions "* ]]; then
    link_options+=(--xnu-grant-source "$scripts/IOUserClient.grant.cpp")
fi
python3 "$scripts/link-erhai-local-gpu.py" \
    --tree "$tree" --baseline "$base" \
    "${usb_link_inputs[@]}" \
    --smp-armcpu "$tree/drivers/ArmCpu/ArmCpu.cpp" \
    --display-archive "$display_archive" \
    --gpu-archive "$gpu_archive" \
    --ufs-object "$gpu/NativeUfsCheckpoints.o" \
    --output "$candidate/source-kernel.macho" "${link_options[@]}"
if [[ ${1:-} == --rebuild-baseline ]]; then
    exit 0
fi
ERHAI_USB_CANDIDATE=1 ERHAI_CPU_DISPLAY=1 ERHAI_VARIANT="$candidate" \
    ERHAI_KERNEL_INPUT="$candidate/source-kernel.macho" \
    python3 "$scripts/prepare-recovery6-kernel.py" >"$candidate/prelink.log" 2>&1 || {
        tail -15 "$candidate/prelink.log"
        exit 1
    }
echo "Prelink complete: $candidate"
