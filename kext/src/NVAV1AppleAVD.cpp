//
// NVAV1AppleAVD.cpp
// NVAV1
//
// Standalone native macOS AppleAVD AV1-only VideoToolbox bridge backed by
// NVIDIA NVDEC (0xC7B0 / 0xC9B0+) via NVRMOpen public KPI (v12+).
//
// Copyright © 2026 Anh Tài (xnpty). All rights reserved.
//

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>

#include "NVAV1/IOSurfaceABI.hpp"
#include "NVAV1/NVAV1Decode.hpp"
#include "NVAV1/NVAV1Gpu.hpp"

namespace {

static IOPMPowerState kAvdPowerStates[2] = {
    {kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
};

static IOSurfaceRoot *copyIOSurfaceRoot() {
    OSDictionary *matching = IOService::serviceMatching("IOSurfaceRoot");
    if (!matching)
        return nullptr;
    OSIterator *iter = IOService::getMatchingServices(matching);
    matching->release();
    if (!iter)
        return nullptr;
    IOSurfaceRoot *root = nullptr;
    if (OSObject *obj = iter->getNextObject()) {
        if (auto *svc = OSDynamicCast(IOService, obj)) {
            svc->retain();
            root = static_cast<IOSurfaceRoot *>(svc);
        }
    }
    iter->release();
    return root;
}

class NVAv1AvdSession final {
    NVAV1GpuRuntime runtime {};
    NVAV1GpuBuffer upload {};
    NVAV1GpuBuffer dpb {};
    NVAV1Layout layout {};
    NVAV1Tracker tracker {};
    NVAV1Tracker nextTracker {};
    NVAV1Frame frame {};
    NVAV1Plan plan {};
    NVAV1GrainScratch grainScratch {};
    uint16_t sessionW = 0;
    uint16_t sessionH = 0;
    uint8_t sessionDepth = 0;

public:
    NVAv1AvdSession() { tracker.reset(); }
    ~NVAv1AvdSession() { closeSession(); }

    bool open(NVAV1GpuContext *ctx) { return runtime.open(ctx); }

    void closeSession() {
        dpb.reset();
        upload.reset();
        runtime.close();
        tracker.reset();
        sessionW = 0;
        sessionH = 0;
        sessionDepth = 0;
    }

    bool isStale() const { return runtime.isStale(); }

    // Advance AV1 DPB tracker for show_existing_frame (cmdStatus == 0x33) without touching NVDEC or any IOSurface.
    bool commitShowExisting(task_t clientTask, uint64_t bitstreamVA, uint32_t bitstreamLen) {
        if (!dpb.address() || !bitstreamVA || !bitstreamLen || bitstreamLen > kNVAV1MaxStream)
            return true;
        if (isStale())
            return false;

        const uint32_t padded = ((bitstreamLen + 255U) & ~255U) + 64U;
        const uint32_t allocSz = (static_cast<uint32_t>(sizeof(NVVideoAv1Upload)) + padded + 4095U) & ~4095U;
        if (allocSz > upload.length()) {
            if (!upload.allocate(runtime.rm(), runtime.vas(), allocSz, false))
                return false;
        }

        auto *stream = static_cast<uint8_t *>(upload.bytes()) + sizeof(NVVideoAv1Upload);
        IOMemoryDescriptor *bsMd = IOMemoryDescriptor::withAddressRange(bitstreamVA, bitstreamLen, kIODirectionOut, clientTask);
        if (!bsMd)
            return false;
        bool readOk = false;
        if (bsMd->prepare(kIODirectionOut) == kIOReturnSuccess) {
            readOk = (bsMd->readBytes(0, stream, bitstreamLen) == bitstreamLen);
            bsMd->complete(kIODirectionOut);
        }
        bsMd->release();
        if (!readOk)
            return false;

        NVAV1Picture pic {};
        pic.sessionWidth = sessionW;
        pic.sessionHeight = sessionH;
        pic.bitDepth = sessionDepth;
        pic.flags = kNVAV1FlagApplyFilmGrain;
        pic.streamBytes = bitstreamLen;
        const NVAV1Admit admitSession {sessionW, sessionH, sessionDepth, 1U};
        uint32_t tileBytes = 0;
        if (nextTracker.admit(pic, stream, bitstreamLen, tracker, admitSession, frame, plan, tileBytes) &&
            frame.showExistingFrame) {
            tracker = nextTracker;
        }
        return true;
    }

    bool decodeObuFrame(task_t clientTask,
                        uint64_t bitstreamVA,
                        uint32_t bitstreamLen,
                        IOSurface *dstSurf,
                        uint16_t hintW,
                        uint16_t hintH,
                        uint8_t hintDepth) {
        if (isStale() || !dstSurf || !bitstreamVA || !bitstreamLen || bitstreamLen > kNVAV1MaxStream)
            return false;

        const uint32_t padded = ((bitstreamLen + 255U) & ~255U) + 64U;
        const uint32_t allocSz = (static_cast<uint32_t>(sizeof(NVVideoAv1Upload)) + padded + 4095U) & ~4095U;
        if (allocSz > upload.length()) {
            if (!upload.allocate(runtime.rm(), runtime.vas(), allocSz, false))
                return false;
        }

        auto *stream = static_cast<uint8_t *>(upload.bytes()) + sizeof(NVVideoAv1Upload);
        IOMemoryDescriptor *bsMd = IOMemoryDescriptor::withAddressRange(bitstreamVA, bitstreamLen, kIODirectionOut, clientTask);
        if (!bsMd)
            return false;
        bool readOk = false;
        if (bsMd->prepare(kIODirectionOut) == kIOReturnSuccess) {
            readOk = (bsMd->readBytes(0, stream, bitstreamLen) == bitstreamLen);
            bsMd->complete(kIODirectionOut);
        }
        bsMd->release();
        if (!readOk)
            return false;
        memset(stream + bitstreamLen, 0, padded - bitstreamLen);

        NVAV1SeqHeader peekSeq {};
        const bool hasSeq = NVAV1Tracker::peekSequenceHeader(stream, bitstreamLen, peekSeq);
        uint16_t wantW = sessionW;
        uint16_t wantH = sessionH;
        uint8_t wantDepth = sessionDepth;
        if (hasSeq) {
            wantW = static_cast<uint16_t>(peekSeq.maxWidth);
            wantH = static_cast<uint16_t>(peekSeq.maxHeight);
            wantDepth = peekSeq.bitDepth;
        } else if (!dpb.address()) {
            return false;
        }
        (void)hintW;
        (void)hintH;
        (void)hintDepth;

        if (!dpb.address() || wantW != sessionW || wantH != sessionH || wantDepth != sessionDepth) {
            if (dpb.address()) {
                dpb.reset();
                tracker.reset();
            }
            if (!layout.derive(wantW, wantH, wantDepth))
                return false;
            sessionW = wantW;
            sessionH = wantH;
            sessionDepth = wantDepth;
        }

        NVAV1Picture pic {};
        pic.sessionWidth = sessionW;
        pic.sessionHeight = sessionH;
        pic.width = 0;
        pic.height = 0;
        pic.profile = 0;
        pic.bitDepth = sessionDepth;
        pic.flags = kNVAV1FlagApplyFilmGrain;
        pic.streamBytes = bitstreamLen;

        const NVAV1Admit admitSession {sessionW, sessionH, sessionDepth, 1U};
        uint32_t tileBytes = 0;
        if (!nextTracker.admit(pic, stream, bitstreamLen, tracker, admitSession, frame, plan, tileBytes))
            return false;

        const uint32_t surfW = static_cast<uint32_t>(dstSurf->getWidth());
        const uint32_t surfH = static_cast<uint32_t>(dstSurf->getHeight());
        const uint32_t pixFmt = dstSurf->getPixelFormat();
        const bool fmtOk = (sessionDepth > 8) ? (pixFmt == 'x420' || pixFmt == 'xf20')
                                              : (pixFmt == '420v' || pixFmt == '420f');
        if (!fmtOk || dstSurf->getPlaneCount() != 2U || surfW < 16U || surfH < 16U) {
            IOLog("NVAV1: unsupported dst surface fmt=0x%08x planes=%u %ux%u depth=%u\n",
                  pixFmt, static_cast<unsigned>(dstSurf->getPlaneCount()), surfW, surfH, sessionDepth);
            return false;
        }

        IOMemoryDescriptor *surfMd = dstSurf->getMemoryDescriptor();
        if (!surfMd)
            return false;
        const uint64_t mdLen = surfMd->getLength();
        const size_t base = dstSurf->getClientAlignedOffset();
        const size_t allocSize = dstSurf->getAllocSize();
        const uint32_t copyW = surfW < plan.outputWidth ? surfW : plan.outputWidth;
        const uint32_t copyH = surfH < plan.outputHeight ? surfH : plan.outputHeight;
        if (!copyW || !copyH)
            return false;

        NVAV1TexBlitDesc blits[2] {};
        uint64_t copyEnd = 0;
        for (unsigned i = 0; i < 2U; ++i) {
            const size_t pOff = dstSurf->getPlaneOffset(i);
            const size_t pSize = dstSurf->getPlaneSize(i);
            const size_t pPitch = dstSurf->getPlaneBytesPerRow(i);
            const uint32_t elemBytes = layout.bps << i;
            const uint32_t pCopyW = (copyW + i) >> i;
            const uint32_t pCopyH = (copyH + i) >> i;
            if (dstSurf->getPlaneBytesPerElement(i) != elemBytes ||
                !pPitch ||
                pPitch < static_cast<uint64_t>(pCopyW) * elemBytes ||
                pPitch > UINT32_MAX ||
                pCopyH > pSize / pPitch ||
                pOff > allocSize ||
                pSize > allocSize - pOff ||
                base > mdLen ||
                pOff > mdLen - base ||
                pSize > mdLen - base - pOff) {
                IOLog("NVAV1: invalid dst plane %u bpe=%zu(want %u) pitch=%zu off=%zu sz=%zu base=%zu alloc=%zu mdLen=%llu\n",
                      i, dstSurf->getPlaneBytesPerElement(i), elemBytes, pPitch, pOff, pSize, base, allocSize,
                      static_cast<unsigned long long>(mdLen));
                return false;
            }
            auto &d = blits[i];
            d.linearOffsetBytes = base + pOff;
            d.linearRowPitch = static_cast<uint32_t>(pPitch);
            d.tiledOffsetBytes = static_cast<uint64_t>(plan.outputSlot) * layout.stride + (i ? layout.lumaBytes : 0ULL);
            d.tiledRowPitch = layout.pitch;
            d.tiledFullWidthBytes = layout.pitch;
            d.tiledFullHeightEl = layout.alignedH >> i;
            d.tiledDepthEl = 1U;
            d.lineBytes = pCopyW * elemBytes;
            d.heightEl = pCopyH;
            d.yLog2 = 1U;
            d.blackwellGobKind = static_cast<uint8_t>(elemBytes == 1U ? 1U : elemBytes == 2U ? 2U : 0U);
            const uint64_t planeEnd = d.linearOffsetBytes + static_cast<uint64_t>(d.linearRowPitch) * d.heightEl;
            if (planeEnd > copyEnd)
                copyEnd = planeEnd;
        }

        const uint64_t mapBytes = (copyEnd + 4095ULL) & ~4095ULL;
        const uint32_t pageCount = static_cast<uint32_t>(mapBytes >> 12);
        if (!pageCount || copyEnd > mdLen || pageCount > (64U * 1024U)) {
            IOLog("NVAV1: dst bounds fail copyEnd=%llu mdLen=%llu pages=%u\n",
                  static_cast<unsigned long long>(copyEnd), static_cast<unsigned long long>(mdLen), pageCount);
            return false;
        }

        // Allocate and clear VRAM DPB on first frame (or after dynamic resolution change).
        uint32_t zeroStamp = 0;
        if (!dpb.address()) {
            if (!dpb.allocate(runtime.rm(), runtime.vas(), layout.bytes, true))
                return false;
            if (runtime.zeroVram(dpb.address(), dpb.length(), zeroStamp) != kIOReturnSuccess)
                return false;
        }

        // Submit NVDEC 0xC7B0 / 0xC9B0+ AV1 decode unless show_existing_frame.
        uint32_t nvdecStamp = 0;
        auto *buffer = static_cast<NVVideoAv1Upload *>(upload.bytes());
        if (!plan.showExisting) {
            if (tileBytes < padded)
                memset(stream + tileBytes, 0, padded - tileBytes);
            buffer->pack(frame, nextTracker.state(), plan, layout, tileBytes, grainScratch);
            const uint32_t words = buffer->encode(
                plan, layout, upload.address(), upload.address() + sizeof(NVVideoAv1Upload), dpb.address());
            if (!words)
                return false;
            if (runtime.submitNvdec(upload.address() + offsetof(NVVideoAv1Upload, commands), words, zeroStamp, nvdecStamp) !=
                kIOReturnSuccess)
                return false;
        }

        // Pin destination IOSurface pages via VT-d/DMAR-safe IODMACommand and Copy Engine detile.
        if (surfMd->prepare(kIODirectionInOut) != kIOReturnSuccess)
            return false;
        IODMACommand *dmaCmd = runtime.ctx()->createDmaCommand();
        if (!dmaCmd || dmaCmd->setMemoryDescriptor(surfMd, true) != kIOReturnSuccess) {
            OSSafeReleaseNULL(dmaCmd);
            surfMd->complete(kIODirectionInOut);
            return false;
        }
        auto *pages = static_cast<uint64_t *>(IOMalloc(sizeof(uint64_t) * pageCount));
        if (!pages) {
            dmaCmd->clearMemoryDescriptor(true);
            dmaCmd->release();
            surfMd->complete(kIODirectionInOut);
            return false;
        }
        uint64_t dmaOff = 0;
        uint32_t rem = pageCount;
        uint64_t *dstPage = pages;
        bool segOk = true;
        IODMACommand::Segment64 segs[16];
        while (rem) {
            UInt64 nextOff = dmaOff;
            UInt32 nSeg = rem < 16U ? rem : 16U;
            if (dmaCmd->gen64IOVMSegments(&nextOff, segs, &nSeg) != kIOReturnSuccess ||
                !nSeg || nSeg > 16U || nextOff <= dmaOff) {
                segOk = false;
                break;
            }
            for (UInt32 i = 0; i < nSeg && rem; ++i) {
                if (!segs[i].fIOVMAddr || !segs[i].fLength) {
                    segOk = false;
                    break;
                }
                const uint64_t avail = (segs[i].fLength + 4095ULL) >> 12;
                if ((segs[i].fLength & 4095ULL) && avail < rem) {
                    segOk = false;
                    break;
                }
                const uint32_t take = avail < rem ? static_cast<uint32_t>(avail) : rem;
                const uint64_t baseAddr = segs[i].fIOVMAddr & ~4095ULL;
                for (uint32_t j = 0; j < take; ++j)
                    *dstPage++ = baseAddr + (static_cast<uint64_t>(j) << 12);
                dmaOff += static_cast<uint64_t>(take) << 12;
                rem -= take;
                if (segs[i].fLength & 4095ULL)
                    break;
            }
            if (!segOk)
                break;
        }

        NVRMOpenAdapter *rm = runtime.rm();
        NVRMMemoryHandle *surfRm = nullptr;
        IOReturn importRc = kIOReturnError;
        if (segOk) {
            importRc = nvrm_kpi_import_phys_memory_owned(
                rm, pages, pageCount, NVRM_MEM_FLAG_SYSMEM | NVRM_MEM_FLAG_CACHED | NVRM_MEM_FLAG_GPU_CACHED, &surfRm);
        } else {
            IOFree(pages, sizeof(uint64_t) * pageCount);
        }

        uint64_t surfGpuVa = 0;
        bool copyOk = false;
        if (importRc == kIOReturnSuccess && surfRm != nullptr) {
            if (nvrm_kpi_map_gpu_va(rm, runtime.vas(), surfRm, 0, 0, mapBytes, 0, &surfGpuVa) == kIOReturnSuccess &&
                surfGpuVa) {
                copyOk = (runtime.detileAndWait(surfGpuVa, dpb.address(), blits, 2U, nvdecStamp) == kIOReturnSuccess);
                nvrm_kpi_unmap_gpu_va(rm, runtime.vas(), surfRm, surfGpuVa);
            }
            nvrm_kpi_free_memory(rm, surfRm);
        }

        dmaCmd->clearMemoryDescriptor(true);
        dmaCmd->release();
        surfMd->complete(kIODirectionInOut);

        if (!copyOk)
            return false;

        const auto *vbuf = static_cast<const volatile NVVideoAv1Upload *>(upload.bytes());
        const bool hwOk = plan.showExisting ||
                          (vbuf->completed == 1U &&
                           vbuf->status.error_status == 0U &&
                           vbuf->status.slice_header_error_code == 0U);
        if (!hwOk) {
            IOLog("NVAV1: NVDEC AV1 frame error comp=%u err=0x%x slErr=0x%x\n",
                  static_cast<unsigned>(vbuf->completed),
                  static_cast<unsigned>(vbuf->status.error_status),
                  static_cast<unsigned>(vbuf->status.slice_header_error_code));
            return false;
        }

        tracker = nextTracker;
        return true;
    }
};

} // namespace

class AppleAVD : public IOService {
    OSDeclareDefaultStructors(AppleAVD);
    NVAV1GpuContext _gpu {};
    IOSurfaceRoot *_surfaceRoot = nullptr;
    bool _eventCbRegistered = false;
    bool _pmJoined = false;

