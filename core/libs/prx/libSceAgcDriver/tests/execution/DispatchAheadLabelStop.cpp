#include "VulkanTestDevice.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Submit/include/Acb.hpp"
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

alignas(256) std::array<std::uint32_t, 7> CounterCode{0xf4080200u, 0xfa000000u, 0xbf8cc07fu, 0x7e000281u, 0xe0c80000u, 0x80020000u, 0xbf810000u};

constexpr std::uint32_t Compute = 0x20u;

alignas(256) std::array<std::uint32_t, 4> StaleBefore{};
alignas(256) std::array<std::uint32_t, 4> StaleAfter{};
alignas(256) std::array<std::uint32_t, 4> FreshAfter{};
alignas(256) std::array<std::uint32_t, 4> TargetBefore{};
alignas(256) std::array<std::uint32_t, 4> TargetAfter{};
alignas(256) volatile std::uint32_t Gate = 1;
alignas(256) volatile std::uint32_t DoneBefore = 0;
alignas(256) volatile std::uint32_t DoneAfter = 0;

std::atomic<bool> Armed{false};

std::uint32_t Low(const volatile void* pointer) {
    return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(pointer));
}

std::uint32_t High(const volatile void* pointer) {
    return static_cast<std::uint32_t>(static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(pointer)) >> 32u);
}

std::array<std::uint32_t, 4> Descriptor(const void* pointer, std::uint32_t bytes) {
    return {Low(pointer), High(pointer) & 0xffffu, bytes, 0x31016facu};
}

void SetShaderRegister(std::vector<std::uint32_t>& words, std::uint32_t offset, std::uint32_t value) {
    words.insert(words.end(), {0xc0017600u, offset, value});
}

void Dispatch(std::vector<std::uint32_t>& words, const void* code, std::initializer_list<std::uint32_t> userData) {
    const auto address = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(code));
    SetShaderRegister(words, 0x20c, static_cast<std::uint32_t>(address >> 8u));
    SetShaderRegister(words, 0x20d, static_cast<std::uint32_t>(address >> 40u) & 0xffu);
    for (const std::uint32_t offset : {0x207u, 0x208u, 0x209u}) SetShaderRegister(words, offset, 1);
    SetShaderRegister(words, 0x212, 0);
    SetShaderRegister(words, 0x213, static_cast<std::uint32_t>(userData.size()) << 1u);
    std::uint32_t offset = 0x240;
    for (const auto value : userData) SetShaderRegister(words, offset++, value);
    words.insert(words.end(), {0xc0031500u, 1, 1, 1, 0x8041u});
}

void WriteData(std::vector<std::uint32_t>& words, const volatile std::uint32_t* target, std::uint32_t value) {
    words.insert(words.end(), {0xc0033700u, 0x00100200u, Low(target), High(target), value});
}

void Submit(std::vector<std::uint32_t>& words) {
    Packet packet{words.data(), static_cast<std::uint32_t>(words.size()), 0, {}};
    Require(sceAgcDriverSubmitAcb(Compute, &packet) == 0, "compute submit failed");
}

void BeforeAdoption() {
    if (Armed.exchange(false)) reinterpret_cast<volatile std::uint32_t&>(TargetAfter[0]) = Low(FreshAfter.data());
}

void WaitIdle() {
    AgcDriverWaitIdle_nid_postfix();
    for (const auto* buffer : {&StaleBefore, &StaleAfter, &FreshAfter}) AgcDriver::GuestMemory::FlushGpuWrites(reinterpret_cast<std::uintptr_t>(buffer->data()), sizeof(*buffer));
}

void Reset() {
    WaitIdle();
    StaleBefore = {};
    StaleAfter = {};
    FreshAfter = {};
    TargetBefore = Descriptor(StaleBefore.data(), sizeof(StaleBefore));
    TargetAfter = Descriptor(StaleAfter.data(), sizeof(StaleAfter));
    DoneBefore = 0;
    DoneAfter = 0;
}

void LabelBetween(bool replaceAfterFirstAdoption) {
    Reset();
    std::vector<std::uint32_t> words;
    words.insert(words.end(), {0xc0053c00u, 0x13u, Low(&Gate), High(&Gate), 1u, 0xffffffffu, 0x19u});
    Dispatch(words, CounterCode.data(), {Low(TargetBefore.data()), High(TargetBefore.data())});
    WriteData(words, &DoneBefore, 1);
    Dispatch(words, CounterCode.data(), {Low(TargetAfter.data()), High(TargetAfter.data())});
    WriteData(words, &DoneAfter, 1);
    Armed = replaceAfterFirstAdoption;
    Submit(words);
    WaitIdle();
    Armed = false;
    Require(DoneBefore == 1 && DoneAfter == 1, "the submission did not finish");
}

}

int main() {
    try {
        auto device = OpenVulkanTestDevice();
        if (!device) return VulkanTestSkipped;
        device.reset();
        Require(High(StaleAfter.data()) == High(FreshAfter.data()), "the stale and fresh buffers differ in their high address word");
        const bool switchedOff = std::getenv("APS5_NO_GROUP_AHEAD_LABEL_STOP") != nullptr;
        AgcDriverSetAheadAdoptHook_nid_postfix(&BeforeAdoption);

        LabelBetween(false);
        Require(StaleBefore[0] == 1 && StaleAfter[0] == 1, "the warm-up dispatches did not run");

        const auto adopted = AgcDriverDispatchesAdoptedAhead_nid_postfix();
        const auto rejected = AgcDriverDispatchesRejectedAhead_nid_postfix();
        LabelBetween(true);
        AgcDriverSetAheadAdoptHook_nid_postfix(nullptr);
        Require(StaleBefore[0] == 1, "the dispatch before the label did not run once");
        Require(FreshAfter[0] == 1 && StaleAfter[0] == 0, "the dispatch after the label used the descriptor it had before the CPU replaced it (stale " + std::to_string(StaleAfter[0]) + ", fresh " + std::to_string(FreshAfter[0]) + ")");
        Require(AgcDriverDispatchesAdoptedAhead_nid_postfix() >= adopted + 1, "no dispatch was resolved ahead and adopted");
        const auto caught = AgcDriverDispatchesRejectedAhead_nid_postfix() - rejected;
        if (switchedOff) Require(caught == 1, "with the label stop off, the dispatch behind the label was not resolved before the one in front of it ran (rejected " + std::to_string(caught) + ")");
        else Require(caught == 0, "the dispatch behind the label was resolved before the dispatches in front of it ran (rejected " + std::to_string(caught) + ")");
        std::cout << "dispatch ahead label stop test passed (" << (switchedOff ? "switched off" : "stopping at labels") << ")\n";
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
