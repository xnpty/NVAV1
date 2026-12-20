//
// NVAV1Gpu.cpp
// NVAV1
//
// Standalone NVRMOpen-backed GPU memory, GPFIFO channel, and Copy Engine
// implementation for native macOS AV1 hardware decoding.
//

#include "NVAV1/NVAV1Gpu.hpp"

#include <string.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMapper.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>

namespace {

static constexpr uint32_t kHostMethodSetObject = 0x0000U;
static constexpr uint32_t kHostMethodNonStallIntr = 0x0020U;
static constexpr uint32_t kHostMethodMemOpA = 0x0028U;
static constexpr uint32_t kHostMethodSemAddrLo = 0x005CU;
static constexpr uint32_t kHostMethodWfi = 0x0078U;

static constexpr uint32_t kMemOpDOpMembar = (0x05U << 27);
static constexpr uint32_t kMemOpDOpL2SysmemInvalidate = (0x0EU << 27);
static constexpr uint32_t kMemOpDOpL2FlushDirty = (0x10U << 27);
static constexpr uint32_t kMemOpDOpL2SysmemNcohInvalidate = (0x11U << 27);

static constexpr uint32_t kClsGpfifoHopperA = 0xC86FU;
static constexpr uint32_t kClsGpfifoBlackwellA = 0xC96FU;
static constexpr uint32_t kClsCopyBlackwellB = 0xCAB5U;

static constexpr uint32_t kSubchMedia = 4U;
static constexpr uint32_t kCopyMethodLaunchDma = 0x0300U;
static constexpr uint32_t kCopyMethodOffsetInUpper = 0x0400U;
static constexpr uint32_t kCopyMethodOffsetOutUpper = 0x0408U;
static constexpr uint32_t kCopyMethodPitchIn = 0x0410U;
static constexpr uint32_t kCopyMethodLineLengthIn = 0x0418U;
static constexpr uint32_t kCopyMethodRemapConstA = 0x0700U;
static constexpr uint32_t kCopyMethodSetDstBlockSize = 0x070CU;
static constexpr uint32_t kCopyMethodSetSrcBlockSize = 0x0728U;
static constexpr uint32_t kCopyMethodSrcOriginX = 0x0744U;
static constexpr uint32_t kCopyMethodDstOriginX = 0x074CU;

static constexpr uint32_t kLaunchDmaPipelined = 0x1U;
static constexpr uint32_t kLaunchDmaNonPipelined = 0x2U;
static constexpr uint32_t kLaunchDmaFlushEnable = (1U << 2);
static constexpr uint32_t kLaunchDmaSrcPitch = (1U << 7);
static constexpr uint32_t kLaunchDmaDstPitch = (1U << 8);
static constexpr uint32_t kLaunchDmaMultiLine = (1U << 9);
static constexpr uint32_t kLaunchDmaRemapEnable = (1U << 10);

static constexpr uint32_t kRemapConstA4B = (4U << 0) | (4U << 4) | (4U << 8) | (4U << 12) | (3U << 16);
static constexpr uint32_t kRemapConstA1B = (4U << 0) | (6U << 4) | (6U << 8) | (6U << 12) | (0U << 16);

static constexpr uint32_t kSemExecReleaseWfi32 = 0x1U | (1U << 20);
static constexpr uint32_t kSemExecReleaseNoWfi32 = 0x1U;
static constexpr uint32_t kSemExecAcqCircGeq32 = 0x3U | (1U << 12);

static constexpr uint32_t kGpEntry1OpcodeSetPbExtBase = 0x4U;

static inline uint32_t makeIncMethodHeader(uint32_t subch, uint32_t byteOffset, uint32_t count) {
    return (0x1U << 29) | ((count & 0x1FFFU) << 16) | ((subch & 0x7U) << 13) | ((byteOffset >> 2) & 0xFFFU);
}

static inline uint32_t makeImmdMethodHeader(uint32_t subch, uint32_t byteOffset, uint32_t immVal) {
    return (0x4U << 29) | ((immVal & 0x1FFFU) << 16) | ((subch & 0x7U) << 13) | ((byteOffset >> 2) & 0xFFFU);
}

static inline void emitHostMemOp(uint32_t *pb, uint32_t &n, uint32_t memOpC, uint32_t memOpD) {
    pb[n++] = makeIncMethodHeader(0, kHostMethodMemOpA, 4);
    pb[n++] = 0U;
    pb[n++] = 0U;
    pb[n++] = memOpC;
    pb[n++] = memOpD;
}

static inline uint32_t encodeBlockSizeWord(uint8_t yLog2, uint8_t zLog2, uint8_t bwKind, bool isBlackwellB) {
    uint32_t v =
        ((static_cast<uint32_t>(yLog2) & 0xFU) << 4) | ((static_cast<uint32_t>(zLog2) & 0xFU) << 8) | (1U << 12);
    if (isBlackwellB)
        v |= (static_cast<uint32_t>(bwKind) & 0x3U) << 16;
    return v;
}

} // namespace