    static void onRmEvent(void *context, uint32_t engineMask);

public:
    NVAV1GpuContext *gpuContext() { return &_gpu; }
    IOSurfaceRoot *surfaceRoot() const { return _surfaceRoot; }

    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) APPLE_KEXT_OVERRIDE;
    IOReturn newUserClient(task_t owningTask,
                           void *securityID,
                           UInt32 type,
                           OSDictionary *properties,
                           IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};

class AppleAVDUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleAVDUserClient);

    struct AvdMemMapping {
        uint32_t id;
        uint32_t devHandle;
        uint32_t surfaceID;
        uint32_t memType;
        uint32_t mapFlags;
        uint32_t size;
        uint64_t userVA;
        uint64_t iova;
        IOBufferMemoryDescriptor *kernBuf;
        IOMemoryMap *userMap;
        bool active;
    };
    static constexpr uint32_t kMaxMappings = 256;

    void releaseMapping(AvdMemMapping &m) {
        OSSafeReleaseNULL(m.userMap);
        OSSafeReleaseNULL(m.kernBuf);
        m.active = false;
    }

    void releaseAllMappings() {
        for (uint32_t i = 0; i < kMaxMappings; ++i)
            releaseMapping(_mappings[i]);
        OSSafeReleaseNULL(_sel0ScratchMap);
        OSSafeReleaseNULL(_sel0ScratchBuf);
        _sel0ScratchVA = 0;
        _pendingOutputSurfID = 0;
    }

    void closeAv1Session() {
        if (_av1Session) {
            delete _av1Session;
            _av1Session = nullptr;
        }
    }

    uint64_t ensureSel0Scratch(uint32_t sz = 393216U) {
        if (_sel0ScratchVA) {
            if (_sel0ScratchBuf) {
                if (void *kp = _sel0ScratchBuf->getBytesNoCopy())
                    memset(kp, 0, _sel0ScratchBuf->getLength());
            }
            return _sel0ScratchVA;
        }
        if (!_task)
            return 0;
        _sel0ScratchBuf = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared, sz, 4096);
        if (!_sel0ScratchBuf)
            return 0;
        if (void *kp = _sel0ScratchBuf->getBytesNoCopy())
            memset(kp, 0, sz);
        _sel0ScratchMap = _sel0ScratchBuf->createMappingInTask(_task, 0, kIOMapAnywhere);
        if (!_sel0ScratchMap) {
            OSSafeReleaseNULL(_sel0ScratchBuf);
            return 0;
        }
        _sel0ScratchVA = _sel0ScratchMap->getAddress();
        return _sel0ScratchVA;
    }

    IOLock *_lock = nullptr;
    task_t _task = nullptr;
    AppleAVD *_provider = nullptr;
    UInt32 _type = 0;
    io_user_reference_t _asyncRef[kOSAsyncRef64Count] {};
    bool _hasAsyncRef = false;
    uint16_t _hintW = 0;
    uint16_t _hintH = 0;
    uint8_t _hintDepth = 8;
    uint32_t _nextMemId = 1;
    uint32_t _pendingOutputSurfID = 0;
    NVAv1AvdSession *_av1Session = nullptr;
    IOBufferMemoryDescriptor *_sel0ScratchBuf = nullptr;
    IOMemoryMap *_sel0ScratchMap = nullptr;
    uint64_t _sel0ScratchVA = 0;
    AvdMemMapping _mappings[kMaxMappings] {};
    uint8_t _cmdIn[3072] {};

