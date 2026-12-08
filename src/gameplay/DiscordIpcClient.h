// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace ru::gameplay {

using DiscordLogFn = void (*)(const char* msg) noexcept;

struct DiscordIpcConfig {
    // Discord Application ID (default in DiscordRichPresence uses verified NFS Rivals ID).
    const char* clientId = "1124352992297111622";

    // Named pipe prefix (overridable for isolated unit/integration tests).
    const wchar_t* pipePrefix = L"\\\\.\\pipe\\discord-ipc-";
    uint32_t maxPipeSlots = 10u;

    // Reconnect & I/O timings (ms).
    uint32_t reconnectInitialMs  = 2000u;
    uint32_t reconnectMaxMs      = 5000u;
    uint32_t ioTimeoutMs         = 3000u;
    uint32_t debounceMs          = 250u;
    uint32_t minUpdateIntervalMs = 4000u;
    uint32_t keepaliveIntervalMs = 20000u;
    uint32_t keepaliveTimeoutMs  = 5000u;

    // Optional PID override for tests (0 uses GetCurrentProcessId()).
    uint32_t pidOverride = 0u;

    // Optional initial status details applied before the worker thread starts,
    // avoiding an empty-details initial frame on live re-enable.
    const char* initialDetails = nullptr;

    // Optional logging callbacks (must be thread-safe).
    DiscordLogFn logInfo  = nullptr;
    DiscordLogFn logDebug = nullptr;
    DiscordLogFn logWarn  = nullptr;
};

// Pure-Win32 (kernel32.dll only) asynchronous Discord IPC client over \\.\pipe\discord-ipc-0..9.
// Resilient to Discord being closed at game launch, started later, closed mid-game, or restarted.
class DiscordIpcClient {
public:
    DiscordIpcClient() noexcept = default;
    ~DiscordIpcClient() noexcept;

    DiscordIpcClient(const DiscordIpcClient&) = delete;
    DiscordIpcClient& operator=(const DiscordIpcClient&) = delete;

    bool Start(const DiscordIpcConfig& cfg) noexcept;
    void Stop(bool inDllMain = false) noexcept;

    // Thread-safe, non-blocking status update (coalesced and rate-limited on worker thread).
    void SetStatus(std::string_view detailsUtf8) noexcept;

    bool IsConnected() const noexcept;
    uint64_t GetSentActivityCount() const noexcept;
    uint64_t GetReconnectCount() const noexcept;

private:
    struct Impl;
    Impl* m_impl = nullptr;
    alignas(void*) void* m_lifecycleLock = nullptr;
    alignas(void*) mutable void* m_implLock = nullptr;
};

// Trims leading/trailing whitespace & control chars, collapses internal CR/LF/TAB to spaces,
// strips remaining C0 controls, clamps cleanly on UTF-8 codepoint boundaries to <= maxBytes,
// and returns an empty string if the result is shorter than 2 bytes.
std::string ClampUtf8(std::string_view input, size_t maxBytes = 128u);

// Appends `text` JSON-escaped (without surrounding quotes) to `out`.
void AppendJsonEscaped(std::string& out, std::string_view text);

// Minimal, zero-dependency JSON field matcher for `"key":"expected"` (tolerates whitespace).
bool JsonHasStringField(std::string_view json, std::string_view key, std::string_view expected) noexcept;

} // namespace ru::gameplay
