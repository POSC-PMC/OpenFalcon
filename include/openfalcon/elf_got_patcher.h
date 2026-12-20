// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>

struct dl_phdr_info;

namespace openfalcon {

struct ElfGotHookSpec {
    const char *symName = nullptr;
    void *replacement = nullptr;
    void **origOut = nullptr; // optional: populated once via resolveOriginal when non-null and *origOut == nullptr
};

struct ElfGotPatchOptions {
    const ElfGotHookSpec *hooks = nullptr;
    size_t hookCount = 0;
    // Returns false to skip a loaded shared object.
    std::function<bool(const struct dl_phdr_info *info, const char *dlpiName, uintptr_t mapLo, uintptr_t mapHi)>
        shouldInspectModule;
    // Optional callback invoked for every PT_LOAD segment of a matched module.
    std::function<void(const struct dl_phdr_info *info, uintptr_t segStart, uintptr_t segEnd)> onPtLoadSegment;
    // Optional resolver invoked when hook.origOut is non-null and currently null.
    std::function<void *(const char *symName, uintptr_t replacementAddr)> resolveOriginal;
};

struct ElfGotPatchStats {
    size_t matchedModules = 0;
    size_t patchedSlots = 0;
    size_t restoredRelroPages = 0;
};

// Scans loaded ELF objects via dl_iterate_phdr, patches matching GOT/PLT slots atomically,
// and restores PROT_READ on dirtied pages strictly inside PT_GNU_RELRO.
// Zero QuickJS / JQuick dependencies so it is safe inside libof_stock_sidecar.so.
ElfGotPatchStats patchLoadedElfGotSlots(const ElfGotPatchOptions &opts);

} // namespace openfalcon
