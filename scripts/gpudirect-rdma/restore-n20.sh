#!/usr/bin/env bash
# Restore the 2026-11-25 n20 disk configuration during a maintenance window.
set -euo pipefail
kernel=5.15.0-140-generic
[[ $EUID = 0 && $(hostname -s) = n20 && $(uname -r) = "$kernel" ]]
vault=/var/backups/gpudirect-rdma-n20-20261125
cd "$vault"
sha256sum -c SHA256SUMS
lib=libcuda.so.590.48.01
libdir=/usr/lib/x86_64-linux-gnu
[[ $(sha256sum "$libdir/$lib" | cut -d' ' -f1) = 491e14ffdc7680369c9629600653c3ed4a83ac65da8d4edb9808c5eaa7f5f973 ]]
restore_file() {
    cp -a "$1" "$2.gdr-restore"
    mv -fT "$2.gdr-restore" "$2"
}
for m in nvidia nvidia-drm nvidia-modeset nvidia-uvm nvidia-peermem; do
    restore_file "$m.ko" "/lib/modules/$kernel/updates/dkms/$m.ko"
done
restore_file "$lib" "$libdir/$lib"
restore_file "initrd.img-$kernel" "/boot/initrd.img-$kernel"
depmod "$kernel"
ldconfig
echo 'Disk configuration restored. Reboot in the maintenance window to activate the original modules.'
