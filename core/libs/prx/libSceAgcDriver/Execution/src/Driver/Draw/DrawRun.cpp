#include "prx/libSceAgcDriver/Execution/include/Driver/Draw/DrawRun.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libc/include/HostThreadLocal.hpp"
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <exception>

namespace AgcDriver::DriverDetail {

namespace {

struct SlotTag {};
struct EndedTag {};
struct SealingTag {};
struct PermitTag {};

constexpr std::size_t SealCount = static_cast<std::size_t>(DrawRunSeal::Count);
constexpr std::array<const char*, SealCount> SealNames{"key", "not-indirect", "packet", "predication", "flush", "enqueue", "drain", "labels", "captured", "empty-indirect", "multi-record", "unsupported", "refused", "overlap", "cap", "finisher", "reads", "end"};
constexpr std::size_t BlockCount = static_cast<std::size_t>(DrawRunBlock::Count);
constexpr std::array<const char*, BlockCount> BlockNames{"not-lowered", "labels", "behind-wait", "not-a-hit", "patched-data", "user-words", "multi-record", "shader-writes", "feedback", "other"};

struct Totals {
    std::atomic<std::uint64_t> runs{0};
    std::atomic<std::uint64_t> members{0};
    std::atomic<std::uint64_t> singles{0};
    std::atomic<std::uint64_t> loweredBatches{0};
    std::array<std::atomic<std::uint64_t>, SealCount> seals{};
    std::array<std::atomic<std::uint64_t>, BlockCount> blocks{};
    std::array<std::atomic<std::uint64_t>, 256> endingPackets{};
    std::atomic<std::uint64_t> reopenedSameKey{0};
};

Totals& Counted() {
    static Totals totals;
    return totals;
}

}

bool DrawRun::Enabled() {
    static const bool enabled = std::getenv("APS5_NO_DRAW_RUNS") == nullptr;
    return enabled;
}

std::shared_ptr<void>& DrawRun::Slot() {
    return HostThreadLocal<std::shared_ptr<void>, SlotTag>();
}

bool DrawRun::Active() {
    return Slot() != nullptr;
}

void DrawRun::Permit(bool permitted) {
    HostThreadLocal<bool, PermitTag>() = permitted;
}

bool DrawRun::Permitted() {
    return HostThreadLocal<bool, PermitTag>();
}

void DrawRun::Seal(DrawRunSeal reason) {
    if (Slot() == nullptr) return;
    auto& sealing = HostThreadLocal<bool, SealingTag>();
    if (sealing) return;
    struct Reset {
        bool& flag;
        ~Reset() { flag = false; }
    };
    sealing = true;
    const Reset reset{sealing};
    Driver::Get().sealDrawRun(reason);
}

bool DrawRun::PatchedStagesAllowed() {
    static const bool allowed = std::getenv("APS5_NO_PATCHED_DRAW_RUNS") == nullptr;
    return allowed;
}

bool DrawRun::Profiled() {
    static const bool profiled = std::getenv("APS5_PROFILE_DRAW") != nullptr;
    return profiled;
}

void DrawRun::NoteBlocked(DrawRunBlock block) {
    if (Profiled()) Counted().blocks[static_cast<std::size_t>(block)].fetch_add(1, std::memory_order_relaxed);
}

void DrawRun::NoteEndingPacket(std::uint32_t opcode) {
    if (Profiled() && Slot() != nullptr) Counted().endingPackets[opcode & 0xffu].fetch_add(1, std::memory_order_relaxed);
}

void DrawRun::NoteEnded(DrawRunSeal reason, std::uint64_t key) {
    if (Profiled()) HostThreadLocal<std::uint64_t, EndedTag>() = reason == DrawRunSeal::Packet ? key : 0;
}

void DrawRun::NoteOpened(std::uint64_t key) {
    if (!Profiled()) return;
    auto& ended = HostThreadLocal<std::uint64_t, EndedTag>();
    if (ended == key) Counted().reopenedSameKey.fetch_add(1, std::memory_order_relaxed);
    ended = 0;
}

void DrawRun::NoteSealed(DrawRunSeal reason, std::size_t members) {
    auto& totals = Counted();
    totals.seals[static_cast<std::size_t>(reason)].fetch_add(1, std::memory_order_relaxed);
    if (members > 1) {
        totals.runs.fetch_add(1, std::memory_order_relaxed);
        totals.members.fetch_add(members, std::memory_order_relaxed);
    } else {
        totals.singles.fetch_add(1, std::memory_order_relaxed);
    }
}

std::string DrawRun::TakeReport() {
    auto& totals = Counted();
    const auto runs = totals.runs.exchange(0, std::memory_order_relaxed);
    const auto members = totals.members.exchange(0, std::memory_order_relaxed);
    const auto singles = totals.singles.exchange(0, std::memory_order_relaxed);
    const auto lowered = totals.loweredBatches.exchange(0, std::memory_order_relaxed);
    std::string seals;
    for (std::size_t i = 0; i < SealCount; ++i) {
        const auto count = totals.seals[i].exchange(0, std::memory_order_relaxed);
        if (count == 0) continue;
        char item[48];
        std::snprintf(item, sizeof(item), " %s %llu", SealNames[i], static_cast<unsigned long long>(count));
        seals += item;
    }
    std::string blocks;
    std::uint64_t blocked = 0;
    for (std::size_t i = 0; i < BlockCount; ++i) {
        const auto count = totals.blocks[i].exchange(0, std::memory_order_relaxed);
        if (count == 0) continue;
        blocked += count;
        char item[48];
        std::snprintf(item, sizeof(item), " %s %llu", BlockNames[i], static_cast<unsigned long long>(count));
        blocks += item;
    }
    std::string packets;
    for (std::size_t opcode = 0; opcode < totals.endingPackets.size(); ++opcode) {
        const auto count = totals.endingPackets[opcode].exchange(0, std::memory_order_relaxed);
        if (count == 0) continue;
        char item[48];
        std::snprintf(item, sizeof(item), " 0x%zx %llu", opcode, static_cast<unsigned long long>(count));
        packets += item;
    }
    const auto reopened = totals.reopenedSameKey.exchange(0, std::memory_order_relaxed);
    if (!blocks.empty()) seals += "; draws that opened no run:" + blocks;
    if (!packets.empty()) seals += "; runs ended by packet:" + packets + "; reopened with the same key " + std::to_string(reopened);
    if (runs == 0 && singles == 0 && blocked == 0) return {};
    char text[192];
    std::snprintf(text, sizeof(text), "; draw runs: %llu runs of %.1f members, %llu lowered batches, %llu single draws; sealed by:", static_cast<unsigned long long>(runs), runs == 0 ? 0.0 : static_cast<double>(members) / static_cast<double>(runs), static_cast<unsigned long long>(lowered), static_cast<unsigned long long>(singles));
    return text + seals;
}

std::uint64_t DrawRun::RunsFormed() {
    return Counted().runs.load(std::memory_order_relaxed);
}

std::uint64_t DrawRun::RunMembers() {
    return Counted().members.load(std::memory_order_relaxed);
}

void DrawRun::NoteLoweredBatch() {
    Counted().loweredBatches.fetch_add(1, std::memory_order_relaxed);
}

std::uint64_t DrawRun::LoweredBatches() {
    return Counted().loweredBatches.load(std::memory_order_relaxed);
}

DrawRun::SealOnExit::~SealOnExit() {
    try {
        Seal(DrawRunSeal::End);
    } catch (...) {
    }
    Permit(false);
}

}
