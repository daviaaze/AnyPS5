#include "VulkanTestDevice.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Submit/include/Acb.hpp"
#include <array>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace AgcDriver::DriverDetail {

struct DriverTestAccess {
    static std::pair<std::uint64_t, std::uint64_t> DispatchCounts() {
        auto& driver = Driver::Get();
        std::lock_guard lock(driver.dispatchCacheMutex);
        return {driver.entryCounters.inserts, driver.dispatchCacheHits};
    }
};

}

namespace {

using AgcDriver::DriverDetail::DriverTestAccess;

constexpr std::size_t ChangingDispatches = 24;
constexpr std::size_t RecoveryBound = 9;
constexpr std::size_t Warmup = 8;
alignas(256) std::array<std::uint32_t, 7> CounterCode{0xf4080200u, 0xfa000000u, 0xbf8cc07fu, 0x7e000281u, 0xe0c80000u, 0x80020000u, 0xbf810000u};
alignas(256) std::array<std::uint32_t, 4> TargetDescriptor{};
alignas(256) std::array<std::array<std::uint32_t, 4>, ChangingDispatches + 1 + Warmup> Outputs{};

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

std::uint64_t Address(const void* pointer) {
    return reinterpret_cast<std::uintptr_t>(pointer);
}

void Run(bool disabled) {
    std::vector<std::uint32_t> words;
    const auto setReg = [&](std::uint32_t reg, std::uint32_t value) { words.insert(words.end(), {0xc0017600u, reg, value}); };
    const auto code = Address(CounterCode.data());
    setReg(0x20c, static_cast<std::uint32_t>(code >> 8));
    setReg(0x20d, static_cast<std::uint32_t>(code >> 40) & 0xffu);
    for (const auto reg : {0x207u, 0x208u, 0x209u}) setReg(reg, 1);
    setReg(0x212, 0);
    setReg(0x213, 4);
    const auto descriptor = Address(TargetDescriptor.data());
    setReg(0x240, static_cast<std::uint32_t>(descriptor));
    setReg(0x241, static_cast<std::uint32_t>(descriptor >> 32));
    words.insert(words.end(), {0xc0031500u, 1, 1, 1, 0x8041u});

    std::array<std::uint32_t, Outputs.size()> expected{};
    const auto dispatch = [&](std::size_t index) {
        const auto target = Address(Outputs[index].data());
        TargetDescriptor = {static_cast<std::uint32_t>(target), static_cast<std::uint32_t>(target >> 32) & 0xffffu, sizeof(Outputs[index]), 0x31016facu};
        Packet packet{words.data(), static_cast<std::uint32_t>(words.size()), 0, {}};
        Require(sceAgcDriverSubmitAcb(0x20u, &packet) == 0, "compute submit failed");
        AgcDriverWaitIdle_nid_postfix();
        AgcDriver::GuestMemory::FlushGpuWrites(Address(Outputs.data()), sizeof(Outputs));
        ++expected[index];
        for (std::size_t i = 0; i < Outputs.size(); ++i) Require(Outputs[i][0] == expected[i], "dispatch incremented the wrong output or failed to increment");
    };

    const auto [initialInserts, initialHits] = DriverTestAccess::DispatchCounts();
    for (std::size_t i = 0; i < ChangingDispatches; ++i) dispatch(i);
    const auto [changingInserts, changingHits] = DriverTestAccess::DispatchCounts();
    Require(changingHits == initialHits, "distinct captured descriptors reused a cache entry");
    Require(changingInserts - initialInserts == (disabled ? ChangingDispatches : Warmup + 2), "unexpected number of inserts for changing captures");

    std::size_t attempts = 0;
    while (attempts < RecoveryBound && DriverTestAccess::DispatchCounts().second == changingHits) {
        dispatch(ChangingDispatches);
        ++attempts;
    }
    const auto [stableInserts, stableHits] = DriverTestAccess::DispatchCounts();
    Require(stableHits == changingHits + 1 && stableInserts == changingInserts + 1, "stable capture did not admit once and hit within the recovery bound");
    if (disabled) Require(attempts == 2, "disabled admission did not insert the first stable miss");

    for (std::size_t i = 0; i < Warmup; ++i) dispatch(ChangingDispatches + 1 + i);
    const auto [finalInserts, finalHits] = DriverTestAccess::DispatchCounts();
    Require(finalInserts - stableInserts == Warmup && finalHits == stableHits, "cache hit did not restore full admission");
}

}

int main(int argc, char** argv) {
    try {
        auto device = OpenVulkanTestDevice();
        if (!device) return VulkanTestSkipped;
        device.reset();
        Run(argc == 2 && std::string_view{argv[1]} == "disabled");
        AgcDriverShutdown_nid_postfix();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        try {
            AgcDriverShutdown_nid_postfix();
        } catch (const std::exception& shutdownError) {
            std::cerr << shutdownError.what() << '\n';
        }
        return 1;
    }
}
