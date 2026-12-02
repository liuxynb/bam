#!/usr/bin/env bash
# Prepare a private driver copy for the one identified x86-64 build.
set -euo pipefail
umask 077
run=${1:?supply a new absolute run directory}
[[ $run = /* ]]
mkdir -p "$(dirname "$run")"
mkdir "$run"
exec > >(tee "$run/prepare.log") 2>&1
set -x
mkdir "$run/backup" "$run/trial"
lib=$(ldconfig -p | awk '/libcuda.so.1 .*x86-64/ {if (!path) path=$NF} END {print path}')
src=$(realpath "$lib")
base=$(basename "$src")
printf '%s\n' "$src" > "$run/system-path"
date -Is
hostname
uname -r
cat /proc/driver/nvidia/version
nvidia-smi -L
nvidia-smi topo -m
rdma link
if command -v show_gids; then show_gids; fi
stat "$src" "$lib" "$(dirname "$lib")/libcuda.so"
cp -p "$src" "$run/backup/$base"
cp -P "$(dirname "$lib")/libcuda.so" "$lib" "$run/backup/"
cmp "$src" "$run/backup/$base"
(cd "$run/backup" && sha256sum "$base" > SHA256SUMS && sha256sum -c SHA256SUMS)
expected=e24ade728a7b2280b60f5603855db23ca137d87d342ecac4219157d2cc5c3694
[[ $base = libcuda.so.590.48.01 && $(sha256sum "$src" | cut -d' ' -f1) = "$expected" ]] || { echo 'Unrecognized driver build. Backup retained.'; exit 1; }
sed -n '1p' "$run/backup/SHA256SUMS"
python3 - "$run/backup/$base" "$run/trial/$base" <<'PY'
from pathlib import Path
import sys
original, trial = map(Path, sys.argv[1:])
data = bytearray(original.read_bytes())
offset = 0x42d69b
assert data[offset-2:offset+1] == bytes.fromhex('83 ca 40')
data[offset] = 0x60
trial.write_bytes(data)
# Reconstruct the original from the on-disk candidate to check all other bytes.
check = bytearray(trial.read_bytes())
assert check[offset] == 0x60
check[offset] = 0x40
assert check == original.read_bytes()
PY
(cd "$run/trial" && ln -s "$base" libcuda.so.1 && ln -s libcuda.so.1 libcuda.so && sha256sum "$base" > SHA256SUMS && sha256sum -c SHA256SUMS)