public:
    bool initWithTask(task_t owningTask,
                      void *securityToken,
                      UInt32 type,
                      OSDictionary *properties) APPLE_KEXT_OVERRIDE;
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    void free() APPLE_KEXT_OVERRIDE;
    IOReturn clientClose() APPLE_KEXT_OVERRIDE;
    IOReturn externalMethod(uint32_t selector,
                            IOExternalMethodArguments *arguments,
                            IOExternalMethodDispatch *dispatch,
                            OSObject *target,
                            void *reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleAVD, IOService);
OSDefineMetaClassAndStructors(AppleAVDUserClient, IOUserClient);

static OSDictionary *makeAv1Caps() {
    OSDictionary *root = OSDictionary::withCapacity(3);
    OSArray *profiles = OSArray::withCapacity(1);
    OSDictionary *details = OSDictionary::withCapacity(1);
    OSDictionary *levelDict = OSDictionary::withCapacity(1);
    OSNumber *prof0 = OSNumber::withNumber(0ULL, 32);
    OSNumber *maxLevel = OSNumber::withNumber(17ULL, 32);
    OSNumber *rating = OSNumber::withNumber(400ULL, 32);
    bool ok = root && profiles && details && levelDict && prof0 && maxLevel && rating &&
              profiles->setObject(prof0) &&
              levelDict->setObject("VTMaxDecodeLevel", maxLevel) &&
              details->setObject("0", levelDict) &&
              root->setObject("VTSupportedProfileArray", profiles) &&
              root->setObject("VTPerProfileDetails", details) &&
              root->setObject("VTRating", rating);
    OSSafeReleaseNULL(rating);
    OSSafeReleaseNULL(maxLevel);
    OSSafeReleaseNULL(prof0);
    OSSafeReleaseNULL(levelDict);
    OSSafeReleaseNULL(details);
    OSSafeReleaseNULL(profiles);
    if (!ok)
        OSSafeReleaseNULL(root);
    return root;
}

