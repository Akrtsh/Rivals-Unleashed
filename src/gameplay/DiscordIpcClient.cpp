// SPDX-License-Identifier: MIT
#include "gameplay/DiscordIpcClient.h"

#include "core/Locks.h"
#include "core/Logger.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <new>
#include <string>
#include <string_view>

namespace ru::gameplay {
namespace {

constexpr uint32_t kOpHandshake        = 0u;
constexpr uint32_t kOpFrame            = 1u;
constexpr uint32_t kOpClose            = 2u;
constexpr uint32_t kOpPing             = 3u;
constexpr uint32_t kOpPong             = 4u;
constexpr size_t   kMaxRxPayloadBytes  = 65536u;
constexpr uint32_t kPipeBusyRetryMs    = 1000u;
constexpr uint32_t kStopClearTimeoutMs = 250u;

#pragma pack(push, 1)
struct IpcHeader {
    uint32_t opcode;
    uint32_t length;
};
#pragma pack(pop)
static_assert(sizeof(IpcHeader) == 8);
static_assert(sizeof(SRWLOCK) == sizeof(void*) && alignof(SRWLOCK) == alignof(void*));

SRWLOCK* AsSrwLock(void*& storage) noexcept {
    return reinterpret_cast<SRWLOCK*>(&storage);
}

uint64_t GetCurrentUnixSeconds() noexcept {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER ui{};
    ui.LowPart  = ft.dwLowDateTime;
    ui.HighPart = ft.dwHighDateTime;
    constexpr uint64_t kEpochDiff100Ns = 116444736000000000ULL;
    return (ui.QuadPart > kEpochDiff100Ns) ? ((ui.QuadPart - kEpochDiff100Ns) / 10000000ULL) : 0ULL;
}

bool IsPipeGoneError(DWORD err) noexcept {
    return err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED ||
           err == ERROR_NO_DATA || err == ERROR_OPERATION_ABORTED || err == ERROR_INVALID_HANDLE;
}

void AppendJsonEscaped(std::string& out, std::string_view text) {
    static constexpr char kHex[] = "0123456789abcdef";
    for (unsigned char uc : text) {
        switch (uc) {
            case '"':  out.append("\\\""); break;
            case '\\': out.append("\\\\"); break;
            case '\b': out.append("\\b");  break;
            case '\f': out.append("\\f");  break;
            case '\n': out.append("\\n");  break;
            case '\r': out.append("\\r");  break;
            case '\t': out.append("\\t");  break;
            default:
                if (uc < 0x20u) {
                    out.append("\\u00");
                    out.push_back(kHex[(uc >> 4) & 0x0Fu]);
                    out.push_back(kHex[uc & 0x0Fu]);
                } else {
                    out.push_back(static_cast<char>(uc));
                }
                break;
        }
    }
}

bool ParseJsonStringToken(std::string_view json, size_t& pos, std::string_view& out, bool& hasEscape) noexcept {
    if (pos >= json.size() || json[pos] != '"') return false;
    const size_t start = ++pos;
    hasEscape = false;
    bool esc = false;
    while (pos < json.size()) {
        const char ch = json[pos++];
        if (esc) { esc = false; }
        else if (ch == '\\') { esc = true; hasEscape = true; }
        else if (ch == '"') { out = json.substr(start, pos - 1u - start); return true; }
    }
    return false;
}

bool JsonHasStringField(std::string_view json, std::string_view key, std::string_view expected) noexcept {
    auto skipWs = [&](size_t& p) noexcept {
        while (p < json.size() && (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' || json[p] == '\n')) ++p;
    };
    size_t pos = 0u;
    while (pos < json.size()) {
        if (json[pos] != '"') { ++pos; continue; }
        std::string_view k, v;
        bool kEsc = false, vEsc = false;
        if (!ParseJsonStringToken(json, pos, k, kEsc)) return false;
        size_t after = pos;
        skipWs(after);
        if (after < json.size() && json[after] == ':') {
            ++after;
            skipWs(after);
            if (after < json.size() && json[after] == '"') {
                if (!ParseJsonStringToken(json, after, v, vEsc)) return false;
                if (!kEsc && !vEsc && k == key && v == expected) return true;
                pos = after;
            }
        }
    }
    return false;
}

void CloseHandleIfValid(HANDLE& h) noexcept {
    if (h != nullptr && h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        h = nullptr;
    }
}

} // namespace

std::string ClampUtf8(std::string_view input, size_t maxBytes) {
    std::string cleaned;
    cleaned.reserve((std::min)(input.size(), maxBytes));
    for (unsigned char uc : input) {
        if (uc == '\r' || uc == '\n' || uc == '\t') {
            if (cleaned.empty() || cleaned.back() != ' ') cleaned.push_back(' ');
        } else if (uc >= 0x20u && uc != 0x7Fu) {
            cleaned.push_back(static_cast<char>(uc));
        }
    }

    size_t start = 0u;
    while (start < cleaned.size() && cleaned[start] == ' ') ++start;
    size_t end = cleaned.size();
    while (end > start && cleaned[end - 1u] == ' ') --end;

    std::string trimmed = cleaned.substr(start, end - start);
    if (trimmed.size() > maxBytes) trimmed.resize(maxBytes);

    size_t validEnd = trimmed.size();
    while (validEnd > 0u) {
        const unsigned char last = static_cast<unsigned char>(trimmed[validEnd - 1u]);
        if (last < 0x80u) break;
        size_t seqStart = validEnd;
        while (seqStart > 0u && (static_cast<unsigned char>(trimmed[seqStart - 1u]) & 0xC0u) == 0x80u) --seqStart;
        if (seqStart == 0u) { validEnd = 0u; break; }
        --seqStart;
        const unsigned char lead = static_cast<unsigned char>(trimmed[seqStart]);
        if (lead < 0x80u) { validEnd = seqStart + 1u; break; }
        const size_t expectedLen =
            (lead >= 0xC2u && lead <= 0xDFu) ? 2u :
            (lead >= 0xE0u && lead <= 0xEFu) ? 3u :
            (lead >= 0xF0u && lead <= 0xF4u) ? 4u : 0u;
        const size_t actualLen = validEnd - seqStart;
        if (expectedLen == 0u || actualLen < expectedLen) { validEnd = seqStart; continue; }
        if (actualLen > expectedLen) validEnd = seqStart + expectedLen;
        break;
    }
    trimmed.resize(validEnd);
    while (!trimmed.empty() && trimmed.back() == ' ') trimmed.pop_back();
    return (trimmed.size() >= 2u) ? trimmed : std::string{};
}

struct DiscordIpcClient::Impl {
    std::string  clientId;
    std::wstring pipePrefix;
    uint32_t     maxPipeSlots        = 10u;
    uint32_t     reconnectInitialMs  = 2000u;
    uint32_t     reconnectMaxMs      = 5000u;
    uint32_t     ioTimeoutMs         = 3000u;
    uint32_t     debounceMs          = 250u;
    uint32_t     minUpdateIntervalMs = 4000u;
    uint32_t     keepaliveIntervalMs = 20000u;
    uint32_t     keepaliveTimeoutMs  = 5000u;
    uint32_t     pid                 = 0u;
    DiscordLogFn logInfo             = nullptr;
    DiscordLogFn logDebug            = nullptr;
    DiscordLogFn logWarn             = nullptr;

    SRWLOCK           stateLock  = SRWLOCK_INIT;
    HANDLE            stopEvent  = nullptr;
    HANDLE            wakeEvent  = nullptr;
    HANDLE            readEvent  = nullptr;
    HANDLE            writeEvent = nullptr;
    HANDLE            thread     = nullptr;
    std::atomic<bool> running{false};

    std::string pendingDetails;
    std::string lastSentDetails;
    ULONGLONG   lastChangeMs        = 0ULL;
    bool        dirty               = false;
    uint64_t    sessionStartUnixSec = 0ULL;

    HANDLE     pipe              = INVALID_HANDLE_VALUE;
    OVERLAPPED readOv{};
    bool       readPending       = false;
    uint8_t    hdrBytes[8]{};
    size_t     hdrFilled         = 0u;
    bool       hasSentInitial    = false;
    ULONGLONG  lastSentMs        = 0ULL;
    ULONGLONG  lastRxMs          = 0ULL;
    bool       pingInFlight      = false;
    ULONGLONG  pingSentMs        = 0ULL;
    uint64_t   nonceCounter      = 0ULL;
    bool       loggedWaitingOnce = false;

    void Log(DiscordLogFn fn, const char* fmt, ...) const noexcept {
        if (!fn) return;
        char buf[512]{};
        va_list args;
        va_start(args, fmt);
        std::vsnprintf(buf, sizeof(buf), fmt, args);
        va_end(args);
        fn(buf);
    }

    void CloseEvents() noexcept {
        CloseHandleIfValid(stopEvent);
        CloseHandleIfValid(wakeEvent);
        CloseHandleIfValid(readEvent);
        CloseHandleIfValid(writeEvent);
    }

    static DWORD WINAPI ThreadProc(LPVOID param) noexcept {
        static_cast<Impl*>(param)->WorkerLoop();
        return 0;
    }

    bool IsStopping() const noexcept {
        return stopEvent && WaitForSingleObject(stopEvent, 0u) == WAIT_OBJECT_0;
    }

    void CancelPendingRead() noexcept {
        if (pipe != INVALID_HANDLE_VALUE && readPending) {
            CancelIoEx(pipe, &readOv);
            DWORD dummy = 0u;
            GetOverlappedResult(pipe, &readOv, &dummy, TRUE);
            readPending = false;
        }
    }

    void CloseConnection() noexcept {
        if (pipe != INVALID_HANDLE_VALUE) {
            CancelPendingRead();
            CloseHandle(pipe);
            pipe = INVALID_HANDLE_VALUE;
        }
        hdrFilled      = 0u;
        pingInFlight   = false;
        hasSentInitial = false;
    }

    bool TransferExactTimeout(bool isWrite, void* buf, size_t len, uint32_t timeoutMs, bool honorStop) noexcept {
        if (pipe == INVALID_HANDLE_VALUE) return false;
        HANDLE ev = isWrite ? writeEvent : readEvent;
        auto* bytes = static_cast<uint8_t*>(buf);
        size_t done = 0u;
        const ULONGLONG deadline = GetTickCount64() + timeoutMs;

        while (done < len) {
            if (honorStop && IsStopping()) return false;
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) return false;

            ResetEvent(ev);
            OVERLAPPED ov{};
            ov.hEvent = ev;
            DWORD xfer = 0u;
            const DWORD chunk = static_cast<DWORD>(len - done);
            const BOOL ok = isWrite
                ? WriteFile(pipe, bytes + done, chunk, &xfer, &ov)
                : ReadFile(pipe, bytes + done, chunk, &xfer, &ov);
            if (!ok) {
                if (GetLastError() != ERROR_IO_PENDING) return false;
                const DWORD remainMs = static_cast<DWORD>(deadline - now);
                HANDLE handles[2] = {ev, stopEvent};
                const DWORD waitRes = WaitForMultipleObjects(honorStop ? 2u : 1u, handles, FALSE, remainMs);
                if (waitRes != WAIT_OBJECT_0) {
                    CancelIoEx(pipe, &ov);
                    DWORD dummy = 0u;
                    GetOverlappedResult(pipe, &ov, &dummy, TRUE);
                    return false;
                }
                if (!GetOverlappedResult(pipe, &ov, &xfer, FALSE)) return false;
            }
            if (xfer == 0u) return false;
            done += xfer;
        }
        return true;
    }

    bool WriteFrame(uint32_t opcode, std::string_view payload, uint32_t timeoutMs, bool honorStop = true) noexcept {
        if (pipe == INVALID_HANDLE_VALUE || payload.size() > kMaxRxPayloadBytes) return false;
        std::string packet(sizeof(IpcHeader) + payload.size(), '\0');
        const IpcHeader hdr{opcode, static_cast<uint32_t>(payload.size())};
        std::memcpy(packet.data(), &hdr, sizeof(hdr));
        if (!payload.empty()) std::memcpy(packet.data() + sizeof(hdr), payload.data(), payload.size());
        return TransferExactTimeout(true, packet.data(), packet.size(), timeoutMs, honorStop);
    }

    bool ReadFrameBody(IpcHeader& outHdr, std::string& outPayload, uint32_t timeoutMs, bool headerPreFilled) noexcept {
        if (!headerPreFilled) hdrFilled = 0u;
        if (hdrFilled < sizeof(IpcHeader)) {
            if (!TransferExactTimeout(false, hdrBytes + hdrFilled, sizeof(IpcHeader) - hdrFilled, timeoutMs, true)) {
                return false;
            }
        }
        std::memcpy(&outHdr, hdrBytes, sizeof(outHdr));
        hdrFilled = 0u;
        if (outHdr.length > kMaxRxPayloadBytes) return false;
        outPayload.resize(outHdr.length);
        return outHdr.length == 0u || TransferExactTimeout(false, outPayload.data(), outHdr.length, timeoutMs, true);
    }

    bool FinishPendingHeaderAndDispatch() noexcept {
        IpcHeader hdr{};
        std::string payload;
        if (!ReadFrameBody(hdr, payload, ioTimeoutMs, true)) return false;

        lastRxMs     = GetTickCount64();
        pingInFlight = false;
        if (hdr.opcode == kOpClose) {
            Log(logDebug, "DiscordIpcClient: received CLOSE frame (%s); reconnecting.", payload.c_str());
            return false;
        }
        if (hdr.opcode == kOpPing) return WriteFrame(kOpPong, payload, ioTimeoutMs);
        if (hdr.opcode == kOpFrame && JsonHasStringField(payload, "evt", "ERROR")) {
            Log(logWarn, "DiscordIpcClient: Discord returned ERROR frame: %s", payload.c_str());
        }
        return true;
    }

    bool ArmHeaderRead() noexcept {
        while (!readPending) {
            if (IsStopping() || pipe == INVALID_HANDLE_VALUE) return false;
            ResetEvent(readEvent);
            std::memset(&readOv, 0, sizeof(readOv));
            readOv.hEvent = readEvent;

            DWORD bytes = 0u;
            if (ReadFile(pipe, hdrBytes + hdrFilled, static_cast<DWORD>(sizeof(IpcHeader) - hdrFilled), &bytes, &readOv)) {
                if (bytes == 0u) return false;
                hdrFilled += bytes;
                if (hdrFilled == sizeof(IpcHeader) && !FinishPendingHeaderAndDispatch()) return false;
                continue;
            }
            const DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) { readPending = true; return true; }
            if (!IsPipeGoneError(err)) Log(logDebug, "DiscordIpcClient: ReadFile failed (err=%lu).", err);
            return false;
        }
        return true;
    }

