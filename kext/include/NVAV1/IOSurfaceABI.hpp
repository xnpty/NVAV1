//
// IOSurfaceABI.hpp
// NVAV1
//
// Minimal kernel-side IOSurface / IOSurfaceRoot declarations for detiling
// NVDEC AV1 frames directly into VideoToolbox destination IOSurfaces.
//

#ifndef nvav1_iosurface_abi_hpp
#define nvav1_iosurface_abi_hpp

#include <stddef.h>
#include <stdint.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSObject.h>

#ifndef APPLE_KEXT_OVERRIDE
#define APPLE_KEXT_OVERRIDE override
#endif

class IOSurface : public OSObject {
public:
    size_t getWidth() const;
    size_t getHeight() const;
    uint32_t getPixelFormat() const;
    uint32_t getPlaneCount() const;
    size_t getAllocSize() const;
    size_t getClientAlignedOffset() const;
    size_t getPlaneSize(unsigned int plane) const;
    size_t getPlaneBytesPerElement(unsigned int plane) const;
    size_t getPlaneBytesPerRow(unsigned int plane) const;
    size_t getPlaneOffset(unsigned int plane) const;
    uint32_t getSurfaceID() const;
    IOMemoryDescriptor *getMemoryDescriptor() const;
};

class IOSurfaceRoot : public IOService {
public:
    IOSurface *lookupSurface(unsigned int surfaceID, task_t task);
};

#endif
