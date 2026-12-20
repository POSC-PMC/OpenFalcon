// SPDX-License-Identifier: MIT
#include "openfalcon/elf_got_patcher.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

#if defined(__linux__)
#include <elf.h>
#include <link.h>
#ifndef PT_GNU_RELRO
#define PT_GNU_RELRO 0x6474e552
#endif
#endif

namespace openfalcon {

namespace {

#if defined(__linux__)
#if defined(__LP64__) || defined(_LP64) || UINTPTR_MAX == 0xffffffffffffffffULL
using OfElfSym  = Elf64_Sym;
using OfElfRel  = Elf64_Rel;
using OfElfRela = Elf64_Rela;
using OfElfDyn  = Elf64_Dyn;
using OfElfPhdr = Elf64_Phdr;
using OfElfAddr = Elf64_Addr;
#define OF_ELF_R_SYM(i)  ELF64_R_SYM(i)
#define OF_ELF_R_TYPE(i) ELF64_R_TYPE(i)
#else
using OfElfSym  = Elf32_Sym;
using OfElfRel  = Elf32_Rel;
using OfElfRela = Elf32_Rela;
using OfElfDyn  = Elf32_Dyn;
using OfElfPhdr = Elf32_Phdr;
using OfElfAddr = Elf32_Addr;
#define OF_ELF_R_SYM(i)  ELF32_R_SYM(i)
#define OF_ELF_R_TYPE(i) ELF32_R_TYPE(i)
#endif

bool isJumpOrGlobReloc(unsigned long rType) {
#if defined(__aarch64__)
    return rType == R_AARCH64_JUMP_SLOT || rType == R_AARCH64_GLOB_DAT;
#elif defined(__arm__)
    return rType == R_ARM_JUMP_SLOT || rType == R_ARM_GLOB_DAT;
#elif defined(__x86_64__)
    return rType == R_X86_64_JUMP_SLOT || rType == R_X86_64_GLOB_DAT;
#else
    (void)rType;
    return true;
#endif
}

struct PatchWalkState {
    const ElfGotPatchOptions *opts = nullptr;
    ElfGotPatchStats stats;
    size_t pageBytes = 4096;
};

int dlIteratePatchCb(struct dl_phdr_info *info, size_t /*size*/, void *data) {
    if (!info || !data) return 0;
    auto *st = static_cast<PatchWalkState *>(data);
    const ElfGotPatchOptions *opts = st->opts;
    if (!opts || !opts->hooks || opts->hookCount == 0) return 0;

    const char *dlpiName = info->dlpi_name ? info->dlpi_name : "";
    uintptr_t minV = UINTPTR_MAX;
    uintptr_t maxV = 0;
    const OfElfDyn *dyn = nullptr;
    uintptr_t relroRawStart = 0;
    uintptr_t relroRawEnd = 0;

    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const OfElfPhdr &ph = info->dlpi_phdr[i];
        if (ph.p_type == PT_LOAD) {
            minV = std::min<uintptr_t>(minV, static_cast<uintptr_t>(ph.p_vaddr));
            maxV = std::max<uintptr_t>(maxV, static_cast<uintptr_t>(ph.p_vaddr + ph.p_memsz));
        } else if (ph.p_type == PT_DYNAMIC) {
            dyn = reinterpret_cast<const OfElfDyn *>(info->dlpi_addr + ph.p_vaddr);
        } else if (ph.p_type == PT_GNU_RELRO) {
            relroRawStart = static_cast<uintptr_t>(info->dlpi_addr + ph.p_vaddr);
            relroRawEnd = relroRawStart + static_cast<uintptr_t>(ph.p_memsz);
        }
    }
    if (!dyn || minV >= maxV) return 0;

    const uintptr_t mapLo = static_cast<uintptr_t>(info->dlpi_addr) + minV;
    const uintptr_t mapHi = static_cast<uintptr_t>(info->dlpi_addr) + maxV;
    if (opts->shouldInspectModule && !opts->shouldInspectModule(info, dlpiName, mapLo, mapHi)) {
        return 0;
    }

    ++st->stats.matchedModules;

