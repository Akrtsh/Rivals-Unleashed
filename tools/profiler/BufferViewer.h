// SPDX-License-Identifier: MIT
#pragma once

namespace ru::profiler {

void StepBufferViewMode(int delta) noexcept; // +1 on F7, -1 on Shift+F7
void RenderBufferViewer(void* swapChain) noexcept; // Called in OnPresentSwapChain BEFORE RenderHudOverlay
void ShutdownBufferViewer() noexcept;

} // namespace ru::profiler
