#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_DRIVER_DRAW_DRAWRUN_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_DRIVER_DRAW_DRAWRUN_HPP

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace AgcDriver::DriverDetail {

enum class DrawRunSeal : std::uint8_t { Key, NotIndirect, Packet, Predication, Flush, Enqueue, Drain, Labels, Captured, EmptyIndirect, MultiRecord, Unsupported, Refused, Overlap, Cap, Finisher, Reads, End, Count };
enum class DrawRunBlock : std::uint8_t { NotLowered, Labels, BehindWait, NotHit, PatchedData, UserWords, MultiRecord, ShaderWrites, Feedback, Other, Count };

class DrawRun {
public:
    static constexpr std::size_t MaxMembers = 64;
    static bool Enabled();
    static bool Active();
    static void Permit(bool permitted);
    static bool Permitted();
    static std::shared_ptr<void>& Slot();
    static void Seal(DrawRunSeal reason);
    static void SealStatePacket();
    static bool Profiled();
    static bool PatchedStagesAllowed();
    static void NoteBlocked(DrawRunBlock block);
    static void NoteEndingPacket(std::uint32_t opcode);
    static void NoteEnded(DrawRunSeal reason, std::uint64_t key);
    static void NoteOpened(std::uint64_t key);
    static void NoteSealed(DrawRunSeal reason, std::size_t members);
    static std::string TakeReport();
    static std::uint64_t RunsFormed();
    static std::uint64_t RunMembers();
    static void NoteLoweredBatch();
    static std::uint64_t LoweredBatches();
    class SealOnExit {
    public:
        SealOnExit() = default;
        SealOnExit(const SealOnExit&) = delete;
        SealOnExit& operator=(const SealOnExit&) = delete;
        ~SealOnExit();
    };
};

}

#endif