    if (opts->onPtLoadSegment) {
        for (int i = 0; i < info->dlpi_phnum; ++i) {
            const OfElfPhdr &ph = info->dlpi_phdr[i];
            if (ph.p_type == PT_LOAD) {
                const uintptr_t segStart = static_cast<uintptr_t>(info->dlpi_addr + ph.p_vaddr);
                const uintptr_t segEnd = segStart + static_cast<uintptr_t>(ph.p_memsz);
                opts->onPtLoadSegment(info, segStart, segEnd);
            }
        }
    }

    auto fixDynPtr = [&](OfElfAddr raw) -> uintptr_t {
        if (raw == 0) return 0;
        const uintptr_t val = static_cast<uintptr_t>(raw);
        if (val >= mapLo && val < mapHi) return val;
        const uintptr_t rebased = static_cast<uintptr_t>(info->dlpi_addr) + val;
        if (rebased >= mapLo && rebased < mapHi) return rebased;
        return 0;
    };

    OfElfAddr strtabRaw = 0;
    OfElfAddr symtabRaw = 0;
    OfElfAddr jmprelRaw = 0;
    size_t jmprelSize = 0;
    OfElfAddr pltrelType = DT_RELA;
    OfElfAddr relaRaw = 0;
    size_t relaSize = 0;
    OfElfAddr relRaw = 0;
    size_t relSize = 0;

    for (const OfElfDyn *d = dyn; d->d_tag != DT_NULL; ++d) {
        switch (d->d_tag) {
            case DT_STRTAB:   strtabRaw = d->d_un.d_ptr; break;
            case DT_SYMTAB:   symtabRaw = d->d_un.d_ptr; break;
            case DT_JMPREL:   jmprelRaw = d->d_un.d_ptr; break;
            case DT_PLTRELSZ: jmprelSize = static_cast<size_t>(d->d_un.d_val); break;
            case DT_PLTREL:   pltrelType = static_cast<OfElfAddr>(d->d_un.d_val); break;
            case DT_RELA:     relaRaw = d->d_un.d_ptr; break;
            case DT_RELASZ:   relaSize = static_cast<size_t>(d->d_un.d_val); break;
            case DT_REL:      relRaw = d->d_un.d_ptr; break;
            case DT_RELSZ:    relSize = static_cast<size_t>(d->d_un.d_val); break;
            default: break;
        }
    }

    const char *strtab = reinterpret_cast<const char *>(fixDynPtr(strtabRaw));
    const OfElfSym *symtab = reinterpret_cast<const OfElfSym *>(fixDynPtr(symtabRaw));
    if (!strtab || !symtab) return 0;

    const size_t pageBytes = st->pageBytes;
    const uintptr_t pageMask = ~(static_cast<uintptr_t>(pageBytes) - 1u);
    const uintptr_t relroPageStart = (relroRawEnd > relroRawStart)
                                         ? ((relroRawStart + pageBytes - 1u) & pageMask)
                                         : 0;
    const uintptr_t relroPageEnd = (relroRawEnd > relroRawStart)
                                       ? (relroRawEnd & pageMask)
                                       : 0;

    std::vector<uintptr_t> dirtiedPages;