bool NVAV1GpuContext::supportsAv1(const NVRMGpuInfo &info) {
    if (!info.nvdecEngineCount || !info.classes.clsCopy || info.classes.clsNvdec < 0xC7B0U)
        return false;
    return info.arch == NVRM_ARCH_AMPERE || info.arch == NVRM_ARCH_ADA || info.arch == NVRM_ARCH_BLACKWELL;
}

IODMACommand *NVAV1GpuContext::createDmaCommand() const {
    IOMapper *mapper = (pciDevice != nullptr) ? IOMapper::copyMapperForDevice(pciDevice) : nullptr;
    IODMACommand *cmd =
        IODMACommand::withSpecification(kIODMACommandOutputHost64, 47, 0, IODMACommand::kMapped, 0, 4096, mapper);
    OSSafeReleaseNULL(mapper);
    return cmd;
}

void NVAV1GpuContext::notifyInterrupt() {
    __atomic_fetch_add(&waitEpoch, 1ULL, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&activeWaiters, __ATOMIC_SEQ_CST) != 0U)
        thread_wakeup(reinterpret_cast<event_t>(&waitEpoch));
}

void NVAV1GpuContext::waitProgress(uint64_t observedEpoch, uint64_t deadline) const {
    auto *self = const_cast<NVAV1GpuContext *>(this);
    __atomic_fetch_add(&self->activeWaiters, 1U, __ATOMIC_SEQ_CST);
    if (assert_wait_deadline(reinterpret_cast<event_t>(&self->waitEpoch), THREAD_UNINT, deadline) == THREAD_WAITING) {
        if (__atomic_load_n(&self->waitEpoch, __ATOMIC_ACQUIRE) != observedEpoch)
            thread_wakeup(reinterpret_cast<event_t>(&self->waitEpoch));
        thread_block(THREAD_CONTINUE_NULL);
    }
    __atomic_fetch_sub(&self->activeWaiters, 1U, __ATOMIC_SEQ_CST);
}

bool NVAV1GpuBuffer::allocate(NVRMOpenAdapter *rm, NVRMVASpaceHandle *vas, uint64_t sizeBytes, bool vidmem) {
    reset();
    if (!rm || !vas || !sizeBytes)
        return false;
    const uint64_t aligned = (sizeBytes + 4095ULL) & ~4095ULL;
    const uint32_t flags = vidmem ? NVRM_MEM_FLAG_VIDMEM
                                  : (NVRM_MEM_FLAG_SYSMEM | NVRM_MEM_FLAG_CACHED | NVRM_MEM_FLAG_GPU_CACHED);
    NVRMMemoryDesc desc {};
    if (nvrm_kpi_alloc_memory(rm, aligned, flags, &_mem, &desc) != kIOReturnSuccess || !_mem) {
        _mem = nullptr;
        return false;
    }
    if (nvrm_kpi_map_gpu_va(rm, vas, _mem, 0, 0, aligned, 0, &_gpuVa) != kIOReturnSuccess || !_gpuVa) {
        nvrm_kpi_free_memory(rm, _mem);
        _mem = nullptr;
        _gpuVa = 0;
        return false;
    }
    _rm = rm;
    _vas = vas;
    _cpu = desc.kernelCpuAddr;
    _length = aligned;
    if (_cpu && !vidmem)
        memset(_cpu, 0, aligned);
    return true;
}

void NVAV1GpuBuffer::reset() {
    if (_rm && _mem) {
        if (_vas && _gpuVa)
            nvrm_kpi_unmap_gpu_va(_rm, _vas, _mem, _gpuVa);
        nvrm_kpi_free_memory(_rm, _mem);
    }
    _rm = nullptr;
    _vas = nullptr;
    _mem = nullptr;
    _gpuVa = 0;
    _cpu = nullptr;
    _length = 0;
}

