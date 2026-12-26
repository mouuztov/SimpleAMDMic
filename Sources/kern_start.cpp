#include <Headers/kern_api.hpp>
#include <Headers/kern_patcher.hpp>
#include <Headers/plugin_start.hpp>
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSUnserialize.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <kern/thread.h>
#include "SMicMachO.hpp"
#include "SMicPayload.hpp"
#include "SMicStart.hpp"
#include "SMicKextLock.hpp"

extern bool ADDPR(startSuccess);
extern "C" {
#include <libkern/kxld.h>
}

namespace {
struct __attribute__((trivial_abi)) OwnedObject {
    OSObject *value;
    ~OwnedObject() { if (value) value->release(); }
    OwnedObject(const OwnedObject &) = delete;
    OwnedObject(OwnedObject &&other) : value(other.value) { other.value = nullptr; }
};
static_assert(sizeof(OwnedObject) == sizeof(void *), "OSSharedPtr ABI storage");

using Register = OwnedObject (*)(OSDictionary *, bool, int);
using Load = OSReturn (*)(const char *, bool, bool, uint8_t, uint8_t, void *);
using Loaded = bool (*)(const char *);
using Lookup = OwnedObject (*)(const char *);
using SendCatalog = void (*)(bool);
using KCHeader = void *(*)(int);
using KCSlide = uintptr_t (*)(int);
using Allocate = kern_return_t (*)(vm_offset_t *, vm_size_t, boolean_t);
using Free = void (*)(vm_offset_t, vm_size_t);

Register registerImage;
Load loadImage;
Loaded isLoaded;
Lookup lookupImage;
SendCatalog sendPersonalities;
IORecursiveLock *kextLock;
OSObject *residentKext {};
KCHeader kcHeader;
KCSlide kcSlide;
Allocate allocateImage;
Free freeImage;
bool startupReady;
char lastLinkError[1024];

struct KextGuard {
    KextGuard() { IORecursiveLockLock(kextLock); }
    ~KextGuard() { IORecursiveLockUnlock(kextLock); }
};

const char *depIDs[] {
    "com.apple.kernel",
    "com.apple.iokit.IOPCIFamily",
    "com.apple.iokit.IOAudioFamily"
};

struct Dependency {
    const char *id {};
    smic::Buffer buffer;
};
Dependency dependencies[8];
size_t dependencyCount;
smic::Buffer kernelInterface;

struct Allocation {
    vm_offset_t address {};
    vm_size_t size {};
    smic::BranchStubs *branches {};
    ~Allocation() { if (branches) IOFree(branches, sizeof(*branches)); }
};
Allocation *branchAllocation;

void state(const char *value, const char *detail = "") {
    smic::publishState(value, detail);
}

void releaseDependencies() {
    for (size_t i = 0; i < dependencyCount; ++i) dependencies[i].buffer.clear();
    dependencyCount = 0;
    kernelInterface.clear();
}

bool liveRead(uint64_t address, void *destination, size_t length, void *) {
    if (address < 0xffffff0000000000ULL || length > 64U * 1024U * 1024U || address > UINT64_MAX - length) return false;
    memcpy(destination, reinterpret_cast<const void *>(address), length);
    return true;
}

const mach_header_64 *findNative(const char *id) {
    for (int kind = 1; kind <= 3; ++kind) {
        auto collection = static_cast<const mach_header_64 *>(kcHeader(kind));
        if (!collection) continue;
        auto image = smic::findEntry(collection, id);
        if (image) return image;
    }
    return nullptr;
}

bool addNative(const char *id, const mach_header_64 *header, bool load) {
    if (dependencyCount >= 8 || !header) return false;
    if (load) {
        state("native-loading", id);
        auto result = loadImage(id, false, true, 0, 2, nullptr);
        if (result != kOSReturnSuccess) {
            IOLog("SimpleAMDMic: native load %s error=0x%x\n", id, result);
            state("native-load-failed", id);
            return false;
        }
    }
    state("native-snapshot", id);
    auto &d = dependencies[dependencyCount];
    if (!smic::snapshot(header, liveRead, nullptr, d.buffer)) {
        state("native-snapshot-failed", id);
        return false;
    }
    d.id = id;
    ++dependencyCount;
    return true;
}

kxld_addr_t allocate(size_t size, KXLDAllocateFlags *flags, void *context) {
    auto a = static_cast<Allocation *>(context);
    if (!size || size > 16U * 1024U * 1024U || a->address || a->size) return 0;
    a->size = (size + 4095) & ~vm_size_t(4095);
    if (branchAllocation == a) {
        a->branches = static_cast<smic::BranchStubs *>(IOMalloc(sizeof(smic::BranchStubs)));
        if (!a->branches) return 0;
        memset(a->branches, 0, sizeof(*a->branches));
        a->branches->offset = a->size;
        a->size += smic::BranchStubs::PageSize;
    }
    if (allocateImage(&a->address, a->size, false) != KERN_SUCCESS) { a->address = 0; return 0; }
    *flags = kKxldAllocateWritable;
    return a->address;
}

void logLink(KXLDLogSubsystem, KXLDLogLevel level, const char *format, va_list args, void *) {
    if (level > kKxldLogBasic && !ADDPR(debugEnabled)) return;
    char text[1024];
    vsnprintf(text, sizeof(text), format, args);
    if (level == kKxldLogErr) {
        strlcpy(lastLinkError, text, sizeof(lastLinkError));
        auto root = IORegistryEntry::getRegistryRoot();
        if (root) root->setProperty("SimpleAMDMicLinkError", text);
    }
    IOLog("SimpleAMDMic: %s\n", text);
}

bool setNumber(OSDictionary *dict, const char *key, uint64_t value) {
    auto n = OSNumber::withNumber(value, 64);
    if (!n) return false;
    auto result = dict->setObject(key, n);
    n->release();
    return result;
}

size_t instructionLength(const uint8_t *code) {
    return Disassembler::quickInstructionSize(reinterpret_cast<uintptr_t>(code), 1);
}

bool kernelDataAddress(uintptr_t address, size_t length) {
    auto header = findNative("com.apple.kernel");
    if (!header) return false;
    auto command = reinterpret_cast<const uint8_t *>(header + 1);
    for (uint32_t i = 0; i < header->ncmds; ++i) {
        auto c = reinterpret_cast<const load_command *>(command);
        if (c->cmd == LC_SEGMENT_64) {
            auto segment = reinterpret_cast<const segment_command_64 *>(c);
            if ((segment->initprot & VM_PROT_WRITE) && address >= segment->vmaddr &&
                address - segment->vmaddr <= segment->vmsize && length <= segment->vmsize - (address - segment->vmaddr))
                return true;
        }
        command += c->cmdsize;
    }
    return false;
}

bool alreadyPresent() {
    auto prev = lookupImage(smic::moduleIdentifier);
    if (prev.value || isLoaded(smic::moduleIdentifier) || findNative(smic::moduleIdentifier)) {
        state("already-present", smic::moduleIdentifier);
        return true;
    }
    return false;
}

bool run() {
    {
        KextGuard guard;
        if (alreadyPresent()) return false;
    }

    for (size_t i = 0; i < sizeof(depIDs) / sizeof(depIDs[0]); ++i) {
        if (!addNative(depIDs[i], findNative(depIDs[i]), i != 0)) return false;
    }

    if (!smic::interfaceFor(dependencies[0].buffer, kernelInterface)) {
        state("kernel-interface-failed");
        return false;
    }

    KXLDContext *linker = nullptr;
    if (kxld_create_context(&linker, allocate, logLink, kKxldFlagDefault, CPU_TYPE_X86_64,
        CPU_SUBTYPE_X86_64_ALL, 4096) != KERN_SUCCESS) {
        state("linker-init-failed");
        return false;
    }

    state("linking", smic::moduleIdentifier);
    smic::Buffer file {static_cast<uint8_t *>(IOMalloc(smic::moduleExecutableSize)), smic::moduleExecutableSize};
    if (!file.data) {
        kxld_destroy_context(linker);
        state("out-of-memory");
        return false;
    }
    memcpy(file.data, smic::moduleExecutable, file.size);

    KXLDDependency deps[8] {};
    for (size_t i = 0; i < dependencyCount; ++i) {
        deps[i].kext = dependencies[i].buffer.data;
        deps[i].kext_size = dependencies[i].buffer.size;
        deps[i].kext_name = const_cast<char *>(dependencies[i].id);
        deps[i].is_direct_dependency = (i == 0);
        for (size_t j = 0; j < smic::moduleLibraryCount; ++j) {
            if (!strcmp(smic::moduleLibraries[j], dependencies[i].id))
                deps[i].is_direct_dependency = true;
        }
    }
    deps[0].interface = kernelInterface.data;
    deps[0].interface_size = kernelInterface.size;
    deps[0].interface_name = const_cast<char *>("SimpleAMDMic.kernel-interface");

    Allocation allocation;
    lastLinkError[0] = 0;
    u_char *linked = nullptr;
    kxld_addr_t kmod = 0;
    branchAllocation = &allocation;
    auto result = smic::validateFile(file.data, file.size) ?
        kxld_link_file(linker, file.data, file.size, smic::moduleIdentifier, &allocation,
            deps, static_cast<unsigned>(dependencyCount), &linked, &kmod) : KERN_INVALID_ARGUMENT;
    branchAllocation = nullptr;
    file.clear();
    kxld_destroy_context(linker);

    if (result != KERN_SUCCESS || !allocation.address || reinterpret_cast<uintptr_t>(linked) != allocation.address ||
        kmod < allocation.address || kmod > allocation.address + allocation.size - sizeof(kmod_info_t)) {
        if (allocation.address) freeImage(allocation.address, allocation.size);
        char detail[512];
        snprintf(detail, sizeof(detail), "%s result=0x%x %s", smic::moduleIdentifier, result, lastLinkError);
        state("link-failed", detail);
        return false;
    }

    if (!allocation.branches || !allocation.branches->emit(linked, allocation.size, allocation.address)) {
        freeImage(allocation.address, allocation.size);
        state("branch-stubs-failed", smic::moduleIdentifier);
        return false;
    }

    auto plist = OSDynamicCast(OSDictionary, OSUnserializeXML(smic::modulePlist));
    auto slide = kcSlide(0);
    auto info = reinterpret_cast<kmod_info_t *>(kmod);
    if (!plist || !smic::preparePrelink(linked, allocation.size, slide) ||
        !setNumber(plist, "_PrelinkExecutableLoadAddr", allocation.address - slide) ||
        !setNumber(plist, "_PrelinkExecutableSize", allocation.size) ||
        !setNumber(plist, "_PrelinkKmodInfo", kmod - slide)) {
        if (plist) plist->release();
        freeImage(allocation.address, allocation.size);
        state("prelink-preparation-failed", smic::moduleIdentifier);
        return false;
    }

    if (allocation.branches->count) info->size = allocation.size;
    info->address -= slide;

    bool ok = false;
    {
        KextGuard guard;
        if (!alreadyPresent()) {
            state("registering", smic::moduleIdentifier);
            auto registered = registerImage(plist, false, 0);
            if (registered.value) {
                residentKext = registered.value;
                registered.value = nullptr;
                ok = true;
                IOLog("SimpleAMDMic: registered and retained %s\n", smic::moduleIdentifier);
            } else {
                state("registration-failed", smic::moduleIdentifier);
            }
        }
    }

    plist->release();
    if (!ok) {
        freeImage(allocation.address, allocation.size);
        return false;
    }

    // Trigger IOKit matching for newly registered AMDMicrophone personality
    if (sendPersonalities) {
        sendPersonalities(true);
    }
    state("registered", smic::moduleIdentifier);
    return true;
}

// Hook-free background waiter: avoids multiroute conflict with SimpleHDA
void loaderThread(void *, wait_result_t) {
    state("waiting-system-kc");
    for (int i = 0; i < 240; ++i) {
        if (kcHeader(2) && isLoaded("com.apple.iokit.IOAudioFamily") && isLoaded("com.apple.iokit.IOPCIFamily")) {
            // Brief settle so SimpleHDA finishes its own SystemKC pass cleanly
            IOSleep(500);
            state("system-kc-ready");
            run();
            releaseDependencies();
            return;
        }
        IOSleep(250);
    }
    state("timeout-waiting-ioaudio");
}

void patcherReady(void *, KernelPatcher &patcher) {
    if (!startupReady) return;
    state("patcher-ready");
    const char *symbols[] {
        "__ZN6OSKext21withPrelinkedInfoDictEP12OSDictionaryb7kc_kind",
        "__ZN6OSKext22loadKextWithIdentifierEPKcbbhhP7OSArray",
        "__ZN6OSKext26isKextWithIdentifierLoadedEPKc",
        "_PE_get_kc_header", "_PE_get_kc_slide", "_kext_alloc", "_kext_free",
        "__ZN6OSKext24lookupKextWithIdentifierEPKc",
        "__ZN6OSKext13cancelRequestEjPPv",
        "__ZN6OSKext33sendAllKextPersonalitiesToCatalogEb"
    };
    constexpr size_t symbolCount = sizeof(symbols) / sizeof(symbols[0]);
    mach_vm_address_t addresses[symbolCount] {};
    for (size_t i = 0; i < symbolCount; ++i) {
        addresses[i] = patcher.solveSymbol(KernelPatcher::KernelID, symbols[i]);
        if (!addresses[i]) {
            patcher.clearError();
            state("kernel-symbol-missing", symbols[i]);
            return;
        }
    }

    registerImage = reinterpret_cast<Register>(addresses[0]);
    loadImage = reinterpret_cast<Load>(addresses[1]);
    isLoaded = reinterpret_cast<Loaded>(addresses[2]);
    kcHeader = reinterpret_cast<KCHeader>(addresses[3]);
    kcSlide = reinterpret_cast<KCSlide>(addresses[4]);
    allocateImage = reinterpret_cast<Allocate>(addresses[5]);
    freeImage = reinterpret_cast<Free>(addresses[6]);
    lookupImage = reinterpret_cast<Lookup>(addresses[7]);
    sendPersonalities = reinterpret_cast<SendCatalog>(addresses[9]);

    auto slot = smic::kextLockSlot(reinterpret_cast<const uint8_t *>(addresses[7]), addresses[7],
        reinterpret_cast<const uint8_t *>(addresses[8]), addresses[8], instructionLength);
    if (!slot || !kernelDataAddress(slot, sizeof(kextLock))) {
        state("native-kext-lock-unverified");
        return;
    }
    memcpy(&kextLock, reinterpret_cast<const void *>(slot), sizeof(kextLock));
    if (reinterpret_cast<uintptr_t>(kextLock) < 0xffffff0000000000ULL) {
        state("native-kext-lock-missing");
        return;
    }

    // Zero kernel function hooks! Launch safe background thread to wait for SystemKC/IOAudioFamily
    thread_t th = nullptr;
    if (kernel_thread_start(loaderThread, nullptr, &th) == KERN_SUCCESS && th) {
        thread_deallocate(th);
    } else {
        state("loader-thread-failed");
    }
}

void start() {
    auto error = lilu.onPatcherLoad(patcherReady);
    if (error != LiluAPI::Error::NoError) {
        ADDPR(startSuccess) = false;
        state("lilu-callback-registration-failed");
        return;
    }
    startupReady = true;
    state("waiting-lilu-patcher");
}

const char *disable[] {"-smicoff"};
const char *debug[] {"-smicdbg"};
}

extern "C" uint64_t smic_branch_stub(uint64_t target) {
    return branchAllocation && branchAllocation->branches ?
        branchAllocation->branches->resolve(branchAllocation->address, target) : 0;
}

void smic::publishState(const char *value, const char *detail) {
    IOLog("SimpleAMDMic: state=%s detail=%s\n", value, detail);
    auto root = IORegistryEntry::getRegistryRoot();
    if (root) {
        root->setProperty("SimpleAMDMicVersion", xStringify(MODULE_VERSION));
        root->setProperty("SimpleAMDMicState", value);
        root->setProperty("SimpleAMDMicDetail", detail);
    }
}

PluginConfiguration ADDPR(config) {
    xStringify(PRODUCT_NAME), parseModuleVersion(xStringify(MODULE_VERSION)), LiluAPI::AllowNormal,
    disable, 1, debug, 1, nullptr, 0,
    KernelVersion::Sonoma, static_cast<KernelVersion>(27), start
};
