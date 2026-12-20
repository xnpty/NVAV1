#!/bin/bash
set -euo pipefail

if [ "$(id -u)" -ne 0 ]; then
  echo "Please run with sudo: sudo bash $0" >&2
  exit 1
fi

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SRC_KEXT="$ROOT/build/NVAV1.kext"
DST_KEXT="/Library/Extensions/NVAV1.kext"
NVRM_KEXT="/Library/Extensions/NVRMOpen.kext"
NVGF_KEXT="/Library/Extensions/NVGeForce.kext"
AUX_KC="/Library/KernelCollections/AuxiliaryKernelExtensions.kc"

[ -d "$SRC_KEXT" ] || { echo "ERROR: $SRC_KEXT not found. Run scripts/build.sh first." >&2; exit 1; }
[ -d "$NVRM_KEXT" ] || { echo "ERROR: $NVRM_KEXT is required (install NVDriver first)." >&2; exit 1; }

if [ -f "$NVGF_KEXT/Contents/MacOS/NVGeForce" ]; then
  if strings "$NVGF_KEXT/Contents/MacOS/NVGeForce" | grep -q "IOAVDAV1DecodeCapabilities"; then
    echo "NOTICE: Installed NVGeForce.kext already includes built-in native AV1 (AppleAVD) support." >&2
    echo "Installing NVAV1.kext alongside it would cause duplicate AppleAVD OSMetaClass symbols in AuxKC." >&2
    echo "Use NVAV1.kext only on stock NVDriver builds without built-in AV1 support." >&2
    exit 1
  fi
fi

echo "=== Enumerating existing AuxKC bundles ==="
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
echo "Found $((${#BUNDLES[@]}/2)) existing bundle(s) in current AuxKC."

STAGE="/Library/Extensions/.NVAV1.kext.stage.$$"
OLD="/Library/Extensions/.NVAV1.kext.old.$$"
NEW_AUX="/Library/KernelCollections/.AuxiliaryKernelExtensions.kc.new.$$"
SWAPPED=0

cleanup() {
  local rc=$?
  rm -rf "$STAGE" "$NEW_AUX"
  if [ "$rc" -ne 0 ] && [ "$SWAPPED" -eq 1 ]; then
    echo "Rolling back NVAV1.kext..." >&2
    rm -rf "$DST_KEXT"
    [ -d "$OLD" ] && mv "$OLD" "$DST_KEXT"
  fi
  rm -rf "$OLD"
}
trap cleanup EXIT

echo "=== Staging $DST_KEXT ==="
ditto "$SRC_KEXT" "$STAGE"
chown -R root:wheel "$STAGE"
chmod -R go-w "$STAGE"
codesign --verify --deep --strict "$STAGE"

[ -d "$DST_KEXT" ] && mv "$DST_KEXT" "$OLD"
mv "$STAGE" "$DST_KEXT"
SWAPPED=1
BUNDLES+=("--bundle-path" "$DST_KEXT")

echo "=== Building new AuxKC with kmutil create ==="
/usr/bin/kmutil create -V release -a x86_64 --new aux \
  --volume-root / --allow-missing-kdk --kernel /System/Library/Kernels/kernel \
  --explicit-only \
  -B /System/Library/KernelCollections/BootKernelExtensions.kc \
  -S /System/Library/KernelCollections/SystemKernelExtensions.kc \
  -A "$NEW_AUX" --no-authorization \
  "${BUNDLES[@]}"

echo "=== Verifying new AuxKC ==="
INSPECT_OUT=$(/usr/bin/kmutil inspect -V release -a x86_64 -A "$NEW_AUX" --no-authorization)
echo "$INSPECT_OUT" | grep -q 'com\.lzhoang2801\.NVRMOpen' || { echo "ERROR: NVRMOpen missing from new AuxKC" >&2; exit 1; }
echo "$INSPECT_OUT" | grep -q 'com\.xnpty\.NVAV1' || { echo "ERROR: NVAV1 missing from new AuxKC" >&2; exit 1; }

chown root:wheel "$NEW_AUX"
chmod 744 "$NEW_AUX"
mv -f "$NEW_AUX" "$AUX_KC"
SWAPPED=0
rm -rf "$OLD"

dwarfdump --uuid "$DST_KEXT/Contents/MacOS/NVAV1"
echo "$INSPECT_OUT" | grep -E 'NVRMOpen|NVAV1'
echo "NVAV1_INSTALL_OK — reboot to activate native AV1 hardware decoding."