bool NVAV1GpuChannel::init(
    NVRMOpenAdapter *rm, NVRMVASpaceHandle *vas, uint32_t engineType, uint32_t objClass, uint32_t entries) {
    destroy();
    if (!rm || !vas || !objClass || !entries)
        return false;
    NVRMChannelCreateParams params {};
    params.gpfifoEntries = entries;
    params.engineType = engineType;
    params.vaspace = vas;
    if (nvrm_kpi_channel_alloc(rm, &params, &_ch, &_info) != kIOReturnSuccess || !_ch ||
        !_info.gpfifoCpuAddr || !_info.pushbufCpuAddr || !_info.pushbufGpuVa || !_info.gpfifoEntries) {
        destroy();
        return false;
    }
    _rm = rm;
    _engineType = engineType;
    _objClass = objClass;
    _gpPut = 0;
    _pbPos = 0;
    _extBase = 0;
    _extBaseValid = false;
    _needSubchBind = true;
    return true;
}

void NVAV1GpuChannel::destroy() {
    if (_rm && _ch)
        nvrm_kpi_channel_free(_rm, _ch);
    _rm = nullptr;
    _ch = nullptr;
    memset(&_info, 0, sizeof(_info));
    _gpPut = 0;
    _pbPos = 0;
    _extBase = 0;
    _extBaseValid = false;
    _needSubchBind = true;
}

void NVAV1GpuChannel::resetChannel() {
    if (_rm && _ch) {
        uint32_t gpGet = 0;
        nvrm_kpi_channel_reset(_rm, _ch, 0U, &gpGet);
        _gpPut = gpGet & (_info.gpfifoEntries ? (_info.gpfifoEntries - 1U) : 0U);
        _pbPos = 0;
        _extBaseValid = false;
        _needSubchBind = true;
    }
}

uint32_t *NVAV1GpuChannel::reservePushbuf(uint32_t dwords, uint64_t &outGpuVa) {
    if (!dwords || dwords > _info.pushbufDwords)
        return nullptr;
    if (_pbPos + dwords > _info.pushbufDwords)
        _pbPos = 0;
    const uint32_t start = _pbPos;
    _pbPos += dwords;
    outGpuVa = _info.pushbufGpuVa + static_cast<uint64_t>(start) * sizeof(uint32_t);
    return _info.pushbufCpuAddr + start;
}

IOReturn NVAV1GpuChannel::appendGpfifo(uint64_t gpuVa, uint32_t dwords, bool sync) {
    if (!_ch || !_info.gpfifoCpuAddr || !_info.gpfifoEntries || !gpuVa || !dwords)
        return kIOReturnBadArgument;
    auto *ring = static_cast<volatile uint64_t *>(_info.gpfifoCpuAddr);
    const uint32_t mask = _info.gpfifoEntries - 1U;
    const uint32_t extBase = static_cast<uint32_t>((gpuVa >> 40) & 0x1FFFFULL);
    if (_info.extendedBaseSupported && (!_extBaseValid || extBase != _extBase)) {
        const uint32_t extLo = (extBase & 0x1FFFFU) << 8;
        const uint32_t extHi = kGpEntry1OpcodeSetPbExtBase;
        ring[_gpPut & mask] = static_cast<uint64_t>(extLo) | (static_cast<uint64_t>(extHi) << 32);
        _gpPut = (_gpPut + 1U) & mask;
        _extBase = extBase;
        _extBaseValid = true;
    }
    const uint32_t lo = static_cast<uint32_t>(gpuVa & 0xFFFFFFFCULL);
    const uint32_t hi =
        static_cast<uint32_t>((gpuVa >> 32) & 0xFFULL) | ((dwords & 0x1FFFFFU) << 10) | (sync ? (1U << 31) : 0U);
    ring[_gpPut & mask] = static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
    _gpPut = (_gpPut + 1U) & mask;
    return kIOReturnSuccess;
}

