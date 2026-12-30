#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Memory/BufferCopy.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Diagnostics.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Draw/DrawPipeline.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Synchronization/DeferredLabels.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/DepthSurface.hpp"
#include "prx/libSceAgcDriver/Graphics/include/GuestBufferMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/RuntimeSwitches.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Texture.hpp"
#include "prx/libSceAgcDriver/Execution/include/Mutex.hpp"
#include "prx/libSceAgcDriver/Execution/include/ProfileOutput.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>

namespace AgcDriver::DriverDetail {

std::atomic<std::uint64_t> knownValueEntries{0}, knownValueReads{0}, knownValueVerified{0}, knownValueMismatches{0};
std::array<std::atomic<std::uint64_t>, CopyPaths> copyPathCounts{};

bool Driver::matchesCopyKernel(std::span<const std::uint32_t> code, const std::vector<std::uint32_t>& userData, const ShaderRecompiler::ShaderComputeStageInfo& compute) {
    static const bool enabled = std::getenv("APS5_NO_COPY_HLE") == nullptr;
    if (!enabled || userData.size() != 12 || compute.numThreads[0] != 64 || compute.numThreads[1] != 1 || compute.numThreads[2] != 1 || !compute.groupIdEnable[0]) return false;
    static constexpr std::size_t copyKernelWords = 38;
    static constexpr std::array<std::uint64_t, 2> copyKernelHashes{0x6ec00fe8aa95f99aull, 0xc771c42e4d069d62ull};
    if (code.size() < copyKernelWords || code[0] != 0xbfa00002u || code[copyKernelWords - 1] != 0xbf810000u) return false;
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (const auto word : code.first(copyKernelWords)) {
        hash ^= word;
        hash *= 0x100000001b3ull;
    }
    if (std::find(copyKernelHashes.begin(), copyKernelHashes.end(), hash) == copyKernelHashes.end()) return false;
    const auto stride = [&](std::size_t word) { return (userData[word] >> 16u) & 0x3fffu; };
    const auto swizzled = [&](std::size_t word) { return ((userData[word] >> 31u) & 1u) != 0; };
    return userData[3] == 0x00014004u && userData[7] == 0x00014004u && userData[11] == 0x0004dfacu && stride(1) == 4 && stride(5) == 4 && stride(9) == 16 && !swizzled(1) && !swizzled(5) && !swizzled(9) && userData[10] >= 1;
}

bool MatchesStreamCopyKernel(std::span<const std::uint32_t> code, const std::vector<std::uint32_t>& userData, const ShaderRecompiler::ShaderComputeStageInfo& compute) {
    static const bool enabled = std::getenv("APS5_NO_COPY_HLE") == nullptr;
    if (!enabled || userData.size() != 8 || compute.numThreads[0] != 64 || compute.numThreads[1] != 1 || compute.numThreads[2] != 1 || !compute.groupIdEnable[0]) return false;
    static constexpr std::array<std::uint32_t, 16> kernel{0xd7460008u, 0x04010e08u, 0x8f6a8708u, 0xd76d0009u, 0x0401806au, 0xe00c2000u, 0x80000008u, 0xe00c2000u, 0x80000409u, 0xbf8c3f71u, 0xe01c2000u, 0x80010008u, 0xbf8c3f70u, 0xe01c2000u, 0x80010409u, 0xbf810000u};
    if (code.size() < kernel.size() || !std::equal(kernel.begin(), kernel.end(), code.begin())) return false;
    const auto stride = [&](std::size_t word) { return (userData[word] >> 16u) & 0x3fffu; };
    const auto swizzled = [&](std::size_t word) { return ((userData[word] >> 31u) & 1u) != 0; };
    const auto dstSel = userData[3] & 0xfffu;
    const bool addTid = ((userData[3] >> 23u) & 1u) != 0;
    const auto outOfBounds = (userData[3] >> 28u) & 3u;
    const auto type = userData[3] >> 30u;
    const auto format = (userData[3] >> 12u) & 0x7fu;
    return stride(1) == 16 && stride(5) == 16 && !swizzled(1) && !swizzled(5) && userData[3] == userData[7] && type == 0 && !addTid && outOfBounds == 0 && dstSel == 0xfacu && format == 0x4bu;
}

std::optional<StreamCopy> StreamCopyRange(const std::vector<std::uint32_t>& userData, std::uint32_t groups) {
    const auto base = [&](std::size_t word) { return userData[word] | (static_cast<std::uint64_t>(userData[word + 1] & 0xffffu) << 32u); };
    const auto elements = std::min<std::uint64_t>(std::uint64_t{groups} * 128u, userData[6]);
    const StreamCopy copy{base(0), base(4), static_cast<std::size_t>(elements) * 16u};
    if (copy.bytes == 0 || copy.bytes > (16u << 20u) || userData[2] < elements || copy.source % 16 != 0 || copy.destination % 16 != 0) return std::nullopt;
    return copy;
}

bool MatchesGcnDwordCopyKernel(std::span<const std::uint32_t> code, const std::vector<std::uint32_t>& userData, const ShaderRecompiler::ShaderComputeStageInfo& compute) {
    static const bool enabled = std::getenv("APS5_NO_COPY_HLE") == nullptr;
    if (!enabled || userData.size() != 8 || compute.numThreads[0] != 64 || compute.numThreads[1] != 1 || compute.numThreads[2] != 1 || !compute.groupIdEnable[0] || compute.threadIdComponentCount == 0u) return false;
    static constexpr std::array<std::uint32_t, 11> kernel{0xbeeb03ffu, 0x00000009u, 0x936ac008u, 0xd2ba0000u, 0x0401006au, 0xe0002000u, 0x80000100u, 0x7da80006u, 0xbf8c0f70u, 0xe0102000u, 0x80010100u};
    if (code.size() <= kernel.size() || !std::equal(kernel.begin(), kernel.end(), code.begin()) || code[kernel.size()] != 0xbf810000u) return false;
    const auto descriptor = [&](std::size_t word) {
        const auto stride = (userData[word + 1] >> 16u) & 0x3fffu;
        const bool swizzled = ((userData[word + 1] >> 31u) & 1u) != 0;
        const bool addTid = ((userData[word + 3] >> 23u) & 1u) != 0;
        const auto type = userData[word + 3] >> 30u;
        const auto dataFormat = (userData[word + 3] >> 15u) & 0xfu;
        const auto selectX = userData[word + 3] & 7u;
        return type == 0 && stride == 4 && !swizzled && !addTid && dataFormat == 4u && selectX == 4u;
    };
    const auto numberFormat = (userData[3] >> 12u) & 7u;
    return descriptor(0) && descriptor(4) && (numberFormat == 4u || numberFormat == 5u || numberFormat == 7u) && ((userData[7] >> 12u) & 7u) == numberFormat;
}

std::optional<StreamCopy> GcnDwordCopyRange(const std::vector<std::uint32_t>& userData, std::uint32_t groups) {
    const auto base = [&](std::size_t word) { return userData[word] | (static_cast<std::uint64_t>(userData[word + 1] & 0xfffu) << 32u); };
    const auto elements = std::min<std::uint64_t>(std::uint64_t{groups} * 64u, userData[6]);
    const StreamCopy copy{base(0), base(4), static_cast<std::size_t>(elements) * 4u};
    if (copy.bytes == 0 || copy.bytes > (16u << 20u) || userData[2] < elements || copy.source % 4 != 0 || copy.destination % 4 != 0) return std::nullopt;
    return copy;
}

bool MatchesIndexedCopyKernel(std::span<const std::uint32_t> code, const std::vector<std::uint32_t>& userData, const ShaderRecompiler::ShaderComputeStageInfo& compute) {
    static const bool enabled = std::getenv("APS5_NO_COPY_HLE") == nullptr;
    if (!enabled || userData.size() != 12 || compute.numThreads[0] != 64 || compute.numThreads[1] != 1 || compute.numThreads[2] != 1 || !compute.groupIdEnable[0]) return false;
    static constexpr std::array<std::uint32_t, 19> kernel{0xbfa00001u, 0xd7460000u, 0x04010c0cu, 0xf4201a84u, 0xfa000000u, 0xbf8cc07fu, 0x7da8006au, 0xbf88000au, 0xf4241a84u, 0xfa000004u, 0xbf8cc07fu, 0x4a08006bu, 0x4a00006au, 0xe0382000u, 0x80000000u, 0xbf8c3f70u, 0xe0782000u, 0x80010004u, 0xbf810000u};
    if (code.size() < kernel.size() || !std::equal(kernel.begin(), kernel.end(), code.begin())) return false;
    const auto stride = [&](std::size_t word) { return (userData[word] >> 16u) & 0x3fffu; };
    const auto swizzled = [&](std::size_t word) { return ((userData[word] >> 31u) & 1u) != 0; };
    const bool addTid = ((userData[3] >> 23u) & 1u) != 0;
    const auto outOfBounds = (userData[3] >> 28u) & 3u;
    const auto type = userData[3] >> 30u;
    return stride(1) == 16 && stride(5) == 16 && stride(9) == 16 && !swizzled(1) && !swizzled(5) && !swizzled(9) && userData[3] == userData[7] && type == 0 && !addTid && outOfBounds == 0 && userData[10] >= 1;
}

bool MatchesTableCopyKernel(std::span<const std::uint32_t> code, const std::vector<std::uint32_t>& userData, const ShaderRecompiler::ShaderComputeStageInfo& compute) {
    static const bool enabled = std::getenv("APS5_NO_COPY_HLE") == nullptr;
    if (!enabled || userData.size() != 2 || compute.numThreads[0] != 64 || compute.numThreads[1] != 1 || compute.numThreads[2] != 1 || !compute.groupIdEnable[0]) return false;
    static constexpr std::array<std::uint32_t, 11> kernel{0xd7460000u, 0x04010c02u, 0xf40c0100u, 0xfa000000u, 0xbf8cc07fu, 0xe030e000u, 0x80010100u, 0xbf8c3f70u, 0xe0706000u, 0x80020100u, 0xbf810000u};
    return code.size() >= kernel.size() && std::equal(kernel.begin(), kernel.end(), code.begin());
}

std::optional<StreamCopy> TableCopyRange(const std::array<std::uint32_t, 8>& table, std::uint32_t groups) {
    const auto base = [&](std::size_t word) { return table[word] | (static_cast<std::uint64_t>(table[word + 1] & 0xffffu) << 32u); };
    const auto stride = [&](std::size_t word) { return (table[word + 1] >> 16u) & 0x3fffu; };
    const auto swizzled = [&](std::size_t word) { return ((table[word + 1] >> 31u) & 1u) != 0; };
    if (stride(0) != 4 || stride(4) != 4 || swizzled(0) || swizzled(4) || table[3] != 0x00005204u || table[7] != 0x00005204u) return std::nullopt;
    const auto elements = std::min<std::uint64_t>(std::uint64_t{groups} * 64u, table[6]);
    if (elements == 0 || elements > table[2]) return std::nullopt;
    const StreamCopy copy{base(0), base(4), static_cast<std::size_t>(elements) * 4u};
    if (copy.bytes > (16u << 20u) || copy.source % 4 != 0 || copy.destination % 4 != 0) return std::nullopt;
    return copy;
}

bool MatchesWideTableCopyKernel(std::span<const std::uint32_t> code, const std::vector<std::uint32_t>& userData, const ShaderRecompiler::ShaderComputeStageInfo& compute) {
    static const bool enabled = std::getenv("APS5_NO_COPY_HLE") == nullptr;
    if (!enabled || Graphics::RuntimeSwitches::Set(Graphics::RuntimeSwitch::NoWideTableCopyHle) || userData.size() != 2 || compute.numThreads[0] != 64 || compute.numThreads[1] != 1 || compute.numThreads[2] != 1 || !compute.groupIdEnable[0] || compute.groupIdEnable[1] || compute.groupIdEnable[2]) return false;
    return code.size() >= WideTableCopyKernel.size() && std::equal(WideTableCopyKernel.begin(), WideTableCopyKernel.end(), code.begin());
}

std::optional<StreamCopy> WideTableCopyRange(const std::array<std::uint32_t, 8>& table, std::uint32_t groups) {
    const auto base = [&](std::size_t word) { return table[word] | (static_cast<std::uint64_t>(table[word + 1] & 0xffffu) << 32u); };
    const auto stride = [&](std::size_t word) { return (table[word + 1] >> 16u) & 0x3fffu; };
    const auto swizzled = [&](std::size_t word) { return ((table[word + 1] >> 31u) & 1u) != 0; };
    if (stride(0) != 16 || stride(4) != 16 || swizzled(0) || swizzled(4) || table[3] != WideTableCopyFormat || table[7] != WideTableCopyFormat) return std::nullopt;
    if (base(0) == 0 || base(4) == 0) return std::nullopt;
    const auto elements = std::min<std::uint64_t>(std::uint64_t{groups} * 64u, table[6]);
    if (elements == 0 || elements > table[2]) return std::nullopt;
    const StreamCopy copy{base(0), base(4), static_cast<std::size_t>(elements) * 16u};
    if (copy.bytes > (16u << 20u) || copy.source % 4 != 0 || copy.destination % 4 != 0) return std::nullopt;
    if (copy.source + copy.bytes < copy.source || copy.destination + copy.bytes < copy.destination) return std::nullopt;
    return copy;
}

std::optional<StreamCopy> IndexedCopyRange(const std::vector<std::uint32_t>& userData, std::uint32_t groups, std::uint32_t count, std::uint32_t sourceOffset, std::uint32_t destinationOffset) {
    const auto base = [&](std::size_t word) { return userData[word] | (static_cast<std::uint64_t>(userData[word + 1] & 0xffffu) << 32u); };
    const auto elements = std::min<std::uint64_t>(std::uint64_t{groups} * 64u, count);
    if (elements == 0 || std::uint64_t{sourceOffset} + elements > userData[2] || std::uint64_t{destinationOffset} + elements > userData[6]) return std::nullopt;
    const StreamCopy copy{base(0) + std::uint64_t{sourceOffset} * 16u, base(4) + std::uint64_t{destinationOffset} * 16u, static_cast<std::size_t>(elements) * 16u};
    if (copy.bytes > (16u << 20u) || copy.source % 16 != 0 || copy.destination % 16 != 0) return std::nullopt;
    return copy;
}

namespace {

std::uint64_t UserDataBase(const std::vector<std::uint32_t>& userData, std::size_t word) {
    return userData[word] | (static_cast<std::uint64_t>(userData[word + 1] & 0xffffu) << 32u);
}

bool Overlap(std::uint64_t first, std::size_t firstBytes, std::uint64_t second, std::size_t secondBytes) {
    return first < second + secondBytes && second < first + firstBytes;
}

std::size_t CopyCpuMax() {
    static const std::size_t limit = [] {
        if (std::getenv("APS5_NO_CPU_COPY") != nullptr) return std::size_t{0};
        const char* text = std::getenv("APS5_COPY_HLE_CPU_MAX");
        return text ? static_cast<std::size_t>(std::strtoull(text, nullptr, 10)) : std::size_t{262144};
    }();
    return limit;
}

std::size_t CopyGpuMax() {
    static const std::size_t limit = [] {
        const char* text = std::getenv("APS5_COPY_HLE_GPU_MAX");
        return text ? static_cast<std::size_t>(std::strtoull(text, nullptr, 10)) : std::numeric_limits<std::size_t>::max();
    }();
    return limit;
}

}

std::optional<StreamCopy> PeriodCopyRange(const std::vector<std::uint32_t>& userData, std::uint32_t groups, std::uint32_t count, std::uint32_t period) {
    const StreamCopy copy{UserDataBase(userData, 0), UserDataBase(userData, 4), static_cast<std::size_t>(count) * 4u};
    if (count == 0 || period < count || groups != (count + 63u) / 64u || count > userData[2] || count > userData[6]) return std::nullopt;
    if (copy.bytes > (16u << 20u) || copy.source % 4 != 0 || copy.destination % 4 != 0) return std::nullopt;
    return copy;
}

std::optional<StreamCopy> CopyDispatchRange(const CopyDispatch& dispatch, const std::vector<std::uint32_t>& userData, std::span<const std::byte> record) {
    std::array<std::uint32_t, 8> words{};
    std::copy(record.begin(), record.end(), std::as_writable_bytes(std::span(words)).begin());
    std::optional<StreamCopy> range;
    switch (dispatch.kernel) {
        case CopyKernel::Period: range = PeriodCopyRange(userData, dispatch.groups[0], words[0], words[1]); break;
        case CopyKernel::Indexed: range = IndexedCopyRange(userData, dispatch.groups[0], words[0], words[1], words[2]); break;
        case CopyKernel::Table: range = TableCopyRange(words, dispatch.groups[0]); break;
        case CopyKernel::WideTable: range = WideTableCopyRange(words, dispatch.groups[0]); break;
        case CopyKernel::GcnDword: range = GcnDwordCopyRange(userData, dispatch.groups[0]); break;
        case CopyKernel::Stream: range = StreamCopyRange(userData, dispatch.groups[0]); break;
        case CopyKernel::None: break;
    }
    if (!range || (dispatch.partialThreads != 0 && words[0] > dispatch.partialThreads)) return std::nullopt;
    if (dispatch.recordBytes != 0 && Overlap(dispatch.record, dispatch.recordBytes, range->destination, range->bytes)) return std::nullopt;
    return range;
}

void Driver::countCopy(int path, std::size_t bytes, std::chrono::steady_clock::time_point started, std::chrono::steady_clock::time_point locked, const VulkanDevice::CopyOutcome* outcome) {
    static const bool profile = std::getenv("APS5_PROFILE_DRAW") != nullptr;
    if (path < 0 || path >= CopyPaths) return;
    copyPathCounts[path].fetch_add(1, std::memory_order_relaxed);
    if (!profile) return;
    using Outcome = VulkanDevice::CopyOutcome;
    static AgcDriver::Mutex countsMutex;
    static std::uint64_t counts[CopyPaths] = {};
    static std::uint64_t refused[Outcome::Refusals] = {};
    static std::uint64_t cpuBytes = 0, gpuBytes = 0, aliasedBytes = 0, syncs = 0, settledBySignal = 0, sourceWaits = 0;
    static double syncedMs = 0, totalMs = 0, lockWaitMs = 0, sourceWaitMs = 0;
    static auto lastReport = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard lock(countsMutex);
    ++counts[path];
    if (path == CopyCpu) cpuBytes += bytes;
    if (path == CopyGpu) gpuBytes += bytes;
    if (path == CopyAliased) aliasedBytes += bytes;
    if (outcome != nullptr) {
        if (outcome->synced) {
            ++syncs;
            syncedMs += outcome->syncMs;
        }
        if (outcome->reason > Outcome::None && outcome->reason < Outcome::Refusals) ++refused[outcome->reason];
        if (outcome->sourceSettledBySignal) ++settledBySignal;
        if (outcome->waitedForSource) {
            ++sourceWaits;
            sourceWaitMs += outcome->waitMs;
        }
    }
    totalMs += std::chrono::duration<double, std::milli>(now - started).count();
    lockWaitMs += std::chrono::duration<double, std::milli>(locked - started).count();
    if (now - lastReport < std::chrono::seconds(10)) return;
    lastReport = now;
    std::uint64_t matched = 0;
    for (const auto count : counts) matched += count;
    matched -= counts[CopyQueued];
    const auto verify = VulkanDevice::CopyVerifyCounts();
    const auto aliasing = VulkanDevice::CopyAliasCounts();

    const auto known = ShaderMemory::KnownValues();
    const auto load = [](const std::atomic<std::uint64_t>& counter) { return static_cast<unsigned long long>(counter.load(std::memory_order_relaxed)); };
    AgcDriver::ProfilePrint_nid_no_patch("[copy] %llu copy kernels matched: cpu %llu (%.1f MiB; source settled by signal %llu), gpu %llu (%.0f MiB; %llu waited %.0f ms), aliased %llu (%.0f MiB; %llu destination images created; transfers instead: no source image %llu, shape %llu, refused %llu); refused cpu: size %llu, image %llu, shadow %llu, source pending %llu, source unsettled %llu, destination pending %llu, destination unsettled %llu, label %llu, reader %llu; kernel run instead: count record pending %llu, shape %llu, not imported %llu, overlapping %llu, inaccessible %llu, over gpu max %llu; waited for the source %llu / %.0f ms; verify: %llu verified, source changed %llu, destination changed %llu, reader missed %llu; known values: %llu entries, %llu reads served, %llu verified, %llu mismatches; took %.0f ms (%.0f ms waiting for the mutex)\n", static_cast<unsigned long long>(matched), static_cast<unsigned long long>(counts[CopyCpu]), cpuBytes / 1048576.0, static_cast<unsigned long long>(settledBySignal), static_cast<unsigned long long>(counts[CopyGpu]), gpuBytes / 1048576.0, static_cast<unsigned long long>(syncs), syncedMs, static_cast<unsigned long long>(counts[CopyAliased]), aliasedBytes / 1048576.0, static_cast<unsigned long long>(aliasing.created), static_cast<unsigned long long>(aliasing.noSource), static_cast<unsigned long long>(aliasing.shape), static_cast<unsigned long long>(aliasing.refused), static_cast<unsigned long long>(refused[Outcome::Size]), static_cast<unsigned long long>(refused[Outcome::Image]), static_cast<unsigned long long>(refused[Outcome::Shadow]), static_cast<unsigned long long>(refused[Outcome::SourcePending]), static_cast<unsigned long long>(refused[Outcome::SourceUnsettled]), static_cast<unsigned long long>(refused[Outcome::DestinationPending]), static_cast<unsigned long long>(refused[Outcome::DestinationUnsettled]), static_cast<unsigned long long>(refused[Outcome::Label]), static_cast<unsigned long long>(refused[Outcome::Reader]), static_cast<unsigned long long>(counts[CopyRecordPending]), static_cast<unsigned long long>(counts[CopyShape]), static_cast<unsigned long long>(counts[CopyNotImported]), static_cast<unsigned long long>(counts[CopyOverlapping]), static_cast<unsigned long long>(counts[CopyInaccessible]), static_cast<unsigned long long>(counts[CopyOverGpuMax]), static_cast<unsigned long long>(sourceWaits), sourceWaitMs, static_cast<unsigned long long>(verify.verified), static_cast<unsigned long long>(verify.sourceChanged), static_cast<unsigned long long>(verify.destinationChanged), static_cast<unsigned long long>(verify.readerMissed), load(knownValueEntries), load(knownValueReads), static_cast<unsigned long long>(known.verified) + load(knownValueVerified), static_cast<unsigned long long>(known.mismatches) + load(knownValueMismatches), totalMs, lockWaitMs);
    AgcDriver::ProfilePrint_nid_no_patch("[copy] %llu copies queued in order behind the draws of queue 0, %llu of them stored the bytes they announced because their source changed first\n", static_cast<unsigned long long>(counts[CopyQueued]), static_cast<unsigned long long>(counts[CopyAnnounced]));
}

void Driver::noteCopyWriter(std::uint64_t program, std::uint64_t begin, std::uint64_t end, std::uint32_t queue, std::span<const std::byte> value, std::uint64_t generation) {
    if (!(writeEvidenceEnabled() || traceCapSync())) return;
    std::shared_ptr<const std::vector<std::byte>> known;
    if (!value.empty() && value.size() == end - begin && generation != 0) {
        known = std::make_shared<const std::vector<std::byte>>(value.begin(), value.end());
        knownValueEntries.fetch_add(1, std::memory_order_relaxed);
    }
    std::lock_guard lock(writtenBuffersMutex);
    writtenBuffers.Push({known || !copyKnownValues() ? program : 0, begin, end, ++writtenBufferSerial, queue, false, std::move(known), generation});
}

bool Driver::copyKnownValues() {
    static const bool enabled = std::getenv("APS5_NO_COPY_KNOWN_VALUES") == nullptr;
    return enabled;
}

bool Driver::knownValueVerify() {
    static const bool verify = std::getenv("APS5_VERIFY_KNOWN_VALUES") != nullptr;
    return verify;
}

CopyKernel Driver::copyKernel(std::span<const std::uint32_t> code, const std::vector<std::uint32_t>& userData, const ShaderRecompiler::ShaderComputeStageInfo& compute) {
    if (matchesCopyKernel(code, userData, compute)) return CopyKernel::Period;
    if (MatchesIndexedCopyKernel(code, userData, compute)) return CopyKernel::Indexed;
    if (MatchesTableCopyKernel(code, userData, compute)) return CopyKernel::Table;
    if (MatchesWideTableCopyKernel(code, userData, compute)) return CopyKernel::WideTable;
    if (MatchesGcnDwordCopyKernel(code, userData, compute)) return CopyKernel::GcnDword;
    if (MatchesStreamCopyKernel(code, userData, compute)) return CopyKernel::Stream;
    return CopyKernel::None;
}

std::optional<CopyDispatch> Driver::decodeCopyDispatch(const QueueState& queue, std::span<const std::uint32_t> packet, CopyKernel kernel, const std::vector<std::uint32_t>& userData) {
    CopyDispatch dispatch;
    dispatch.kernel = kernel;
    dispatch.groups = {packet[1], packet[2], packet[3]};
    if ((packet[4] & 0x20u) != 0) {
        for (std::uint32_t axis = 0; axis < 3; ++axis) {
            const auto threads = std::max(readRegister(queue.shader, 0x207 + axis) & 0xffffu, 1u);
            dispatch.groups[axis] = ThreadDimensionGroups(dispatch.groups[axis], threads);
        }
        if (packet[1] % 64u != 0) dispatch.partialThreads = packet[1];
    }
    if (kernel == CopyKernel::Table || kernel == CopyKernel::WideTable) {
        dispatch.record = UserDataBase(userData, 0);
        dispatch.recordBytes = 32;
    } else if (kernel == CopyKernel::Period || kernel == CopyKernel::Indexed) {
        dispatch.record = UserDataBase(userData, 8);
        dispatch.recordBytes = kernel == CopyKernel::Indexed ? 12 : 8;
    }
    const bool countsThreads = kernel == CopyKernel::Period || kernel == CopyKernel::Indexed;
    if (dispatch.groups[1] != 1 || dispatch.groups[2] != 1 || (dispatch.partialThreads != 0 && !countsThreads)) return std::nullopt;
    return dispatch;
}

bool Driver::enqueueCopy(const QueueState& queue, std::uint32_t queueId, std::span<const std::uint32_t> packet, CopyKernel kernel, const std::vector<std::uint32_t>& userData, std::uint64_t programAddress) {
    static const bool enabled = std::getenv("APS5_NO_QUEUED_COPIES") == nullptr;
    if (!enabled || !DrawPipeline::Active() || !DrawPipeline::Queue0().Busy() || !deferredLabels().labels.empty() || Graphics::LeaseWritesMayBePending()) return false;
    const auto dispatch = decodeCopyDispatch(queue, packet, kernel, userData);
    if (!dispatch) return false;
    std::vector<std::byte> record;
    if (dispatch->recordBytes != 0) {
        if (!GuestMemory::Accessible(reinterpret_cast<const void*>(dispatch->record), dispatch->recordBytes)) return false;
        record = knownCopySource({dispatch->record, 0, dispatch->recordBytes});
        if (record.empty()) return false;
    }
    const auto range = CopyDispatchRange(*dispatch, userData, record);
    if (!range || range->bytes > CopyGpuMax() || Overlap(range->source, range->bytes, range->destination, range->bytes)) return false;
    if (!GuestMemory::Accessible(reinterpret_cast<const void*>(range->source), range->bytes) || !GuestMemory::Accessible(reinterpret_cast<const void*>(range->destination), range->bytes, true)) return false;
    const auto now = std::chrono::steady_clock::now();
    countCopy(CopyQueued, range->bytes, now, now);
    const std::pair<std::uint64_t, std::uint64_t> source{range->source, range->source + range->bytes};
    const std::pair<std::uint64_t, std::uint64_t> destination{range->destination, range->destination + range->bytes};
    auto known = knownCopySource({range->source, range->destination, range->bytes});
    auto commit = [this, queueId, copy = *range, programAddress, announced = known] { commitQueuedCopy(copy, queueId, programAddress, announced); };
    if (!known.empty()) DrawPipeline::Queue0().EnqueueStore(std::move(commit), range->destination, std::move(known), {source});
    else DrawPipeline::Queue0().Enqueue(DrawPipeline::CommitKind::DmaCopy, std::move(commit), {destination}, 0, {}, {source});
    return true;
}

bool Driver::copySourceHolds(std::uint64_t source, std::span<const std::byte> announced) {
    if (announced.empty()) return true;
    std::vector<std::byte> current(announced.size());
    if (!Graphics::Recorder::SnapshotWriteOverlaps(source, announced.size())) GuestMemory::Read(source, current, 1);
    else if (!Graphics::Recorder::LookupStoredBytes(source, current)) return false;
    return std::ranges::equal(current, announced);
}

void Driver::commitQueuedCopy(const StreamCopy& copy, std::uint32_t queueId, std::uint64_t programAddress, std::span<const std::byte> announced) {
    DrawPipeline::Queue0().ReleaseRunningReads();
    GuestMemory::SetCurrentPacket(0x15, queueId);
    const auto started = std::chrono::steady_clock::now();
    if (const auto localDevice = device.Load()) {
        GuestMemory::TagGpuLockSite(GuestMemory::GpuLockSite::Copy);
        std::lock_guard gpuLock(GuestMemory::GpuMutex());
        const auto locked = std::chrono::steady_clock::now();
        recordLabelsForPacket(localDevice.get(), queueId);
        localDevice->ReapRecorded();
        if (!copySourceHolds(copy.source, announced)) countCopy(CopyAnnounced, copy.bytes, started, locked);
        else if (copyRange(copy, queueId, programAddress, localDevice, started, locked)) return;
    }
    if (announced.empty()) {
        commitMemoryCopy({copy.source, copy.destination, copy.bytes}, queueId);
        return;
    }
    Graphics::NoteCopyDestination(copy.destination, copy.bytes);
    commitStore(queueId, copy.destination, announced);
}

bool Driver::copyBuffer(QueueState& queue, std::uint32_t queueId, std::span<const std::uint32_t> packet, CopyKernel kernel, const std::vector<std::uint32_t>& userData, const std::shared_ptr<VulkanDevice>& localDevice, std::uint64_t programAddress) {
    const auto started = std::chrono::steady_clock::now();
    const auto dispatch = decodeCopyDispatch(queue, packet, kernel, userData);
    if (!dispatch) {
        countCopy(CopyShape, 0, started, started);
        return false;
    }
    GuestMemory::TagGpuLockSite(GuestMemory::GpuLockSite::Copy);
    std::lock_guard gpuLock(GuestMemory::GpuMutex());
    const auto locked = std::chrono::steady_clock::now();

    recordLabelsForPacket(localDevice.get(), queueId);

    if (queueId == 0) localDevice->ReapRecorded();

    std::array<std::byte, 32> storage{};
    const auto record = std::span(storage).first(dispatch->recordBytes);
    const bool table = kernel == CopyKernel::Table || kernel == CopyKernel::WideTable;
    if (!record.empty()) {
        if (kernel != CopyKernel::Period) Graphics::FinishLeaseWrites();
        const auto labelPending = [&] {
            for (auto dword = dispatch->record & ~std::uint64_t{3}; dword < dispatch->record + record.size(); dword += 4) {
                if (localDevice->PendingLabel(dword, 4, 0).has_value()) return true;
            }
            return false;
        };
        const bool accessible = GuestMemory::Accessible(reinterpret_cast<const void*>(dispatch->record), record.size());
        bool published = false;
        if (!accessible || Graphics::Recorder::SnapshotWriteOverlaps(dispatch->record, record.size()) || Graphics::StorageTexture::FlushPending(dispatch->record, record.size(), nullptr, "buffer copy record", Graphics::PublishScope::Whole, &published) || published || labelPending()) {
            if (traceCopy()) traceCopyPending(accessible ? "copy record" : "inaccessible copy record", dispatch->record, record.size(), table ? 0 : UserDataBase(userData, 0), table ? 0 : UserDataBase(userData, 4), 0, localDevice);
            countCopy(CopyRecordPending, 0, started, locked);
            return false;
        }
        std::memcpy(record.data(), reinterpret_cast<const void*>(dispatch->record), record.size());
    }
    const auto range = CopyDispatchRange(*dispatch, userData, record);
    if (!range) {
        countCopy(CopyShape, 0, started, locked);
        return false;
    }
    if (table) {
        static std::atomic<std::uint64_t> tableCopies{0};
        if ((tableCopies.fetch_add(1, std::memory_order_relaxed) & 0xfffu) == 0) std::fprintf(stderr, "[copyhle] %stable copy 0x%llx -> 0x%llx (0x%zx bytes), %llu so far\n", kernel == CopyKernel::WideTable ? "wide " : "", static_cast<unsigned long long>(range->source), static_cast<unsigned long long>(range->destination), range->bytes, static_cast<unsigned long long>(tableCopies.load(std::memory_order_relaxed)));
    }
    if (Overlap(range->source, range->bytes, range->destination, range->bytes)) {
        countCopy(CopyOverlapping, range->bytes, started, locked);
        return false;
    }
    if (!GuestMemory::Accessible(reinterpret_cast<const void*>(range->source), range->bytes) || !GuestMemory::Accessible(reinterpret_cast<const void*>(range->destination), range->bytes, true)) {
        countCopy(CopyInaccessible, range->bytes, started, locked);
        return false;
    }
    return copyRange(*range, queueId, programAddress, localDevice, started, locked);
}

bool Driver::copyRange(const StreamCopy& copy, std::uint32_t queueId, std::uint64_t programAddress, const std::shared_ptr<VulkanDevice>& localDevice, std::chrono::steady_clock::time_point started, std::chrono::steady_clock::time_point locked) {
    const auto source = copy.source;
    const auto destination = copy.destination;
    const auto bytes = copy.bytes;
    const auto outcome = localDevice->CopyBuffer(destination, source, bytes, CopyCpuMax(), CopyGpuMax(), copyKnownValues() ? KnownValueMaxBytes : 0, programAddress, queueId, [&](std::span<const std::byte> value, std::uint64_t generation) { noteCopyWriter(programAddress, destination, destination + bytes, queueId, value, generation); });
    countCopy(outcome.path, bytes, started, locked, &outcome);
    if (traceCopy() && bytes <= CopyCpuMax() && outcome.path != CopyCpu) traceCopyRefused(outcome, source, destination, bytes, localDevice);
    if (outcome.path == CopyNotImported || outcome.path == CopyOverGpuMax) return false;
    static const bool traceDccKeys = std::getenv("APS5_TRACE_DCC_KEYS") != nullptr;
    if (traceDccKeys) {
        char writer[96];
        std::snprintf(writer, sizeof(writer), "copy 0x%llx from 0x%llx", static_cast<unsigned long long>(programAddress), static_cast<unsigned long long>(source));
        const std::pair<std::uint64_t, std::uint64_t> range{destination, destination + bytes};
        Graphics::StorageTexture::TraceDccKeyWriters(writer, std::span(&range, 1));
    }
    Graphics::NoteCopyDestination(destination, bytes);

    if (outcome.path == CopyCpu) noteForeignWriter(destination, destination + bytes, queueId);
    return true;
}

void Driver::traceCopyRefused(const VulkanDevice::CopyOutcome& outcome, std::uint64_t source, std::uint64_t destination, std::size_t bytes, const std::shared_ptr<VulkanDevice>& localDevice) {
    using Outcome = VulkanDevice::CopyOutcome;
    static constexpr const char* rules[Outcome::Refusals] = {"none", "size", "pending image", "source pending", "source unsettled", "destination pending", "destination unsettled", "label", "reader", "shadowed"};
    static constexpr const char* readers[] = {"dispatch element", "gpu copy", "address-based", "indirect", "storage upload", "copy source"};
    if (outcome.reason == Outcome::SourcePending || outcome.reason == Outcome::SourceUnsettled) {
        traceCopyPending(rules[outcome.reason], source, bytes, source, destination, bytes, localDevice);
        return;
    }
    if (outcome.reason == Outcome::DestinationPending || outcome.reason == Outcome::DestinationUnsettled || outcome.reason == Outcome::Label) {
        traceCopyPending(rules[outcome.reason], destination, bytes, source, destination, bytes, localDevice);
        return;
    }
    static std::atomic<int> shown{0};
    if (shown.fetch_add(1) >= 160 || outcome.reason <= Outcome::None || outcome.reason >= Outcome::Refusals) return;
    if (outcome.reason == Outcome::Reader) {
        const auto kind = outcome.readerKind >= 0 && outcome.readerKind < 6 ? readers[outcome.readerKind] : "?";
        std::fprintf(stderr, "[copyhle] reader refused the CPU copy 0x%llx -> 0x%llx (0x%zx bytes): batch %llu%s of queue 0x%x reads the destination in place (%s)\n", static_cast<unsigned long long>(source), static_cast<unsigned long long>(destination), bytes, static_cast<unsigned long long>(outcome.readerSerial), outcome.readerOpen ? " (open)" : "", outcome.readerQueue, kind);
        return;
    }
    std::fprintf(stderr, "[copyhle] %s refused the CPU copy 0x%llx -> 0x%llx (0x%zx bytes)\n", rules[outcome.reason], static_cast<unsigned long long>(source), static_cast<unsigned long long>(destination), bytes);
}

bool Driver::traceCopy() {
    static const bool enabled = std::getenv("APS5_TRACE_COPY_HLE") != nullptr;
    return enabled;
}

void Driver::traceCopyPending(const char* what, std::uint64_t address, std::size_t bytes, std::uint64_t source, std::uint64_t destination, std::size_t copyBytes, const std::shared_ptr<VulkanDevice>& localDevice) {
    static std::atomic<int> shown{0};
    if (shown.fetch_add(1) >= 160) return;
    char pending[160];
    std::snprintf(pending, sizeof(pending), " no recorded write");
    if (auto* recorder = Graphics::Recorder::Active()) {
        if (const auto info = recorder->DescribePendingWrite(address, bytes)) {
            std::snprintf(pending, sizeof(pending), " batch %llu%s%s range 0x%llx+0x%llx (%zu batches to finish)", static_cast<unsigned long long>(info->serial), info->open ? " open" : "", info->signaled ? " signaled" : " unsignaled", static_cast<unsigned long long>(info->rangeBegin), static_cast<unsigned long long>(info->rangeEnd - info->rangeBegin), info->batchesToFinish);
        }
    }
    std::uint32_t labels = 0;
    for (auto dword = address & ~std::uint64_t{3}; dword < address + bytes; dword += 4) {
        if (localDevice->PendingLabel(dword, 4, 0).has_value()) ++labels;
    }
    std::fprintf(stderr, "[copyhle] %s 0x%llx+0x%zx pending (copy 0x%llx -> 0x%llx, 0x%zx bytes):%s; label dwords %u; writers:%s\n", what, static_cast<unsigned long long>(address), bytes, static_cast<unsigned long long>(source), static_cast<unsigned long long>(destination), copyBytes, pending, labels, describeWriters(address, address + bytes).c_str());
}

}
