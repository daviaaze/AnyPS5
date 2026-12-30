#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Draw/DrawPipeline.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Memory/BufferCopy.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "VulkanTestDevice.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using AgcDriver::DriverDetail::CopyDispatch;
using AgcDriver::DriverDetail::CopyDispatchRange;
using AgcDriver::DriverDetail::CopyKernel;
using AgcDriver::DriverDetail::copyPathCounts;
using AgcDriver::DriverDetail::DrawPipeline;
using AgcDriver::DriverDetail::WideTableCopyFormat;
using Range = std::pair<std::uint64_t, std::uint64_t>;
using Words = std::vector<std::uint32_t>;

alignas(256) constexpr std::array<std::uint32_t, 38> PeriodCode{
    0xbfa00002u, 0xd7460000u, 0x04010c0cu, 0xf4201a84u, 0xfa000000u, 0xbf8cc07fu, 0x7da8006au, 0xbf88001du,
    0xf4200204u, 0xfa000004u, 0xbf8cc07fu, 0x7e020c08u, 0x81ea0880u, 0x7e025701u, 0x100202ffu, 0x4f7ffffeu,
    0x7e020f01u, 0x7ed60501u, 0x936a6b6au, 0x9aea6b6au, 0x4a02026au, 0xd56a0001u, 0x00020101u, 0xd5690001u,
    0x00020208u, 0x4c020300u, 0x7d860208u, 0x4e040208u, 0x02020501u, 0x7d860208u, 0x4e040208u, 0x02020501u,
    0xe0002000u, 0x80000101u, 0xbf8c3f70u, 0xe0102000u, 0x80010100u, 0xbf810000u};
alignas(256) constexpr std::array<std::uint32_t, 16> StreamCode{0xd7460008u, 0x04010e08u, 0x8f6a8708u, 0xd76d0009u, 0x0401806au, 0xe00c2000u, 0x80000008u, 0xe00c2000u, 0x80000409u, 0xbf8c3f71u, 0xe01c2000u, 0x80010008u, 0xbf8c3f70u, 0xe01c2000u, 0x80010409u, 0xbf810000u};
constexpr std::uint32_t DispatchOpcode = 0x15;
constexpr std::uint32_t Untouched = 0xcafebabeu;
constexpr std::uint32_t Elements = 32768;
alignas(256) std::array<std::uint32_t, Elements> Source{};
alignas(256) std::array<std::uint32_t, Elements> Middle{};
alignas(256) std::array<std::uint32_t, Elements> Destination{};
alignas(256) std::array<std::uint32_t, 4> Record{};
alignas(256) std::array<std::uint32_t, 64> Label{};

void check(bool condition, const std::string& what) {
    if (!condition) throw std::runtime_error("queued copies: " + what);
}

void SetEnvironment(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

std::uint64_t AddressOf(const void* data) {
    return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(data));
}

Range Over(const void* data, std::size_t bytes) {
    return {AddressOf(data), AddressOf(data) + bytes};
}

void Append(Words& words, const void* base, std::uint32_t stride, std::uint32_t records, std::uint32_t format) {
    const auto address = AddressOf(base);
    words.insert(words.end(), {static_cast<std::uint32_t>(address), static_cast<std::uint32_t>((address >> 32u) & 0xffffu) | (stride << 16u), records, format});
}

Words Dispatch(std::span<const std::uint32_t> code, const Words& data, std::uint32_t launch, bool threads) {
    Words words{0xc0037600u, 0x207u, 64u, 1u, 1u};
    const auto address = AddressOf(code.data());
    words.insert(words.end(), {0xc0027600u, 0x20cu, static_cast<std::uint32_t>(address >> 8u), static_cast<std::uint32_t>(address >> 40u)});
    words.insert(words.end(), {0xc0017600u, 0x213u, (static_cast<std::uint32_t>(data.size()) << 1u) | (1u << 7u)});
    words.insert(words.end(), {0xc0007600u | (static_cast<std::uint32_t>(data.size()) << 16u), 0x240u});
    words.insert(words.end(), data.begin(), data.end());
    words.insert(words.end(), {0xc0031500u, launch, 1u, 1u, threads ? 0x61u : 0x41u});
    return words;
}

Words PeriodCopy(const std::uint32_t* source, const std::uint32_t* destination, std::uint32_t launch, bool threads = false) {
    Words data;
    Append(data, source, 4, Elements, 0x00014004u);
    Append(data, destination, 4, Elements, 0x00014004u);
    Append(data, Record.data(), 16, 1, 0x0004dfacu);
    return Dispatch(PeriodCode, data, launch, threads);
}

