// SPDX-License-Identifier: MIT
#include "display/FsrDx12BridgeInternal.h"

#include "core/HookTransaction.h"
#include "core/SehMemory.h"

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <type_traits>
#include <utility>

namespace ru::display::fsr_detail {

std::atomic<bool> g_bypassAmdxcSigCheck{false};

namespace {

constexpr uint32_t kAmdVendorId = 0x1002u;

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
ru::NoDestruct<SafetyHookInline> g_amdxcVerifyHook{};
HMODULE                          g_amdxcVerifyHookedModule = nullptr;
std::atomic<uint32_t>            g_activeVerifyCalls{0u};
ru::seh::FaultSite               g_amdxcScanFault{"FsrDx12Bridge::AmdxcPeScan"};

bool    g_selfDirCached = false;
wchar_t g_selfDir[MAX_PATH * 4]{};

void AnchorFuncForModulePath() noexcept {}

const wchar_t* StripExtendedPathPrefix(const wchar_t* path) noexcept {
    if (path != nullptr && _wcsnicmp(path, L"\\\\?\\", 4) == 0 && _wcsnicmp(path, L"\\\\?\\UNC\\", 8) != 0) {
        return path + 4;
    }
    return path;
}

void NormalizeDirString(const wchar_t* input, wchar_t* outBuf, size_t outCap) noexcept {
    outBuf[0] = L'\0';
    if (input == nullptr || input[0] == L'\0' || outCap == 0u) {
        return;
    }
    wchar_t fullBuf[MAX_PATH * 4]{};
    const DWORD len = GetFullPathNameW(input, static_cast<DWORD>(_countof(fullBuf)), fullBuf, nullptr);
    const wchar_t* src = (len > 0u && len < _countof(fullBuf)) ? fullBuf : input;
    src = StripExtendedPathPrefix(src);
    wcsncpy_s(outBuf, outCap, src, _TRUNCATE);

    size_t outLen = wcslen(outBuf);
    while (outLen > 3u && (outBuf[outLen - 1u] == L'\\' || outBuf[outLen - 1u] == L'/')) {
        outBuf[--outLen] = L'\0';
    }
}

void CacheSelfDirLocked() noexcept {
    if (g_selfDirCached) {
        return;
    }
    g_selfDirCached = true;

    wchar_t modBuf[MAX_PATH * 4]{};
    HMODULE selfMod = nullptr;
    (void)GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&AnchorFuncForModulePath),
        &selfMod);

    DWORD selfLen = 0u;
    if (selfMod != nullptr) {
        selfLen = GetModuleFileNameW(selfMod, modBuf, static_cast<DWORD>(_countof(modBuf)));
    }
    if (selfLen == 0u || selfLen >= _countof(modBuf)) {
        selfLen = GetModuleFileNameW(nullptr, modBuf, static_cast<DWORD>(_countof(modBuf)));
    }
    if (selfLen > 0u && selfLen < _countof(modBuf)) {
        wchar_t* lastSlash = wcsrchr(modBuf, L'\\');
        if (lastSlash != nullptr) {
            *lastSlash = L'\0';
            NormalizeDirString(modBuf, g_selfDir, _countof(g_selfDir));
        }
    }
}

