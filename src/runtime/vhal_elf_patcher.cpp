// SPDX-License-Identifier: MIT
#include "openfalcon/vhal.h"
#include "vhal_internal.h"
#include "openfalcon/gst_pipeline_underlay.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
#include <unordered_set>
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

struct VhalModuleAddrRange {
    uintptr_t start = 0;
    uintptr_t end = 0;
    std::string appId;
};

std::mutex g_vhalPatchMutex;
std::unordered_set<std::string> g_vhalHookedMods;
std::vector<VhalModuleAddrRange> g_vhalAddrRanges;
thread_local std::string t_lastPluginAppId;

#if defined(__linux__)
#if defined(__LP64__) || defined(_LP64) || UINTPTR_MAX == 0xffffffffffffffffULL
using VhalElfSym  = Elf64_Sym;
using VhalElfRel  = Elf64_Rel;
using VhalElfRela = Elf64_Rela;
using VhalElfDyn  = Elf64_Dyn;
using VhalElfPhdr = Elf64_Phdr;
using VhalElfAddr = Elf64_Addr;
#define VHAL_ELF_R_SYM(i) ELF64_R_SYM(i)
#else
using VhalElfSym  = Elf32_Sym;
using VhalElfRel  = Elf32_Rel;
using VhalElfRela = Elf32_Rela;
using VhalElfDyn  = Elf32_Dyn;
using VhalElfPhdr = Elf32_Phdr;
using VhalElfAddr = Elf32_Addr;
#define VHAL_ELF_R_SYM(i) ELF32_R_SYM(i)
#endif

struct VhalGotPatchCtx {
    std::string targetCanon;
    std::string targetBase;
    std::string ownerAppId;
    bool matchSubEngineStdcpp = false;
    int patchedSlots = 0;
    int restoredRelroPages = 0;
};

