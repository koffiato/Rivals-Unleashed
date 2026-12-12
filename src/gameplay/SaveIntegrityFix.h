// SPDX-License-Identifier: MIT
#pragma once

namespace ru::gameplay {

// Installs Win32MemoryCardManager save-game integrity, concurrency, and CRC32 fixes:
// - Queues overlapping MemoryCardSaveMessageBase requests while SaveThread is busy
//   (prevents lost saves, >=700 KB heap leaks, and permanent ProfileOptionsManager lockout).
// - Replaces direct CREATE_ALWAYS overwrites with verified .tmp + FlushFileBuffers +
//   .bak backup + MoveFileExW atomic replacement, and bails before touching body on header failure.
// - Verifies zlib CRC32 (seed 0x12345678) and >=4-byte length on load (preventing 1..3-byte
//   unsigned underflow ~4 GB OOM crashes) with automatic recovery from verified .bak backups.
// - Synchronizes loads, existence probes, and ~Win32MemoryCardManager teardown against SaveThread.
void InstallSaveIntegrityFix();
void ShutdownSaveIntegrityFix(bool inDllMain = false);

} // namespace ru::gameplay