bool IsAsiDirFidelityFxDllPath(LPCWSTR filePath) noexcept {
    if (filePath == nullptr || filePath[0] == L'\0') {
        return false;
    }

    wchar_t fullBuf[MAX_PATH * 4]{};
    wchar_t* filePart = nullptr;
    const DWORD len = GetFullPathNameW(filePath, static_cast<DWORD>(_countof(fullBuf)), fullBuf, &filePart);
    if (len == 0u || len >= _countof(fullBuf) || filePart == nullptr) {
        return false;
    }

    const wchar_t* dirStart = StripExtendedPathPrefix(fullBuf);
    if (filePart <= dirStart) {
        return false;
    }

    const size_t nameLen = wcslen(filePart);
    constexpr size_t kPrefixLen = 15u; // "amd_fidelityfx_"
    constexpr size_t kSuffixLen = 4u;  // ".dll"
    if (nameLen <= kPrefixLen + kSuffixLen) {
        return false;
    }
    if (_wcsnicmp(filePart, L"amd_fidelityfx_", kPrefixLen) != 0 ||
        _wcsicmp(filePart + nameLen - kSuffixLen, L".dll") != 0) {
        return false;
    }

    size_t dirLen = static_cast<size_t>(filePart - dirStart);
    while (dirLen > 3u && (dirStart[dirLen - 1u] == L'\\' || dirStart[dirLen - 1u] == L'/')) {
        --dirLen;
    }

    wchar_t dirBuf[MAX_PATH * 4]{};
    if (dirLen == 0u || dirLen >= _countof(dirBuf)) {
        return false;
    }
    wmemcpy(dirBuf, dirStart, dirLen);
    dirBuf[dirLen] = L'\0';

    return g_selfDir[0] != L'\0' && _wcsicmp(dirBuf, g_selfDir) == 0;
}

uint32_t __fastcall DetourVerifyFfxDll(LPCWSTR filePath) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVerifyCalls);

    if (filePath != nullptr && filePath[0] != L'\0') {
        if (g_bypassAmdxcSigCheck.load(std::memory_order_acquire) ||
            IsAsiDirFidelityFxDllPath(filePath)) {
            return 0u;
        }
    }

    if (g_amdxcVerifyHook) {
        return g_amdxcVerifyHook->call<uint32_t>(filePath);
    }
    return 1u;
}

bool ContainsAddress(const uintptr_t* list, size_t count, uintptr_t value) noexcept {
    for (size_t i = 0u; i < count; ++i) {
        if (list[i] == value) {
            return true;
        }
    }
    return false;
}

void AppendUniqueAddress(uintptr_t* list, size_t& count, size_t maxCount, uintptr_t value) noexcept {
    if (count < maxCount && !ContainsAddress(list, count, value)) {
        list[count++] = value;
    }
}