int dlIteratePatchVhalCb(struct dl_phdr_info *info, size_t /*size*/, void *data) {
    if (!info || !info->dlpi_name || !info->dlpi_name[0] || !data) return 0;
    auto *pctx = static_cast<VhalGotPatchCtx *>(data);

    std::string curName(info->dlpi_name);
    std::string curCanon = vhal_internal::resolvePathReal(curName);
    size_t sl = curName.rfind('/');
    std::string curBase = (sl == std::string::npos) ? curName : curName.substr(sl + 1);

    bool matchedPrimary = (curCanon == pctx->targetCanon || curName == pctx->targetCanon ||
                           curBase == pctx->targetBase);
    bool matchedStdcpp = pctx->matchSubEngineStdcpp &&
                         (curBase == "libstdc++.so.6" || curBase.rfind("libstdc++.so.", 0) == 0);
    if (!matchedPrimary && !matchedStdcpp) return 0;

    // Never patch shared OS/vendor libs outside third-party apps (except compat32 stdc++ in sub-engine)
    if (!matchedStdcpp &&
        (vhal_internal::hasDirPrefix(curCanon, "/etc") ||
         vhal_internal::hasDirPrefix(curCanon, "/oem") ||
         vhal_internal::hasDirPrefix(curCanon, "/usr") ||
         vhal_internal::hasDirPrefix(curCanon, "/lib") ||
         vhal_internal::hasDirPrefix(curCanon, "/lib64"))) {
        return 0;
    }

    const VhalElfDyn *dyn = nullptr;
    uintptr_t relroRawStart = 0;
    uintptr_t relroRawEnd = 0;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const VhalElfPhdr &ph = info->dlpi_phdr[i];
        if (ph.p_type == PT_DYNAMIC) {
            dyn = reinterpret_cast<const VhalElfDyn *>(info->dlpi_addr + ph.p_vaddr);
        } else if (ph.p_type == PT_GNU_RELRO) {
            relroRawStart = static_cast<uintptr_t>(info->dlpi_addr + ph.p_vaddr);
            relroRawEnd = relroRawStart + static_cast<uintptr_t>(ph.p_memsz);
        } else if (ph.p_type == PT_LOAD && matchedPrimary && !pctx->ownerAppId.empty()) {
            const uintptr_t segStart = static_cast<uintptr_t>(info->dlpi_addr + ph.p_vaddr);
            const uintptr_t segEnd = segStart + static_cast<uintptr_t>(ph.p_memsz);
            vhalRegisterModuleAddressRange(segStart, segEnd, pctx->ownerAppId);
        }
    }
    if (!dyn) return 0;

    VhalElfAddr strtabAddr = 0;
    VhalElfAddr symtabAddr = 0;
    VhalElfAddr jmprelAddr = 0;
    size_t jmprelSize = 0;
    VhalElfAddr pltrelType = DT_RELA;
    VhalElfAddr relaAddr = 0;
    size_t relaSize = 0;
    VhalElfAddr relAddr = 0;
    size_t relSize = 0;

    auto normAddr = [&](VhalElfAddr val) -> VhalElfAddr {
        if (val == 0) return 0;
        return (val < info->dlpi_addr) ? (info->dlpi_addr + val) : val;
    };

    for (const VhalElfDyn *d = dyn; d->d_tag != DT_NULL; ++d) {
        switch (d->d_tag) {
            case DT_STRTAB:   strtabAddr = normAddr(d->d_un.d_ptr); break;
            case DT_SYMTAB:   symtabAddr = normAddr(d->d_un.d_ptr); break;
            case DT_JMPREL:   jmprelAddr = normAddr(d->d_un.d_ptr); break;
            case DT_PLTRELSZ: jmprelSize = static_cast<size_t>(d->d_un.d_val); break;
            case DT_PLTREL:   pltrelType = static_cast<VhalElfAddr>(d->d_un.d_val); break;
            case DT_RELA:     relaAddr   = normAddr(d->d_un.d_ptr); break;
            case DT_RELASZ:   relaSize   = static_cast<size_t>(d->d_un.d_val); break;
            case DT_REL:      relAddr    = normAddr(d->d_un.d_ptr); break;
            case DT_RELSZ:    relSize    = static_cast<size_t>(d->d_un.d_val); break;
            default: break;
        }
    }
    if (!strtabAddr || !symtabAddr) return 0;

    const char *strtab = reinterpret_cast<const char *>(strtabAddr);
    const VhalElfSym *symtab = reinterpret_cast<const VhalElfSym *>(symtabAddr);
    const long pageSz = ::sysconf(_SC_PAGESIZE);
    const size_t pageBytes = static_cast<size_t>(pageSz > 0 ? pageSz : 4096);
    const uintptr_t pageMask = ~(static_cast<uintptr_t>(pageBytes) - 1);
    const uintptr_t relroPageStart = (relroRawEnd > relroRawStart)
                                         ? ((relroRawStart + pageBytes - 1) & pageMask)
                                         : 0;
    const uintptr_t relroPageEnd = (relroRawEnd > relroRawStart)
                                       ? (relroRawEnd & pageMask)
                                       : 0;
    std::vector<uintptr_t> dirtiedPages;
    const auto &table = vhal_internal::vhalHookTable(!matchedPrimary && matchedStdcpp);

    auto patchSlot = [&](VhalElfAddr rOffset, unsigned long rSym) {
        if (rSym == 0) return;
        const VhalElfSym &sym = symtab[rSym];
        const char *sname = strtab + sym.st_name;
        if (!sname || !sname[0]) return;
        for (const auto &spec : table) {
            if (std::strcmp(sname, spec.symName) == 0) {
                void **slot = reinterpret_cast<void **>(info->dlpi_addr + rOffset);
                uintptr_t page = reinterpret_cast<uintptr_t>(slot) & pageMask;
                if (::mprotect(reinterpret_cast<void *>(page), pageBytes,
                               PROT_READ | PROT_WRITE) == 0) {
                    *slot = spec.replacement;
                    if (std::find(dirtiedPages.begin(), dirtiedPages.end(), page) == dirtiedPages.end()) {
                        dirtiedPages.push_back(page);
                    }
                    ++pctx->patchedSlots;
                }
                break;
            }
        }
    };

    if (jmprelAddr && jmprelSize > 0) {
        if (pltrelType == DT_RELA) {
            const auto *ents = reinterpret_cast<const VhalElfRela *>(jmprelAddr);
            size_t cnt = jmprelSize / sizeof(VhalElfRela);
            for (size_t i = 0; i < cnt; ++i) {
                patchSlot(ents[i].r_offset, VHAL_ELF_R_SYM(ents[i].r_info));
            }
        } else {
            const auto *ents = reinterpret_cast<const VhalElfRel *>(jmprelAddr);
            size_t cnt = jmprelSize / sizeof(VhalElfRel);
            for (size_t i = 0; i < cnt; ++i) {
                patchSlot(ents[i].r_offset, VHAL_ELF_R_SYM(ents[i].r_info));
            }
        }
    }
    if (relaAddr && relaSize > 0) {
        const auto *ents = reinterpret_cast<const VhalElfRela *>(relaAddr);
        size_t cnt = relaSize / sizeof(VhalElfRela);
        for (size_t i = 0; i < cnt; ++i) {
            patchSlot(ents[i].r_offset, VHAL_ELF_R_SYM(ents[i].r_info));
        }
    }
    if (relAddr && relSize > 0) {
        const auto *ents = reinterpret_cast<const VhalElfRel *>(relAddr);
        size_t cnt = relSize / sizeof(VhalElfRel);
        for (size_t i = 0; i < cnt; ++i) {
            patchSlot(ents[i].r_offset, VHAL_ELF_R_SYM(ents[i].r_info));
        }
    }

    // Restore PROT_READ only on pages strictly inside PT_GNU_RELRO so Partial-RELRO .got.plt stays writable.
    if (relroPageEnd > relroPageStart) {
        for (uintptr_t page : dirtiedPages) {
            if (page >= relroPageStart && (page + pageBytes) <= relroPageEnd) {
                if (::mprotect(reinterpret_cast<void *>(page), pageBytes, PROT_READ) == 0) {
                    ++pctx->restoredRelroPages;
                }
            }
        }
    }
    return 0;
}
#endif

} // namespace

