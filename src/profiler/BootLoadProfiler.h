// SPDX-License-Identifier: MIT
#pragma once

#include "profiler/ProfilerCommon.h"

#include <cstdint>
#include <iosfwd>

namespace ru::profiler {

void InstallBootLoadProbes() noexcept;
void MarkBootLoadFirstPresent() noexcept;
void RecordBootLoadSubsystemTicks(SubsystemId id, int64_t ticks) noexcept;
void RecordBootLoadMainTick() noexcept;
void RecordBootLoadSimStep() noexcept;
void RecordBootLoadPresent() noexcept;
void LogBootLoadSummary(const char* reason) noexcept;
void AppendBootLoadReport(std::ostream& os) noexcept;

} // namespace ru::profiler