IOReturn NVAV1GpuChannel::submitNvdec(uint64_t entryGpuVa,
                                      uint32_t entryDwords,
                                      uint64_t barrierSemVa,
                                      uint32_t barrierVal,
                                      uint64_t releaseSemVa,
                                      uint32_t releaseVal) {
    if (!_rm || !_ch || !entryGpuVa || !entryDwords || !releaseSemVa)
        return kIOReturnBadArgument;

    uint64_t preVa = 0;
    uint32_t *pre = reservePushbuf(20U, preVa);
    if (!pre)
        return kIOReturnNoSpace;
    uint32_t nPre = 0;
    if (_needSubchBind) {
        pre[nPre++] = makeIncMethodHeader(kSubchMedia, kHostMethodSetObject, 1);
        pre[nPre++] = _objClass;
    }
    if (barrierSemVa != 0ULL) {
        pre[nPre++] = makeIncMethodHeader(0, kHostMethodSemAddrLo, 5);
        pre[nPre++] = static_cast<uint32_t>(barrierSemVa & 0xFFFFFFFFULL);
        pre[nPre++] = static_cast<uint32_t>(barrierSemVa >> 32);
        pre[nPre++] = barrierVal;
        pre[nPre++] = 0U;
        pre[nPre++] = kSemExecAcqCircGeq32;
    }
    const uint32_t invOp =
        (_info.clsGpfifo >= kClsGpfifoBlackwellA) ? kMemOpDOpL2SysmemNcohInvalidate : kMemOpDOpL2SysmemInvalidate;
    emitHostMemOp(pre, nPre, 0U, invOp);

    uint64_t postVa = 0;
    uint32_t *post = reservePushbuf(16U, postVa);
    if (!post)
        return kIOReturnNoSpace;
    uint32_t nPost = 0;
    post[nPost++] = makeImmdMethodHeader(0, kHostMethodWfi, 1U);
    emitHostMemOp(post, nPost, 0U, kMemOpDOpL2FlushDirty);
    if (_info.clsGpfifo < kClsGpfifoBlackwellA)
        emitHostMemOp(post, nPost, 0U, kMemOpDOpMembar);
    post[nPost++] = makeIncMethodHeader(0, kHostMethodSemAddrLo, 5);
    post[nPost++] = static_cast<uint32_t>(releaseSemVa & 0xFFFFFFFFULL);
    post[nPost++] = static_cast<uint32_t>(releaseSemVa >> 32);
    post[nPost++] = releaseVal;
    post[nPost++] = 0U;
    post[nPost++] = (_info.clsGpfifo >= kClsGpfifoHopperA) ? kSemExecReleaseNoWfi32 : kSemExecReleaseWfi32;
    post[nPost++] = makeImmdMethodHeader(0, kHostMethodNonStallIntr, 0U);

    __atomic_thread_fence(__ATOMIC_RELEASE);
    IOReturn rc = appendGpfifo(preVa, nPre, true);
    if (rc == kIOReturnSuccess)
        rc = appendGpfifo(entryGpuVa, entryDwords, true);
    if (rc == kIOReturnSuccess)
        rc = appendGpfifo(postVa, nPost, true);
    if (rc == kIOReturnSuccess) {
        _needSubchBind = false;
        nvrm_kpi_channel_kick_doorbell(_rm, _ch, _gpPut);
    }
    return rc;
}

