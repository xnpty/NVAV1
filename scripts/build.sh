#!/bin/bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build"
SDKROOT="$(xcrun --show-sdk-path)"
export SDKROOT
MINOS="13.0"
VER="1.0.0"
NAME="NVAV1"
BID="com.xnpty.NVAV1"
JOBS="${NVAV1_JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || echo 4)}"

# Locate MacKernelSDK (can be overridden via MACKERNELSDK=/path/to/MacKernelSDK)
KSDK="${MACKERNELSDK:-}"
if [ -z "$KSDK" ]; then
  for cand in \
    "$ROOT/vendor/MacKernelSDK" \
    "$ROOT/../NVDriver/MacKernelSDK" \
    "$HOME/Projects/NVDriver/MacKernelSDK"; do
    if [ -f "$cand/Library/x86_64/libkmod.a" ]; then
      KSDK="$cand"
      break
    fi
  done
fi

if [ -z "$KSDK" ] || [ ! -f "$KSDK/Library/x86_64/libkmod.a" ]; then
  echo "ERROR: MacKernelSDK not found." >&2
  echo "Clone https://github.com/acidanthera/MacKernelSDK into vendor/MacKernelSDK" >&2
  echo "or pass MACKERNELSDK=/path/to/MacKernelSDK." >&2
  exit 1
fi

OBJ="$OUT/obj"
KEXT="$OUT/$NAME.kext"
TOOLS_OUT="$OUT/tools"

echo "=== Building $NAME.kext (standalone AppleAVD AV1 decoder) ==="
echo "  MacKernelSDK: $KSDK"
rm -rf "$OBJ" "$KEXT" "$TOOLS_OUT"
mkdir -p "$KEXT/Contents/MacOS" "$OBJ" "$TOOLS_OUT"

cat > "$OBJ/${NAME}_info.c" <<EOF
#include <mach/mach_types.h>
extern kern_return_t _start(kmod_info_t *ki, void *data);
extern kern_return_t _stop(kmod_info_t *ki, void *data);
__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL($BID, "$VER", _start, _stop)
__private_extern__ kmod_start_func_t *_realmain = 0;
__private_extern__ kmod_stop_func_t *_antimain = 0;
__private_extern__ int _kext_apple_cc = __APPLE_CC__;
EOF

COMMON_KFLAGS=(
  -arch x86_64 -mmacosx-version-min=$MINOS -isysroot "$SDKROOT"
  -mkernel -nostdinc -I"$KSDK/Headers"
  -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT
  -O3 -funroll-loops -fvisibility-inlines-hidden
  -msoft-float -mno-mmx -mno-sse -mno-sse2 -mno-3dnow -mno-avx
  -fno-non-call-exceptions -fno-builtin -fno-asynchronous-unwind-tables -fno-common -g
  -Wno-unknown-warning-option -Wno-ossharedptr-misuse -Wno-vla -Wno-deprecated-declarations
)

xcrun clang "${COMMON_KFLAGS[@]}" -std=gnu11 -c "$OBJ/${NAME}_info.c" -o "$OBJ/${NAME}_info.o"

SRCS=("$ROOT/kext/src"/*.cpp)
printf '%s\0' "${SRCS[@]}" | xargs -0 -I{} -P"$JOBS" bash -c '
  src=$1; shift; out=$1; shift
  o="$out/$(basename "${src%.*}").o"
  xcrun clang++ "$@" -c "$src" -o "$o" || { echo "FAILED: $src" >&2; exit 255; }
' _ {} "$OBJ" \
  "${COMMON_KFLAGS[@]}" -fapple-kext -fno-rtti -fno-exceptions -std=gnu++17 \
  -I"$ROOT/kext/include" \
  -I"$ROOT/kext/include/vendor"

xcrun clang++ -arch x86_64 -mmacosx-version-min=$MINOS -isysroot "$SDKROOT" \
  -nostdlib -fapple-kext -static -Xlinker -kext \
  "$OBJ"/*.o "$KSDK/Library/x86_64/libkmod.a" \
  -o "$KEXT/Contents/MacOS/$NAME"

cp "$ROOT/kext/Info.plist" "$KEXT/Contents/Info.plist"
plutil -lint "$KEXT/Contents/Info.plist" >/dev/null
strip -x -T "$KEXT/Contents/MacOS/$NAME" 2>/dev/null || strip -x "$KEXT/Contents/MacOS/$NAME"
codesign -f -s - --timestamp=none "$KEXT"
codesign --verify --deep --strict "$KEXT"

if nm -mu "$KEXT/Contents/MacOS/$NAME" | grep -iE 'weak|chkstk'; then
  echo "ERROR: weak or chkstk symbols detected in $NAME.kext!" >&2
  exit 1
fi
echo "ZERO_WEAK_SYMBOLS"
dwarfdump --uuid "$KEXT/Contents/MacOS/$NAME"

echo "=== Building VideoToolbox verification tools ==="
xcrun clang++ -O2 -std=c++17 "$ROOT/tools/vt_av1_verify.cpp" \
  -framework CoreFoundation -framework CoreMedia -framework CoreVideo -framework IOSurface -framework VideoToolbox \
  -o "$TOOLS_OUT/vt_av1_verify"
xcrun clang++ -O2 -std=c++17 "$ROOT/tools/vt_stress.cpp" \
  -framework CoreFoundation -framework CoreMedia -framework CoreVideo -framework VideoToolbox \
  -o "$TOOLS_OUT/vt_stress"

echo "NVAV1_BUILD_OK"
