// SPDX-License-Identifier: MIT
#pragma once

namespace ru::frostbite {

// Replaces NFS14.exe's stock LZ4 block decompressor with the MASM SSSE3 kernel
// (when SSSE3 is available) and parallelizes multi-block CasDecompressJob::runSync batches.
void InstallLz4FastDecoder();

} // namespace ru::frostbite