void vhalRegisterModuleAddressRange(uintptr_t start, uintptr_t end, const std::string &appId) {
    if (end <= start || appId.empty()) return;
    std::lock_guard<std::mutex> lk(g_vhalPatchMutex);
    for (auto &r : g_vhalAddrRanges) {
        if (r.start == start && r.end == end) {
            r.appId = appId;
            return;
        }
    }
    g_vhalAddrRanges.push_back(VhalModuleAddrRange{start, end, appId});
}

void vhalClearModuleAddressRangesForApp(const std::string &appId) {
    if (appId.empty()) return;
    std::lock_guard<std::mutex> lk(g_vhalPatchMutex);
    g_vhalAddrRanges.erase(
        std::remove_if(g_vhalAddrRanges.begin(), g_vhalAddrRanges.end(),
                       [&](const VhalModuleAddrRange &r) { return r.appId == appId; }),
        g_vhalAddrRanges.end());
    if (t_lastPluginAppId == appId) {
        t_lastPluginAppId.clear();
    }
}

void vhalResetThreadPluginAppId() {
    t_lastPluginAppId.clear();
}

std::string vhalResolveCallerAppId(const void *retAddr) {
    const uintptr_t pc = reinterpret_cast<uintptr_t>(retAddr);
    if (pc != 0) {
        std::lock_guard<std::mutex> lk(g_vhalPatchMutex);
        for (const auto &r : g_vhalAddrRanges) {
            if (pc >= r.start && pc < r.end) {
                t_lastPluginAppId = r.appId;
                return r.appId;
            }
        }
    }
    if (!t_lastPluginAppId.empty()) {
        return t_lastPluginAppId;
    }
    return vhalCurrentAppId();
}

void *vhalLookupPluginDlsym(void *handle, const char *symbol) {
    return vhalLookupGstPluginDlsym(handle, symbol);
}

void installPluginVhalHooks(const std::string &pluginSoPath, const std::string &ownerAppId) {
    if (pluginSoPath.empty()) return;
    std::string canon = vhal_internal::resolvePathReal(pluginSoPath);
    if (canon.empty()) canon = pluginSoPath;
    if (vhal_internal::hasDirPrefix(canon, "/etc/miniapp") ||
        vhal_internal::hasDirPrefix(canon, "/oem") ||
        vhal_internal::hasDirPrefix(canon, "/usr/lib")) {
        return;
    }

    vhal_internal::ensureRealLibcLoaded();

    bool alreadyHooked = false;
    {
        std::lock_guard<std::mutex> lk(g_vhalPatchMutex);
        alreadyHooked = !g_vhalHookedMods.insert(canon).second;
    }
    if (alreadyHooked) return;

#if defined(__linux__)
    VhalGotPatchCtx ctx;
    ctx.targetCanon = canon;
    size_t sl = canon.rfind('/');
    ctx.targetBase = (sl == std::string::npos) ? canon : canon.substr(sl + 1);
    ctx.ownerAppId = ownerAppId.empty() ? vhal_internal::inferAppIdFromPluginPath(canon) : ownerAppId;
    ctx.matchSubEngineStdcpp = vhal_internal::isSubEngineMode();
    dl_iterate_phdr(dlIteratePatchVhalCb, &ctx);
    std::fprintf(stderr,
                 "[OpenFalcon/VHAL] Hooked plugin %s (app=%s, got_slots=%d, relro_restored=%d, subEngine=%d)\n",
                 ctx.targetBase.c_str(), ctx.ownerAppId.c_str(), ctx.patchedSlots,
                 ctx.restoredRelroPages, ctx.matchSubEngineStdcpp ? 1 : 0);
#endif
}

} // namespace openfalcon
