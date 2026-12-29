// SPDX-License-Identifier: MIT
//
// a830_iokit_loader.hpp -- Dynamic IOKit C loader for iOS arm64/arm64e
// binaries & Metal bundles compiled with stock Apple Xcode iPhoneOS SDK
// (avoids missing private IOKit.tbd / IOKitLib.h in public iPhoneOS SDKs).
#pragma once

#include <dlfcn.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach.h>
#else
typedef int kern_return_t;
typedef uint32_t mach_port_t;
typedef uint64_t mach_vm_address_t;
typedef uint64_t mach_vm_size_t;
typedef const void *CFMutableDictionaryRef;
typedef const void *CFDictionaryRef;
#ifndef KERN_SUCCESS
#define KERN_SUCCESS 0
#endif
static inline mach_port_t mach_task_self() { return 0; }
#endif

namespace a830::iokit {

typedef mach_port_t io_object_t;
typedef io_object_t io_service_t;
typedef io_object_t io_connect_t;
typedef uint32_t    IOOptionBits;

struct Api {
    using FnMatching    = CFMutableDictionaryRef (*)(const char *name);
    using FnGetService  = io_service_t (*)(mach_port_t mainPort, CFDictionaryRef matching);
    using FnOpen        = kern_return_t (*)(io_service_t service, mach_port_t owningTask, uint32_t type, io_connect_t *connect);
    using FnClose       = kern_return_t (*)(io_connect_t connect);
    using FnRetain      = kern_return_t (*)(io_object_t object);
    using FnRelease     = kern_return_t (*)(io_object_t object);
    using FnGetRegId    = kern_return_t (*)(io_object_t entry, uint64_t *entryID);
    using FnCallStruct  = kern_return_t (*)(io_connect_t connect, uint32_t selector,
                                            const void *inStruct, size_t inStructCnt,
                                            void *outStruct, size_t *outStructCnt);
    using FnMapMem64    = kern_return_t (*)(io_connect_t connect, uint32_t memType, mach_port_t intoTask,
                                            mach_vm_address_t *atAddress, mach_vm_size_t *ofSize, IOOptionBits options);
    using FnUnmapMem64  = kern_return_t (*)(io_connect_t connect, uint32_t memType, mach_port_t fromTask,
                                            mach_vm_address_t atAddress);

    void         *handle     = nullptr;
    FnMatching    matching   = nullptr;
    FnGetService  getService = nullptr;
    FnOpen        open       = nullptr;
    FnClose       close      = nullptr;
    FnRetain      retain     = nullptr;
    FnRelease     release    = nullptr;
    FnGetRegId    getRegId   = nullptr;
    FnCallStruct  callStruct = nullptr;
    FnMapMem64    mapMem64   = nullptr;
    FnUnmapMem64  unmapMem64 = nullptr;

    bool loaded() const { return handle != nullptr && open != nullptr && callStruct != nullptr && mapMem64 != nullptr; }

    bool load() {
        if (loaded()) return true;
        handle = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
        if (!handle) {
            handle = dlopen("/System/Library/Frameworks/IOKit.framework/Versions/A/IOKit", RTLD_LAZY);
        }
        if (!handle) return false;
        matching   = reinterpret_cast<FnMatching>(dlsym(handle, "IOServiceMatching"));
        getService = reinterpret_cast<FnGetService>(dlsym(handle, "IOServiceGetMatchingService"));
        open       = reinterpret_cast<FnOpen>(dlsym(handle, "IOServiceOpen"));
        close      = reinterpret_cast<FnClose>(dlsym(handle, "IOServiceClose"));
        retain     = reinterpret_cast<FnRetain>(dlsym(handle, "IOObjectRetain"));
        release    = reinterpret_cast<FnRelease>(dlsym(handle, "IOObjectRelease"));
        getRegId   = reinterpret_cast<FnGetRegId>(dlsym(handle, "IORegistryEntryGetRegistryEntryID"));
        callStruct = reinterpret_cast<FnCallStruct>(dlsym(handle, "IOConnectCallStructMethod"));
        mapMem64   = reinterpret_cast<FnMapMem64>(dlsym(handle, "IOConnectMapMemory64"));
        unmapMem64 = reinterpret_cast<FnUnmapMem64>(dlsym(handle, "IOConnectUnmapMemory64"));
        return matching && getService && open && close && release && callStruct && mapMem64 && unmapMem64;
    }
};

inline Api &api() {
    static Api instance;
    if (!instance.loaded()) instance.load();
    return instance;
}

} // namespace a830::iokit
