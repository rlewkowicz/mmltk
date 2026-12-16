#!/bin/bash
set -euo pipefail
release=7.3.9-200.fc44.mmltk.fee8efb4.x86_64
target=/etc/dkms/gpu-unlock-2.0.0-${release}.conf
test "$(uname -r)" = "$release"
test ! -d /sys/module/gpu_unlock
test "$(modinfo -k "$release" -F version nvidia)" = 620.85.02
test ! -e "$target"
stage=$(mktemp /etc/dkms/.gpu-unlock-override.XXXXXX)
trap 'rm -f -- "$stage"' EXIT
cat > "$stage" <<'CONFIG'
# Exact custom DMA kernel: its signed, enrolled modules are supplied by the
# package. Optional gpu_unlock is not qualified for this kernel and it has
# no kernel-devel tree. Keep stock-kernel DKMS autoinstall unchanged.
# Review: /optimize-drivers/state/postboot-review/e497d344-05c4-4023-b3cc-66d443f1c964
AUTOINSTALL="no"
CONFIG
bash -n "$stage"
chmod 0644 "$stage"
sync -f "$stage"
mv -n -- "$stage" "$target"
restorecon "$target"
sync -f /etc/dkms
systemctl restart dkms.service
systemctl is-active dkms.service
systemctl show dkms.service -p Result -p ExecMainStatus
dkms status
sha256sum "$target"