bool ResolveAmdxcVerifyValidator(HMODULE hMod, uintptr_t& outValidatorAddr) noexcept {
    outValidatorAddr = 0u;
    if (hMod == nullptr) {
        return false;
    }

    __try {
        const uintptr_t base = reinterpret_cast<uintptr_t>(hMod);
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE ||
            dos->e_lfanew < static_cast<LONG>(sizeof(IMAGE_DOS_HEADER)) ||
            dos->e_lfanew > 0x4000L) {
            return false;
        }

        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE ||
            nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
            nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
            return false;
        }

        const uint32_t imageSize = nt->OptionalHeader.SizeOfImage;
        if (imageSize <= nt->OptionalHeader.SizeOfHeaders) {
            return false;
        }

        const IMAGE_DATA_DIRECTORY& importDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (importDir.VirtualAddress == 0u ||
            importDir.Size < sizeof(IMAGE_IMPORT_DESCRIPTOR) ||
            importDir.VirtualAddress >= imageSize ||
            importDir.Size > imageSize - importDir.VirtualAddress) {
            return false;
        }

        uintptr_t wvtIatSlot = 0u;
        uintptr_t cqoIatSlot = 0u;
        const uint32_t importEnd = importDir.VirtualAddress + importDir.Size;

        for (uint32_t descRva = importDir.VirtualAddress;
             descRva + sizeof(IMAGE_IMPORT_DESCRIPTOR) <= importEnd;
             descRva += static_cast<uint32_t>(sizeof(IMAGE_IMPORT_DESCRIPTOR))) {
            const auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + descRva);
            if (desc->Name == 0u) {
                break;
            }
            if (desc->Name >= imageSize || desc->FirstThunk >= imageSize) {
                continue;
            }

            const char* dllName = reinterpret_cast<const char*>(base + desc->Name);
            const bool isWintrust = (_stricmp(dllName, "WINTRUST.dll") == 0);
            const bool isCrypt32  = (_stricmp(dllName, "CRYPT32.dll") == 0);
            if (!isWintrust && !isCrypt32) {
                continue;
            }

            const uint32_t iltRva = (desc->OriginalFirstThunk != 0u) ? desc->OriginalFirstThunk : desc->FirstThunk;
            if (iltRva >= imageSize) {
                continue;
            }

            for (uint32_t idx = 0u; ; ++idx) {
                const uint32_t slotOff = idx * static_cast<uint32_t>(sizeof(uint64_t));
                if (iltRva + slotOff + sizeof(uint64_t) > imageSize ||
                    desc->FirstThunk + slotOff + sizeof(uint64_t) > imageSize) {
                    break;
                }
                const uint64_t thunkVal = *reinterpret_cast<const uint64_t*>(base + iltRva + slotOff);
                if (thunkVal == 0ULL) {
                    break;
                }
                if ((thunkVal & IMAGE_ORDINAL_FLAG64) != 0ULL) {
                    continue;
                }
                const uint64_t hintNameRva = thunkVal & 0x7FFFFFFFULL;
                if (hintNameRva + 3ULL >= imageSize) {
                    continue;
                }
                const char* fnName = reinterpret_cast<const char*>(base + hintNameRva + sizeof(WORD));
                const size_t maxFnLen = static_cast<size_t>(imageSize - (hintNameRva + sizeof(WORD)));
                if (strnlen(fnName, maxFnLen) >= maxFnLen) {
                    continue;
                }
                if (isWintrust && std::strcmp(fnName, "WinVerifyTrust") == 0) {
                    wvtIatSlot = base + desc->FirstThunk + slotOff;
                } else if (isCrypt32 && std::strcmp(fnName, "CryptQueryObject") == 0) {
                    cqoIatSlot = base + desc->FirstThunk + slotOff;
                }
            }
        }

        if (wvtIatSlot == 0u || cqoIatSlot == 0u) {
            return false;
        }

        constexpr size_t kMaxCalls = 32u;
        constexpr size_t kMaxThunks = 16u;
        uintptr_t wvtCalls[kMaxCalls]{};
        uintptr_t cqoCalls[kMaxCalls]{};
        uintptr_t wvtThunks[kMaxThunks]{};
        uintptr_t cqoThunks[kMaxThunks]{};
        size_t wvtCallCount = 0u;
        size_t cqoCallCount = 0u;
        size_t wvtThunkCount = 0u;
        size_t cqoThunkCount = 0u;

        const IMAGE_SECTION_HEADER* sections = IMAGE_FIRST_SECTION(nt);
        const uint16_t numSections = nt->FileHeader.NumberOfSections;

        auto forEachExecSection = [&](uint32_t minSize, auto&& fn) noexcept {
            for (uint16_t s = 0u; s < numSections; ++s) {
                const IMAGE_SECTION_HEADER& sec = sections[s];
                if ((sec.Characteristics & (IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_EXECUTE)) == 0u) {
                    continue;
                }
                const uint32_t secRva = sec.VirtualAddress;
                const uint32_t secSize = sec.Misc.VirtualSize;
                if (secRva >= imageSize || secSize < minSize || secSize > imageSize - secRva) {
                    continue;
                }
                fn(base + secRva, reinterpret_cast<const uint8_t*>(base + secRva), secSize);
            }
        };

        forEachExecSection(6u, [&](uintptr_t secBase, const uint8_t* code, uint32_t secSize) noexcept {
            for (uint32_t i = 0u; i + 6u <= secSize; ++i) {
                if (code[i] == 0xFFu && (code[i + 1u] == 0x15u || code[i + 1u] == 0x25u)) {
                    int32_t rel32 = 0;
                    std::memcpy(&rel32, code + i + 2u, sizeof(rel32));
                    const uintptr_t site = secBase + i;
                    const uintptr_t target = static_cast<uintptr_t>(
                        static_cast<intptr_t>(site + 6u) + static_cast<intptr_t>(rel32));
                    if (target == wvtIatSlot) {
                        if (code[i + 1u] == 0x15u) {
                            AppendUniqueAddress(wvtCalls, wvtCallCount, kMaxCalls, site);
                        } else {
                            AppendUniqueAddress(wvtThunks, wvtThunkCount, kMaxThunks, site);
                        }
                    } else if (target == cqoIatSlot) {
                        if (code[i + 1u] == 0x15u) {
                            AppendUniqueAddress(cqoCalls, cqoCallCount, kMaxCalls, site);
                        } else {
                            AppendUniqueAddress(cqoThunks, cqoThunkCount, kMaxThunks, site);
                        }
                    }
                }
            }
        });

        if (wvtThunkCount > 0u || cqoThunkCount > 0u) {
            forEachExecSection(5u, [&](uintptr_t secBase, const uint8_t* code, uint32_t secSize) noexcept {
                for (uint32_t i = 0u; i + 5u <= secSize; ++i) {
                    if (code[i] == 0xE8u) {
                        int32_t rel32 = 0;
                        std::memcpy(&rel32, code + i + 1u, sizeof(rel32));
                        const uintptr_t site = secBase + i;
                        const uintptr_t target = static_cast<uintptr_t>(
                            static_cast<intptr_t>(site + 5u) + static_cast<intptr_t>(rel32));
                        if (wvtThunkCount > 0u && ContainsAddress(wvtThunks, wvtThunkCount, target)) {
                            AppendUniqueAddress(wvtCalls, wvtCallCount, kMaxCalls, site);
                        }
                        if (cqoThunkCount > 0u && ContainsAddress(cqoThunks, cqoThunkCount, target)) {
                            AppendUniqueAddress(cqoCalls, cqoCallCount, kMaxCalls, site);
                        }
                    }
                }
            });
        }

        if (wvtCallCount == 0u || cqoCallCount == 0u) {
            return false;
        }

        uintptr_t matchedFn = 0u;
        for (size_t i = 0u; i < wvtCallCount; ++i) {
            DWORD64 imgBase = 0ULL;
            PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(static_cast<DWORD64>(wvtCalls[i]), &imgBase, nullptr);
            if (rf == nullptr || imgBase != static_cast<DWORD64>(base)) {
                continue;
            }
            const uintptr_t fnBegin = base + rf->BeginAddress;
            const uintptr_t fnEnd = base + rf->EndAddress;
            if (fnEnd <= fnBegin || rf->EndAddress > imageSize) {
                continue;
            }

            bool hasCqoInBody = false;
            for (size_t j = 0u; j < cqoCallCount; ++j) {
                if (cqoCalls[j] >= fnBegin && cqoCalls[j] < fnEnd) {
                    hasCqoInBody = true;
                    break;
                }
            }
            if (!hasCqoInBody) {
                continue;
            }

            if (matchedFn != 0u && matchedFn != fnBegin) {
                return false;
            }
            matchedFn = fnBegin;
        }

        if (matchedFn == 0u) {
            return false;
        }

        outValidatorAddr = matchedFn;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_amdxcScanFault, GetExceptionCode())) {
        outValidatorAddr = 0u;
        return false;
    }
}

