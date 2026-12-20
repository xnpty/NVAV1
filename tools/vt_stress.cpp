#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <vector>

struct Pkt { uint64_t pts; std::vector<uint8_t> data; };
static bool extractSeq(const std::vector<uint8_t> &p, std::vector<uint8_t> &out) {
    size_t pos = 0;
    while (pos < p.size()) {
        size_t s = pos; uint8_t h = p[pos++]; uint8_t t = (h >> 3) & 15;
        if (h & 4) pos++;
        size_t sz = 0;
        if (h & 2) { for (int i = 0; i < 8; ++i) { uint8_t b = p[pos++]; if (i < 5) sz |= size_t(b & 0x7f) << (i*7); if (!(b & 0x80)) break; } }
        else sz = p.size() - pos;
        if (t == 1) { out.assign(p.begin()+s, p.begin()+pos+sz); return true; }
        pos += sz;
    }
    return false;
}

struct RefFrame { std::vector<uint8_t> y, u, v; };
struct Ctx {
    size_t w = 0, h = 0, cw = 0, ch = 0, cycleFrames = 0;
    const std::vector<RefFrame> *refs = nullptr;
    std::mutex mu;
    int got = 0, errs = 0, badFrames = 0, maxDY = 0, maxDUV = 0;
};

static void cb(void *rc, void *, OSStatus st, VTDecodeInfoFlags, CVImageBufferRef img, CMTime pts, CMTime) {
    auto *ctx = static_cast<Ctx *>(rc);
    std::lock_guard<std::mutex> lk(ctx->mu);
    if (st != noErr || !img) {
        ctx->errs++;
        if (ctx->errs <= 8) printf("  CB_ERR st=%d pts=%lld\n", (int)st, (long long)pts.value);
        return;
    }
    CVPixelBufferLockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
    size_t gw = CVPixelBufferGetWidth(img), gh = CVPixelBufferGetHeight(img);
    if (gw != ctx->w || gh != ctx->h) {
        ctx->badFrames++;
        if (ctx->badFrames <= 5) printf("  DIM_MISMATCH pts=%lld got=%zux%zu want=%zux%zu\n", (long long)pts.value, gw, gh, ctx->w, ctx->h);
        CVPixelBufferUnlockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
        ctx->got++;
        return;
    }
    size_t idx = static_cast<size_t>(pts.value % static_cast<int64_t>(ctx->cycleFrames));
    const auto &rf = (*ctx->refs)[idx];
    auto *yb = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(img, 0);
    auto *uvb = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(img, 1);
    size_t ys = CVPixelBufferGetBytesPerRowOfPlane(img, 0), uvs = CVPixelBufferGetBytesPerRowOfPlane(img, 1);
    int fdY = 0, fdUV = 0;
    for (size_t r = 0; r < ctx->h; ++r) {
        const uint8_t *row = yb + r * ys;
        const uint8_t *ref = rf.y.data() + r * ctx->w;
        for (size_t c = 0; c < ctx->w; ++c) {
            int d = std::abs(int(row[c]) - int(ref[c]));
            if (d > fdY) fdY = d;
        }
    }
    for (size_t r = 0; r < ctx->ch; ++r) {
        const uint8_t *row = uvb + r * uvs;
        const uint8_t *ru = rf.u.data() + r * ctx->cw;
        const uint8_t *rv = rf.v.data() + r * ctx->cw;
        for (size_t c = 0; c < ctx->cw; ++c) {
            int du = std::abs(int(row[2 * c]) - int(ru[c]));
            int dv = std::abs(int(row[2 * c + 1]) - int(rv[c]));
            if (du > fdUV) fdUV = du;
            if (dv > fdUV) fdUV = dv;
        }
    }
    CVPixelBufferUnlockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
    if (fdY > ctx->maxDY) ctx->maxDY = fdY;
    if (fdUV > ctx->maxDUV) ctx->maxDUV = fdUV;
    if (fdY || fdUV) {
        ctx->badFrames++;
        if (ctx->badFrames <= 5) printf("  BAD_FRAME pts=%lld refIdx=%zu diff=%d/%d\n", (long long)pts.value, idx, fdY, fdUV);
    }
    ctx->got++;
}