IOReturn NVAV1GpuChannel::submitCopyZero(uint64_t dstGpuVa,
                                         uint64_t sizeBytes,
                                         uint64_t releaseSemVa,
                                         uint32_t releaseVal) {
    if (!_rm || !_ch || !dstGpuVa || !sizeBytes || !releaseSemVa)
        return kIOReturnBadArgument;

    static constexpr uint32_t kMaxDim = 16384U;
    static constexpr uint64_t kChunkCap = static_cast<uint64_t>(kMaxDim) * static_cast<uint64_t>(kMaxDim) * 4ULL;
    const uint64_t fullChunks = (sizeBytes + kChunkCap - 1ULL) / kChunkCap;
    const uint32_t maxDwords = static_cast<uint32_t>(36U + fullChunks * 8U);

    uint64_t pbVa = 0;
    uint32_t *pb = reservePushbuf(maxDwords, pbVa);
    if (!pb)
        return kIOReturnNoSpace;
    uint32_t n = 0;

    if (_needSubchBind) {
        pb[n++] = makeIncMethodHeader(kSubchMedia, kHostMethodSetObject, 1);
        pb[n++] = _objClass;
    }

    uint64_t va = dstGpuVa;
    uint64_t rem = sizeBytes;
    const uint64_t misalign = va & 3ULL;
    if (misalign != 0ULL) {
        const uint64_t head = (4ULL - misalign < rem) ? (4ULL - misalign) : rem;
        const uint32_t headXfer =
            (head == rem) ? (kLaunchDmaNonPipelined | kLaunchDmaFlushEnable) : kLaunchDmaPipelined;
        pb[n++] = makeIncMethodHeader(kSubchMedia, kCopyMethodRemapConstA, 3);
        pb[n++] = 0U;
        pb[n++] = 0U;
        pb[n++] = kRemapConstA1B;
        pb[n++] = makeIncMethodHeader(kSubchMedia, kCopyMethodOffsetOutUpper, 6);
        pb[n++] = static_cast<uint32_t>(va >> 32);
        pb[n++] = static_cast<uint32_t>(va & 0xFFFFFFFFULL);
        pb[n++] = static_cast<uint32_t>(head);
        pb[n++] = static_cast<uint32_t>(head);
        pb[n++] = static_cast<uint32_t>(head);
        pb[n++] = 1U;
        pb[n++] = makeImmdMethodHeader(
            kSubchMedia, kCopyMethodLaunchDma, headXfer | kLaunchDmaSrcPitch | kLaunchDmaDstPitch | kLaunchDmaRemapEnable);
        va += head;
        rem -= head;
    }

    if (rem >= 4ULL) {
        pb[n++] = makeIncMethodHeader(kSubchMedia, kCopyMethodRemapConstA, 3);
        pb[n++] = 0U;
        pb[n++] = 0U;
        pb[n++] = kRemapConstA4B;
        pb[n++] = makeIncMethodHeader(kSubchMedia, kCopyMethodPitchIn, 2);
        pb[n++] = kMaxDim * 4U;
        pb[n++] = kMaxDim * 4U;

        while (rem >= 4ULL) {
            uint64_t w = 0;
            uint64_t h = 1;
            if (rem >= kChunkCap) {
                w = kMaxDim;
                h = kMaxDim;
            } else if (rem >= static_cast<uint64_t>(kMaxDim) * 4ULL) {
                w = kMaxDim;
                h = rem / (static_cast<uint64_t>(kMaxDim) * 4ULL);
            } else {
                w = rem / 4ULL;
                h = 1;
            }
            const uint64_t bytes = w * h * 4ULL;
            const uint32_t chunkXfer =
                (rem == bytes) ? (kLaunchDmaNonPipelined | kLaunchDmaFlushEnable) : kLaunchDmaPipelined;
            pb[n++] = makeIncMethodHeader(kSubchMedia, kCopyMethodOffsetOutUpper, 2);
            pb[n++] = static_cast<uint32_t>(va >> 32);
            pb[n++] = static_cast<uint32_t>(va & 0xFFFFFFFFULL);
            pb[n++] = makeIncMethodHeader(kSubchMedia, kCopyMethodLineLengthIn, 2);
            pb[n++] = static_cast<uint32_t>(w);
            pb[n++] = static_cast<uint32_t>(h);
            pb[n++] = makeImmdMethodHeader(kSubchMedia,
                                           kCopyMethodLaunchDma,
                                           chunkXfer | kLaunchDmaSrcPitch | kLaunchDmaDstPitch |
                                               kLaunchDmaRemapEnable | ((h > 1ULL) ? kLaunchDmaMultiLine : 0U));
            va += bytes;
            rem -= bytes;
        }
    }

    if (rem > 0ULL) {
        pb[n++] = makeIncMethodHeader(kSubchMedia, kCopyMethodRemapConstA, 3);
        pb[n++] = 0U;
        pb[n++] = 0U;
        pb[n++] = kRemapConstA1B;
        pb[n++] = makeIncMethodHeader(kSubchMedia, kCopyMethodOffsetOutUpper, 6);
        pb[n++] = static_cast<uint32_t>(va >> 32);
        pb[n++] = static_cast<uint32_t>(va & 0xFFFFFFFFULL);
        pb[n++] = static_cast<uint32_t>(rem);
        pb[n++] = static_cast<uint32_t>(rem);
        pb[n++] = static_cast<uint32_t>(rem);
        pb[n++] = 1U;
        pb[n++] = makeImmdMethodHeader(kSubchMedia,
                                       kCopyMethodLaunchDma,
                                       kLaunchDmaNonPipelined | kLaunchDmaFlushEnable | kLaunchDmaSrcPitch |
                                           kLaunchDmaDstPitch | kLaunchDmaRemapEnable);
    }

    if (_info.clsGpfifo >= kClsGpfifoHopperA)
        pb[n++] = makeImmdMethodHeader(0, kHostMethodWfi, 1U);
    pb[n++] = makeIncMethodHeader(0, kHostMethodSemAddrLo, 5);
    pb[n++] = static_cast<uint32_t>(releaseSemVa & 0xFFFFFFFFULL);
    pb[n++] = static_cast<uint32_t>(releaseSemVa >> 32);
    pb[n++] = releaseVal;
    pb[n++] = 0U;
    pb[n++] = (_info.clsGpfifo >= kClsGpfifoHopperA) ? kSemExecReleaseNoWfi32 : kSemExecReleaseWfi32;
    pb[n++] = makeImmdMethodHeader(0, kHostMethodNonStallIntr, 0U);

    __atomic_thread_fence(__ATOMIC_RELEASE);
    const IOReturn rc = appendGpfifo(pbVa, n, true);
    if (rc == kIOReturnSuccess) {
        _needSubchBind = false;
        nvrm_kpi_channel_kick_doorbell(_rm, _ch, _gpPut);
    }
    return rc;
}