bool EnsureAmdxcVerifyBypassLocked(HMODULE hAmdxcffx) noexcept {
    CacheSelfDirLocked();
    if (hAmdxcffx == nullptr) {
        return false;
    }
    if (g_amdxcVerifyHook && g_amdxcVerifyHookedModule == hAmdxcffx) {
        return true;
    }
    if (g_amdxcVerifyHook && g_amdxcVerifyHookedModule != hAmdxcffx) {
        ResetAmdxcVerifyBypassLocked();
    }

    uintptr_t validatorAddr = 0u;
    if (!ResolveAmdxcVerifyValidator(hAmdxcffx, validatorAddr) || validatorAddr == 0u) {
        ru::seh::ReportFaultOnce(g_amdxcScanFault);
        log::Warn("FsrDx12Bridge: could not locate amdxcffx64.dll signature validator function.");
        return false;
    }

    auto res = safetyhook::InlineHook::create(
        reinterpret_cast<void*>(validatorAddr),
        reinterpret_cast<void*>(&DetourVerifyFfxDll),
        safetyhook::InlineHook::StartDisabled);
    if (!res) {
        log::Warn("FsrDx12Bridge: SafetyHookInline create failed for amdxcffx64.dll validator.");
        return false;
    }

    g_amdxcVerifyHook = std::move(*res);
    if (const auto enableRes = g_amdxcVerifyHook->enable(); !enableRes) {
        g_amdxcVerifyHook->reset();
        log::Warn("FsrDx12Bridge: SafetyHookInline enable failed for amdxcffx64.dll validator.");
        return false;
    }

    g_amdxcVerifyHookedModule = hAmdxcffx;
    const uintptr_t rva = validatorAddr - reinterpret_cast<uintptr_t>(hAmdxcffx);
    log::Debug("FsrDx12Bridge: installed amdxcffx64.dll signature-check bypass at RVA 0x%llX.",
              static_cast<unsigned long long>(rva));
    return true;
}