    bool TryOpenAndHandshakeSlot(uint32_t slot, bool& sawBusy) noexcept {
        wchar_t path[160]{};
        std::swprintf(path, std::size(path), L"%s%u", pipePrefix.c_str(), slot);

        HANDLE h = CreateFileW(
            path, GENERIC_READ | GENERIC_WRITE, 0u, nullptr, OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            if (GetLastError() == ERROR_PIPE_BUSY) sawBusy = true;
            return false;
        }
        pipe = h;
        hdrFilled = 0u;
        readPending = false;

        std::string hs;
        hs.reserve(64u + clientId.size());
        hs.append("{\"v\":1,\"client_id\":\"");
        AppendJsonEscaped(hs, clientId);
        hs.append("\"}");

        if (!WriteFrame(kOpHandshake, hs, ioTimeoutMs)) { CloseConnection(); return false; }

        const ULONGLONG deadline = GetTickCount64() + ioTimeoutMs;
        while (!IsStopping()) {
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) break;
            const uint32_t remain = static_cast<uint32_t>(deadline - now);
            IpcHeader hdr{};
            std::string rx;
            if (!ReadFrameBody(hdr, rx, remain, false)) break;
            if (hdr.opcode == kOpPing) { if (!WriteFrame(kOpPong, rx, remain)) break; continue; }
            if (hdr.opcode == kOpClose) break;
            if (hdr.opcode == kOpFrame && JsonHasStringField(rx, "evt", "READY")) {
                lastRxMs          = GetTickCount64();
                pingInFlight      = false;
                hasSentInitial    = false;
                loggedWaitingOnce = false;
                Log(logInfo, "DiscordIpcClient: connected on pipe slot %u (client_id=%s).", slot, clientId.c_str());
                return true;
            }
        }
        CloseConnection();
        return false;
    }

