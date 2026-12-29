#pragma once

#include <cstdint>
#include <string_view>

namespace AgcDriver {

enum class GpuClockMode { Auto, Peak };
enum class PeakClockIoctlOutcome { Success, Busy, Unsupported, Failed };

GpuClockMode ParseGpuClockMode(const char* text);
bool IsAmdgpuKernelDriver(std::string_view name);
PeakClockIoctlOutcome ClassifyPeakClockIoctl(int error);

class GpuClockHold {
public:
    GpuClockHold() = default;
    ~GpuClockHold();
    GpuClockHold(const GpuClockHold&) = delete;
    GpuClockHold& operator=(const GpuClockHold&) = delete;

    void HoldPeak(bool hasRenderNode, std::int64_t renderMajor, std::int64_t renderMinor);
    void Reset();

private:
#if defined(__linux__)
    int fd = -1;
    std::uint32_t context = 0;
#endif
};

} // namespace AgcDriver