void AppleAVD::onRmEvent(void *context, uint32_t engineMask) {
    auto *self = static_cast<AppleAVD *>(context);
    if (!self)
        return;
    if (engineMask & NVRM_EVENT_MASK_RC_ERROR)
        __atomic_fetch_add(&self->_gpu.resetGen, 1U, __ATOMIC_SEQ_CST);
    self->_gpu.notifyInterrupt();
}

bool AppleAVD::start(IOService *provider) {
    if (!IOService::start(provider))
        return false;

    const uint32_t kpiVer = nvrm_kpi_get_version();
    if (kpiVer < kNVAV1MinKpiVersion) {
        IOLog("NVAV1: NVRMOpen KPI version %u is too old (need >= %u)\n", kpiVer, kNVAV1MinKpiVersion);
        return false;
    }

    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider->getProvider());
    NVRMOpenAdapter *rm = nullptr;
    if (pci) {
        rm = nvrm_kpi_lookup_adapter_by_bdf(0, pci->getBusNumber(), pci->getDeviceNumber(), pci->getFunctionNumber());
    }
    if (!rm)
        rm = nvrm_kpi_lookup_adapter_by_index(0);
    if (!rm) {
        IOLog("NVAV1: failed to locate NVRMOpenAdapter\n");
        return false;
    }

    // Padded query buffer for forward/backward compatibility across NVRMOpen KPI v12 and v13+.
    union {
        NVRMGpuInfo info;
        uint8_t pad[512];
    } infoBuf {};
    if (nvrm_kpi_get_gpu_info(rm, &infoBuf.info) != kIOReturnSuccess) {
        IOLog("NVAV1: nvrm_kpi_get_gpu_info failed\n");
        return false;
    }
    if (!NVAV1GpuContext::supportsAv1(infoBuf.info)) {
        IOLog("NVAV1: GPU %s (arch=0x%x nvdec=0x%x) does not support AV1 hardware decode\n",
              infoBuf.info.chipName, static_cast<unsigned>(infoBuf.info.arch), infoBuf.info.classes.clsNvdec);
        return false;
    }

    _gpu.rm = rm;
    _gpu.pciDevice = pci;
    if (_gpu.pciDevice)
        _gpu.pciDevice->retain();
    _gpu.gpuInfo = infoBuf.info;
    _gpu.resetGen = 1U;
    _gpu.sleeping = 0U;

    if (nvrm_kpi_register_event_cb(rm, &AppleAVD::onRmEvent, this) == kIOReturnSuccess)
        _eventCbRegistered = true;

    // Join IOKit power tree for S3 sleep/wake without clobbering NVGeForce's single-slot PM hook.
    PMinit();
    provider->joinPMtree(this);
    if (registerPowerDriver(this, kAvdPowerStates, 2) == kIOReturnSuccess)
        _pmJoined = true;

    _surfaceRoot = copyIOSurfaceRoot();
    setProperty("IOUserClientClass", "AppleAVDUserClient");
    setProperty("AVCSupported", 0xFFFFFFFFULL, 32);
    setProperty("NVAV1ChipName", _gpu.gpuInfo.chipName);
    setProperty("NVAV1NvdecClass", static_cast<uint64_t>(_gpu.gpuInfo.classes.clsNvdec), 32);
    if (OSDictionary *caps = makeAv1Caps()) {
        setProperty("IOAVDAV1DecodeCapabilities", caps);
        caps->release();
    }
    registerService();
    IOLog("NVAV1: published native AppleAVD AV1 decoder on %s (nvdec=0x%x copy=0x%x kpi=%u surfaceRoot=%d)\n",
          _gpu.gpuInfo.chipName, _gpu.gpuInfo.classes.clsNvdec, _gpu.gpuInfo.classes.clsCopy, kpiVer,
          _surfaceRoot ? 1 : 0);
    return true;
}