    bool TryConnectAnySlot(bool& sawBusy) noexcept {
        sawBusy = false;
        for (uint32_t slot = 0u; slot < maxPipeSlots && !IsStopping(); ++slot) {
            if (TryOpenAndHandshakeSlot(slot, sawBusy)) return true;
        }
        return false;
    }

    bool SendActivity(std::string_view details) noexcept {
        std::string frame;
        frame.reserve(220u + details.size());
        frame.append("{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":");
        frame.append(std::to_string(pid));
        frame.append(",\"activity\":{\"timestamps\":{\"start\":");
        frame.append(std::to_string(sessionStartUnixSec));
        frame.push_back('}');
        if (details.size() >= 2u) {
            frame.append(",\"details\":\"");
            AppendJsonEscaped(frame, details);
            frame.push_back('"');
        }
        frame.append("}},\"nonce\":\"ru-");
        frame.append(std::to_string(++nonceCounter));
        frame.append("\"}");

        if (!WriteFrame(kOpFrame, frame, ioTimeoutMs)) return false;
        Log(logDebug, "DiscordIpcClient: sent SET_ACTIVITY (details=\"%.*s\").",
            static_cast<int>(details.size()), details.data());
        return true;
    }

    void WorkerLoop() noexcept {
        uint32_t backoffMs = reconnectInitialMs;

        while (!IsStopping()) {
            bool sawBusy = false;
            if (!TryConnectAnySlot(sawBusy)) {
                if (!loggedWaitingOnce) {
                    loggedWaitingOnce = true;
                    Log(logDebug, "DiscordIpcClient: Discord not running; waiting in background to auto-connect.");
                }
                const uint32_t waitMs = sawBusy ? (std::min)(backoffMs, kPipeBusyRetryMs) : backoffMs;
                if (!sawBusy) backoffMs = (std::min)(backoffMs + 1000u, reconnectMaxMs);

                const ULONGLONG retryAt = GetTickCount64() + waitMs;
                HANDLE handles[2] = {stopEvent, wakeEvent};
                while (!IsStopping()) {
                    const ULONGLONG now = GetTickCount64();
                    if (now >= retryAt) break;
                    if (WaitForMultipleObjects(2u, handles, FALSE, static_cast<DWORD>(retryAt - now)) == WAIT_OBJECT_0) {
                        return;
                    }
                }
                continue;
            }

            backoffMs = reconnectInitialMs;

            while (!IsStopping() && pipe != INVALID_HANDLE_VALUE) {
                if (!ArmHeaderRead()) break;

                const ULONGLONG now = GetTickCount64();
                if (pingInFlight) {
                    if (now >= pingSentMs + keepaliveTimeoutMs) {
                        Log(logDebug, "DiscordIpcClient: keepalive PONG timeout; reconnecting.");
                        break;
                    }
                } else if (now >= lastRxMs + keepaliveIntervalMs) {
                    if (!WriteFrame(kOpPing, "{}", ioTimeoutMs)) break;
                    pingInFlight = true;
                    pingSentMs   = now;
                }

                bool shouldSendNow = false;
                std::string detailsSnapshot;
                ULONGLONG sendAtMs = 0ULL;
                {
                    ru::SrwSharedLock lock(stateLock);
                    if (!hasSentInitial || dirty || pendingDetails != lastSentDetails) {
                        sendAtMs = hasSentInitial ? (std::max)(lastChangeMs + debounceMs, lastSentMs + minUpdateIntervalMs) : now;
                        if (now >= sendAtMs) {
                            shouldSendNow   = true;
                            detailsSnapshot = pendingDetails;
                        }
                    }
                }

                if (shouldSendNow) {
                    if (!SendActivity(detailsSnapshot)) break;
                    hasSentInitial = true;
                    lastSentMs     = GetTickCount64();
                    ru::SrwExclusiveLock lock(stateLock);
                    lastSentDetails = detailsSnapshot;
                    if (pendingDetails == lastSentDetails) dirty = false;
                    continue;
                }

                const ULONGLONG nowAfter   = GetTickCount64();
                const ULONGLONG kaDeadline = pingInFlight ? (pingSentMs + keepaliveTimeoutMs) : (lastRxMs + keepaliveIntervalMs);
                const ULONGLONG nextWake   = (sendAtMs > 0ULL && sendAtMs < kaDeadline) ? sendAtMs : kaDeadline;
                const DWORD waitMs         = (nextWake > nowAfter) ? static_cast<DWORD>(nextWake - nowAfter) : 1u;

                HANDLE handles[3] = {stopEvent, wakeEvent, readEvent};
                const DWORD res = WaitForMultipleObjects(3u, handles, FALSE, waitMs);
                if (res == WAIT_OBJECT_0) break;
                if (res == WAIT_OBJECT_0 + 2u) {
                    DWORD bytes = 0u;
                    if (!GetOverlappedResult(pipe, &readOv, &bytes, FALSE)) {
                        if (GetLastError() == ERROR_IO_INCOMPLETE) continue;
                        readPending = false;
                        break;
                    }
                    readPending = false;
                    if (bytes == 0u) break;
                    hdrFilled += bytes;
                    if (!FinishPendingHeaderAndDispatch()) break;
                }
            }

            if (IsStopping()) {
                CancelPendingRead();
                if (pipe != INVALID_HANDLE_VALUE) {
                    const std::string clearFrame =
                        "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":" + std::to_string(pid) +
                        ",\"activity\":null},\"nonce\":\"ru-clear\"}";
                    (void)WriteFrame(kOpFrame, clearFrame, kStopClearTimeoutMs, false);
                }
                CloseConnection();
                return;
            }

            Log(logDebug, "DiscordIpcClient: disconnected from Discord; will reconnect automatically.");
            CloseConnection();
        }
    }
};

DiscordIpcClient::~DiscordIpcClient() noexcept {
    Stop();
}

bool DiscordIpcClient::Start(const DiscordIpcConfig& cfg) noexcept {
    ru::SrwExclusiveLock lifecycleGuard(*AsSrwLock(m_lifecycleLock));
    {
        ru::SrwSharedLock implGuard(*AsSrwLock(m_implLock));
        if (m_impl && m_impl->running.load(std::memory_order_acquire)) return true;
    }

    auto* impl = new (std::nothrow) Impl();
    if (!impl) return false;

    impl->clientId            = (cfg.clientId && cfg.clientId[0] != '\0') ? cfg.clientId : "1124352992297111622";
    impl->pipePrefix          = (cfg.pipePrefix && cfg.pipePrefix[0] != L'\0') ? cfg.pipePrefix : L"\\\\.\\pipe\\discord-ipc-";
    impl->maxPipeSlots        = (std::clamp)(cfg.maxPipeSlots, 1u, 32u);
    impl->reconnectInitialMs  = (std::max)(cfg.reconnectInitialMs, 50u);
    impl->reconnectMaxMs      = (std::max)(cfg.reconnectMaxMs, impl->reconnectInitialMs);
    impl->ioTimeoutMs         = (std::max)(cfg.ioTimeoutMs, 100u);
    impl->debounceMs          = cfg.debounceMs;
    impl->minUpdateIntervalMs = cfg.minUpdateIntervalMs;
    impl->keepaliveIntervalMs = (std::max)(cfg.keepaliveIntervalMs, 200u);
    impl->keepaliveTimeoutMs  = (std::max)(cfg.keepaliveTimeoutMs, 100u);
    impl->pid                 = (cfg.pidOverride != 0u) ? cfg.pidOverride : GetCurrentProcessId();
    impl->logInfo             = cfg.logInfo;
    impl->logDebug            = cfg.logDebug;
    impl->logWarn             = cfg.logWarn;
    impl->sessionStartUnixSec = GetCurrentUnixSeconds();

    if (cfg.initialDetails && cfg.initialDetails[0] != '\0') {
        std::string clamped = ClampUtf8(cfg.initialDetails, 128u);
        if (!clamped.empty()) {
            impl->pendingDetails = std::move(clamped);
            impl->lastChangeMs   = GetTickCount64();
            impl->dirty          = true;
        }
    }

    impl->stopEvent  = CreateEventW(nullptr, TRUE,  FALSE, nullptr);
    impl->wakeEvent  = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    impl->readEvent  = CreateEventW(nullptr, TRUE,  FALSE, nullptr);
    impl->writeEvent = CreateEventW(nullptr, TRUE,  FALSE, nullptr);
    if (!impl->stopEvent || !impl->wakeEvent || !impl->readEvent || !impl->writeEvent) {
        impl->CloseEvents();
        delete impl;
        return false;
    }

    impl->running.store(true, std::memory_order_release);
    impl->thread = CreateThread(nullptr, 0u, &Impl::ThreadProc, impl, 0u, nullptr);
    if (!impl->thread) {
        impl->running.store(false, std::memory_order_release);
        impl->CloseEvents();
        delete impl;
        return false;
    }

    ru::SrwExclusiveLock implGuard(*AsSrwLock(m_implLock));
    m_impl = impl;
    return true;
}

void DiscordIpcClient::Stop(bool inDllMain) noexcept {
    ru::SrwExclusiveLock lifecycleGuard(*AsSrwLock(m_lifecycleLock));
    Impl* impl = nullptr;
    {
        ru::SrwExclusiveLock implGuard(*AsSrwLock(m_implLock));
        impl = m_impl;
        m_impl = nullptr;
    }
    if (!impl) return;

    impl->running.store(false, std::memory_order_release);
    if (impl->stopEvent) SetEvent(impl->stopEvent);
    if (impl->thread) {
        const DWORD waitRes = WaitForSingleObject(impl->thread, inDllMain ? 0u : 2000u);
        if (waitRes != WAIT_OBJECT_0) {
            if (!inDllMain) {
                ru::log::Warn("DiscordIpcClient: worker thread did not exit within 2000 ms (wait=0x%lX); skipping cleanup.",
                              static_cast<unsigned long>(waitRes));
            }
            return;
        }
        CloseHandleIfValid(impl->thread);
    }
    impl->CloseConnection();
    {
        ru::SrwExclusiveLock stateGuard(impl->stateLock);
        CloseHandleIfValid(impl->wakeEvent);
    }
    impl->CloseEvents();
    delete impl;
}

void DiscordIpcClient::SetStatus(std::string_view detailsUtf8) noexcept {
    std::string clamped = ClampUtf8(detailsUtf8, 128u);
    if (clamped.empty()) return;

    ru::SrwSharedLock implGuard(*AsSrwLock(m_implLock));
    Impl* impl = m_impl;
    if (impl && impl->running.load(std::memory_order_acquire)) {
        ru::SrwExclusiveLock stateGuard(impl->stateLock);
        if (clamped != impl->pendingDetails) {
            impl->pendingDetails = std::move(clamped);
            impl->lastChangeMs   = GetTickCount64();
            impl->dirty          = true;
            if (impl->wakeEvent) SetEvent(impl->wakeEvent);
        }
    }
}

} // namespace ru::gameplay
