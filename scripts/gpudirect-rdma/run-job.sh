#!/usr/bin/env bash
set -euo pipefail
[[ $# -ge 3 ]] || { echo 'usage: run-job.sh RUN GPU_UUID COMMAND [ARG...]' >&2; exit 2; }
run=$(realpath "$1")
uuid=$2
shift 2
exec 9<"$run/validation.lock"
flock -n -s 9
if ! grep -Fxq -- "$uuid" "$run/passed-uuids"; then
    echo "GPU $uuid has no successful RDMA read/write validation in $run" >&2
    exit 1
fi
system=$(cat "$run/system-path")
current=$(ldconfig -p | awk '/libcuda.so.1 .*x86-64/ {if (!path) path=$NF} END {print path}')
[[ $(realpath "$current") = "$system" ]]
cmp "$system" "$run/backup/$(basename "$system")"
(cd "$run/trial" && sha256sum -c SHA256SUMS)
export CUDA_VISIBLE_DEVICES="$uuid"
export LD_LIBRARY_PATH="$run/trial${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
exec "$@"
