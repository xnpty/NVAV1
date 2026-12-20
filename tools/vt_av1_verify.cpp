#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurface.h>
#include <VideoToolbox/VideoToolbox.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

struct IvfPacket {
    uint64_t pts = 0;
    std::vector<uint8_t> data;
};

struct IvfFile {
    uint16_t width = 0;
    uint16_t height = 0;
    std::vector<IvfPacket> packets;
};

static bool readIvf(const std::string &path, IvfFile &out) {
    std::ifstream f(path, std::ios::binary);
    if (!f)
        return false;
    uint8_t hdr[32];
    if (!f.read(reinterpret_cast<char *>(hdr), 32) || std::memcmp(hdr, "DKIF", 4) != 0)
        return false;
    out.width = static_cast<uint16_t>(hdr[12] | (hdr[13] << 8));
    out.height = static_cast<uint16_t>(hdr[14] | (hdr[15] << 8));
    while (true) {
        uint8_t fh[12];
        if (!f.read(reinterpret_cast<char *>(fh), 12))
            break;
        uint32_t sz = static_cast<uint32_t>(fh[0]) | (static_cast<uint32_t>(fh[1]) << 8) |
                      (static_cast<uint32_t>(fh[2]) << 16) | (static_cast<uint32_t>(fh[3]) << 24);
        uint64_t pts = 0;
        std::memcpy(&pts, fh + 4, 8);
        IvfPacket pkt;
        pkt.pts = pts;
        pkt.data.resize(sz);
        if (sz > 0 && !f.read(reinterpret_cast<char *>(pkt.data.data()), sz))
            return false;
        out.packets.push_back(std::move(pkt));
    }
    return !out.packets.empty();
}

static bool extractSeqHdrObu(const std::vector<uint8_t> &pkt, std::vector<uint8_t> &out) {
    size_t pos = 0;
    while (pos < pkt.size()) {
        const size_t start = pos;
        const uint8_t h = pkt[pos++];
        if (h & 0x80U)
            return false;
        const uint8_t obuType = (h >> 3) & 0x0FU;
        const bool hasExt = (h & 0x04U) != 0;
        const bool hasSize = (h & 0x02U) != 0;
        if (hasExt) {
            if (pos >= pkt.size())
                return false;
            pos++;
        }
        size_t payloadSize = 0;
        if (hasSize) {
            bool done = false;
            for (unsigned i = 0; i < 8 && pos < pkt.size(); ++i) {
                uint8_t b = pkt[pos++];
                if (i < 5)
                    payloadSize |= static_cast<size_t>(b & 0x7FU) << (i * 7);
                if (!(b & 0x80U)) {
                    done = true;
                    break;
                }
            }
            if (!done)
                return false;
        } else {
            payloadSize = pkt.size() - pos;
        }
        if (payloadSize > pkt.size() - pos)
            return false;
        const size_t end = pos + payloadSize;
        if (obuType == 1) {
            out.assign(pkt.begin() + start, pkt.begin() + end);
            return true;
        }
        pos = end;
    }
    return false;
}

struct DecodedFrame {
    int64_t pts = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t pixFmt = 0;
    uint32_t surfId = 0;
    OSStatus status = noErr;
    std::vector<uint8_t> yuv420; // I420 (8-bit: uint8, 10-bit: uint16 LE 0..1023)
};

struct SessionCtx {
    std::mutex mu;
    int bitDepth = 8;
    std::vector<DecodedFrame> frames;
    int errCount = 0;
};