Words StreamCopyOf(const std::uint32_t* source, const std::uint32_t* destination, std::uint32_t groups) {
    Words data;
    Append(data, source, 16, Elements / 4u, 0x0004bfacu);
    Append(data, destination, 16, Elements / 4u, 0x0004bfacu);
    return Dispatch(StreamCode, data, groups, false);
}

Words Fill(std::uint32_t value, const void* destination, std::uint32_t bytes) {
    const auto address = AddressOf(destination);
    return {0xc0055000u, 2u << 29u, value, 0u, static_cast<std::uint32_t>(address), static_cast<std::uint32_t>(address >> 32u), bytes};
}

Words Store(const void* destination, std::uint32_t value) {
    const auto address = AddressOf(destination);
    return {0xc0033700u, 0x00100200u, static_cast<std::uint32_t>(address), static_cast<std::uint32_t>(address >> 32u), value};
}

Words operator+(Words first, const Words& second) {
    first.insert(first.end(), second.begin(), second.end());
    return first;
}

template <typename Ready>
void WaitUntil(Ready ready, const std::string& what) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!ready()) {
        check(std::chrono::steady_clock::now() < deadline, "timed out waiting for " + what);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

std::uint64_t Queued() {
    return copyPathCounts[AgcDriver::DriverDetail::CopyQueued].load();
}

std::uint64_t Taken() {
    using namespace AgcDriver::DriverDetail;
    return copyPathCounts[CopyCpu].load() + copyPathCounts[CopyGpu].load() + copyPathCounts[CopyAliased].load() + copyPathCounts[CopyNotImported].load() + copyPathCounts[CopyAnnounced].load();
}

bool Enabled() {
    return std::getenv("APS5_NO_QUEUED_COPIES") == nullptr;
}

std::uint32_t Pattern(std::uint32_t seed, std::size_t index) {
    return static_cast<std::uint32_t>(index) * 2654435761u + seed;
}

void Reset(std::uint32_t seed, std::uint32_t count) {
    AgcDriverWaitIdle_nid_postfix();
    WaitUntil([] { return DrawPipeline::QueuedItems() == 0; }, "the pipeline to empty");
    for (std::size_t i = 0; i < Source.size(); ++i) Source[i] = Pattern(seed, i);
    Middle.fill(Untouched);
    Destination.fill(Untouched);
    Record = {count, count, 0, 0};
}

void Settle() {
    AgcDriverWaitIdle_nid_postfix();
    WaitUntil([] { return DrawPipeline::QueuedItems() == 0; }, "the pipeline to empty");
    for (const auto* block : {&Source, &Middle, &Destination}) AgcDriver::GuestMemory::FlushGpuWrites(AddressOf(block->data()), sizeof(*block));
}

void ExpectCopied(const std::string& name, std::uint32_t seed, std::size_t count) {
    for (std::size_t i = 0; i < Destination.size(); ++i) {
        const auto expected = i < count ? Pattern(seed, i) : Untouched;
        check(Destination[i] == expected, name + ": word " + std::to_string(i) + " is " + std::to_string(Destination[i]) + ", expected " + std::to_string(expected));
    }
}

struct Held {
    std::vector<Range> writes;
    std::function<void()> store;
};

void SubmitBehind(const std::string& name, const Held& held, Words words, std::uint32_t queues, const std::function<void()>& whileHeld = {}) {
    const auto expected = Enabled() ? queues : 0u;
    const auto queued = Queued();
    const auto drains = DrawPipeline::DrainRequestsByOpcode(DispatchOpcode);
    const auto released = std::make_shared<std::atomic<bool>>(false);
    struct Release {
        std::atomic<bool>& flag;
        ~Release() { flag.store(true, std::memory_order_release); }
    } release{*released};
    DrawPipeline::Queue0().Enqueue([released, store = held.store] {
        while (!released->load(std::memory_order_acquire)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (store) store();
    }, held.writes);
    Packet packet{words.data(), static_cast<std::uint32_t>(words.size()), 0, {}};
    AgcDriver::Submit(&packet, 0);
    WaitUntil([&] { return DrawPipeline::DrainRequestsByOpcode(DispatchOpcode) != drains || (expected != 0 && Queued() - queued == expected && DrawPipeline::QueuedItems() > expected); }, name + " to be queued or to drain the held pipeline");
    check((DrawPipeline::DrainRequestsByOpcode(DispatchOpcode) == drains) == (expected != 0), name + (expected != 0 ? ": the copy drained the pipeline" : ": the copy did not wait for the held item"));
    if (expected != 0 && whileHeld) whileHeld();
    released->store(true, std::memory_order_release);
    Settle();
    check(Queued() - queued == expected, name + ": " + std::to_string(Queued() - queued) + " copies were queued, expected " + std::to_string(expected));
}

void ShapeTests() {
    const auto source = AddressOf(Source.data()), destination = AddressOf(Destination.data()), record = AddressOf(Record.data());
    Words period;
    Append(period, Source.data(), 4, 4096, 0x00014004u);
    Append(period, Destination.data(), 4, 4096, 0x00014004u);
    Append(period, Record.data(), 16, 1, 0x0004dfacu);
    const auto range = [&](CopyDispatch dispatch, std::uint32_t count, std::uint32_t repeat) {
        const std::array<std::uint32_t, 2> words{count, repeat};
        return CopyDispatchRange(dispatch, period, std::as_bytes(std::span(words)));
    };
    const CopyDispatch whole{CopyKernel::Period, {16, 1, 1}, 0, record, 8};
    const auto copy = range(whole, 1000, 1000);
    check(copy && copy->source == source && copy->destination == destination && copy->bytes == 4000, "a period copy of 1000 elements was not taken");
    check(!range(whole, 1000, 999), "a period below the count was taken");
    check(!range(whole, 0, 16), "a copy of 0 elements was taken");
    check(!range(whole, 900, 900), "a launch of more groups than the count needs was taken");
    auto partial = whole;
    partial.partialThreads = 1000;
    check(range(partial, 1000, 1000).has_value(), "a launch of exactly the copied threads was refused");
    partial.partialThreads = 999;
    check(!range(partial, 1000, 1000), "a launch of fewer threads than the count was taken");
    auto written = whole;
    written.record = destination + 3992;
    check(!range(written, 1000, 1000), "a copy over its own count was taken");
    written.record = destination + 4000;
    check(range(written, 1000, 1000).has_value(), "a count right after the destination was refused");
    Words table;
    Append(table, Source.data(), 16, 64, WideTableCopyFormat);
    Append(table, Destination.data(), 16, 64, WideTableCopyFormat);
    const auto wide = CopyDispatchRange({CopyKernel::WideTable, {1, 1, 1}, 0, record, 32}, {}, std::as_bytes(std::span(table)));
    check(wide && wide->source == source && wide->destination == destination && wide->bytes == 1024, "a wide table copy of 64 elements was not taken");
    check(!CopyDispatchRange({CopyKernel::WideTable, {1, 1, 1}, 0, destination + 1008, 32}, {}, std::as_bytes(std::span(table))), "a copy over its own descriptors was taken");
    check(!CopyDispatchRange({}, period, {}), "a dispatch without a copy kernel was taken");
}

void QueueTests() {
    constexpr std::uint32_t Count = 1000;
    Reset(1, Count);
    auto taken = Taken();
    SubmitBehind("a copy of settled memory", {}, PeriodCopy(Source.data(), Destination.data(), 16), 1, [] {
        check(Destination[0] == Untouched, "the copy ran before the item queued ahead of it");
        std::vector<std::byte> bytes(Count * 4u);
        check(DrawPipeline::Queue0().StoredBytes(AddressOf(Destination.data()), bytes.size(), bytes) == DrawPipeline::QueuedWrite::Stored && std::memcmp(bytes.data(), Source.data(), bytes.size()) == 0, "a read behind the copy is not answered with the copied bytes");
    });
    ExpectCopied("a copy of settled memory", 1, Count);
    check(Taken() - taken == 1, "the queued copy did not run once");

    Reset(2, Count);
    SubmitBehind("a copy of a pending write", {{Over(Source.data(), sizeof(Source))}, [] { for (std::size_t i = 0; i < Source.size(); ++i) Source[i] = Pattern(3, i); }}, PeriodCopy(Source.data(), Destination.data(), 16), 1, [] {
        check(DrawPipeline::Queue0().StoredBytes(AddressOf(Destination.data()), 4, {}) == DrawPipeline::QueuedWrite::Unknown, "a read behind a copy of a pending write is answered before that write");
    });
    ExpectCopied("a copy of a pending write", 3, Count);

    Reset(4, 100);
    SubmitBehind("a copy whose count is still written", {{Over(Record.data(), sizeof(Record))}, [] { Record = {Count, Count, 0, 0}; }}, PeriodCopy(Source.data(), Destination.data(), 16), 0);
    ExpectCopied("a copy whose count is still written", 4, Count);

    Reset(5, Count);
    taken = Taken();
    SubmitBehind("a copy of a queued copy", {}, PeriodCopy(Source.data(), Middle.data(), 16) + StreamCopyOf(Middle.data(), Destination.data(), 1), 2);
    ExpectCopied("a copy of a queued copy", 5, 512);
    check(Taken() - taken == 2, "the two queued copies did not run once each");

    Reset(6, Count);
    SubmitBehind("a source overwritten behind the copy", {}, PeriodCopy(Source.data(), Destination.data(), 16) + Fill(0x5a5a5a5au, Source.data(), 4096), 1);
    ExpectCopied("a source overwritten behind the copy", 6, Count);
    check(Source[0] == 0x5a5a5a5au && Source[1023] == 0x5a5a5a5au && Source[1024] == Pattern(6, 1024), "the fill behind the copy did not land");

    Reset(7, Count);
    SubmitBehind("a destination overwritten ahead of the copy", {}, Fill(0x77777777u, Destination.data(), 8192) + PeriodCopy(Source.data(), Destination.data(), 16), 1);
    for (std::size_t i = 0; i < 2048; ++i) check(Destination[i] == (i < Count ? Pattern(7, i) : 0x77777777u), "word " + std::to_string(i) + " does not hold the copy over the fill ahead of it");

    Reset(8, Count);
    SubmitBehind("a copy above 64 KiB", {}, StreamCopyOf(Source.data(), Destination.data(), 48), 1);
    ExpectCopied("a copy above 64 KiB", 8, 24576);

    Reset(9, Count);
    SubmitBehind("a launch counted in threads", {}, PeriodCopy(Source.data(), Destination.data(), Count, true), 1);
    ExpectCopied("a launch counted in threads", 9, Count);

    Reset(10, Count);
    SubmitBehind("a launch of fewer threads than the count", {}, PeriodCopy(Source.data(), Destination.data(), Count - 10u, true), 0);
    ExpectCopied("a launch of fewer threads than the count", 10, Count - 10u);

    Reset(11, Count);
    const auto queued = Queued();
    auto idle = PeriodCopy(Source.data(), Destination.data(), 16);
    Packet packet{idle.data(), static_cast<std::uint32_t>(idle.size()), 0, {}};
    AgcDriver::Submit(&packet, 0);
    Settle();
    ExpectCopied("a copy with nothing queued", 11, Count);
    check(Queued() == queued, "a copy with nothing queued ahead of it was queued");

    Reset(12, Count);
    SubmitBehind("a source changed out of order before the copy runs", {}, PeriodCopy(Source.data(), Destination.data(), 16), 1, [] {
        std::array<std::byte, 4> answer{};
        check(DrawPipeline::Queue0().StoredBytes(AddressOf(Destination.data()), answer.size(), answer) == DrawPipeline::QueuedWrite::Stored && std::bit_cast<std::uint32_t>(answer) == Pattern(12, 0), "a read behind the copy is not answered with the source of the time it was queued");
        std::ranges::fill(Source, 0x99999999u);
    });
    ExpectCopied("a source changed out of order before the copy runs", 12, Count);
}

void LabelTest() {
    constexpr std::uint32_t Count = 16384;
    for (std::uint32_t round = 0; round < 16; ++round) {
        Reset(100 + round, Count);
        auto* const label = reinterpret_cast<volatile std::uint32_t*>(Label.data());
        *label = 0;
        const auto released = std::make_shared<std::atomic<bool>>(false);
        DrawPipeline::Queue0().Enqueue([released] {
            while (!released->load(std::memory_order_acquire)) std::this_thread::yield();
        }, {});
        auto words = PeriodCopy(Source.data(), Destination.data(), Count / 64u) + Store(Label.data(), round + 1u);
        Packet packet{words.data(), static_cast<std::uint32_t>(words.size()), 0, {}};
        const auto drains = DrawPipeline::DrainRequestsByOpcode(DispatchOpcode);
        AgcDriver::Submit(&packet, 0);
        struct Release {
            std::atomic<bool>& flag;
            ~Release() { flag.store(true, std::memory_order_release); }
        } release{*released};
        WaitUntil([&] { return DrawPipeline::QueuedItems() >= 3 || DrawPipeline::DrainRequestsByOpcode(DispatchOpcode) != drains; }, "the copy and its label");
        check(*label == 0, "the label landed before the item queued ahead of it");
        released->store(true, std::memory_order_release);
        WaitUntil([&] { return *label == round + 1u; }, "the label behind the copy");
        std::size_t stale = 0;
        for (std::size_t i = 0; i < Count; ++i) stale += Destination[i] != Pattern(100 + round, i);
        check(stale == 0, "round " + std::to_string(round) + ": " + std::to_string(stale) + " words were not copied when the label behind the copy landed");
    }
}

}

int main() {
    SetEnvironment("APS5_PIPELINED_DRAWS", "8");
    SetEnvironment("APS5_PIPELINE_DISPATCH", "1");
    try {
        ShapeTests();
        {
            const auto device = OpenVulkanTestDevice();
            if (!device) return VulkanTestSkipped;
        }
        QueueTests();
        LabelTest();
        AgcDriverShutdown_nid_postfix();
        std::puts("queued copy tests passed");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        AgcDriverShutdown_nid_postfix();
        return 1;
    }
}
