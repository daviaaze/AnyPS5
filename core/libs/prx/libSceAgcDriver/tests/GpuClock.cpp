#include "prx/libSceAgcDriver/Execution/include/GpuClock.hpp"
#include <cerrno>
#include <initializer_list>
#include <iostream>
#include <stdexcept>

namespace {

using namespace AgcDriver;

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void ParseTests() {
    Require(ParseGpuClockMode(nullptr) == GpuClockMode::Auto, "an unset switch must leave clocks alone");
    Require(ParseGpuClockMode("auto") == GpuClockMode::Auto, "auto must leave clocks alone");
    Require(ParseGpuClockMode("peak") == GpuClockMode::Peak, "peak must request a hold");
    for (const char* text : {"", "PEAK", "1", " peak", "off"}) {
        bool rejected = false;
        try {
            static_cast<void>(ParseGpuClockMode(text));
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        Require(rejected, "invalid clock modes must be rejected");
    }
}

void DriverTests() {
    Require(IsAmdgpuKernelDriver("amdgpu"), "amdgpu must be eligible");
    for (const char* driver : {"", "radeon", "i915", "amdgpu-other", "radv"}) {
        Require(!IsAmdgpuKernelDriver(driver), "the request must go only to amdgpu");
    }
}

void IoctlTests() {
    Require(ClassifyPeakClockIoctl(0) == PeakClockIoctlOutcome::Success, "a successful ioctl must acquire the hold");
    Require(ClassifyPeakClockIoctl(EBUSY) == PeakClockIoctlOutcome::Busy, "a conflicting holder must report busy");
    for (const int error : {EINVAL, ENOTTY, ENOSYS, EOPNOTSUPP}) {
        Require(ClassifyPeakClockIoctl(error) == PeakClockIoctlOutcome::Unsupported, "an unsupported request must be reported as such");
    }
    for (const int error : {EACCES, ENOMEM, EIO}) {
        Require(ClassifyPeakClockIoctl(error) == PeakClockIoctlOutcome::Failed, "other failures must keep their diagnostic errno");
    }
}

} // namespace

int main() {
    try {
        ParseTests();
        DriverTests();
        IoctlTests();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