IOReturn AppleAVD::setPowerState(unsigned long powerStateOrdinal, IOService *) {
    if (powerStateOrdinal == 0UL) {
        __atomic_store_n(&_gpu.sleeping, 1U, __ATOMIC_RELEASE);
        __atomic_fetch_add(&_gpu.resetGen, 1U, __ATOMIC_SEQ_CST);
        _gpu.notifyInterrupt();
    } else {
        __atomic_store_n(&_gpu.sleeping, 0U, __ATOMIC_RELEASE);
    }
    return kIOPMAckImplied;
}

void AppleAVD::stop(IOService *provider) {
    __atomic_store_n(&_gpu.sleeping, 1U, __ATOMIC_RELEASE);
    __atomic_fetch_add(&_gpu.resetGen, 1U, __ATOMIC_SEQ_CST);
    _gpu.notifyInterrupt();
    if (_eventCbRegistered && _gpu.rm) {
        nvrm_kpi_unregister_event_cb(_gpu.rm, &AppleAVD::onRmEvent, this);
        _eventCbRegistered = false;
    }
    if (_pmJoined) {
        PMstop();
        _pmJoined = false;
    }
    OSSafeReleaseNULL(_surfaceRoot);
    OSSafeReleaseNULL(_gpu.pciDevice);
    _gpu.rm = nullptr;
    IOService::stop(provider);
}

