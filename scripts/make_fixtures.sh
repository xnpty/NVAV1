#!/bin/bash
set -euo pipefail

OUT="${1:-./fixtures}"
mkdir -p "$OUT"

for tool in ffmpeg aomenc aomdec; do
  if ! command -v "$tool" >/dev/null 2>&1; then
    echo "ERROR: missing '$tool'. Install with: brew install ffmpeg aom" >&2
    exit 1
  fi
done

gen_y4m() {
  local w=$1 h=$2 n=$3 fmt=$4 dst=$5
  ffmpeg -y -hide_banner -loglevel error \
    -f lavfi -i "testsrc2=size=${w}x${h}:rate=30:duration=$(awk "BEGIN{printf \"%.4f\", $n/30}")" \
    -frames:v "$n" -pix_fmt "$fmt" -f yuv4mpegpipe "$dst"
}

encode_and_ref() {
  local y4m=$1 ivf=$2 ref=$3; shift 3
  aomenc --quiet --ivf --cpu-used=6 --end-usage=q --cq-level=32 "$@" -o "$ivf" "$y4m"
  aomdec --rawvideo -o "$ref" "$ivf"
}

echo "=== Generating AV1 test vectors in $OUT ==="
gen_y4m 64   64   1  yuv420p     "$OUT/in_64.y4m"
gen_y4m 128  128  1  yuv420p     "$OUT/in_128.y4m"
gen_y4m 320  240  12 yuv420p     "$OUT/in_320_8b.y4m"
gen_y4m 320  240  24 yuv420p     "$OUT/in_320_bf.y4m"
gen_y4m 320  240  8  yuv420p10le "$OUT/in_320_10b.y4m"
gen_y4m 640  360  18 yuv420p     "$OUT/in_640.y4m"
gen_y4m 1920 1080 6  yuv420p     "$OUT/in_1080.y4m"

encode_and_ref "$OUT/in_64.y4m"      "$OUT/key64_8b.ivf"      "$OUT/ref_key64_8b.yuv"      --kf-max-dist=1
encode_and_ref "$OUT/in_128.y4m"     "$OUT/key128_8b.ivf"     "$OUT/ref_key128_8b.yuv"     --kf-max-dist=1 --sb-size=64
encode_and_ref "$OUT/in_128.y4m"     "$OUT/min128_sb128.ivf"  "$OUT/ref_min128_sb128.yuv"  --kf-max-dist=1 --sb-size=128
encode_and_ref "$OUT/in_320_8b.y4m"  "$OUT/gop320_8b.ivf"     "$OUT/ref_gop320_8b.yuv"     --lag-in-frames=0
encode_and_ref "$OUT/in_320_bf.y4m"  "$OUT/bframes320_8b.ivf" "$OUT/ref_bframes320_8b.yuv" --lag-in-frames=12 --enable-order-hint=1
encode_and_ref "$OUT/in_320_10b.y4m" "$OUT/gop320_10b.ivf"    "$OUT/ref_gop320_10b.yuv"    --bit-depth=10 --input-bit-depth=10 --lag-in-frames=0
encode_and_ref "$OUT/in_320_8b.y4m"  "$OUT/grain320_8b.ivf"   "$OUT/ref_grain320_8b.yuv"   --denoise-noise-level=16 --lag-in-frames=0
encode_and_ref "$OUT/in_640.y4m"     "$OUT/tiles640_8b.ivf"   "$OUT/ref_tiles640_8b.yuv"   --tile-columns=1 --tile-rows=1 --limit=6
encode_and_ref "$OUT/in_640.y4m"     "$OUT/feat_aq1.ivf"      "$OUT/ref_feat_aq1.yuv"      --aq-mode=1 --lag-in-frames=8
encode_and_ref "$OUT/in_1080.y4m"    "$OUT/hd1080_8b.ivf"     "$OUT/ref_hd1080_8b.yuv"     --tile-columns=1 --enable-global-motion=1 --lag-in-frames=4

rm -f "$OUT"/in_*.y4m
echo "FIXTURES_READY: $OUT"
