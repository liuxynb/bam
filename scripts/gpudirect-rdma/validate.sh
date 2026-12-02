#!/usr/bin/env bash
set -euo pipefail
run=$(realpath "${1:?run directory}")
shift
[[ $# = 3 ]] || { echo 'usage: validate.sh RUN DEVICE PORT GID_INDEX' >&2; exit 2; }
script_dir=$(dirname "$(realpath "$0")")
exec 9>"$run/validation.lock"
flock -n -x 9
: > "$run/passed-uuids"
exec > >(tee "$(mktemp "$run/validation-XXXXXXXX.log")") 2>&1
set -x
date -Is
system=$(cat "$run/system-path")
trial=$(realpath "$run/trial/libcuda.so.1")
cmp "$system" "$run/backup/$(basename "$system")"
(cd "$run/trial" && sha256sum -c SHA256SUMS)
cc -O2 -Wall -Wextra -I"${CUDA_INCLUDE_DIR:?set CUDA_INCLUDE_DIR to the directory containing cuda.h}" "$script_dir/verify.c" -o "$run/verify" -libverbs -lcuda -ldl
"$run/verify" host "$@"
gpus=$(nvidia-smi --query-gpu=uuid --format=csv,noheader)
[[ -n $gpus ]]
passed=$(mktemp "$run/candidates-XXXXXXXX")
trap 'rm -f "$passed"' EXIT
failed=0
while read -r uuid; do
    CUDA_VISIBLE_DEVICES="$uuid" VERIFY_LIB="$system" "$run/verify" cuda "$@"
    if CUDA_VISIBLE_DEVICES="$uuid" VERIFY_LIB="$trial" LD_LIBRARY_PATH="$run/trial${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" "$run/verify" gpu "$@"; then
        printf '%s\n' "$uuid" >> "$passed"
    else
        failed=1
    fi
    CUDA_VISIBLE_DEVICES="$uuid" VERIFY_LIB="$system" "$run/verify" cuda "$@"
done <<< "$gpus"
cmp "$system" "$run/backup/$(basename "$system")"
mv "$passed" "$run/passed-uuids"
exit "$failed"
