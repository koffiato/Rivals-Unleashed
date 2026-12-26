// SPDX-License-Identifier: MIT
#pragma once

namespace ru::diag {

// Starts the non-invasive in-process hang watchdog and unhandled-exception stack logger.
void InstallHangDebugger();

// Called once per real swapchain Present frame to update the watchdog heartbeat and game HWND.
void NotifyPresentFrame(void* hwnd) noexcept;

} // namespace ru::diag