IOReturn AppleAVD::newUserClient(task_t owningTask,
                                 void *securityID,
                                 UInt32 type,
                                 OSDictionary *properties,
                                 IOUserClient **handler) {
    if (!handler)
        return kIOReturnBadArgument;
    auto *uc = new AppleAVDUserClient();
    if (!uc)
        return kIOReturnNoMemory;
    if (!uc->initWithTask(owningTask, securityID, type, properties) || !uc->attach(this) || !uc->start(this)) {
        uc->detach(this);
        uc->release();
        return kIOReturnError;
    }
    *handler = uc;
    return kIOReturnSuccess;
}

bool AppleAVDUserClient::initWithTask(task_t owningTask,
                                      void *securityToken,
                                      UInt32 type,
                                      OSDictionary *properties) {
    if (!IOUserClient::initWithTask(owningTask, securityToken, type, properties))
        return false;
    _lock = IOLockAlloc();
    if (!_lock)
        return false;
    _task = owningTask;
    _type = type;
    return true;
}

bool AppleAVDUserClient::start(IOService *provider) {
    if (!IOUserClient::start(provider))
        return false;
    _provider = OSDynamicCast(AppleAVD, provider);
    return _provider != nullptr;
}

void AppleAVDUserClient::stop(IOService *provider) {
    if (_lock)
        IOLockLock(_lock);
    closeAv1Session();
    releaseAllMappings();
    _hasAsyncRef = false;
    _provider = nullptr;
    if (_lock)
        IOLockUnlock(_lock);
    IOUserClient::stop(provider);
}

void AppleAVDUserClient::free() {
    if (_lock) {
        IOLockFree(_lock);
        _lock = nullptr;
    }
    IOUserClient::free();
}

IOReturn AppleAVDUserClient::clientClose() {
    if (_lock)
        IOLockLock(_lock);
    _hasAsyncRef = false;
    closeAv1Session();
    releaseAllMappings();
    if (_lock)
        IOLockUnlock(_lock);
    terminate();
    return kIOReturnSuccess;
}

static void writeStructOut(IOExternalMethodArguments *args, const void *src, uint32_t len) {
    if (args->structureOutput && args->structureOutputSize >= len) {
        memcpy(args->structureOutput, src, len);
        args->structureOutputSize = len;
    } else if (args->structureOutputDescriptor &&
               args->structureOutputDescriptor->getLength() >= len) {
        args->structureOutputDescriptor->writeBytes(0, src, len);
    }
}

static void zeroStructOut(IOExternalMethodArguments *args, uint32_t outSize) {
    if (args->structureOutput && outSize > 0) {
        memset(args->structureOutput, 0, outSize);
        args->structureOutputSize = outSize;
    } else if (args->structureOutputDescriptor && outSize > 0) {
        uint8_t zeros[256] {};
        uint32_t pos = 0;
        while (pos < outSize) {
            const uint32_t chunk = (outSize - pos) < sizeof(zeros) ? (outSize - pos) : static_cast<uint32_t>(sizeof(zeros));
            args->structureOutputDescriptor->writeBytes(pos, zeros, chunk);
            pos += chunk;
        }
    }
}

static uint32_t readStructIn(IOExternalMethodArguments *args, void *dst, uint32_t cap) {
    uint32_t inSize = args->structureInputSize;
    if (args->structureInputDescriptor)
        inSize = static_cast<uint32_t>(args->structureInputDescriptor->getLength());
    const uint32_t n = inSize < cap ? inSize : cap;
    if (!n)
        return 0;
    if (args->structureInput)
        memcpy(dst, args->structureInput, n);
    else if (args->structureInputDescriptor)
        args->structureInputDescriptor->readBytes(0, dst, n);
    return n;
}

