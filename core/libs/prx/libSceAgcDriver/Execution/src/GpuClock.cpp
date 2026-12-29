#include "prx/libSceAgcDriver/Execution/include/GpuClock.hpp"
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>

#if defined(__linux__)
#include <cstddef>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#endif

namespace AgcDriver {

GpuClockMode ParseGpuClockMode(const char* text) {
    if (text == nullptr || std::strcmp(text, "auto") == 0) return GpuClockMode::Auto;
    if (std::strcmp(text, "peak") == 0) return GpuClockMode::Peak;
    throw std::invalid_argument(std::string("APS5_GPU_CLOCK=") + text + " is not auto or peak");
}

bool IsAmdgpuKernelDriver(std::string_view name) {
    return name == "amdgpu";
}

PeakClockIoctlOutcome ClassifyPeakClockIoctl(int error) {
    if (error == 0) return PeakClockIoctlOutcome::Success;
    if (error == EBUSY) return PeakClockIoctlOutcome::Busy;
    if (error == EINVAL || error == ENOTTY || error == ENOSYS || error == EOPNOTSUPP) return PeakClockIoctlOutcome::Unsupported;
    return PeakClockIoctlOutcome::Failed;
}

namespace {

void LogClock(const char* text) {
    std::fprintf(stderr, "[gpu-clock] %s\n", text);
}

#if defined(__linux__)

struct DrmVersion {
    int major, minor, patchlevel;
    std::size_t nameLength;
    char* name;
    std::size_t dateLength;
    char* date;
    std::size_t descriptionLength;
    char* description;
};

struct AmdgpuContext {
    std::uint32_t operation, flags, id;
    std::int32_t priority;
};

static_assert(sizeof(AmdgpuContext) == 16);
constexpr unsigned long DrmIoctlVersion = _IOWR('d', 0x00, DrmVersion);
constexpr unsigned long DrmIoctlAmdgpuCtx = _IOWR('d', 0x42, AmdgpuContext);
constexpr std::uint32_t AmdgpuCtxAlloc = 1;
constexpr std::uint32_t AmdgpuCtxFree = 2;
constexpr std::uint32_t AmdgpuCtxSetStablePstate = 6;
constexpr std::uint32_t AmdgpuStablePstatePeak = 4;

int ContextIoctl(int fd, AmdgpuContext& args) {
    int result;
    do {
        result = ioctl(fd, DrmIoctlAmdgpuCtx, &args);
    } while (result == -1 && errno == EINTR);
    return result == -1 ? errno : 0;
}

bool ReportIoctlResult(const char* operation, int error) {
    switch (ClassifyPeakClockIoctl(error)) {
        case PeakClockIoctlOutcome::Success: return true;
        case PeakClockIoctlOutcome::Busy: LogClock("peak clocks not held: busy"); break;
        case PeakClockIoctlOutcome::Unsupported: LogClock("peak clocks not held: not supported"); break;
        case PeakClockIoctlOutcome::Failed:
            std::fprintf(stderr, "[gpu-clock] peak clocks not held: %s failed (errno %d)\n", operation, error);
            break;
    }
    return false;
}

#endif

} // namespace

GpuClockHold::~GpuClockHold() {
    Reset();
}

void GpuClockHold::Reset() {
#if defined(__linux__)
    if (fd == -1) return;
    AmdgpuContext release{AmdgpuCtxFree, 0, context, 0};
    ContextIoctl(fd, release);
    close(fd);
    fd = -1;
#endif
}

void GpuClockHold::HoldPeak([[maybe_unused]] bool hasRenderNode, [[maybe_unused]] std::int64_t renderMajor, [[maybe_unused]] std::int64_t renderMinor) {
#if defined(__linux__)
    if (!hasRenderNode) {
        LogClock("peak clocks not held: no render node");
        return;
    }
    char path[48];
    std::snprintf(path, sizeof(path), "/dev/dri/renderD%lld", static_cast<long long>(renderMinor));
    const int node = open(path, O_RDWR | O_CLOEXEC);
    if (node == -1) {
        const int error = errno;
        std::fprintf(stderr, "[gpu-clock] peak clocks not held: open failed for %s (errno %d)\n", path, error);
        return;
    }
    struct stat info{};
    if (fstat(node, &info) == -1) {
        const int error = errno;
        close(node);
        std::fprintf(stderr, "[gpu-clock] peak clocks not held: render node stat failed (errno %d)\n", error);
        return;
    }
    if (!S_ISCHR(info.st_mode) || major(info.st_rdev) != renderMajor || minor(info.st_rdev) != renderMinor) {
        close(node);
        LogClock("peak clocks not held: no matching render node");
        return;
    }
    char driver[sizeof("amdgpu") - 1]{};
    DrmVersion version{};
    version.name = driver;
    version.nameLength = sizeof(driver);
    if (ioctl(node, DrmIoctlVersion, &version) == -1) {
        const int error = errno;
        close(node);
        std::fprintf(stderr, "[gpu-clock] peak clocks not held: DRM driver query failed (errno %d)\n", error);
        return;
    }
    if (version.nameLength > sizeof(driver) || !IsAmdgpuKernelDriver({driver, version.nameLength})) {
        close(node);
        LogClock("peak clocks not held: not amdgpu");
        return;
    }
    AmdgpuContext allocate{AmdgpuCtxAlloc, 0, 0, 0};
    if (!ReportIoctlResult("amdgpu context allocation", ContextIoctl(node, allocate))) {
        close(node);
        return;
    }
    AmdgpuContext peak{AmdgpuCtxSetStablePstate, AmdgpuStablePstatePeak, allocate.operation, 0};
    if (!ReportIoctlResult("amdgpu peak clock request", ContextIoctl(node, peak))) {
        close(node);
        return;
    }
    fd = node;
    context = allocate.operation;
    LogClock("peak clocks held");
#else
    LogClock("peak clocks not held: not Linux");
#endif
}

} // namespace AgcDriver