static void vtCallback(void *refcon, void *, OSStatus status, VTDecodeInfoFlags,
                       CVImageBufferRef imageBuffer, CMTime pts, CMTime) {
    auto *ctx = static_cast<SessionCtx *>(refcon);
    DecodedFrame df;
    df.pts = pts.value;
    df.status = status;
    if (status != noErr || !imageBuffer) {
        std::lock_guard<std::mutex> lk(ctx->mu);
        ctx->errCount++;
        std::fprintf(stderr, "  [VT cb ERR] status=%d image=%p pts=%lld\n",
                     static_cast<int>(status), static_cast<void *>(imageBuffer), static_cast<long long>(pts.value));
        return;
    }
    CVPixelBufferLockBaseAddress(imageBuffer, kCVPixelBufferLock_ReadOnly);
    df.width = static_cast<uint32_t>(CVPixelBufferGetWidth(imageBuffer));
    df.height = static_cast<uint32_t>(CVPixelBufferGetHeight(imageBuffer));
    df.pixFmt = CVPixelBufferGetPixelFormatType(imageBuffer);
    if (IOSurfaceRef s = CVPixelBufferGetIOSurface(imageBuffer))
        df.surfId = IOSurfaceGetID(s);

    const uint32_t w = df.width, h = df.height;
    const uint32_t cw = (w + 1) >> 1, ch = (h + 1) >> 1;
    const auto *yBase = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(imageBuffer, 0));
    const auto *uvBase = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(imageBuffer, 1));
    const size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(imageBuffer, 0);
    const size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(imageBuffer, 1);

    if (ctx->bitDepth > 8) {
        const size_t ySamples = static_cast<size_t>(w) * h;
        const size_t uvSamples = static_cast<size_t>(cw) * ch;
        df.yuv420.resize((ySamples + 2 * uvSamples) * 2);
        auto *dstY = reinterpret_cast<uint16_t *>(df.yuv420.data());
        auto *dstU = dstY + ySamples;
        auto *dstV = dstU + uvSamples;
        for (uint32_t r = 0; r < h; ++r) {
            const auto *row = reinterpret_cast<const uint16_t *>(yBase + r * yStride);
            for (uint32_t c = 0; c < w; ++c)
                dstY[r * w + c] = static_cast<uint16_t>(row[c] >> 6);
        }
        for (uint32_t r = 0; r < ch; ++r) {
            const auto *row = reinterpret_cast<const uint16_t *>(uvBase + r * uvStride);
            for (uint32_t c = 0; c < cw; ++c) {
                dstU[r * cw + c] = static_cast<uint16_t>(row[2 * c] >> 6);
                dstV[r * cw + c] = static_cast<uint16_t>(row[2 * c + 1] >> 6);
            }
        }
    } else {
        const size_t yBytes = static_cast<size_t>(w) * h;
        const size_t uvBytes = static_cast<size_t>(cw) * ch;
        df.yuv420.resize(yBytes + 2 * uvBytes);
        uint8_t *dstY = df.yuv420.data();
        uint8_t *dstU = dstY + yBytes;
        uint8_t *dstV = dstU + uvBytes;
        for (uint32_t r = 0; r < h; ++r)
            std::memcpy(dstY + r * w, yBase + r * yStride, w);
        for (uint32_t r = 0; r < ch; ++r) {
            const uint8_t *row = uvBase + r * uvStride;
            for (uint32_t c = 0; c < cw; ++c) {
                dstU[r * cw + c] = row[2 * c];
                dstV[r * cw + c] = row[2 * c + 1];
            }
        }
    }
    CVPixelBufferUnlockBaseAddress(imageBuffer, kCVPixelBufferLock_ReadOnly);

    std::lock_guard<std::mutex> lk(ctx->mu);
    ctx->frames.push_back(std::move(df));
}

static double calcPsnr(uint64_t sumSq, uint64_t n, double maxVal) {
    if (sumSq == 0)
        return 999.99;
    const double mse = static_cast<double>(sumSq) / static_cast<double>(n);
    return 10.0 * std::log10((maxVal * maxVal) / mse);
}

struct TestCase {
    const char *name;
    const char *ivf;
    const char *refYuv;
    int bitDepth;
    bool asyncMode;
    bool requireHw;
    bool expectCreateFail;
    double minPsnrY;
    double minPsnrUV;
    int maxDiffY;
    int maxDiffUV;
};