IOReturn AppleAVDUserClient::externalMethod(uint32_t selector,
                                            IOExternalMethodArguments *args,
                                            IOExternalMethodDispatch *,
                                            OSObject *,
                                            void *) {
    if (!args || !_lock)
        return kIOReturnBadArgument;
    const bool isAsync = (args->asyncWakePort != MACH_PORT_NULL);
    uint32_t outSize = args->structureOutputSize;
    if (args->structureOutputDescriptor)
        outSize = static_cast<uint32_t>(args->structureOutputDescriptor->getLength());

    IOLockLock(_lock);
    if (!_provider || !_provider->gpuContext()->rm) {
        IOLockUnlock(_lock);
        return kIOReturnNotReady;
    }

    if (selector == 8 && isAsync) {
        uint64_t cb[2] {};
        readStructIn(args, cb, sizeof(cb));
        uint64_t fnAddr = cb[0];
        uint64_t refcon = cb[1];
        if (!fnAddr && args->asyncReferenceCount > kIOAsyncCalloutFuncIndex) {
            fnAddr = args->asyncReference[kIOAsyncCalloutFuncIndex];
            if (args->asyncReferenceCount > kIOAsyncCalloutRefconIndex)
                refcon = args->asyncReference[kIOAsyncCalloutRefconIndex];
        }
        setAsyncReference64(_asyncRef, args->asyncWakePort, static_cast<mach_vm_address_t>(fnAddr), refcon, _task);
        _hasAsyncRef = (fnAddr != 0);
        uint32_t zero = 0;
        writeStructOut(args, &zero, sizeof(zero));
        IOLockUnlock(_lock);
        return kIOReturnSuccess;
    }

    if (selector == 0 && outSize >= 4U) {
        uint32_t inHdr[8] {};
        readStructIn(args, inHdr, sizeof(inHdr));
        const uint32_t inW = inHdr[0];
        const uint32_t inH = inHdr[1];
        const uint8_t inDepth = (inHdr[4] == 2U) ? 10U : 8U;
        if ((inW > 0U && inW < 66U) ||
            (inH > 0U && inH < 66U) ||
            inW > kNVAV1MaxDimension ||
            inH > kNVAV1MaxDimension) {
            IOLockUnlock(_lock);
            return kIOReturnUnsupported;
        }
        closeAv1Session();
        _hintW = static_cast<uint16_t>(inW);
        _hintH = static_cast<uint16_t>(inH);
        _hintDepth = inDepth;

        uint32_t outBuf[64] {};
        const uint32_t words = (outSize / 4U) < 64U ? (outSize / 4U) : 64U;
        outBuf[0] = 1U;
        outBuf[16] = 400U;
        const uint64_t sva = ensureSel0Scratch(393216U);
        if (sva) {
            static constexpr uint32_t kSel0Offs[5] {0x00000U, 0x20000U, 0x30000U, 0x40000U, 0x50000U};
            static constexpr uint32_t kSel0Words[5] {4U, 6U, 8U, 10U, 14U};
            for (unsigned k = 0; k < 5U; ++k) {
                const uint64_t addr = sva + kSel0Offs[k];
                outBuf[kSel0Words[k]] = static_cast<uint32_t>(addr);
                outBuf[kSel0Words[k] + 1U] = static_cast<uint32_t>(addr >> 32);
            }
        }
        zeroStructOut(args, outSize);
        writeStructOut(args, outBuf, words * 4U);
        if (args->structureOutput)
            args->structureOutputSize = outSize;
        IOLockUnlock(_lock);
        return kIOReturnSuccess;
    }

    if (selector == 1) {
        closeAv1Session();
        zeroStructOut(args, outSize);
        IOLockUnlock(_lock);
        return kIOReturnSuccess;
    }

    if (selector == 3) {
        uint32_t inW32[12] {};
        readStructIn(args, inW32, sizeof(inW32));
        const uint32_t surfaceID = inW32[0];
        const uint32_t size = inW32[2] ? inW32[2] : inW32[8];
        const uint32_t devHandle = inW32[4];
        const uint32_t memType = inW32[5];
        const uint32_t mapFlags = inW32[10];
        uint64_t cpuVA = static_cast<uint64_t>(inW32[6]) | (static_cast<uint64_t>(inW32[7]) << 32);
        const uint32_t memId = _nextMemId++;

        IOBufferMemoryDescriptor *kernBuf = nullptr;
        IOMemoryMap *userMap = nullptr;
        if (!cpuVA && !surfaceID && size > 0U && size <= (64U << 20) && _task) {
            kernBuf = IOBufferMemoryDescriptor::inTaskWithOptions(
                kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared, size, 4096);
            if (kernBuf) {
                if (void *kp = kernBuf->getBytesNoCopy())
                    memset(kp, 0, size);
                userMap = kernBuf->createMappingInTask(_task, 0, kIOMapAnywhere);
                if (userMap)
                    cpuVA = userMap->getAddress();
                else
                    OSSafeReleaseNULL(kernBuf);
            }
        }

        uint32_t slot = (memId - 1U) % kMaxMappings;
        for (uint32_t i = 0; i < kMaxMappings; ++i) {
            if (!_mappings[i].active) {
                slot = i;
                break;
            }
        }
        releaseMapping(_mappings[slot]);
        const uint64_t iova = 0x10000000ULL + (static_cast<uint64_t>(slot) + 1ULL) * 0x01000000ULL;
        _mappings[slot] = AvdMemMapping {
            memId, devHandle, surfaceID, memType, mapFlags, size, cpuVA, iova, kernBuf, userMap, true};

        if (memType == 3U && surfaceID != 0U && surfaceID != 0xFFFFFFFFU && (mapFlags & 0x100U) == 0U)
            _pendingOutputSurfID = surfaceID;

        uint32_t outBuf[64] {};
        const uint32_t words = (outSize / 4U) < 64U ? (outSize / 4U) : 64U;
        outBuf[0] = static_cast<uint32_t>(cpuVA);
        outBuf[1] = static_cast<uint32_t>(cpuVA >> 32);
        outBuf[2] = static_cast<uint32_t>(iova);
        outBuf[3] = static_cast<uint32_t>(iova >> 32);
        outBuf[4] = size;
        outBuf[5] = 0U;
        outBuf[6] = memId;
        zeroStructOut(args, outSize);
        writeStructOut(args, outBuf, words * 4U);
        if (args->structureOutput)
            args->structureOutputSize = outSize;
        IOLockUnlock(_lock);
        return kIOReturnSuccess;
    }

    if (selector == 4) {
        uint32_t unmapW[8] {};
        readStructIn(args, unmapW, sizeof(unmapW));
        const uint64_t unmapVA = static_cast<uint64_t>(unmapW[0]) | (static_cast<uint64_t>(unmapW[1]) << 32);
        const uint64_t unmapIova = static_cast<uint64_t>(unmapW[2]) | (static_cast<uint64_t>(unmapW[3]) << 32);
        const uint32_t unmapId = unmapW[6];
        for (uint32_t i = 0; i < kMaxMappings; ++i) {
            auto &m = _mappings[i];
            if (!m.active)
                continue;
            const bool match = unmapId ? (m.id == unmapId)
                                       : (unmapVA ? (m.userVA == unmapVA) : (unmapIova && m.iova == unmapIova));
            if (match) {
                releaseMapping(m);
                break;
            }
        }
        zeroStructOut(args, outSize);
        IOLockUnlock(_lock);
        return kIOReturnSuccess;
    }

    if (selector == 2 && _task) {
        memset(_cmdIn, 0, sizeof(_cmdIn));
        const uint32_t copyLen = readStructIn(args, _cmdIn, sizeof(_cmdIn));
        uint64_t bitstreamVA = 0;
        uint32_t primarySurfID = 0, frameId = 0, cmdStatus = 0, decSurfID = 0, dispSurfID = 0, bitstreamLen = 0;
        if (copyLen >= 0x164U) {
            memcpy(&bitstreamVA, _cmdIn + 0x010, sizeof(bitstreamVA));
            memcpy(&primarySurfID, _cmdIn + 0x128, sizeof(primarySurfID));
            memcpy(&frameId, _cmdIn + 0x12c, sizeof(frameId));
            memcpy(&cmdStatus, _cmdIn + 0x130, sizeof(cmdStatus));
            memcpy(&decSurfID, _cmdIn + 0x150, sizeof(decSurfID));
            memcpy(&dispSurfID, _cmdIn + 0x154, sizeof(dispSurfID));
            memcpy(&bitstreamLen, _cmdIn + 0x160, sizeof(bitstreamLen));
        }

        const uint32_t fallbackSurfID = _pendingOutputSurfID;
        _pendingOutputSurfID = 0;

        const auto validSurfId = [](uint32_t id) -> uint32_t {
            return (id != 0U && id != 0xFFFFFFFFU) ? id : 0U;
        };

        bool decodeOk = false;
        if (cmdStatus == 0x33U) {
            decodeOk = true;
            if (_av1Session && !_av1Session->isStale() && bitstreamVA && bitstreamLen)
                _av1Session->commitShowExisting(_task, bitstreamVA, bitstreamLen);
        } else {
            uint32_t outSurfID = validSurfId(primarySurfID);
            if (!outSurfID)
                outSurfID = validSurfId(dispSurfID);
            if (!outSurfID)
                outSurfID = validSurfId(decSurfID);
            if (!outSurfID)
                outSurfID = validSurfId(fallbackSurfID);

            IOSurfaceRoot *surfRoot = _provider->surfaceRoot();
            bool releaseRoot = false;
            if (!surfRoot) {
                surfRoot = copyIOSurfaceRoot();
                releaseRoot = (surfRoot != nullptr);
            }
            if (surfRoot && outSurfID && bitstreamVA && bitstreamLen) {
                IOSurface *dstSurf = surfRoot->lookupSurface(outSurfID, _task);
                if (dstSurf) {
                    if (_av1Session && _av1Session->isStale())
                        closeAv1Session();
                    if (!_av1Session) {
                        auto *sess = new NVAv1AvdSession();
                        if (sess && sess->open(_provider->gpuContext()))
                            _av1Session = sess;
                        else if (sess)
                            delete sess;
                    }
                    if (_av1Session) {
                        decodeOk = _av1Session->decodeObuFrame(
                            _task, bitstreamVA, bitstreamLen, dstSurf, _hintW, _hintH, _hintDepth);
                    }
                    dstSurf->release();
                }
            }
            if (releaseRoot)
                surfRoot->release();
        }

        zeroStructOut(args, outSize);
        if (_hasAsyncRef) {
            io_user_reference_t asyncArgs[6] {0U, frameId, decodeOk ? 0U : 1U, frameId & 0xFU, 0U, 0U};
            sendAsyncResult64(_asyncRef, kIOReturnSuccess, asyncArgs, 6U);
        }
        IOLockUnlock(_lock);
        return kIOReturnSuccess;
    }

    IOLockUnlock(_lock);
    return kIOReturnUnsupported;
}