IOReturn NVAV1GpuChannel::submitCopyDetile(uint64_t linearBaseVa,
                                           uint64_t tiledBaseVa,
                                           const NVAV1TexBlitDesc *blits,
                                           uint32_t blitCount,
                                           uint32_t clsCopy,
                                           uint64_t barrierSemVa,
                                           uint32_t barrierVal,
                                           uint64_t releaseSemVa,
                                           uint32_t releaseVal) {
    if (!_rm || !_ch || !linearBaseVa || !tiledBaseVa || !blits || !blitCount || !releaseSemVa)
        return kIOReturnBadArgument;

    const uint32_t maxDwords = 36U + blitCount * 20U;
    uint64_t pbVa = 0;
    uint32_t *pb = reservePushbuf(maxDwords, pbVa);
    if (!pb)
        return kIOReturnNoSpace;
    uint32_t n = 0;
    const bool isBlackwellB = (clsCopy >= kClsCopyBlackwellB);

    if (_needSubchBind) {
        pb[n++] = makeIncMethodHeader(kSubchMedia, kHostMethodSetObject, 1);
        pb[n++] = _objClass;
    }

    if (barrierSemVa != 0ULL) {
        pb[n++] = makeIncMethodHeader(0, kHostMethodSemAddrLo, 5);
        pb[n++] = static_cast<uint32_t>(barrierSemVa & 0xFFFFFFFFULL);
        pb[n++] = static_cast<uint32_t>(barrierSemVa >> 32);
        pb[n++] = barrierVal;
        pb[n++] = 0U;
        pb[n++] = kSemExecAcqCircGeq32;
    }

    uint32_t lastValidBlit = blitCount;
    for (uint32_t b = blitCount; b > 0U; --b) {
        if (blits[b - 1U].lineBytes && blits[b - 1U].heightEl) {
            lastValidBlit = b - 1U;
            break;
        }
    }

    for (uint32_t b = 0; b < blitCount; ++b) {
        const NVAV1TexBlitDesc &d = blits[b];
        if (!d.lineBytes || !d.heightEl)
            continue;
        const bool toTiled = (d.linearToTiled != 0);
        const uint64_t srcVa = toTiled ? (linearBaseVa + d.linearOffsetBytes) : (tiledBaseVa + d.tiledOffsetBytes);
        const uint64_t dstVa = toTiled ? (tiledBaseVa + d.tiledOffsetBytes) : (linearBaseVa + d.linearOffsetBytes);
        const uint32_t srcPitch = toTiled ? d.linearRowPitch : d.tiledRowPitch;
        const uint32_t dstPitch = toTiled ? d.tiledRowPitch : d.linearRowPitch;

        pb[n++] = makeIncMethodHeader(kSubchMedia, kCopyMethodOffsetInUpper, 8);
        pb[n++] = static_cast<uint32_t>(srcVa >> 32);
        pb[n++] = static_cast<uint32_t>(srcVa & 0xFFFFFFFFULL);
        pb[n++] = static_cast<uint32_t>(dstVa >> 32);
        pb[n++] = static_cast<uint32_t>(dstVa & 0xFFFFFFFFULL);
        pb[n++] = srcPitch;
        pb[n++] = dstPitch;
        pb[n++] = d.lineBytes;
        pb[n++] = d.heightEl;

        const uint32_t blkWord = encodeBlockSizeWord(d.yLog2, d.zLog2, d.blackwellGobKind, isBlackwellB);
        if (toTiled) {
            pb[n++] = makeIncMethodHeader(kSubchMedia, kCopyMethodSetDstBlockSize, 5);
            pb[n++] = blkWord;
            pb[n++] = d.tiledFullWidthBytes;
            pb[n++] = d.tiledFullHeightEl;
            pb[n++] = d.tiledDepthEl;
            pb[n++] = d.tiledLayer;
            pb[n++] = makeIncMethodHeader(kSubchMedia, kCopyMethodDstOriginX, 2);
            pb[n++] = d.tiledOriginXBytes;
            pb[n++] = d.tiledOriginYEl;
        } else {
            pb[n++] = makeIncMethodHeader(kSubchMedia, kCopyMethodSetSrcBlockSize, 5);
            pb[n++] = blkWord;
            pb[n++] = d.tiledFullWidthBytes;
            pb[n++] = d.tiledFullHeightEl;
            pb[n++] = d.tiledDepthEl;
            pb[n++] = d.tiledLayer;
            pb[n++] = makeIncMethodHeader(kSubchMedia, kCopyMethodSrcOriginX, 2);
            pb[n++] = d.tiledOriginXBytes;
            pb[n++] = d.tiledOriginYEl;
        }

        const uint32_t layoutBits = toTiled ? kLaunchDmaSrcPitch : kLaunchDmaDstPitch;
        const uint32_t xferFlags =
            (b == lastValidBlit) ? (kLaunchDmaNonPipelined | kLaunchDmaFlushEnable) : kLaunchDmaPipelined;
        pb[n++] = makeImmdMethodHeader(
            kSubchMedia, kCopyMethodLaunchDma, xferFlags | kLaunchDmaMultiLine | layoutBits);
    }

    pb[n++] = makeImmdMethodHeader(0, kHostMethodWfi, 1U);
    emitHostMemOp(pb, n, 0U, kMemOpDOpL2FlushDirty);
    if (_info.clsGpfifo < kClsGpfifoBlackwellA)
        emitHostMemOp(pb, n, 0U, kMemOpDOpMembar);
    pb[n++] = makeIncMethodHeader(0, kHostMethodSemAddrLo, 5);
    pb[n++] = static_cast<uint32_t>(releaseSemVa & 0xFFFFFFFFULL);
    pb[n++] = static_cast<uint32_t>(releaseSemVa >> 32);
    pb[n++] = releaseVal;
    pb[n++] = 0U;
    pb[n++] = (_info.clsGpfifo >= kClsGpfifoHopperA) ? kSemExecReleaseNoWfi32 : kSemExecReleaseWfi32;
    pb[n++] = makeImmdMethodHeader(0, kHostMethodNonStallIntr, 0U);

    __atomic_thread_fence(__ATOMIC_RELEASE);
    const IOReturn rc = appendGpfifo(pbVa, n, true);
    if (rc == kIOReturnSuccess) {
        _needSubchBind = false;
        nvrm_kpi_channel_kick_doorbell(_rm, _ch, _gpPut);
    }
    return rc;
}

