// SPDX-License-Identifier: MIT
#pragma once

namespace ru::audio {

void InstallHeadphoneBinauralFix();
void PollHeadphoneBinauralDiagnostics() noexcept;
void ShutdownHeadphoneBinauralFix();

} // namespace ru::audio