    auto processReloc = [&](OfElfAddr rOffset, unsigned long symIdx, unsigned long rType) {
        if (symIdx == 0 || !isJumpOrGlobReloc(rType)) return;
        const char *sname = strtab + symtab[symIdx].st_name;
        if (!sname || !sname[0]) return;

        const ElfGotHookSpec *matched = nullptr;
        for (size_t i = 0; i < opts->hookCount; ++i) {
            const ElfGotHookSpec &spec = opts->hooks[i];
            if (spec.symName && std::strcmp(sname, spec.symName) == 0) {
                matched = &spec;
                break;
            }
        }
        if (!matched) return;

        const uintptr_t slotAddr = static_cast<uintptr_t>(info->dlpi_addr + rOffset);
        if (slotAddr < mapLo || slotAddr + sizeof(uintptr_t) > mapHi) return;

        auto *slotPtr = reinterpret_cast<uintptr_t *>(slotAddr);
        const uintptr_t hookAddr = reinterpret_cast<uintptr_t>(matched->replacement);
        const uintptr_t curVal = __atomic_load_n(slotPtr, __ATOMIC_ACQUIRE);
        if (curVal == hookAddr) return;

        if (matched->origOut && opts->resolveOriginal) {
            void *origPtr = opts->resolveOriginal(matched->symName, hookAddr);
            if (!origPtr) return;
            if (!__atomic_load_n(matched->origOut, __ATOMIC_ACQUIRE)) {
                __atomic_store_n(matched->origOut, origPtr, __ATOMIC_RELEASE);
            }
        }

        const uintptr_t pageStart = slotAddr & pageMask;
        const uintptr_t pageLen = ((slotAddr + sizeof(uintptr_t) - pageStart + pageBytes - 1u) / pageBytes) * pageBytes;
        if (::mprotect(reinterpret_cast<void *>(pageStart), pageLen, PROT_READ | PROT_WRITE) != 0) {
            return;
        }
        __atomic_store_n(slotPtr, hookAddr, __ATOMIC_RELEASE);
        for (uintptr_t p = pageStart; p < pageStart + pageLen; p += pageBytes) {
            if (std::find(dirtiedPages.begin(), dirtiedPages.end(), p) == dirtiedPages.end()) {
                dirtiedPages.push_back(p);
            }
        }
        ++st->stats.patchedSlots;
    };

    if (uintptr_t jmpBase = fixDynPtr(jmprelRaw); jmpBase && jmprelSize > 0) {
        if (pltrelType == DT_REL) {
            const auto *ents = reinterpret_cast<const OfElfRel *>(jmpBase);
            const size_t cnt = jmprelSize / sizeof(OfElfRel);
            for (size_t i = 0; i < cnt; ++i) {
                processReloc(ents[i].r_offset, OF_ELF_R_SYM(ents[i].r_info), OF_ELF_R_TYPE(ents[i].r_info));
            }
        } else {
            const auto *ents = reinterpret_cast<const OfElfRela *>(jmpBase);
            const size_t cnt = jmprelSize / sizeof(OfElfRela);
            for (size_t i = 0; i < cnt; ++i) {
                processReloc(ents[i].r_offset, OF_ELF_R_SYM(ents[i].r_info), OF_ELF_R_TYPE(ents[i].r_info));
            }
        }
    }
    if (uintptr_t rBase = fixDynPtr(relaRaw); rBase && relaSize > 0) {
        const auto *ents = reinterpret_cast<const OfElfRela *>(rBase);
        const size_t cnt = relaSize / sizeof(OfElfRela);
        for (size_t i = 0; i < cnt; ++i) {
            processReloc(ents[i].r_offset, OF_ELF_R_SYM(ents[i].r_info), OF_ELF_R_TYPE(ents[i].r_info));
        }
    }
    if (uintptr_t rBase = fixDynPtr(relRaw); rBase && relSize > 0) {
        const auto *ents = reinterpret_cast<const OfElfRel *>(rBase);
        const size_t cnt = relSize / sizeof(OfElfRel);
        for (size_t i = 0; i < cnt; ++i) {
            processReloc(ents[i].r_offset, OF_ELF_R_SYM(ents[i].r_info), OF_ELF_R_TYPE(ents[i].r_info));
        }
    }

    // Restore PROT_READ only on pages strictly inside PT_GNU_RELRO so Partial-RELRO .got.plt stays writable.
    if (relroPageEnd > relroPageStart) {
        for (uintptr_t page : dirtiedPages) {
            if (page >= relroPageStart && (page + pageBytes) <= relroPageEnd) {
                if (::mprotect(reinterpret_cast<void *>(page), pageBytes, PROT_READ) == 0) {
                    ++st->stats.restoredRelroPages;
                }
            }
        }
    }
    return 0;
}
#endif

} // namespace

ElfGotPatchStats patchLoadedElfGotSlots(const ElfGotPatchOptions &opts) {
    PatchWalkState state;
    state.opts = &opts;
#if defined(__linux__)
    const long pageSz = ::sysconf(_SC_PAGESIZE);
    state.pageBytes = static_cast<size_t>(pageSz > 0 ? pageSz : 4096);
    ::dl_iterate_phdr(dlIteratePatchCb, &state);
#endif
    return state.stats;
}

} // namespace openfalcon