int main(int argc, char **argv) {
    if (argc < 6) {
        fprintf(stderr, "Usage: %s <ivf> <ref.yuv> <loops> <async:0|1> <label>\n", argv[0]);
        return 2;
    }
    std::ifstream f(argv[1], std::ios::binary);
    uint8_t hdr[32];
    if (!f.read((char *)hdr, 32)) return 1;
    uint16_t w = hdr[12] | (hdr[13] << 8), h = hdr[14] | (hdr[15] << 8);
    std::vector<Pkt> pkts;
    while (true) {
        uint8_t fh[12];
        if (!f.read((char *)fh, 12)) break;
        uint32_t sz = fh[0] | (fh[1] << 8) | (fh[2] << 16) | (fh[3] << 24);
        Pkt p; memcpy(&p.pts, fh + 4, 8); p.data.resize(sz);
        if (!f.read((char *)p.data.data(), sz)) break;
        pkts.push_back(std::move(p));
    }
    int loops = atoi(argv[3]);
    bool asyncMode = atoi(argv[4]) != 0;
    size_t cw = (w + 1) / 2, ch = (h + 1) / 2;
    std::ifstream rf(argv[2], std::ios::binary);
    std::vector<RefFrame> refs;
    while (true) {
        RefFrame r; r.y.resize(size_t(w) * h); r.u.resize(cw * ch); r.v.resize(cw * ch);
        if (!rf.read((char *)r.y.data(), r.y.size())) break;
        if (!rf.read((char *)r.u.data(), r.u.size())) break;
        if (!rf.read((char *)r.v.data(), r.v.size())) break;
        refs.push_back(std::move(r));
    }
    if (refs.empty()) { fprintf(stderr, "Empty ref %s\n", argv[2]); return 1; }

    std::vector<uint8_t> seq; extractSeq(pkts[0].data, seq);
    std::vector<uint8_t> av1c = {0x81, 0x08, 0x0C, 0x00};
    av1c.insert(av1c.end(), seq.begin(), seq.end());
    CFDataRef d = CFDataCreate(nullptr, av1c.data(), av1c.size());
    const void *ak[1] = {CFSTR("av1C")}, *av[1] = {d};
    CFDictionaryRef atoms = CFDictionaryCreate(nullptr, ak, av, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void *ek[1] = {kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms}, *ev[1] = {atoms};
    CFDictionaryRef exts = CFDictionaryCreate(nullptr, ek, ev, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CMVideoFormatDescriptionRef fmt = nullptr;
    CMVideoFormatDescriptionCreate(nullptr, kCMVideoCodecType_AV1, w, h, exts, &fmt);
    const void *sk[1] = {kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder}, *sv[1] = {kCFBooleanTrue};
    CFDictionaryRef spec = CFDictionaryCreate(nullptr, sk, sv, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    int32_t pf = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    CFNumberRef pn = CFNumberCreate(nullptr, kCFNumberSInt32Type, &pf);
    CFDictionaryRef em = CFDictionaryCreate(nullptr, nullptr, nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void *dk[2] = {kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferIOSurfacePropertiesKey}, *dv[2] = {pn, em};
    CFDictionaryRef da = CFDictionaryCreate(nullptr, dk, dv, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    Ctx ctx;
    ctx.w = w; ctx.h = h; ctx.cw = cw; ctx.ch = ch;
    ctx.cycleFrames = refs.size();
    ctx.refs = &refs;
    VTDecompressionOutputCallbackRecord cbr {cb, &ctx};
    VTDecompressionSessionRef sess = nullptr;
    OSStatus cst = VTDecompressionSessionCreate(nullptr, fmt, spec, da, &cbr, &sess);
    if (cst != noErr || !sess) { printf("%-20s CREATE_FAIL st=%d\n", argv[5], (int)cst); return 1; }

    VTDecodeFrameFlags dflags = asyncMode ? kVTDecodeFrame_EnableAsynchronousDecompression : 0;
    for (int lp = 0; lp < loops; ++lp) {
        int64_t ptsBase = static_cast<int64_t>(lp) * static_cast<int64_t>(refs.size());
        for (auto &p : pkts) {
            CMBlockBufferRef bb = nullptr;
            CMBlockBufferCreateWithMemoryBlock(nullptr, p.data.data(), p.data.size(), kCFAllocatorNull, nullptr, 0, p.data.size(), 0, &bb);
            CMSampleBufferRef sb = nullptr;
            size_t ss = p.data.size();
            CMSampleTimingInfo ti {CMTimeMake(1, 30), CMTimeMake(ptsBase + static_cast<int64_t>(p.pts), 30), kCMTimeInvalid};
            CMSampleBufferCreate(nullptr, bb, true, nullptr, nullptr, fmt, 1, 1, &ti, 1, &ss, &sb);
            VTDecodeInfoFlags fl = 0;
            OSStatus dst = VTDecompressionSessionDecodeFrame(sess, sb, dflags, nullptr, &fl);
            if (dst != noErr) {
                std::lock_guard<std::mutex> lk(ctx.mu);
                ctx.errs++;
                if (ctx.errs <= 8) printf("  DEC_ERR st=%d pts=%lld\n", (int)dst, (long long)(ptsBase + p.pts));
            }
            CFRelease(sb); CFRelease(bb);
        }
    }
    VTDecompressionSessionWaitForAsynchronousFrames(sess);
    VTDecompressionSessionInvalidate(sess);
    CFRelease(sess);

    int want = loops * static_cast<int>(refs.size());
    printf("%-20s %s %ux%u got=%d/%d errs=%d bad=%d maxD=%d/%d\n",
           argv[5], asyncMode ? "ASYNC" : "SYNC ", w, h, ctx.got, want, ctx.errs, ctx.badFrames, ctx.maxDY, ctx.maxDUV);
    return (ctx.got == want && ctx.errs == 0 && ctx.badFrames == 0) ? 0 : 1;
}