bool NVAV1GpuRuntime::open(NVAV1GpuContext *ctx) {
    close();
    if (!ctx || !ctx->rm || __atomic_load_n(&ctx->sleeping, __ATOMIC_ACQUIRE))
        return false;
    _ctx = ctx;
    _generation = __atomic_load_n(&ctx->resetGen, __ATOMIC_ACQUIRE);
    if (nvrm_kpi_vaspace_alloc(ctx->rm, 0, kNVAV1VaSpaceSize, &_vas) != kIOReturnSuccess || !_vas) {
        close();
        return false;
    }
    if (!_semBuf.allocate(ctx->rm, _vas, 4096ULL, false) || !nvdecSemCpu() || !copySemCpu()) {
        close();
        return false;
    }
    if (!_nvdec.init(ctx->rm, _vas, NVRM_ENGINE_NVDEC, ctx->gpuInfo.classes.clsNvdec, 1024U) ||
        !_copy.init(ctx->rm, _vas, NVRM_ENGINE_COPY, ctx->gpuInfo.classes.clsCopy, 1024U)) {
        close();
        return false;
    }
    _nvdecStamp = 0;
    _copyStamp = 0;
    _failed = false;
    return true;
}

void NVAV1GpuRuntime::close() {
    if (_ctx && !_failed && !__atomic_load_n(&_ctx->sleeping, __ATOMIC_ACQUIRE)) {
        if (_copyStamp)
            (void)waitCopyStamp(_copyStamp, 500U);
        if (_nvdecStamp)
            (void)waitNvdecStamp(_nvdecStamp, 500U);
    }
    _copy.destroy();
    _nvdec.destroy();
    _semBuf.reset();
    if (_ctx && _ctx->rm && _vas) {
        nvrm_kpi_vaspace_free(_ctx->rm, _vas);
        _vas = nullptr;
    }
    _ctx = nullptr;
    _nvdecStamp = 0;
    _copyStamp = 0;
    _failed = false;
}

bool NVAV1GpuRuntime::isStale() const {
    if (_failed || !_ctx || !_ctx->rm || !_vas)
        return true;
    if (__atomic_load_n(&_ctx->sleeping, __ATOMIC_ACQUIRE) != 0U)
        return true;
    return __atomic_load_n(&_ctx->resetGen, __ATOMIC_ACQUIRE) != _generation;
}

