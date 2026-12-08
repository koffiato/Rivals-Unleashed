// SPDX-License-Identifier: MIT
#pragma once

namespace ru::gameplay {

// Installs native Rich Presence status-capture hooks and starts the background Discord IPC client
// if `enabled` is true. Hooks always remain installed so Discord Rich Presence can be toggled
// live via SetDiscordRichPresenceEnabled() without restarting the game.
void InstallDiscordRichPresence(bool enabled, const char* clientIdOverride = nullptr) noexcept;

// Toggles Discord Rich Presence live at runtime (starts IPC and sends cached status when enabled;
// clears Discord activity and stops the IPC worker when disabled).
void SetDiscordRichPresenceEnabled(bool enabled) noexcept;

// Returns whether Discord Rich Presence IPC output is currently enabled.
bool IsDiscordRichPresenceEnabled() noexcept;

// Drains active hook calls, unhooks, and stops the Discord IPC client cleanly.
void ShutdownDiscordRichPresence(bool inDllMain = false) noexcept;

} // namespace ru::gameplay
