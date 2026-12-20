//
// NVAV1Gpu.hpp
// NVAV1
//
// Standalone NVRMOpen-backed GPU memory, NVDEC channel, and Copy Engine detile
// runtime. Links solely to com.lzhoang2801.NVRMOpen public KPI (v12+).
//

#ifndef nvav1_gpu_hpp
#define nvav1_gpu_hpp

#include <stdint.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOReturn.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <NVRMOpen/NVRMOpenKPI.h>

static constexpr uint64_t kNVAV1VaSpaceSize = 4ULL << 30; // 4 GiB isolated per-session VA space
static constexpr uint32_t kNVAV1MinKpiVersion = 12U;

struct NVAV1TexBlitDesc {
    uint64_t linearOffsetBytes;
    uint32_t linearRowPitch;
    uint64_t tiledOffsetBytes;
    uint32_t tiledRowPitch;
    uint32_t tiledFullWidthBytes;
    uint32_t tiledFullHeightEl;
    uint32_t tiledDepthEl;
    uint32_t lineBytes;
    uint32_t heightEl;
    uint32_t tiledOriginXBytes;
    uint32_t tiledOriginYEl;
    uint32_t tiledLayer;
    uint8_t yLog2;
    uint8_t zLog2;
    uint8_t blackwellGobKind;
    uint8_t linearToTiled;
};

struct NVAV1GpuContext {
    NVRMOpenAdapter *rm = nullptr;
    IOPCIDevice *pciDevice = nullptr;
    NVRMGpuInfo gpuInfo {};
    uint32_t resetGen = 0;
    uint32_t sleeping = 0;
    uint64_t waitEpoch = 0;
    uint32_t activeWaiters = 0;

    static bool supportsAv1(const NVRMGpuInfo &info);
    IODMACommand *createDmaCommand() const;
    void notifyInterrupt();
    void waitProgress(uint64_t observedEpoch, uint64_t deadline) const;
};

class NVAV1GpuBuffer {
    NVRMOpenAdapter *_rm = nullptr;
    NVRMVASpaceHandle *_vas = nullptr;
    NVRMMemoryHandle *_mem = nullptr;
    uint64_t _gpuVa = 0;
    void *_cpu = nullptr;
    uint64_t _length = 0;

public:
    NVAV1GpuBuffer() = default;
    ~NVAV1GpuBuffer() { reset(); }
    NVAV1GpuBuffer(const NVAV1GpuBuffer &) = delete;
    NVAV1GpuBuffer &operator=(const NVAV1GpuBuffer &) = delete;

    bool allocate(NVRMOpenAdapter *rm, NVRMVASpaceHandle *vas, uint64_t sizeBytes, bool vidmem);
    void reset();

    uint64_t address() const { return _gpuVa; }
    void *bytes() const { return _cpu; }
    uint64_t length() const { return _length; }
};

class NVAV1GpuChannel {
    NVRMOpenAdapter *_rm = nullptr;
    NVRMChannelHandle *_ch = nullptr;
    NVRMChannelInfo _info {};
    uint32_t _engineType = 0;
    uint32_t _objClass = 0;
    uint32_t _gpPut = 0;
    uint32_t _pbPos = 0;
    uint32_t _extBase = 0;
    bool _extBaseValid = false;
    bool _needSubchBind = true;

    IOReturn appendGpfifo(uint64_t gpuVa, uint32_t dwords, bool sync);
    uint32_t *reservePushbuf(uint32_t dwords, uint64_t &outGpuVa);

public:
    NVAV1GpuChannel() = default;
    ~NVAV1GpuChannel() { destroy(); }
    NVAV1GpuChannel(const NVAV1GpuChannel &) = delete;
    NVAV1GpuChannel &operator=(const NVAV1GpuChannel &) = delete;

    bool init(NVRMOpenAdapter *rm, NVRMVASpaceHandle *vas, uint32_t engineType, uint32_t objClass, uint32_t entries = 1024U);
    void destroy();
    void resetChannel();

    IOReturn submitNvdec(uint64_t entryGpuVa,
                         uint32_t entryDwords,
                         uint64_t barrierSemVa,
                         uint32_t barrierVal,
                         uint64_t releaseSemVa,
                         uint32_t releaseVal);

    IOReturn submitCopyZero(uint64_t dstGpuVa,
                            uint64_t sizeBytes,
                            uint64_t releaseSemVa,
                            uint32_t releaseVal);

    IOReturn submitCopyDetile(uint64_t linearBaseVa,
                              uint64_t tiledBaseVa,
                              const NVAV1TexBlitDesc *blits,
                              uint32_t blitCount,
                              uint32_t clsCopy,
                              uint64_t barrierSemVa,
                              uint32_t barrierVal,
                              uint64_t releaseSemVa,
                              uint32_t releaseVal);
};

class NVAV1GpuRuntime {
    NVAV1GpuContext *_ctx = nullptr;
    NVRMVASpaceHandle *_vas = nullptr;
    NVAV1GpuBuffer _semBuf {};
    NVAV1GpuChannel _nvdec {};
    NVAV1GpuChannel _copy {};
    uint32_t _nvdecStamp = 0;
    uint32_t _copyStamp = 0;
    uint32_t _generation = 0;
    bool _failed = false;

public:
    NVAV1GpuRuntime() = default;
    ~NVAV1GpuRuntime() { close(); }

    bool open(NVAV1GpuContext *ctx);
    void close();
    bool isStale() const;

    NVRMOpenAdapter *rm() const { return _ctx ? _ctx->rm : nullptr; }
    NVRMVASpaceHandle *vas() const { return _vas; }
    const NVAV1GpuContext *ctx() const { return _ctx; }

    IOReturn zeroVram(uint64_t dstGpuVa, uint64_t bytes, uint32_t &outCopyStamp);
    IOReturn submitNvdec(uint64_t entryGpuVa,
                         uint32_t entryDwords,
                         uint32_t waitCopyStamp,
                         uint32_t &outNvdecStamp);
    IOReturn detileAndWait(uint64_t linearBaseVa,
                           uint64_t tiledBaseVa,
                           const NVAV1TexBlitDesc *blits,
                           uint32_t blitCount,
                           uint32_t waitNvdecStamp,
                           uint32_t timeoutMs = 2000U);
    IOReturn waitCopyStamp(uint32_t target, uint32_t timeoutMs = 2000U);
    IOReturn waitNvdecStamp(uint32_t target, uint32_t timeoutMs = 2000U);

    uint64_t nvdecSemVa() const { return _semBuf.address(); }
    uint64_t copySemVa() const { return _semBuf.address() ? (_semBuf.address() + 16ULL) : 0ULL; }
    volatile uint32_t *nvdecSemCpu() const { return static_cast<volatile uint32_t *>(_semBuf.bytes()); }
    volatile uint32_t *copySemCpu() const {
        return _semBuf.bytes() ? reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(_semBuf.bytes()) + 16U)
                               : nullptr;
    }

private:
    IOReturn waitSemaphore(volatile uint32_t *semCpu, uint32_t target, uint32_t timeoutMs);
};

#endif