IOReturn NVAV1GpuRuntime::waitSemaphore(volatile uint32_t *semCpu, uint32_t target, uint32_t timeoutMs) {
    if (!semCpu || !_ctx)
        return kIOReturnNotReady;
    for (unsigned spin = 0; spin < 256U; ++spin) {
        const uint32_t cur = __atomic_load_n(semCpu, __ATOMIC_ACQUIRE);
        if (static_cast<int32_t>(cur - target) >= 0)
            return kIOReturnSuccess;
        __builtin_ia32_pause();
    }

    uint64_t finalDeadline = 0;
    clock_interval_to_deadline(timeoutMs, kMillisecondScale, &finalDeadline);
    for (;;) {
        const uint64_t epoch = __atomic_load_n(&_ctx->waitEpoch, __ATOMIC_ACQUIRE);
        const uint32_t cur = __atomic_load_n(semCpu, __ATOMIC_ACQUIRE);
        if (static_cast<int32_t>(cur - target) >= 0)
            return kIOReturnSuccess;
        if (isStale())
            return kIOReturnAborted;
        uint64_t now = 0;
        clock_get_uptime(&now);
        if (now >= finalDeadline) {
            _failed = true;
            _nvdec.resetChannel();
            _copy.resetChannel();
            return kIOReturnTimeout;
        }
        uint64_t sliceDeadline = 0;
        clock_interval_to_deadline(2U, kMillisecondScale, &sliceDeadline);
        if (sliceDeadline > finalDeadline)
            sliceDeadline = finalDeadline;
        _ctx->waitProgress(epoch, sliceDeadline);
    }
}

IOReturn NVAV1GpuRuntime::zeroVram(uint64_t dstGpuVa, uint64_t bytes, uint32_t &outCopyStamp) {
    if (isStale())
        return kIOReturnNotReady;
    const uint32_t stamp = ++_copyStamp;
    const IOReturn rc = _copy.submitCopyZero(dstGpuVa, bytes, copySemVa(), stamp);
    if (rc != kIOReturnSuccess) {
        _failed = true;
        return rc;
    }
    outCopyStamp = stamp;
    return kIOReturnSuccess;
}

IOReturn NVAV1GpuRuntime::submitNvdec(uint64_t entryGpuVa,
                                      uint32_t entryDwords,
                                      uint32_t waitCopyStampVal,
                                      uint32_t &outNvdecStamp) {
    if (isStale())
        return kIOReturnNotReady;
    const uint32_t stamp = ++_nvdecStamp;
    const uint64_t barrierVa = waitCopyStampVal ? copySemVa() : 0ULL;
    const IOReturn rc = _nvdec.submitNvdec(entryGpuVa, entryDwords, barrierVa, waitCopyStampVal, nvdecSemVa(), stamp);
    if (rc != kIOReturnSuccess) {
        _failed = true;
        return rc;
    }
    outNvdecStamp = stamp;
    return kIOReturnSuccess;
}

IOReturn NVAV1GpuRuntime::detileAndWait(uint64_t linearBaseVa,
                                        uint64_t tiledBaseVa,
                                        const NVAV1TexBlitDesc *blits,
                                        uint32_t blitCount,
                                        uint32_t waitNvdecStampVal,
                                        uint32_t timeoutMs) {
    if (isStale())
        return kIOReturnNotReady;
    const uint32_t stamp = ++_copyStamp;
    const uint64_t barrierVa = waitNvdecStampVal ? nvdecSemVa() : 0ULL;
    const IOReturn rc = _copy.submitCopyDetile(linearBaseVa,
                                               tiledBaseVa,
                                               blits,
                                               blitCount,
                                               _ctx->gpuInfo.classes.clsCopy,
                                               barrierVa,
                                               waitNvdecStampVal,
                                               copySemVa(),
                                               stamp);
    if (rc != kIOReturnSuccess) {
        _failed = true;
        return rc;
    }
    return waitCopyStamp(stamp, timeoutMs);
}

IOReturn NVAV1GpuRuntime::waitCopyStamp(uint32_t target, uint32_t timeoutMs) {
    return waitSemaphore(copySemCpu(), target, timeoutMs);
}

IOReturn NVAV1GpuRuntime::waitNvdecStamp(uint32_t target, uint32_t timeoutMs) {
    return waitSemaphore(nvdecSemCpu(), target, timeoutMs);
}
