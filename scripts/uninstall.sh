#!/bin/bash
set -euo pipefail

if [ "$(id -u)" -ne 0 ]; then
  echo "Please run with sudo: sudo bash $0" >&2
  exit 1
fi

DST_KEXT="/Library/Extensions/NVAV1.kext"
AUX_KC="/Library/KernelCollections/AuxiliaryKernelExtensions.kc"
NEW_AUX="/Library/KernelCollections/.AuxiliaryKernelExtensions.kc.new.$$"

trap 'rm -rf "$NEW_AUX"' EXIT

BUNDLES=()
while IFS= read -r bpath; do
  [ -n "$bpath" ] || continue
  [ "$bpath" = "$DST_KEXT" ] && continue
  [ -d "$bpath" ] && BUNDLES+=("--bundle-path" "$bpath")
done < <(/usr/bin/kmutil inspect -V release -a x86_64 -A "$AUX_KC" --no-authorization | awk -F'\t' 'NF>=3 && $3 ~ /\.kext$/ {print $3}')

if [ "${#BUNDLES[@]}" -eq 0 ]; then
  echo "ERROR: could not enumerate existing AuxKC bundles." >&2
  exit 1
fi

echo "=== Rebuilding AuxKC without NVAV1.kext ==="
/usr/bin/kmutil create -V release -a x86_64 --new aux \
  --volume-root / --allow-missing-kdk --kernel /System/Library/Kernels/kernel \
  --explicit-only \
  -B /System/Library/KernelCollections/BootKernelExtensions.kc \
  -S /System/Library/KernelCollections/SystemKernelExtensions.kc \
  -A "$NEW_AUX" --no-authorization \
  "${BUNDLES[@]}"

chown root:wheel "$NEW_AUX"
chmod 744 "$NEW_AUX"
mv -f "$NEW_AUX" "$AUX_KC"
rm -rf "$DST_KEXT"

echo "NVAV1_UNINSTALL_OK — reboot to apply."