static bool runCase(const std::string &dir, const TestCase &tc) {
    IvfFile ivf;
    if (!readIvf(dir + "/" + tc.ivf, ivf)) {
        std::printf("[FAIL] %-22s cannot read %s\n", tc.name, tc.ivf);
        return false;
    }
    std::vector<uint8_t> seqObu;
    if (!extractSeqHdrObu(ivf.packets[0].data, seqObu)) {
        std::printf("[FAIL] %-22s no SeqHdr OBU in pkt 0\n", tc.name);
        return false;
    }

    // Build av1C box: marker=1,version=1; profile=0,level=8; high_bitdepth=(bd>8), subsampling_xy=11
    const uint8_t byte2 = tc.bitDepth > 8 ? 0x4CU : 0x0CU;
    std::vector<uint8_t> av1c = {0x81, 0x08, byte2, 0x00};
    av1c.insert(av1c.end(), seqObu.begin(), seqObu.end());

    CFDataRef av1cData = CFDataCreate(kCFAllocatorDefault, av1c.data(), static_cast<CFIndex>(av1c.size()));
    const void *atomKeys[1] = {CFSTR("av1C")};
    const void *atomVals[1] = {av1cData};
    CFDictionaryRef atoms = CFDictionaryCreate(kCFAllocatorDefault, atomKeys, atomVals, 1,
                                               &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void *extKeys[1] = {kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms};
    const void *extVals[1] = {atoms};
    CFDictionaryRef exts = CFDictionaryCreate(kCFAllocatorDefault, extKeys, extVals, 1,
                                              &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    CMVideoFormatDescriptionRef fmt = nullptr;
    OSStatus st = CMVideoFormatDescriptionCreate(kCFAllocatorDefault, kCMVideoCodecType_AV1,
                                                 ivf.width, ivf.height, exts, &fmt);
    CFRelease(exts);
    CFRelease(atoms);
    CFRelease(av1cData);
    if (st != noErr || !fmt) {
        std::printf("[FAIL] %-22s CMVideoFormatDescriptionCreate st=%d\n", tc.name, static_cast<int>(st));
        return false;
    }

    CFDictionaryRef spec = nullptr;
    if (tc.requireHw) {
        const void *specKeys[1] = {kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder};
        const void *specVals[1] = {kCFBooleanTrue};
        spec = CFDictionaryCreate(kCFAllocatorDefault, specKeys, specVals, 1,
                                  &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    }

    int32_t pixFmt = tc.bitDepth > 8 ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
                                     : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    CFNumberRef pixNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &pixFmt);
    CFDictionaryRef emptyDict = CFDictionaryCreate(kCFAllocatorDefault, nullptr, nullptr, 0,
                                                   &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void *dstKeys[2] = {kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferIOSurfacePropertiesKey};
    const void *dstVals[2] = {pixNum, emptyDict};
    CFDictionaryRef dstAttrs = CFDictionaryCreate(kCFAllocatorDefault, dstKeys, dstVals, 2,
                                                  &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    SessionCtx ctx;
    ctx.bitDepth = tc.bitDepth;
    VTDecompressionOutputCallbackRecord cb {vtCallback, &ctx};
    VTDecompressionSessionRef sess = nullptr;
    st = VTDecompressionSessionCreate(kCFAllocatorDefault, fmt, spec, dstAttrs, &cb, &sess);

    CFRelease(dstAttrs);
    CFRelease(emptyDict);
    CFRelease(pixNum);
    if (spec)
        CFRelease(spec);

    if (tc.expectCreateFail) {
        if (sess) {
            VTDecompressionSessionInvalidate(sess);
            CFRelease(sess);
        }
        CFRelease(fmt);
        const bool ok = (st != noErr);
        std::printf("[%s] %-22s (%ux%u RequireHW=1 expected reject) createSt=%d\n",
                    ok ? "PASS" : "FAIL", tc.name, ivf.width, ivf.height, static_cast<int>(st));
        return ok;
    }

    if (st != noErr || !sess) {
        CFRelease(fmt);
        std::printf("[FAIL] %-22s VTDecompressionSessionCreate st=%d\n", tc.name, static_cast<int>(st));
        return false;
    }

    Boolean usingHw = false;
    CFTypeRef hwVal = nullptr;
    if (VTSessionCopyProperty(sess, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
                              kCFAllocatorDefault, &hwVal) == noErr && hwVal) {
        usingHw = CFBooleanGetValue(static_cast<CFBooleanRef>(hwVal));
        CFRelease(hwVal);
    }

    const auto t0 = std::chrono::steady_clock::now();
    bool decodeCallOk = true;
    const VTDecodeFrameFlags dflags = tc.asyncMode ? kVTDecodeFrame_EnableAsynchronousDecompression : 0;
    for (size_t i = 0; i < ivf.packets.size(); ++i) {
        auto &p = ivf.packets[i];
        CMBlockBufferRef block = nullptr;
        CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, p.data.data(), p.data.size(),
                                           kCFAllocatorNull, nullptr, 0, p.data.size(), 0, &block);
        CMSampleBufferRef sbuf = nullptr;
        const size_t sampleSize = p.data.size();
        CMSampleTimingInfo timing {CMTimeMake(1, 30), CMTimeMake(static_cast<int64_t>(p.pts), 30), kCMTimeInvalid};
        CMSampleBufferCreate(kCFAllocatorDefault, block, true, nullptr, nullptr, fmt, 1, 1, &timing, 1, &sampleSize, &sbuf);
        VTDecodeInfoFlags outFlags = 0;
        OSStatus dst = VTDecompressionSessionDecodeFrame(sess, sbuf, dflags, nullptr, &outFlags);
        if (dst != noErr) {
            std::fprintf(stderr, "  [VT decode ERR] %s pkt=%zu st=%d\n", tc.name, i, static_cast<int>(dst));
            decodeCallOk = false;
        }
        if (sbuf)
            CFRelease(sbuf);
        if (block)
            CFRelease(block);
    }
    VTDecompressionSessionWaitForAsynchronousFrames(sess);
    const auto t1 = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    VTDecompressionSessionInvalidate(sess);
    CFRelease(sess);
    CFRelease(fmt);

    // Load reference YUV
    std::ifstream rf(dir + "/" + tc.refYuv, std::ios::binary);
    if (!rf) {
        std::printf("[FAIL] %-22s cannot read ref %s\n", tc.name, tc.refYuv);
        return false;
    }
    rf.seekg(0, std::ios::end);
    const size_t refSz = static_cast<size_t>(rf.tellg());
    rf.seekg(0, std::ios::beg);
    std::vector<uint8_t> ref(refSz);
    rf.read(reinterpret_cast<char *>(ref.data()), static_cast<std::streamsize>(refSz));

    const uint32_t w = ivf.width, h = ivf.height;
    const uint32_t cw = (w + 1) >> 1, ch = (h + 1) >> 1;
    const size_t bps = tc.bitDepth > 8 ? 2 : 1;
    const size_t yBytes = static_cast<size_t>(w) * h * bps;
    const size_t uvBytes = static_cast<size_t>(cw) * ch * bps;
    const size_t frameBytes = yBytes + 2 * uvBytes;
    const size_t refFrames = frameBytes ? (refSz / frameBytes) : 0;

    // Sort decoded frames by PTS (presentation order, matching aomdec output)
    std::sort(ctx.frames.begin(), ctx.frames.end(),
              [](const DecodedFrame &a, const DecodedFrame &b) { return a.pts < b.pts; });

    double minPY = 999.99, minPU = 999.99, minPV = 999.99;
    int maxDY = 0, maxDUV = 0;
    const size_t cmpN = std::min(ctx.frames.size(), refFrames);
    const double maxVal = tc.bitDepth > 8 ? 1023.0 : 255.0;
    for (size_t fi = 0; fi < cmpN; ++fi) {
        const auto &df = ctx.frames[fi];
        if (df.yuv420.size() != frameBytes) {
            decodeCallOk = false;
            continue;
        }
        const uint8_t *refP = ref.data() + fi * frameBytes;
        uint64_t sqY = 0, sqU = 0, sqV = 0;
        if (tc.bitDepth > 8) {
            const auto *gy = reinterpret_cast<const uint16_t *>(df.yuv420.data());
            const auto *gu = gy + static_cast<size_t>(w) * h;
            const auto *gv = gu + static_cast<size_t>(cw) * ch;
            const auto *ry = reinterpret_cast<const uint16_t *>(refP);
            const auto *ru = ry + static_cast<size_t>(w) * h;
            const auto *rv = ru + static_cast<size_t>(cw) * ch;
            for (size_t k = 0; k < static_cast<size_t>(w) * h; ++k) {
                int d = std::abs(static_cast<int>(gy[k]) - static_cast<int>(ry[k]));
                if (d > maxDY) maxDY = d;
                sqY += static_cast<uint64_t>(d) * d;
            }
            for (size_t k = 0; k < static_cast<size_t>(cw) * ch; ++k) {
                int du = std::abs(static_cast<int>(gu[k]) - static_cast<int>(ru[k]));
                int dv = std::abs(static_cast<int>(gv[k]) - static_cast<int>(rv[k]));
                if (du > maxDUV) maxDUV = du;
                if (dv > maxDUV) maxDUV = dv;
                sqU += static_cast<uint64_t>(du) * du;
                sqV += static_cast<uint64_t>(dv) * dv;
            }
        } else {
            const uint8_t *gy = df.yuv420.data();
            const uint8_t *gu = gy + static_cast<size_t>(w) * h;
            const uint8_t *gv = gu + static_cast<size_t>(cw) * ch;
            const uint8_t *ry = refP;
            const uint8_t *ru = ry + static_cast<size_t>(w) * h;
            const uint8_t *rv = ru + static_cast<size_t>(cw) * ch;
            for (size_t k = 0; k < static_cast<size_t>(w) * h; ++k) {
                int d = std::abs(static_cast<int>(gy[k]) - static_cast<int>(ry[k]));
                if (d > maxDY) maxDY = d;
                sqY += static_cast<uint64_t>(d) * d;
            }
            for (size_t k = 0; k < static_cast<size_t>(cw) * ch; ++k) {
                int du = std::abs(static_cast<int>(gu[k]) - static_cast<int>(ru[k]));
                int dv = std::abs(static_cast<int>(gv[k]) - static_cast<int>(rv[k]));
                if (du > maxDUV) maxDUV = du;
                if (dv > maxDUV) maxDUV = dv;
                sqU += static_cast<uint64_t>(du) * du;
                sqV += static_cast<uint64_t>(dv) * dv;
            }
        }
        minPY = std::min(minPY, calcPsnr(sqY, static_cast<size_t>(w) * h, maxVal));
        minPU = std::min(minPU, calcPsnr(sqU, static_cast<size_t>(cw) * ch, maxVal));
        minPV = std::min(minPV, calcPsnr(sqV, static_cast<size_t>(cw) * ch, maxVal));
    }

    const bool hwMatch = tc.requireHw ? (usingHw == 1) : (usingHw == 0);
    const bool ok = decodeCallOk && ctx.errCount == 0 && hwMatch &&
                    ctx.frames.size() == refFrames && refFrames > 0 &&
                    minPY >= tc.minPsnrY && minPU >= tc.minPsnrUV && minPV >= tc.minPsnrUV &&
                    maxDY <= tc.maxDiffY && maxDUV <= tc.maxDiffUV;

    std::printf("[%s] %-22s %4ux%-4u %2db %-5s HW=%d frames=%zu/%zu PSNR=%.2f/%.2f/%.2f maxD=%d/%d (%.1f ms)\n",
                ok ? "PASS" : "FAIL", tc.name, w, h, tc.bitDepth, tc.asyncMode ? "async" : "sync",
                usingHw ? 1 : 0, ctx.frames.size(), refFrames, minPY, minPU, minPV, maxDY, maxDUV, ms);
    return ok;
}

int main(int argc, char **argv) {
    const std::string dir = (argc > 1) ? argv[1] : "./fixtures";
    const Boolean h264 = VTIsHardwareDecodeSupported(kCMVideoCodecType_H264);
    const Boolean hevc = VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC);
    const Boolean av1 = VTIsHardwareDecodeSupported(kCMVideoCodecType_AV1);
    std::printf("VTIsHardwareDecodeSupported: avc1=%d hvc1=%d av01=%d\n", h264, hevc, av1);
    if (!av1) {
        std::fprintf(stderr, "FATAL: VTIsHardwareDecodeSupported('av01') == 0\n");
        return 1;
    }

    const TestCase cases[] = {
        {"key128_8b",        "key128_8b.ivf",       "ref_key128_8b.yuv",       8,  false, true,  false, 999.0, 999.0, 0, 0},
        {"min128_sb128",     "min128_sb128.ivf",    "ref_min128_sb128.yuv",    8,  false, true,  false, 999.0, 999.0, 0, 0},
        {"gop320_8b_sync",   "gop320_8b.ivf",       "ref_gop320_8b.yuv",       8,  false, true,  false, 999.0, 999.0, 0, 0},
        {"gop320_8b_async",  "gop320_8b.ivf",       "ref_gop320_8b.yuv",       8,  true,  true,  false, 999.0, 999.0, 0, 0},
        {"tiles640_8b",      "tiles640_8b.ivf",     "ref_tiles640_8b.yuv",     8,  true,  true,  false, 999.0, 999.0, 0, 0},
        {"bframes320_sync",  "bframes320_8b.ivf",   "ref_bframes320_8b.yuv",   8,  false, true,  false, 999.0, 999.0, 0, 0},
        {"bframes320_async", "bframes320_8b.ivf",   "ref_bframes320_8b.yuv",   8,  true,  true,  false, 999.0, 999.0, 0, 0},
        {"gop320_10b",       "gop320_10b.ivf",      "ref_gop320_10b.yuv",      10, true,  true,  false, 999.0, 999.0, 0, 0},
        {"grain320_8b",      "grain320_8b.ivf",     "ref_grain320_8b.yuv",     8,  true,  true,  false, 999.0,  60.0, 0, 1},
        {"feat_aq1",         "feat_aq1.ivf",        "ref_feat_aq1.yuv",        8,  true,  true,  false, 999.0, 999.0, 0, 0},
        {"hd1080_8b",        "hd1080_8b.ivf",       "ref_hd1080_8b.yuv",       8,  true,  true,  false, 999.0, 999.0, 0, 0},
        {"key64_hw_reject",  "key64_8b.ivf",        "ref_key64_8b.yuv",        8,  false, true,  true,  0.0,   0.0,   0, 0},
    };

    int passed = 0, total = 0;
    for (const auto &tc : cases) {
        std::ifstream probe(dir + "/" + tc.ivf, std::ios::binary);
        if (!probe.good())
            continue;
        total++;
        if (runCase(dir, tc))
            passed++;
    }
    if (total == 0) {
        std::fprintf(stderr, "No fixtures found in '%s'. Run scripts/make_fixtures.sh first.\n", dir.c_str());
        return 2;
    }
    std::printf("\n=== SUMMARY: %d / %d PASSED ===\n", passed, total);
    return (passed == total) ? 0 : 1;
}
