// SPDX-License-Identifier: MIT
#pragma once

namespace ru::loader {

// Returns true when this DLL owns the active Rivals-Unleashed instance inside NFS14.exe x64.
bool IsRivalsActiveForProcess();

} // namespace ru::loader
