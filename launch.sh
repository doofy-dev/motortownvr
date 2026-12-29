#!/bin/bash
set -eu

fail() {
    printf 'Motor Town VR: %s\n' "$1" >&2
    exit 2
}

script=$(realpath -- "$0")
workspace=${script%/*}
launcher=$workspace/MotorTownVR.exe
if [[ ! -f $launcher ]]; then
    launcher=$workspace/build-windows/MotorTownVR.exe
fi
[[ -f $launcher ]] || fail "Keep MotorTownVR.exe next to this script or build it in build-windows."

command=("$@")
for index in "${!command[@]}"; do
    target=${command[index]}
    name=${target##*/}
    [[ ${name,,} == motortown-win64-shipping.exe && -f $target ]] || continue
    ((index > 0)) || fail "Start the launcher through Steam with %command%."
    [[ $target == /* ]] || target=$PWD/$target
    windows_path="Z:${target//\//\\}"

    cd -- "$workspace"
    exec "${command[@]:0:index}" "$launcher" "$windows_path" "${command[@]:index+1}"
done

fail "Steam's launch command did not contain MotorTown-Win64-Shipping.exe."