std::filesystem::path GetModuleDirFromHandle(HMODULE mod) noexcept {
    wchar_t buf[MAX_PATH * 4]{};
    const DWORD len = GetModuleFileNameW(mod, buf, static_cast<DWORD>(_countof(buf)));
    if (len == 0u || len >= _countof(buf)) {
        return {};
    }
    return std::filesystem::path(buf).parent_path();
}

} // namespace

void ResetAmdxcVerifyBypassLocked() noexcept {
    if (g_amdxcVerifyHook) {
        (void)g_amdxcVerifyHook->disable();
        (void)ru::hooks::DrainActiveCalls(g_activeVerifyCalls, 200);
        g_amdxcVerifyHook->reset();
    }
    g_amdxcVerifyHookedModule = nullptr;
}

HMODULE FindAndLoadFidelityFxDllLocked(const wchar_t* dllName) noexcept {
    CacheSelfDirLocked();
    if (dllName == nullptr || dllName[0] == L'\0' || g_selfDir[0] == L'\0') {
        return nullptr;
    }

    wchar_t cand[MAX_PATH * 4]{};
    const int written = _snwprintf_s(cand, _countof(cand), _TRUNCATE, L"%ls\\%ls", g_selfDir, dllName);
    if (written <= 0) {
        return nullptr;
    }
    if (HMODULE existing = GetModuleHandleW(cand)) {
        return existing;
    }

    const DWORD attrs = GetFileAttributesW(cand);
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
        if (HMODULE loaded = LoadLibraryExW(cand, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)) {
            return loaded;
        }
        return LoadLibraryW(cand);
    }
    return nullptr;
}

void TryArmAmdDriverBypassIfAmdLocked(FsrBridgeState& b, uint32_t vendorId) noexcept {
    if (vendorId != kAmdVendorId) {
        return;
    }
    if (b.hAmdxcffxDll != nullptr) {
        (void)EnsureAmdxcVerifyBypassLocked(b.hAmdxcffxDll);
        return;
    }
    HMODULE hAmdxc = GetModuleHandleW(L"amdxc64.dll");
    if (hAmdxc == nullptr) {
        return;
    }
    const std::filesystem::path drvDir = GetModuleDirFromHandle(hAmdxc);
    if (drvDir.empty()) {
        return;
    }
    const std::filesystem::path ffxPath = drvDir / L"amdxcffx64.dll";
    b.hAmdxcffxDll = LoadLibraryW(ffxPath.c_str());
    if (b.hAmdxcffxDll != nullptr) {
        (void)EnsureAmdxcVerifyBypassLocked(b.hAmdxcffxDll);
    }
}

} // namespace ru::display::fsr_detail
