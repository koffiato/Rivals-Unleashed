// SPDX-License-Identifier: MIT
#include "gameplay/DiscordIpcClient.h"

#include "core/Logger.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <new>
#include <string>
#include <string_view>

namespace ru::gameplay {
namespace {

constexpr uint32_t kOpHandshake = 0u;
constexpr uint32_t kOpFrame     = 1u;
constexpr uint32_t kOpClose     = 2u;
constexpr uint32_t kOpPing      = 3u;
constexpr uint32_t kOpPong      = 4u;

constexpr size_t   kMaxRxPayloadBytes = 65536u;
constexpr uint32_t kPipeBusyRetryMs   = 1000u;
constexpr uint32_t kStopClearTimeoutMs = 250u;

#pragma pack(push, 1)
struct IpcHeader {
    uint32_t opcode;
    uint32_t length;
};
#pragma pack(pop)
static_assert(sizeof(IpcHeader) == 8, "Discord IPC header must be 8 bytes");

uint64_t GetCurrentUnixSeconds() noexcept {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER ui{};
    ui.LowPart  = ft.dwLowDateTime;
    ui.HighPart = ft.dwHighDateTime;
    constexpr uint64_t kEpochDiff100Ns = 116444736000000000ULL;
    if (ui.QuadPart <= kEpochDiff100Ns) {
        return 0ULL;
    }
    return (ui.QuadPart - kEpochDiff100Ns) / 10000000ULL;
}

bool IsAsciiWhitespace(char ch) noexcept {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
}

bool IsPipeGoneError(DWORD err) noexcept {
    return err == ERROR_BROKEN_PIPE ||
           err == ERROR_PIPE_NOT_CONNECTED ||
           err == ERROR_NO_DATA ||
           err == ERROR_OPERATION_ABORTED ||
           err == ERROR_INVALID_HANDLE;
}

static_assert(sizeof(SRWLOCK) == sizeof(void*) && alignof(SRWLOCK) == alignof(void*),
              "SRWLOCK must match pointer size and alignment");

SRWLOCK* AsSrwLock(void*& storage) noexcept {
    return reinterpret_cast<SRWLOCK*>(&storage);
}

} // namespace

std::string ClampUtf8(std::string_view input, size_t maxBytes) {
    std::string cleaned;
    cleaned.reserve((std::min)(input.size(), maxBytes));

    for (unsigned char uc : input) {
        if (uc == '\r' || uc == '\n' || uc == '\t') {
            if (cleaned.empty() || cleaned.back() != ' ') {
                cleaned.push_back(' ');
            }
        } else if (uc < 0x20u || uc == 0x7Fu) {
            continue;
        } else {
            cleaned.push_back(static_cast<char>(uc));
        }
    }

    size_t start = 0;
    while (start < cleaned.size() && cleaned[start] == ' ') {
        ++start;
    }
    size_t end = cleaned.size();
    while (end > start && cleaned[end - 1] == ' ') {
        --end;
    }

    std::string trimmed = cleaned.substr(start, end - start);
    if (trimmed.size() > maxBytes) {
        trimmed.resize(maxBytes);
    }

    // Strip any trailing incomplete or malformed UTF-8 sequences (both after maxBytes
    // truncation and if the caller passed a pre-truncated string).
    size_t validEnd = trimmed.size();
    while (validEnd > 0) {
        const unsigned char last = static_cast<unsigned char>(trimmed[validEnd - 1]);
        if (last < 0x80u) {
            break;
        }
        size_t seqStart = validEnd;
        while (seqStart > 0 && (static_cast<unsigned char>(trimmed[seqStart - 1]) & 0xC0u) == 0x80u) {
            --seqStart;
        }
        if (seqStart == 0) {
            validEnd = 0;
            break;
        }
        --seqStart;
        const unsigned char lead = static_cast<unsigned char>(trimmed[seqStart]);
        if (lead < 0x80u) {
            // Orphaned continuation byte(s) after ASCII.
            validEnd = seqStart + 1u;
            break;
        }
        size_t expectedLen = 0u;
        if (lead >= 0xC2u && lead <= 0xDFu) {
            expectedLen = 2u;
        } else if (lead >= 0xE0u && lead <= 0xEFu) {
            expectedLen = 3u;
        } else if (lead >= 0xF0u && lead <= 0xF4u) {
            expectedLen = 4u;
        }
        const size_t actualLen = validEnd - seqStart;
        if (expectedLen == 0u || actualLen < expectedLen) {
            validEnd = seqStart;
            continue;
        }
        if (actualLen > expectedLen) {
            validEnd = seqStart + expectedLen;
        }
        break;
    }
    trimmed.resize(validEnd);
    while (!trimmed.empty() && trimmed.back() == ' ') {
        trimmed.pop_back();
    }

    if (trimmed.size() < 2u) {
        return {};
    }
    return trimmed;
}

void AppendJsonEscaped(std::string& out, std::string_view text) {
    static constexpr char kHex[] = "0123456789abcdef";
    for (unsigned char uc : text) {
        switch (uc) {
            case '"':  out.append("\\\""); break;
            case '\\': out.append("\\\\"); break;
            case '\b': out.append("\\b"); break;
            case '\f': out.append("\\f"); break;
            case '\n': out.append("\\n"); break;
            case '\r': out.append("\\r"); break;
            case '\t': out.append("\\t"); break;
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

bool JsonHasStringField(std::string_view json, std::string_view key, std::string_view expected) noexcept {
    size_t pos = 0;
    bool inString = false;
    bool escaped  = false;

    while (pos < json.size()) {
        const char ch = json[pos];
        if (!inString) {
            if (ch == '"') {
                const size_t keyStart = pos + 1;
                size_t scan = keyStart;
                bool keyEscaped = false;
                while (scan < json.size()) {
                    const char kc = json[scan];
                    if (keyEscaped) {
                        keyEscaped = false;
                    } else if (kc == '\\') {
                        keyEscaped = true;
                    } else if (kc == '"') {
                        break;
                    }
                    ++scan;
                }
                if (scan >= json.size()) {
                    return false;
                }

                const std::string_view foundKey = json.substr(keyStart, scan - keyStart);
                size_t after = scan + 1;
                while (after < json.size() && IsAsciiWhitespace(json[after])) {
                    ++after;
                }
                if (after < json.size() && json[after] == ':') {
                    ++after;
                    while (after < json.size() && IsAsciiWhitespace(json[after])) {
                        ++after;
                    }
                    if (!keyEscaped && foundKey == key && after < json.size() && json[after] == '"') {
                        const size_t valStart = after + 1;
                        size_t valEnd = valStart;
                        bool valEscaped = false;
                        while (valEnd < json.size()) {
                            const char vc = json[valEnd];
                            if (valEscaped) {
                                valEscaped = false;
                            } else if (vc == '\\') {
                                valEscaped = true;
                            } else if (vc == '"') {
                                break;
                            }
                            ++valEnd;
                        }
                        if (valEnd < json.size() && !valEscaped &&
                            json.substr(valStart, valEnd - valStart) == expected) {
                            return true;
                        }
                    }
                }
                pos = scan + 1;
                continue;
            }
            ++pos;
        } else {
            if (escaped) {
                escaped = false;
            } else if (ch == '\\') {
                escaped = true;
            } else if (ch == '"') {
                inString = false;
            }
            ++pos;
        }
    }
    return false;
}

struct DiscordIpcClient::Impl {
    // Config strings copied so caller pointers need not outlive Start().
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

    // Lifecycle & synchronization.
    SRWLOCK           stateLock  = SRWLOCK_INIT;
    HANDLE            stopEvent  = nullptr; // manual-reset
    HANDLE            wakeEvent  = nullptr; // auto-reset
    HANDLE            readEvent  = nullptr; // manual-reset
    HANDLE            writeEvent = nullptr; // manual-reset
    HANDLE            thread     = nullptr;
    std::atomic<bool> running{false};
    std::atomic<bool> connected{false};
    std::atomic<uint64_t> sentActivityCount{0};
    std::atomic<uint64_t> reconnectCount{0};

    // Cached status state (guarded by stateLock).
    std::string pendingDetails;
    std::string lastSentDetails;
    ULONGLONG   lastChangeMs = 0ULL;
    bool        dirty        = false;
    uint64_t    sessionStartUnixSec = 0ULL;

    // Worker-thread-only connection state.
    HANDLE     pipe               = INVALID_HANDLE_VALUE;
    OVERLAPPED readOv{};
    bool       readPending        = false;
    uint8_t    hdrBytes[8]{};
    size_t     hdrFilled          = 0u;
    bool       hasSentInitial     = false;
    ULONGLONG  lastSentMs         = 0ULL;
    ULONGLONG  lastRxMs           = 0ULL;
    bool       pingInFlight       = false;
    ULONGLONG  pingSentMs         = 0ULL;
    uint64_t   nonceCounter       = 0ULL;
    bool       loggedWaitingOnce  = false;
    bool       everConnected      = false;

    void Log(DiscordLogFn fn, const char* fmt, ...) const noexcept {
        if (!fn) {
            return;
        }
        char buf[512]{};
        va_list args;
        va_start(args, fmt);
        std::vsnprintf(buf, sizeof(buf), fmt, args);
        va_end(args);
        fn(buf);
    }

    static DWORD WINAPI ThreadProc(LPVOID param) noexcept {
        auto* self = static_cast<Impl*>(param);
        self->WorkerLoop();
        return 0;
    }

    bool IsStopping() const noexcept {
        return stopEvent && WaitForSingleObject(stopEvent, 0) == WAIT_OBJECT_0;
    }

    void CloseConnection() noexcept {
        if (pipe != INVALID_HANDLE_VALUE) {
            if (readPending) {
                CancelIoEx(pipe, &readOv);
                DWORD dummy = 0;
                GetOverlappedResult(pipe, &readOv, &dummy, TRUE);
                readPending = false;
            }
            CloseHandle(pipe);
            pipe = INVALID_HANDLE_VALUE;
        }
        hdrFilled      = 0u;
        pingInFlight   = false;
        hasSentInitial = false;
        connected.store(false, std::memory_order_release);
    }

    bool WriteExactTimeout(const void* data, size_t len, uint32_t timeoutMs, bool honorStop) noexcept {
        if (pipe == INVALID_HANDLE_VALUE) {
            return false;
        }
        const auto* bytes = static_cast<const uint8_t*>(data);
        size_t sent = 0u;
        const ULONGLONG deadline = GetTickCount64() + timeoutMs;

        while (sent < len) {
            if (honorStop && IsStopping()) {
                return false;
            }
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) {
                return false;
            }
            const DWORD remainMs = static_cast<DWORD>(deadline - now);

            ResetEvent(writeEvent);
            OVERLAPPED ov{};
            ov.hEvent = writeEvent;

            DWORD written = 0;
            const DWORD chunk = static_cast<DWORD>(len - sent);
            if (WriteFile(pipe, bytes + sent, chunk, &written, &ov)) {
                if (written == 0) {
                    return false;
                }
                sent += written;
                continue;
            }

            const DWORD err = GetLastError();
            if (err != ERROR_IO_PENDING) {
                return false;
            }

            DWORD waitRes = WAIT_FAILED;
            if (honorStop) {
                HANDLE handles[2] = {stopEvent, writeEvent};
                waitRes = WaitForMultipleObjects(2, handles, FALSE, remainMs);
                if (waitRes != WAIT_OBJECT_0 + 1) {
                    CancelIoEx(pipe, &ov);
                    DWORD dummy = 0;
                    GetOverlappedResult(pipe, &ov, &dummy, TRUE);
                    return false;
                }
            } else {
                waitRes = WaitForSingleObject(writeEvent, remainMs);
                if (waitRes != WAIT_OBJECT_0) {
                    CancelIoEx(pipe, &ov);
                    DWORD dummy = 0;
                    GetOverlappedResult(pipe, &ov, &dummy, TRUE);
                    return false;
                }
            }

            if (!GetOverlappedResult(pipe, &ov, &written, FALSE) || written == 0) {
                return false;
            }
            sent += written;
        }
        return true;
    }

    bool WriteFrame(uint32_t opcode, std::string_view payload, uint32_t timeoutMs, bool honorStop = true) noexcept {
        if (pipe == INVALID_HANDLE_VALUE || payload.size() > kMaxRxPayloadBytes) {
            return false;
        }
        std::string packet;
        packet.resize(sizeof(IpcHeader) + payload.size());
        IpcHeader hdr{opcode, static_cast<uint32_t>(payload.size())};
        std::memcpy(packet.data(), &hdr, sizeof(hdr));
        if (!payload.empty()) {
            std::memcpy(packet.data() + sizeof(hdr), payload.data(), payload.size());
        }
        return WriteExactTimeout(packet.data(), packet.size(), timeoutMs, honorStop);
    }

    bool ReadExactTimeout(void* dst, size_t len, uint32_t timeoutMs) noexcept {
        if (pipe == INVALID_HANDLE_VALUE) {
            return false;
        }
        auto* out = static_cast<uint8_t*>(dst);
        size_t got = 0u;
        const ULONGLONG deadline = GetTickCount64() + timeoutMs;

        while (got < len) {
            if (IsStopping()) {
                return false;
            }
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) {
                return false;
            }
            const DWORD remainMs = static_cast<DWORD>(deadline - now);

            ResetEvent(readEvent);
            OVERLAPPED ov{};
            ov.hEvent = readEvent;

            DWORD bytes = 0;
            if (ReadFile(pipe, out + got, static_cast<DWORD>(len - got), &bytes, &ov)) {
                if (bytes == 0) {
                    return false;
                }
                got += bytes;
                continue;
            }

            const DWORD err = GetLastError();
            if (err != ERROR_IO_PENDING) {
                return false;
            }

            HANDLE handles[2] = {stopEvent, readEvent};
            const DWORD waitRes = WaitForMultipleObjects(2, handles, FALSE, remainMs);
            if (waitRes != WAIT_OBJECT_0 + 1) {
                CancelIoEx(pipe, &ov);
                DWORD dummy = 0;
                GetOverlappedResult(pipe, &ov, &dummy, TRUE);
                return false;
            }

            if (!GetOverlappedResult(pipe, &ov, &bytes, FALSE) || bytes == 0) {
                return false;
            }
            got += bytes;
        }
        return true;
    }

    bool ReadFrameTimeout(uint32_t& outOpcode, std::string& outPayload, uint32_t timeoutMs) noexcept {
        IpcHeader hdr{};
        if (!ReadExactTimeout(&hdr, sizeof(hdr), timeoutMs)) {
            return false;
        }
        if (hdr.length > kMaxRxPayloadBytes) {
            return false;
        }
        outOpcode = hdr.opcode;
        outPayload.resize(hdr.length);
        if (hdr.length > 0u) {
            if (!ReadExactTimeout(outPayload.data(), hdr.length, timeoutMs)) {
                return false;
            }
        }
        return true;
    }

    // Completes a header read after at least 1 byte has already arrived or while polling.
    // Returns false if the pipe broke or timed out before a complete frame arrived.
    bool FinishPendingHeaderAndDispatch() noexcept {
        if (hdrFilled < sizeof(IpcHeader)) {
            if (!ReadExactTimeout(hdrBytes + hdrFilled, sizeof(IpcHeader) - hdrFilled, ioTimeoutMs)) {
                return false;
            }
            hdrFilled = sizeof(IpcHeader);
        }

        IpcHeader hdr{};
        std::memcpy(&hdr, hdrBytes, sizeof(hdr));
        hdrFilled = 0u;

        if (hdr.length > kMaxRxPayloadBytes) {
            Log(logWarn, "DiscordIPC: invalid frame length (%u); reconnecting.", hdr.length);
            return false;
        }

        std::string payload;
        payload.resize(hdr.length);
        if (hdr.length > 0u && !ReadExactTimeout(payload.data(), hdr.length, ioTimeoutMs)) {
            return false;
        }

        lastRxMs     = GetTickCount64();
        pingInFlight = false;

        if (hdr.opcode == kOpClose) {
            Log(logInfo, "DiscordIPC: received CLOSE frame (%s); reconnecting.", payload.c_str());
            return false;
        }
        if (hdr.opcode == kOpPing) {
            if (!WriteFrame(kOpPong, payload, ioTimeoutMs)) {
                return false;
            }
            return true;
        }
        if (hdr.opcode == kOpPong) {
            return true;
        }
        if (hdr.opcode == kOpFrame) {
            if (JsonHasStringField(payload, "evt", "ERROR")) {
                Log(logWarn, "DiscordIPC: Discord returned ERROR frame: %s", payload.c_str());
            } else {
                Log(logDebug, "DiscordIPC: rx frame (%zu bytes)", payload.size());
            }
        }
        return true;
    }

    // Arms a persistent async header read so pipe closure is detected immediately.
    bool ArmHeaderRead() noexcept {
        while (!readPending) {
            if (IsStopping() || pipe == INVALID_HANDLE_VALUE) {
                return false;
            }
            ResetEvent(readEvent);
            std::memset(&readOv, 0, sizeof(readOv));
            readOv.hEvent = readEvent;

            DWORD bytes = 0;
            const DWORD want = static_cast<DWORD>(sizeof(IpcHeader) - hdrFilled);
            if (ReadFile(pipe, hdrBytes + hdrFilled, want, &bytes, &readOv)) {
                if (bytes == 0) {
                    return false;
                }
                hdrFilled += bytes;
                if (hdrFilled == sizeof(IpcHeader)) {
                    if (!FinishPendingHeaderAndDispatch()) {
                        return false;
                    }
                    continue;
                }
                continue;
            }

            const DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                readPending = true;
                return true;
            }
            if (!IsPipeGoneError(err)) {
                Log(logDebug, "DiscordIPC: ReadFile failed (err=%lu).", err);
            }
            return false;
        }
        return true;
    }

    bool TryOpenAndHandshakeSlot(uint32_t slot, bool& sawBusy) noexcept {
        wchar_t path[160]{};
        std::swprintf(path, sizeof(path) / sizeof(path[0]), L"%s%u", pipePrefix.c_str(), slot);

        HANDLE h = CreateFileW(
            path,
            GENERIC_READ | GENERIC_WRITE,
            0,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED,
            nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            const DWORD err = GetLastError();
            if (err == ERROR_PIPE_BUSY) {
                sawBusy = true;
            }
            return false;
        }

        pipe = h;
        hdrFilled = 0u;
        readPending = false;

        std::string hs;
        hs.reserve(64 + clientId.size());
        hs.append("{\"v\":1,\"client_id\":\"");
        AppendJsonEscaped(hs, clientId);
        hs.append("\"}");

        if (!WriteFrame(kOpHandshake, hs, ioTimeoutMs)) {
            CloseConnection();
            return false;
        }

        const ULONGLONG hsDeadline = GetTickCount64() + ioTimeoutMs;
        while (!IsStopping()) {
            const ULONGLONG now = GetTickCount64();
            if (now >= hsDeadline) {
                break;
            }
            const uint32_t remain = static_cast<uint32_t>(hsDeadline - now);
            uint32_t op = 0;
            std::string rx;
            if (!ReadFrameTimeout(op, rx, remain)) {
                break;
            }
            if (op == kOpPing) {
                if (!WriteFrame(kOpPong, rx, remain)) {
                    break;
                }
                continue;
            }
            if (op == kOpClose) {
                break;
            }
            if (op == kOpFrame && JsonHasStringField(rx, "evt", "READY")) {
                lastRxMs       = GetTickCount64();
                pingInFlight   = false;
                hasSentInitial = false;
                connected.store(true, std::memory_order_release);
                if (everConnected) {
                    reconnectCount.fetch_add(1ULL, std::memory_order_acq_rel);
                }
                everConnected     = true;
                loggedWaitingOnce = false;
                Log(logInfo, "DiscordIPC: connected on pipe slot %u (client_id=%s).", slot, clientId.c_str());
                return true;
            }
        }

        CloseConnection();
        return false;
    }

    bool TryConnectAnySlot(bool& sawBusy) noexcept {
        sawBusy = false;
        for (uint32_t slot = 0u; slot < maxPipeSlots; ++slot) {
            if (IsStopping()) {
                return false;
            }
            if (TryOpenAndHandshakeSlot(slot, sawBusy)) {
                return true;
            }
        }
        return false;
    }

    bool SendActivity(std::string_view details) noexcept {
        std::string frame;
        frame.reserve(220 + details.size());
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

        if (!WriteFrame(kOpFrame, frame, ioTimeoutMs)) {
            return false;
        }
        sentActivityCount.fetch_add(1ULL, std::memory_order_acq_rel);
        Log(logDebug, "DiscordIPC: sent SET_ACTIVITY (details=\"%.*s\").",
            static_cast<int>(details.size()), details.data());
        return true;
    }

    void SendClearOnStop() noexcept {
        if (pipe == INVALID_HANDLE_VALUE) {
            return;
        }
        std::string frame;
        frame.reserve(128);
        frame.append("{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":");
        frame.append(std::to_string(pid));
        frame.append(",\"activity\":null},\"nonce\":\"ru-clear\"}");
        (void)WriteFrame(kOpFrame, frame, kStopClearTimeoutMs, false);
    }

    void WorkerLoop() noexcept {
        uint32_t currentBackoffMs = reconnectInitialMs;

        while (!IsStopping()) {
            // 1. Disconnected phase: scan discord-ipc-0..N with bounded backoff.
            bool sawBusy = false;
            if (!TryConnectAnySlot(sawBusy)) {
                if (!loggedWaitingOnce) {
                    loggedWaitingOnce = true;
                    Log(logInfo, "DiscordIPC: Discord not running; waiting in background to auto-connect.");
                }

                const uint32_t waitMs = sawBusy
                    ? (std::min)(currentBackoffMs, kPipeBusyRetryMs)
                    : currentBackoffMs;
                if (!sawBusy) {
                    const uint32_t nextBackoff = currentBackoffMs + 1000u;
                    currentBackoffMs = (std::min)(nextBackoff, reconnectMaxMs);
                }

                const ULONGLONG retryAt = GetTickCount64() + waitMs;
                while (!IsStopping()) {
                    const ULONGLONG now = GetTickCount64();
                    if (now >= retryAt) {
                        break;
                    }
                    const DWORD remain = static_cast<DWORD>(retryAt - now);
                    HANDLE waitHandles[2] = {stopEvent, wakeEvent};
                    const DWORD res = WaitForMultipleObjects(2, waitHandles, FALSE, remain);
                    if (res == WAIT_OBJECT_0) {
                        return;
                    }
                    // On wakeEvent (status updated while disconnected), keep waiting out remaining backoff.
                }
                continue;
            }

            currentBackoffMs = reconnectInitialMs;

            // 2. Connected phase: maintain persistent overlapped ReadFile, handle keepalive & coalesced sends.
            while (!IsStopping() && pipe != INVALID_HANDLE_VALUE) {
                if (!ArmHeaderRead()) {
                    break;
                }

                const ULONGLONG now = GetTickCount64();

                // Check keepalive deadline.
                if (pingInFlight) {
                    if (now >= pingSentMs + keepaliveTimeoutMs) {
                        Log(logInfo, "DiscordIPC: keepalive PONG timeout; reconnecting.");
                        break;
                    }
                } else if (now >= lastRxMs + keepaliveIntervalMs) {
                    if (!WriteFrame(kOpPing, "{}", ioTimeoutMs)) {
                        break;
                    }
                    pingInFlight = true;
                    pingSentMs   = now;
                }

                // Check whether an activity frame is ready to send.
                bool shouldSendNow = false;
                std::string detailsSnapshot;
                ULONGLONG sendAtMs = 0ULL;
                {
                    AcquireSRWLockShared(&stateLock);
                    const bool needsSend = (!hasSentInitial) || dirty || (pendingDetails != lastSentDetails);
                    if (needsSend) {
                        if (!hasSentInitial) {
                            sendAtMs = now;
                        } else {
                            const ULONGLONG debounceAt = lastChangeMs + debounceMs;
                            const ULONGLONG rateAt     = lastSentMs + minUpdateIntervalMs;
                            sendAtMs = (std::max)(debounceAt, rateAt);
                        }
                        if (now >= sendAtMs) {
                            shouldSendNow   = true;
                            detailsSnapshot = pendingDetails;
                        }
                    }
                    ReleaseSRWLockShared(&stateLock);
                }

                if (shouldSendNow) {
                    if (!SendActivity(detailsSnapshot)) {
                        break;
                    }
                    hasSentInitial = true;
                    lastSentMs     = GetTickCount64();

                    AcquireSRWLockExclusive(&stateLock);
                    lastSentDetails = detailsSnapshot;
                    if (pendingDetails == lastSentDetails) {
                        dirty = false;
                    }
                    ReleaseSRWLockExclusive(&stateLock);
                    continue;
                }

                // Compute next wake timeout from keepalive and scheduled send deadlines.
                const ULONGLONG nowAfter = GetTickCount64();
                const ULONGLONG kaDeadline = pingInFlight
                    ? (pingSentMs + keepaliveTimeoutMs)
                    : (lastRxMs + keepaliveIntervalMs);
                ULONGLONG nextWake = kaDeadline;
                if (sendAtMs > 0ULL && sendAtMs < nextWake) {
                    nextWake = sendAtMs;
                }
                const DWORD waitMs = (nextWake > nowAfter)
                    ? static_cast<DWORD>(nextWake - nowAfter)
                    : 1u;

                HANDLE handles[3] = {stopEvent, wakeEvent, readEvent};
                const DWORD res = WaitForMultipleObjects(3, handles, FALSE, waitMs);
                if (res == WAIT_OBJECT_0) {
                    break;
                }
                if (res == WAIT_OBJECT_0 + 2) {
                    DWORD bytes = 0;
                    const BOOL ok = GetOverlappedResult(pipe, &readOv, &bytes, FALSE);
                    readPending = false;
                    if (!ok || bytes == 0) {
                        break;
                    }
                    hdrFilled += bytes;
                    if (!FinishPendingHeaderAndDispatch()) {
                        break;
                    }
                }
            }

            if (IsStopping()) {
                // Cancel pending read cleanly before writing clear-activity on shutdown.
                if (pipe != INVALID_HANDLE_VALUE && readPending) {
                    CancelIoEx(pipe, &readOv);
                    DWORD dummy = 0;
                    GetOverlappedResult(pipe, &readOv, &dummy, TRUE);
                    readPending = false;
                }
                SendClearOnStop();
                CloseConnection();
                return;
            }

            Log(logInfo, "DiscordIPC: disconnected from Discord; will reconnect automatically.");
            CloseConnection();
        }
    }
};

DiscordIpcClient::~DiscordIpcClient() noexcept {
    Stop();
}

bool DiscordIpcClient::Start(const DiscordIpcConfig& cfg) noexcept {
    AcquireSRWLockExclusive(AsSrwLock(m_lifecycleLock));

    bool alreadyRunning = false;
    AcquireSRWLockShared(AsSrwLock(m_implLock));
    alreadyRunning = (m_impl != nullptr && m_impl->running.load(std::memory_order_acquire));
    ReleaseSRWLockShared(AsSrwLock(m_implLock));
    if (alreadyRunning) {
        ReleaseSRWLockExclusive(AsSrwLock(m_lifecycleLock));
        return true;
    }

    auto* impl = new (std::nothrow) Impl();
    if (!impl) {
        ReleaseSRWLockExclusive(AsSrwLock(m_lifecycleLock));
        return false;
    }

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

    impl->stopEvent  = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    impl->wakeEvent  = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    impl->readEvent  = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    impl->writeEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!impl->stopEvent || !impl->wakeEvent || !impl->readEvent || !impl->writeEvent) {
        if (impl->stopEvent)  CloseHandle(impl->stopEvent);
        if (impl->wakeEvent)  CloseHandle(impl->wakeEvent);
        if (impl->readEvent)  CloseHandle(impl->readEvent);
        if (impl->writeEvent) CloseHandle(impl->writeEvent);
        delete impl;
        ReleaseSRWLockExclusive(AsSrwLock(m_lifecycleLock));
        return false;
    }

    impl->running.store(true, std::memory_order_release);
    impl->thread = CreateThread(nullptr, 0, &Impl::ThreadProc, impl, 0, nullptr);
    if (!impl->thread) {
        impl->running.store(false, std::memory_order_release);
        CloseHandle(impl->stopEvent);
        CloseHandle(impl->wakeEvent);
        CloseHandle(impl->readEvent);
        CloseHandle(impl->writeEvent);
        delete impl;
        ReleaseSRWLockExclusive(AsSrwLock(m_lifecycleLock));
        return false;
    }

    AcquireSRWLockExclusive(AsSrwLock(m_implLock));
    m_impl = impl;
    ReleaseSRWLockExclusive(AsSrwLock(m_implLock));

    ReleaseSRWLockExclusive(AsSrwLock(m_lifecycleLock));
    return true;
}

void DiscordIpcClient::Stop(bool inDllMain) noexcept {
    AcquireSRWLockExclusive(AsSrwLock(m_lifecycleLock));

    AcquireSRWLockExclusive(AsSrwLock(m_implLock));
    Impl* impl = m_impl;
    m_impl = nullptr;
    ReleaseSRWLockExclusive(AsSrwLock(m_implLock));
    if (!impl) {
        ReleaseSRWLockExclusive(AsSrwLock(m_lifecycleLock));
        return;
    }

    impl->running.store(false, std::memory_order_release);
    if (impl->stopEvent) {
        SetEvent(impl->stopEvent);
    }
    if (impl->thread) {
        const DWORD waitMs = inDllMain ? 0u : 2000u;
        const DWORD waitRes = WaitForSingleObject(impl->thread, waitMs);
        if (waitRes != WAIT_OBJECT_0) {
            if (!inDllMain) {
                ru::log::Warn(
                    "DiscordIpcClient: worker thread did not exit within 2000 ms (wait=0x%lX); skipping cleanup to avoid UAF.",
                    static_cast<unsigned long>(waitRes));
            }
            ReleaseSRWLockExclusive(AsSrwLock(m_lifecycleLock));
            return;
        }
        CloseHandle(impl->thread);
        impl->thread = nullptr;
    }
    impl->CloseConnection();

    AcquireSRWLockExclusive(&impl->stateLock);
    HANDLE wake = impl->wakeEvent;
    impl->wakeEvent = nullptr;
    ReleaseSRWLockExclusive(&impl->stateLock);
    if (wake) {
        CloseHandle(wake);
    }
    if (impl->stopEvent) {
        CloseHandle(impl->stopEvent);
        impl->stopEvent = nullptr;
    }
    if (impl->readEvent) {
        CloseHandle(impl->readEvent);
        impl->readEvent = nullptr;
    }
    if (impl->writeEvent) {
        CloseHandle(impl->writeEvent);
        impl->writeEvent = nullptr;
    }

    delete impl;
    ReleaseSRWLockExclusive(AsSrwLock(m_lifecycleLock));
}

void DiscordIpcClient::SetStatus(std::string_view detailsUtf8) noexcept {
    std::string clamped = ClampUtf8(detailsUtf8, 128u);
    if (clamped.empty()) {
        return;
    }

    AcquireSRWLockShared(AsSrwLock(m_implLock));
    Impl* impl = m_impl;
    if (impl && impl->running.load(std::memory_order_acquire)) {
        AcquireSRWLockExclusive(&impl->stateLock);
        if (clamped != impl->pendingDetails) {
            impl->pendingDetails = std::move(clamped);
            impl->lastChangeMs   = GetTickCount64();
            impl->dirty          = true;
            if (impl->wakeEvent) {
                SetEvent(impl->wakeEvent);
            }
        }
        ReleaseSRWLockExclusive(&impl->stateLock);
    }
    ReleaseSRWLockShared(AsSrwLock(m_implLock));
}

bool DiscordIpcClient::IsConnected() const noexcept {
    AcquireSRWLockShared(AsSrwLock(m_implLock));
    const Impl* impl = m_impl;
    const bool ok = (impl != nullptr && impl->connected.load(std::memory_order_acquire));
    ReleaseSRWLockShared(AsSrwLock(m_implLock));
    return ok;
}

uint64_t DiscordIpcClient::GetSentActivityCount() const noexcept {
    AcquireSRWLockShared(AsSrwLock(m_implLock));
    const Impl* impl = m_impl;
    const uint64_t count = impl ? impl->sentActivityCount.load(std::memory_order_acquire) : 0ULL;
    ReleaseSRWLockShared(AsSrwLock(m_implLock));
    return count;
}

uint64_t DiscordIpcClient::GetReconnectCount() const noexcept {
    AcquireSRWLockShared(AsSrwLock(m_implLock));
    const Impl* impl = m_impl;
    const uint64_t count = impl ? impl->reconnectCount.load(std::memory_order_acquire) : 0ULL;
    ReleaseSRWLockShared(AsSrwLock(m_implLock));
    return count;
}

} // namespace ru::gameplay
