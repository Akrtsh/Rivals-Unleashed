// SPDX-License-Identifier: MIT
#include "display/FsrDx12BridgeInternal.h"

#include <cstdio>

namespace ru::display::fsr_detail {

std::atomic<bool> g_loggedDredReport{false};

namespace {

constexpr GUID kClsidD3d12DeviceRemovedExtendedData = {
    0x4a75bbc4u, 0x9ff4u, 0x4ad8u,
    { 0x9fu, 0x18u, 0xabu, 0xaeu, 0x84u, 0xdcu, 0x5fu, 0xf2u }
};

const char* DredAutoBreadcrumbOpName(D3D12_AUTO_BREADCRUMB_OP op, char (&fallback)[16]) noexcept {
    switch (op) {
        case D3D12_AUTO_BREADCRUMB_OP_SETMARKER:                                   return "SETMARKER";
        case D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT:                                  return "BEGINEVENT";
        case D3D12_AUTO_BREADCRUMB_OP_ENDEVENT:                                    return "ENDEVENT";
        case D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED:                               return "DRAWINSTANCED";
        case D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED:                        return "DRAWINDEXEDINSTANCED";
        case D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT:                             return "EXECUTEINDIRECT";
        case D3D12_AUTO_BREADCRUMB_OP_DISPATCH:                                    return "DISPATCH";
        case D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGION:                            return "COPYBUFFERREGION";
        case D3D12_AUTO_BREADCRUMB_OP_COPYTEXTUREREGION:                           return "COPYTEXTUREREGION";
        case D3D12_AUTO_BREADCRUMB_OP_COPYRESOURCE:                                return "COPYRESOURCE";
        case D3D12_AUTO_BREADCRUMB_OP_COPYTILES:                                   return "COPYTILES";
        case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCE:                          return "RESOLVESUBRESOURCE";
        case D3D12_AUTO_BREADCRUMB_OP_CLEARRENDERTARGETVIEW:                       return "CLEARRENDERTARGETVIEW";
        case D3D12_AUTO_BREADCRUMB_OP_CLEARUNORDEREDACCESSVIEW:                    return "CLEARUNORDEREDACCESSVIEW";
        case D3D12_AUTO_BREADCRUMB_OP_CLEARDEPTHSTENCILVIEW:                       return "CLEARDEPTHSTENCILVIEW";
        case D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER:                             return "RESOURCEBARRIER";
        case D3D12_AUTO_BREADCRUMB_OP_EXECUTEBUNDLE:                               return "EXECUTEBUNDLE";
        case D3D12_AUTO_BREADCRUMB_OP_PRESENT:                                     return "PRESENT";
        case D3D12_AUTO_BREADCRUMB_OP_RESOLVEQUERYDATA:                            return "RESOLVEQUERYDATA";
        case D3D12_AUTO_BREADCRUMB_OP_BEGINSUBMISSION:                             return "BEGINSUBMISSION";
        case D3D12_AUTO_BREADCRUMB_OP_ENDSUBMISSION:                               return "ENDSUBMISSION";
        case D3D12_AUTO_BREADCRUMB_OP_WRITEBUFFERIMMEDIATE:                        return "WRITEBUFFERIMMEDIATE";
        case D3D12_AUTO_BREADCRUMB_OP_BUILDRAYTRACINGACCELERATIONSTRUCTURE:        return "BUILDRAYTRACINGAS";
        case D3D12_AUTO_BREADCRUMB_OP_EMITRAYTRACINGACCELERATIONSTRUCTUREPOSTBUILDINFO: return "EMITRAYTRACINGASINFO";
        case D3D12_AUTO_BREADCRUMB_OP_COPYRAYTRACINGACCELERATIONSTRUCTURE:         return "COPYRAYTRACINGAS";
        case D3D12_AUTO_BREADCRUMB_OP_DISPATCHRAYS:                                return "DISPATCHRAYS";
        case D3D12_AUTO_BREADCRUMB_OP_INITIALIZEMETACOMMAND:                       return "INITIALIZEMETACOMMAND";
        case D3D12_AUTO_BREADCRUMB_OP_EXECUTEMETACOMMAND:                          return "EXECUTEMETACOMMAND";
        case D3D12_AUTO_BREADCRUMB_OP_SETPIPELINESTATE1:                           return "SETPIPELINESTATE1";
        case D3D12_AUTO_BREADCRUMB_OP_EXECUTEEXTENSIONCOMMAND:                     return "EXECUTEEXTENSIONCOMMAND";
        case D3D12_AUTO_BREADCRUMB_OP_DISPATCHMESH:                                return "DISPATCHMESH";
        case D3D12_AUTO_BREADCRUMB_OP_BARRIER:                                     return "BARRIER";
        case D3D12_AUTO_BREADCRUMB_OP_BEGIN_COMMAND_LIST:                          return "BEGIN_COMMAND_LIST";
        case D3D12_AUTO_BREADCRUMB_OP_DISPATCHGRAPH:                               return "DISPATCHGRAPH";
        default:
            std::snprintf(fallback, sizeof(fallback), "OP_%u", static_cast<unsigned>(op));
            return fallback;
    }
}

const char* DredAllocationTypeName(D3D12_DRED_ALLOCATION_TYPE t, char (&fallback)[16]) noexcept {
    switch (t) {
        case D3D12_DRED_ALLOCATION_TYPE_COMMAND_QUEUE:     return "COMMAND_QUEUE";
        case D3D12_DRED_ALLOCATION_TYPE_COMMAND_ALLOCATOR: return "COMMAND_ALLOCATOR";
        case D3D12_DRED_ALLOCATION_TYPE_PIPELINE_STATE:    return "PIPELINE_STATE";
        case D3D12_DRED_ALLOCATION_TYPE_COMMAND_LIST:      return "COMMAND_LIST";
        case D3D12_DRED_ALLOCATION_TYPE_FENCE:             return "FENCE";
        case D3D12_DRED_ALLOCATION_TYPE_DESCRIPTOR_HEAP:   return "DESCRIPTOR_HEAP";
        case D3D12_DRED_ALLOCATION_TYPE_HEAP:              return "HEAP";
        case D3D12_DRED_ALLOCATION_TYPE_QUERY_HEAP:        return "QUERY_HEAP";
        case D3D12_DRED_ALLOCATION_TYPE_COMMAND_SIGNATURE: return "COMMAND_SIGNATURE";
        case D3D12_DRED_ALLOCATION_TYPE_PIPELINE_LIBRARY:  return "PIPELINE_LIBRARY";
        case D3D12_DRED_ALLOCATION_TYPE_RESOURCE:          return "RESOURCE";
        case D3D12_DRED_ALLOCATION_TYPE_PASS:              return "PASS";
        case D3D12_DRED_ALLOCATION_TYPE_STATE_OBJECT:      return "STATE_OBJECT";
        case D3D12_DRED_ALLOCATION_TYPE_METACOMMAND:       return "METACOMMAND";
        default:
            std::snprintf(fallback, sizeof(fallback), "TYPE_%u", static_cast<unsigned>(t));
            return fallback;
    }
}

void CopyDredTextToAscii(const wchar_t* nameW, const char* nameA, char* outBuf, size_t outCap) noexcept {
    if (outBuf == nullptr || outCap == 0u) {
        return;
    }
    outBuf[0] = '\0';
    if (nameW != nullptr) {
        size_t i = 0u;
        for (; i + 1u < outCap; ++i) {
            const wchar_t wc = nameW[i];
            if (wc == L'\0') {
                break;
            }
            outBuf[i] = (wc >= 0x20 && wc < 0x7F) ? static_cast<char>(wc) : '?';
        }
        outBuf[i] = '\0';
        if (i > 0u) {
            return;
        }
    }
    if (nameA != nullptr) {
        size_t i = 0u;
        for (; i + 1u < outCap; ++i) {
            const char ch = nameA[i];
            if (ch == '\0') {
                break;
            }
            outBuf[i] = (ch >= 0x20 && ch < 0x7F) ? ch : '?';
        }
        outBuf[i] = '\0';
    }
}

void LogDredBreadcrumbs1Seh(const D3D12_AUTO_BREADCRUMB_NODE1* head) noexcept {
    __try {
        uint32_t nodeIdx = 0u;
        for (const D3D12_AUTO_BREADCRUMB_NODE1* n = head; n != nullptr && nodeIdx < 8u; n = n->pNext, ++nodeIdx) {
            char qName[128]{};
            char clName[128]{};
            CopyDredTextToAscii(n->pCommandQueueDebugNameW, n->pCommandQueueDebugNameA, qName, sizeof(qName));
            CopyDredTextToAscii(n->pCommandListDebugNameW, n->pCommandListDebugNameA, clName, sizeof(clName));
            const uint32_t count = n->BreadcrumbCount;
            const uint32_t lastCompleted = (n->pLastBreadcrumbValue != nullptr) ? *n->pLastBreadcrumbValue : 0u;
            log::Error(
                "FsrDx12Bridge [DRED] Node[%u]: queue='%s' cmdList='%s' breadcrumbs=%u lastCompleted=%u contexts=%u.",
                nodeIdx,
                qName[0] != '\0' ? qName : "<unnamed>",
                clName[0] != '\0' ? clName : "<unnamed>",
                count,
                lastCompleted,
                n->BreadcrumbContextsCount);

            if (n->pBreadcrumbContexts != nullptr && n->BreadcrumbContextsCount > 0u) {
                bool hasLatestCtx = false;
                uint32_t latestIdx = 0u;
                const wchar_t* latestStr = nullptr;
                for (uint32_t ci = 0u; ci < n->BreadcrumbContextsCount; ++ci) {
                    const D3D12_DRED_BREADCRUMB_CONTEXT& bc = n->pBreadcrumbContexts[ci];
                    if (bc.BreadcrumbIndex <= lastCompleted && bc.pContextString != nullptr &&
                        (!hasLatestCtx || bc.BreadcrumbIndex >= latestIdx)) {
                        hasLatestCtx = true;
                        latestIdx    = bc.BreadcrumbIndex;
                        latestStr    = bc.pContextString;
                    }
                }
                if (hasLatestCtx && latestStr != nullptr) {
                    char ctxBuf[256]{};
                    CopyDredTextToAscii(latestStr, nullptr, ctxBuf, sizeof(ctxBuf));
                    log::Error("FsrDx12Bridge [DRED]   lastContext[@%u]: '%s'", latestIdx, ctxBuf);
                }
            }

            if (n->pCommandHistory != nullptr && count > 0u) {
                const uint32_t winStart = (lastCompleted > 4u) ? (lastCompleted - 4u) : 0u;
                uint32_t winEnd = lastCompleted + 8u;
                if (winEnd > count) {
                    winEnd = count;
                }
                if (winStart < winEnd) {
                    uint32_t printed = 0u;
                    for (uint32_t i = winStart; i < winEnd && printed < 12u; ++i, ++printed) {
                        char opFallback[16]{};
                        const char* opName = DredAutoBreadcrumbOpName(n->pCommandHistory[i], opFallback);
                        const char* marker = "";
                        if (lastCompleted > 0u && i + 1u == lastCompleted) {
                            marker = " <-- lastCompleted";
                        } else if (i == lastCompleted) {
                            marker = " <-- in-flight";
                        }
                        char ctxSuffix[288]{};
                        if (n->pBreadcrumbContexts != nullptr) {
                            for (uint32_t ci = 0u; ci < n->BreadcrumbContextsCount; ++ci) {
                                const D3D12_DRED_BREADCRUMB_CONTEXT& bc = n->pBreadcrumbContexts[ci];
                                if (bc.BreadcrumbIndex == i && bc.pContextString != nullptr) {
                                    char ctxBuf[256]{};
                                    CopyDredTextToAscii(bc.pContextString, nullptr, ctxBuf, sizeof(ctxBuf));
                                    std::snprintf(ctxSuffix, sizeof(ctxSuffix), " ctx='%s'", ctxBuf);
                                    break;
                                }
                            }
                        }
                        log::Error("FsrDx12Bridge [DRED]   op[%u]=%s%s%s", i, opName, ctxSuffix, marker);
                    }
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        log::Error("FsrDx12Bridge [DRED]: exception while reading auto-breadcrumbs v1.");
    }
}

void LogDredBreadcrumbs0Seh(const D3D12_AUTO_BREADCRUMB_NODE* head) noexcept {
    __try {
        uint32_t nodeIdx = 0u;
        for (const D3D12_AUTO_BREADCRUMB_NODE* n = head; n != nullptr && nodeIdx < 8u; n = n->pNext, ++nodeIdx) {
            char qName[128]{};
            char clName[128]{};
            CopyDredTextToAscii(n->pCommandQueueDebugNameW, n->pCommandQueueDebugNameA, qName, sizeof(qName));
            CopyDredTextToAscii(n->pCommandListDebugNameW, n->pCommandListDebugNameA, clName, sizeof(clName));
            const uint32_t count = n->BreadcrumbCount;
            const uint32_t lastCompleted = (n->pLastBreadcrumbValue != nullptr) ? *n->pLastBreadcrumbValue : 0u;
            log::Error(
                "FsrDx12Bridge [DRED] Node[%u]: queue='%s' cmdList='%s' breadcrumbs=%u lastCompleted=%u.",
                nodeIdx,
                qName[0] != '\0' ? qName : "<unnamed>",
                clName[0] != '\0' ? clName : "<unnamed>",
                count,
                lastCompleted);
            if (n->pCommandHistory != nullptr && count > 0u) {
                const uint32_t winStart = (lastCompleted > 4u) ? (lastCompleted - 4u) : 0u;
                uint32_t winEnd = lastCompleted + 8u;
                if (winEnd > count) {
                    winEnd = count;
                }
                uint32_t printed = 0u;
                for (uint32_t i = winStart; i < winEnd && printed < 12u; ++i, ++printed) {
                    char opFallback[16]{};
                    const char* opName = DredAutoBreadcrumbOpName(n->pCommandHistory[i], opFallback);
                    const char* marker = "";
                    if (lastCompleted > 0u && i + 1u == lastCompleted) {
                        marker = " <-- lastCompleted";
                    } else if (i == lastCompleted) {
                        marker = " <-- in-flight";
                    }
                    log::Error("FsrDx12Bridge [DRED]   op[%u]=%s%s", i, opName, marker);
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        log::Error("FsrDx12Bridge [DRED]: exception while reading auto-breadcrumbs v0.");
    }
}

void LogDredPageFault1Seh(const D3D12_DRED_PAGE_FAULT_OUTPUT1& pf) noexcept {
    __try {
        if (pf.PageFaultVA == 0ULL) {
            log::Error("FsrDx12Bridge [DRED] PageFaultVA=0x0 (no D3D12 page fault).");
            return;
        }
        log::Error("FsrDx12Bridge [DRED] PageFaultVA=0x%llX.", static_cast<unsigned long long>(pf.PageFaultVA));
        uint32_t idx = 0u;
        for (const D3D12_DRED_ALLOCATION_NODE1* a = pf.pHeadExistingAllocationNode; a != nullptr && idx < 8u; a = a->pNext, ++idx) {
            char nameBuf[128]{};
            char typeFallback[16]{};
            CopyDredTextToAscii(a->ObjectNameW, a->ObjectNameA, nameBuf, sizeof(nameBuf));
            log::Error(
                "FsrDx12Bridge [DRED]   existing[%u]: '%s' (%s)",
                idx, nameBuf[0] != '\0' ? nameBuf : "<unnamed>", DredAllocationTypeName(a->AllocationType, typeFallback));
        }
        idx = 0u;
        for (const D3D12_DRED_ALLOCATION_NODE1* a = pf.pHeadRecentFreedAllocationNode; a != nullptr && idx < 8u; a = a->pNext, ++idx) {
            char nameBuf[128]{};
            char typeFallback[16]{};
            CopyDredTextToAscii(a->ObjectNameW, a->ObjectNameA, nameBuf, sizeof(nameBuf));
            log::Error(
                "FsrDx12Bridge [DRED]   freed[%u]: '%s' (%s)",
                idx, nameBuf[0] != '\0' ? nameBuf : "<unnamed>", DredAllocationTypeName(a->AllocationType, typeFallback));
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        log::Error("FsrDx12Bridge [DRED]: exception while reading page-fault output v1.");
    }
}

void LogDredPageFault0Seh(const D3D12_DRED_PAGE_FAULT_OUTPUT& pf) noexcept {
    __try {
        if (pf.PageFaultVA == 0ULL) {
            log::Error("FsrDx12Bridge [DRED] PageFaultVA=0x0 (no D3D12 page fault).");
            return;
        }
        log::Error("FsrDx12Bridge [DRED] PageFaultVA=0x%llX.", static_cast<unsigned long long>(pf.PageFaultVA));
        uint32_t idx = 0u;
        for (const D3D12_DRED_ALLOCATION_NODE* a = pf.pHeadExistingAllocationNode; a != nullptr && idx < 8u; a = a->pNext, ++idx) {
            char nameBuf[128]{};
            char typeFallback[16]{};
            CopyDredTextToAscii(a->ObjectNameW, a->ObjectNameA, nameBuf, sizeof(nameBuf));
            log::Error(
                "FsrDx12Bridge [DRED]   existing[%u]: '%s' (%s)",
                idx, nameBuf[0] != '\0' ? nameBuf : "<unnamed>", DredAllocationTypeName(a->AllocationType, typeFallback));
        }
        idx = 0u;
        for (const D3D12_DRED_ALLOCATION_NODE* a = pf.pHeadRecentFreedAllocationNode; a != nullptr && idx < 8u; a = a->pNext, ++idx) {
            char nameBuf[128]{};
            char typeFallback[16]{};
            CopyDredTextToAscii(a->ObjectNameW, a->ObjectNameA, nameBuf, sizeof(nameBuf));
            log::Error(
                "FsrDx12Bridge [DRED]   freed[%u]: '%s' (%s)",
                idx, nameBuf[0] != '\0' ? nameBuf : "<unnamed>", DredAllocationTypeName(a->AllocationType, typeFallback));
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        log::Error("FsrDx12Bridge [DRED]: exception while reading page-fault output v0.");
    }
}

void QueryAndLogDredDeviceSeh(ID3D12Device* dev) noexcept {
    __try {
        ID3D12DeviceRemovedExtendedData1* dred1 = nullptr;
        const HRESULT hrQi1 = dev->QueryInterface(
            __uuidof(ID3D12DeviceRemovedExtendedData1), reinterpret_cast<void**>(&dred1));
        if (SUCCEEDED(hrQi1) && dred1 != nullptr) {
            D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 bc1{};
            const HRESULT hrBc1 = dred1->GetAutoBreadcrumbsOutput1(&bc1);
            if (SUCCEEDED(hrBc1)) {
                if (bc1.pHeadAutoBreadcrumbNode != nullptr) {
                    LogDredBreadcrumbs1Seh(bc1.pHeadAutoBreadcrumbNode);
                } else {
                    log::Error("FsrDx12Bridge [DRED]: auto-breadcrumbs v1 returned empty list.");
                }
            } else {
                log::Error("FsrDx12Bridge [DRED]: GetAutoBreadcrumbsOutput1 failed (hr=0x%08lX).",
                           static_cast<unsigned long>(hrBc1));
            }

            D3D12_DRED_PAGE_FAULT_OUTPUT1 pf1{};
            const HRESULT hrPf1 = dred1->GetPageFaultAllocationOutput1(&pf1);
            if (SUCCEEDED(hrPf1)) {
                LogDredPageFault1Seh(pf1);
            } else {
                log::Error("FsrDx12Bridge [DRED]: GetPageFaultAllocationOutput1 failed (hr=0x%08lX).",
                           static_cast<unsigned long>(hrPf1));
            }
            dred1->Release();
            return;
        }

        ID3D12DeviceRemovedExtendedData* dred0 = nullptr;
        const HRESULT hrQi0 = dev->QueryInterface(
            __uuidof(ID3D12DeviceRemovedExtendedData), reinterpret_cast<void**>(&dred0));
        if (SUCCEEDED(hrQi0) && dred0 != nullptr) {
            D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT bc0{};
            const HRESULT hrBc0 = dred0->GetAutoBreadcrumbsOutput(&bc0);
            if (SUCCEEDED(hrBc0)) {
                if (bc0.pHeadAutoBreadcrumbNode != nullptr) {
                    LogDredBreadcrumbs0Seh(bc0.pHeadAutoBreadcrumbNode);
                } else {
                    log::Error("FsrDx12Bridge [DRED]: auto-breadcrumbs v0 returned empty list.");
                }
            } else {
                log::Error("FsrDx12Bridge [DRED]: GetAutoBreadcrumbsOutput failed (hr=0x%08lX).",
                           static_cast<unsigned long>(hrBc0));
            }

            D3D12_DRED_PAGE_FAULT_OUTPUT pf0{};
            const HRESULT hrPf0 = dred0->GetPageFaultAllocationOutput(&pf0);
            if (SUCCEEDED(hrPf0)) {
                LogDredPageFault0Seh(pf0);
            } else {
                log::Error("FsrDx12Bridge [DRED]: GetPageFaultAllocationOutput failed (hr=0x%08lX).",
                           static_cast<unsigned long>(hrPf0));
            }
            dred0->Release();
            return;
        }

        log::Error("FsrDx12Bridge [DRED]: ID3D12DeviceRemovedExtendedData unavailable (hr1=0x%08lX, hr0=0x%08lX).",
                   static_cast<unsigned long>(hrQi1),
                   static_cast<unsigned long>(hrQi0));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        log::Error("FsrDx12Bridge [DRED]: exception querying DRED interfaces.");
    }
}

} // namespace

void EnableD3d12DredLocked(FsrBridgeState& b) noexcept {
    if (b.dredAttempted) {
        return;
    }
    b.dredAttempted = true;
    b.dredEnabled   = false;
    if (b.pfnD3d12GetInterface == nullptr) {
        log::Debug("FsrDx12Bridge: D3D12GetInterface unavailable; DRED disabled.");
        return;
    }

    ID3D12DeviceRemovedExtendedDataSettings1* settings1 = nullptr;
    const HRESULT hr1 = b.pfnD3d12GetInterface(
        kClsidD3d12DeviceRemovedExtendedData,
        __uuidof(ID3D12DeviceRemovedExtendedDataSettings1),
        reinterpret_cast<void**>(&settings1));
    if (SUCCEEDED(hr1) && settings1 != nullptr) {
        settings1->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        settings1->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        settings1->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        settings1->Release();
        b.dredEnabled = true;
        log::Debug("FsrDx12Bridge: D3D12 DRED enabled (settings1: breadcrumbs+pagefault+context).");
        return;
    }

    ID3D12DeviceRemovedExtendedDataSettings* settings0 = nullptr;
    const HRESULT hr0 = b.pfnD3d12GetInterface(
        kClsidD3d12DeviceRemovedExtendedData,
        __uuidof(ID3D12DeviceRemovedExtendedDataSettings),
        reinterpret_cast<void**>(&settings0));
    if (SUCCEEDED(hr0) && settings0 != nullptr) {
        settings0->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        settings0->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        settings0->Release();
        b.dredEnabled = true;
        log::Debug("FsrDx12Bridge: D3D12 DRED enabled (settings0: breadcrumbs+pagefault).");
        return;
    }

    log::Debug("FsrDx12Bridge: D3D12 DRED settings unavailable (hr1=0x%08lX, hr0=0x%08lX).",
               static_cast<unsigned long>(hr1),
               static_cast<unsigned long>(hr0));
}

void LogDredReportSehLocked(const FsrBridgeState& b, const char* sourceTag, HRESULT d3d11Reason) noexcept {
    if (g_loggedDredReport.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    const HRESULT d3d12Reason = (b.d3d12Dev != nullptr) ? b.d3d12Dev->GetDeviceRemovedReason() : S_OK;
    const uint64_t fenceCompleted = (b.d3d12Fence != nullptr) ? b.d3d12Fence->GetCompletedValue() : 0ULL;
    log::Error(
        "FsrDx12Bridge [DRED] source='%s' d3d11Reason=0x%08lX d3d12Reason=0x%08lX fenceCompleted=%llu fenceValue=%llu dredEnabled=%d.",
        sourceTag != nullptr ? sourceTag : "<unknown>",
        static_cast<unsigned long>(d3d11Reason),
        static_cast<unsigned long>(d3d12Reason),
        static_cast<unsigned long long>(fenceCompleted),
        static_cast<unsigned long long>(b.fenceValue),
        b.dredEnabled ? 1 : 0);

    const LastFsrDispatchSnapshot& d = b.lastDispatch;
    log::Error(
        "FsrDx12Bridge [DRED] lastDispatch seq=%llu mode=%s ver=0x%llX %ux%u->%ux%u fmt=%s "
        "sharedMv=%d sharedReact=%d fuse24=%d rawDepth=%d sharp=%d(%.2f) reset=%d flags=0x%X "
        "jitter=(%.4f,%.4f) dt=%.2fms near=%.4f far=%.1f fovY=%.4f sig11=%llu sig12=%llu.",
        static_cast<unsigned long long>(d.dispatchSeq),
        GetFsrDisplayName(d.mode),
        static_cast<unsigned long long>(d.versionId),
        d.intW, d.intH, d.dspW, d.dspH,
        d.useR11G11B10 ? "R11G11B10_FLOAT" : "RGBA16F",
        d.sharedMv ? 1 : 0,
        d.sharedReact ? 1 : 0,
        d.fuseStage24 ? 1 : 0,
        d.depthIsRawNdc ? 1 : 0,
        d.enableSharpening ? 1 : 0,
        static_cast<double>(d.sharpness),
        d.reset ? 1 : 0,
        d.flags,
        static_cast<double>(d.jitterX),
        static_cast<double>(d.jitterY),
        static_cast<double>(d.dtMs),
        static_cast<double>(d.nearPlane),
        static_cast<double>(d.farPlane),
        static_cast<double>(d.fovY),
        static_cast<unsigned long long>(d.signalD3d11),
        static_cast<unsigned long long>(d.signalD3d12));

    if (b.d3d12Dev != nullptr) {
        QueryAndLogDredDeviceSeh(b.d3d12Dev);
    } else {
        log::Error("FsrDx12Bridge [DRED]: d3d12Dev is null.");
    }
    log::Flush();
}

} // namespace ru::display::fsr_detail
