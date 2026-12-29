// SPDX-License-Identifier: MIT
#pragma once

namespace ru::interp {

// Installs client-local Havok breakables and debris responsiveness hooks
// (launch speed clamp, dynamic prop velocity/scatter guards, shard activation
// budget, DebrisManager VFI transform reorder, and uninitialized transform guard).
void InstallDebrisInterpolation() noexcept;

} // namespace ru::interp
