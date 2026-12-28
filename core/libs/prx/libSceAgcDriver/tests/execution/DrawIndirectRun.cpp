#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Draw/DrawRun.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Draw.hpp"
#include "prx/libSceAgcDriver/Submit/include/Dcb.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "VulkanTestDevice.hpp"
#include "../WatchedBlock.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <initializer_list>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <spirv/unified1/spirv.hpp>
#include <utility>
#include <vector>

namespace {

using AgcDriver::Graphics::Require;
using AgcDriver::DriverDetail::DrawRun;

constexpr std::byte Kept{0x40};
constexpr std::uint32_t BaseVertexLocation = 0x8c;
constexpr std::uint32_t BaseInstanceLocation = 0x8d;
constexpr std::uint32_t IndexLimit = 18;
constexpr std::uint32_t Draws = 700;
constexpr std::uint32_t RecordWords = 5;

alignas(256) constexpr std::array<std::uint32_t, 20> VertexCode{
    0x7e000d05u, 0x080200f4u, 0x10020300u, 0x100202f4u, 0x060202f3u, 0x060400f3u, 0x10040500u, 0x060404f3u,
    0x7e060208u, 0x7e0802f2u, 0x7e0a02ffu, 0x44800000u, 0xf80000d1u, 0x00000005u, 0xf80008cfu, 0x04030201u, 0xbf810000u, 0xbf810000u, 0xbf810000u, 0xbf810000u,
};
alignas(256) constexpr auto LoweredVertexCode = [] {
    auto code = VertexCode;
    std::move_backward(code.begin(), code.end() - 1, code.end());
    code[0] = 0x80080908u;
    return code;
}();
alignas(256) constexpr std::array<std::uint32_t, 8> PixelCode{0x7e000200u, 0x7e020280u, 0xf800180fu, 0x00010100u, 0xbf810000u, 0xbf810000u, 0xbf810000u, 0xbf810000u};
alignas(256) constexpr std::array<std::uint32_t, 14> ChasedPixelCode{0xf4040080u, 0xfa000000u, 0xbf8cc07fu, 0xf4000101u, 0xfa000000u, 0xbf8cc07fu, 0x7e000204u, 0x7e020280u, 0xf800180fu, 0x00010100u, 0xbf810000u, 0xbf810000u, 0xbf810000u, 0xbf810000u};
alignas(256) constexpr std::array<std::uint32_t, 14> FeedbackPixelCode{0xf4000100u, 0xfa000000u, 0xbf8cc07fu, 0x7e000204u, 0x7e020280u, 0xf800180fu, 0x00010100u, 0xbf810000u, 0xbf810000u, 0xbf810000u, 0xbf810000u, 0xbf810000u, 0xbf810000u, 0xbf810000u};
alignas(256) constexpr std::array<std::uint32_t, 9> WriterCode{0xf4080200u, 0xfa000000u, 0xbf8cc07fu, 0x7e000202u, 0x7e020203u, 0x7e040204u, 0xe07c0000u, 0x80020000u, 0xbf810000u};

alignas(256) std::array<std::uint32_t, 4> ColorWord{0x3f800000u, 0, 0, 0};
alignas(256) std::array<std::uint64_t, 4> ColorRoot{};
bool Completion = false;
bool Feedback = false;
const void* FeedbackSource = nullptr;
constexpr std::size_t TargetBlock = 65536;
using Target = std::span<std::byte>;
Target TargetA, TargetB, TargetC, TargetD;
alignas(256) std::array<std::uint16_t, IndexLimit + 3> Indices{};
alignas(256) std::array<std::uint32_t, Draws * RecordWords> CpuRecords{};
alignas(256) std::array<std::uint32_t, Draws * RecordWords> GpuRecords{};
alignas(256) std::array<std::array<std::uint32_t, 4>, Draws> Descriptors{};
alignas(64) std::array<std::uint32_t, 8> Labels{};

struct Header {
    Shader shader{};
    ShaderUserData userData{};
};
alignas(8) Header VertexHeader{};
alignas(8) Header PixelHeader{};

void Register(Header& header, const std::uint32_t* code, std::size_t bytes, std::uint8_t type) {
    header.shader.file_header = 0x34333231u;
    header.shader.version = 0x18u;
    header.shader.header_size = sizeof(Header);
    header.shader.shader_size = static_cast<std::uint32_t>(bytes);
    header.shader.code = code;
    header.shader.type = type;
    header.shader.user_data = &header.userData;
    AgcDriverRegisterShader_nid_postfix(&header.shader);
}

std::uint32_t Low(const void* pointer) { return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(pointer)); }
std::uint32_t High(const void* pointer) { return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(pointer) >> 32u); }

void Append(std::vector<std::uint32_t>& words, std::uint32_t opcode, std::initializer_list<std::uint32_t> payload) {
    words.push_back(0xc0000000u | (static_cast<std::uint32_t>(payload.size() - 1) << 16u) | (opcode << 8u));
    words.insert(words.end(), payload);
}

void AppendState(std::vector<std::uint32_t>& words, bool lowered) {
    const auto vertex = reinterpret_cast<std::uintptr_t>(lowered ? LoweredVertexCode.data() : VertexCode.data());
    const auto pixel = reinterpret_cast<std::uintptr_t>(Feedback ? FeedbackPixelCode.data() : Completion ? ChasedPixelCode.data() : PixelCode.data());
    const std::vector<std::pair<std::uint32_t, std::uint32_t>> context{
        {0x2d5, 0x2000}, {0x1b6, 0}, {0x207, 0x01200000}, {0x200, 0}, {0x203, 0x800},
        {0x2dc, 0xaa00}, {0x2f8, 0}, {0x292, 2}, {0x293, 0}, {0x80, 0}, {0x8d, 0}, {0x83, 0xffff}, {0x8c, 0xa},
        {0x2f9, 0x2d}, {0x313, 0x6000}, {0x30e, 0xffffffff}, {0x30f, 0xffffffff},
        {0x206, 0x43f}, {0x204, 0x80000}, {0x205, 0x240}, {0x8e, 0xf}, {0x8f, 0xf}, {0x202, 0xcc0010},
        {0x1c4, 0}, {0x1c5, 9}, {0x1c3, 4}, {0x31c, 0x28028}, {0x31b, 0}, {0x31d, 0}, {0x3b0, (63u << 14u) | 3u},
        {0x3b8, 0x9000000u | (0x1bu << 14u)}, {0x1e0, 0}, {0xc, 0}, {0xd, 0x40040}, {0x81, 0x80000000}, {0x82, 0x40040},
        {0x90, 0x80000000}, {0x91, 0x40040}, {0x94, 0x80000000}, {0x95, 0x40040},
        {0x10f, std::bit_cast<std::uint32_t>(32.0f)}, {0x110, std::bit_cast<std::uint32_t>(32.0f)},
        {0x111, std::bit_cast<std::uint32_t>(-2.0f)}, {0x112, std::bit_cast<std::uint32_t>(2.0f)},
        {0x113, std::bit_cast<std::uint32_t>(1.0f)}, {0x114, 0}, {0xb4, 0}, {0xb5, std::bit_cast<std::uint32_t>(1.0f)},
        {0x2fe, 0}, {0x302, 0}, {0x306, 0}, {0x30a, 0},
    };
    Append(words, 0x79, {0x242, 4});
    Append(words, 0x79, {0x24a, 0});
    for (const auto& [offset, value] : context) Append(words, 0x69, {offset, value});
    Append(words, 0x76, {0xc8, static_cast<std::uint32_t>(vertex >> 8u)});
    Append(words, 0x76, {0xc9, static_cast<std::uint32_t>(vertex >> 40u)});
    Append(words, 0x76, {0x8b, lowered ? 4u : 2u});
    if (lowered) Append(words, 0x76, {BaseVertexLocation, 0, 0});
    else Append(words, 0x76, {BaseVertexLocation, 0});
    Append(words, 0x76, {0x008, static_cast<std::uint32_t>(pixel >> 8u)});
    Append(words, 0x76, {0x009, static_cast<std::uint32_t>(pixel >> 40u)});
    Append(words, 0x76, {0x00b, Completion || Feedback ? 4u : 2u});
    if (Feedback) Append(words, 0x76, {0x00c, Low(FeedbackSource), High(FeedbackSource)});
    else if (Completion) Append(words, 0x76, {0x00c, Low(ColorRoot.data()), High(ColorRoot.data())});
    else Append(words, 0x76, {0x00c, std::bit_cast<std::uint32_t>(1.0f)});
}

void AppendTarget(std::vector<std::uint32_t>& words, Target& target) {
    const auto address = reinterpret_cast<std::uintptr_t>(target.data());
    Append(words, 0x69, {0x318, static_cast<std::uint32_t>(address >> 8u)});
    Append(words, 0x69, {0x390, static_cast<std::uint32_t>(address >> 40u)});
}

void AppendLabel(std::vector<std::uint32_t>& words, std::uint32_t* target, std::uint32_t value) {
    const auto address = reinterpret_cast<std::uintptr_t>(target);
    words.insert(words.end(), {0xc0064900u, 0x514u, (1u << 29u) | (2u << 24u), static_cast<std::uint32_t>(address), static_cast<std::uint32_t>(address >> 32u), value, 0, 0});
}

void AppendWriteArguments(std::vector<std::uint32_t>& words, const std::array<std::uint32_t, 4>& descriptor, std::array<std::uint32_t, 3> values) {
    const auto address = reinterpret_cast<std::uintptr_t>(WriterCode.data());
    Append(words, 0x76, {0x20c, static_cast<std::uint32_t>(address >> 8u)});
    Append(words, 0x76, {0x20d, static_cast<std::uint32_t>(address >> 40u)});
    for (const auto offset : {0x207u, 0x208u, 0x209u}) Append(words, 0x76, {offset, 1});
    Append(words, 0x76, {0x212, 0});
    Append(words, 0x76, {0x213, 10});
    Append(words, 0x76, {0x240, Low(descriptor.data()), High(descriptor.data()), values[0], values[1], values[2]});
    Append(words, 0x15, {1, 1, 1, 0x8041});
}

std::array<std::uint32_t, RecordWords> Arguments(std::uint32_t draw, bool lowered) {
    std::array<std::uint32_t, RecordWords> arguments{3, 1, 3 * (draw % 6), draw % 4, lowered ? draw % 2 : draw};
    if (lowered) {
        if (draw % 11 == 4) arguments[0] = 0;
        if (draw % 11 == 5) arguments[2] = IndexLimit - 2;
        if (draw % 11 == 6) arguments[2] = IndexLimit;
    }
    return arguments;
}

void FillRecords(std::array<std::uint32_t, Draws * RecordWords>& records, bool gpuWritten, bool lowered) {
    for (std::uint32_t draw = 0; draw < Draws; ++draw) {
        auto arguments = Arguments(draw, lowered);
        if (gpuWritten && draw % 7 == 3) std::fill_n(arguments.begin(), 3, 0u);
        std::copy(arguments.begin(), arguments.end(), records.data() + std::size_t{draw} * RecordWords);
    }
}

std::vector<std::uint32_t> Build(Target& first, Target& second, std::array<std::uint32_t, Draws * RecordWords>& records, bool gpuWritten, bool lowered) {
    std::vector<std::uint32_t> words;
    AppendState(words, lowered);
    Append(words, 0x2a, {0});
    Append(words, 0x26, {Low(Indices.data()), High(Indices.data())});
    Append(words, 0x13, {IndexLimit});
    const auto* base = records.data();
    Append(words, 0x11, {1, Low(base), High(base)});
    for (std::uint32_t draw = 0; draw < Draws; ++draw) {
        if (draw % 50 == 0) {
            AppendTarget(words, (draw / 50) % 2 == 0 ? first : second);
            Append(words, 0x76, {BaseVertexLocation, draw});
        }
        if (draw % 200 == 0 && draw != 0) AppendLabel(words, &Labels[draw / 200], draw);
        const auto* record = records.data() + std::size_t{draw} * RecordWords;
        if (lowered && draw % 13 == 4) {
            base = record;
            Append(words, 0x11, {1, Low(base), High(base)});
        }
        if (gpuWritten && draw % 7 == 3) {
            const auto arguments = Arguments(draw, lowered);
            Descriptors[draw] = {Low(record), High(record) & 0xffffu, RecordWords * 4, 0x31016facu};
            AppendWriteArguments(words, Descriptors[draw], {arguments[0], arguments[1], arguments[2]});
        }
        Append(words, 0x25, {static_cast<std::uint32_t>((record - base) * sizeof(std::uint32_t)), BaseVertexLocation, lowered ? BaseInstanceLocation : 0u, 0});
    }
    return words;
}

void Flush(const Target& target) {
    AgcDriver::GuestMemory::FlushGpuWrites(reinterpret_cast<std::uintptr_t>(target.data()), target.size());
}

std::size_t Covered(const Target& target) {
    return static_cast<std::size_t>(std::count_if(target.begin(), target.end(), [](std::byte value) { return value != Kept; }));
}

void Submit(std::vector<std::uint32_t>& words, const std::string& what) {
    Packet packet{words.data(), static_cast<std::uint32_t>(words.size()), 0, {}};
    Require(sceAgcDriverSubmitDcb(&packet) == 0, what + " submit failed");
    AgcDriverWaitIdle_nid_postfix();
}

void Run(Target& first, Target& second, std::array<std::uint32_t, Draws * RecordWords>& records, bool gpuWritten, bool lowered, const std::string& what) {
    std::ranges::fill(first, Kept);
    std::ranges::fill(second, Kept);
    Labels.fill(0);
    FillRecords(records, gpuWritten, lowered);
    auto words = Build(first, second, records, gpuWritten, lowered);
    Submit(words, what);
    Flush(first);
    Flush(second);
    for (std::uint32_t label = 1; label < 4; ++label) Require(Labels[label] == label * 200, what + ": label " + std::to_string(label) + " holds " + std::to_string(Labels[label]) + ", expected " + std::to_string(label * 200));
    Require(Covered(first) != 0 && Covered(second) != 0, what + ": the indirect draws left a target untouched");
}

std::uint64_t Hash(std::uint64_t hash, const Target& target) {
    for (const auto value : target) hash = (hash ^ static_cast<std::uint64_t>(value)) * 0x100000001b3ull;
    return hash;
}

void SetColorWord(float value) {
    ColorWord[0] = std::bit_cast<std::uint32_t>(value);
}

void ChangeColorDuringRun() {
    if (DrawRun::Active()) SetColorWord(0.4f);
}

void RepeatTriangle() {
    for (std::size_t index = 0; index < Indices.size(); ++index) Indices[index] = static_cast<std::uint16_t>(index % 3);
}

std::vector<std::uint32_t> BuildMembers(std::span<const std::array<std::uint32_t, RecordWords>> members, bool lowered, bool accumulate) {
    for (std::size_t member = 0; member < members.size(); ++member) std::ranges::copy(members[member], CpuRecords.begin() + static_cast<std::ptrdiff_t>(member * RecordWords));
    std::vector<std::uint32_t> words;
    AppendState(words, lowered);
    if (accumulate) {
        Append(words, 0x69, {0x1e0, 0x40000101});
        Append(words, 0x76, {0x00c, std::bit_cast<std::uint32_t>(1.0f / 255.0f)});
    }
    AppendTarget(words, TargetA);
    Append(words, 0x2a, {0});
    Append(words, 0x26, {Low(Indices.data()), High(Indices.data())});
    Append(words, 0x13, {IndexLimit});
    Append(words, 0x11, {1, Low(CpuRecords.data()), High(CpuRecords.data())});
    for (std::size_t member = 0; member < members.size(); ++member) {
        Append(words, 0x25, {static_cast<std::uint32_t>(member * RecordWords * sizeof(std::uint32_t)), BaseVertexLocation, lowered ? BaseInstanceLocation : 0u, 0});
    }
    return words;
}

void Accumulate(bool requireRuns) {
    constexpr std::array<std::array<std::uint32_t, RecordWords>, 6> Members{{
        {3, 1, 0, 0, 0}, {3, 2, 0, 0, 0}, {3, 4, 0, 0, 0}, {3, 8, 0, 0, 0},
        {3, 16, IndexLimit, 0, 0}, {6, 32, IndexLimit - 3, 0, 0},
    }};
    constexpr std::byte Sum{1 + 2 + 4 + 8 + 32};
    RepeatTriangle();
    std::ranges::fill(TargetA, std::byte{0});
    auto warm = BuildMembers(std::span(Members).first(1), true, true);
    Submit(warm, "the accumulating warm-up");
    Flush(TargetA);
    std::ranges::fill(TargetA, std::byte{0});
    static_cast<void>(AgcDriver::Graphics::TakeVkDrawCounts());
    const auto batches = DrawRun::LoweredBatches();
    auto words = BuildMembers(Members, true, true);
    Submit(words, "the accumulating members");
    Flush(TargetA);
    const auto counts = AgcDriver::Graphics::TakeVkDrawCounts();
    Require(counts.indirect == 0, "a lowered member was drawn from its raw record");
    Require(counts.indexed == 5, "expected five clamped indexed draws, recorded " + std::to_string(counts.indexed));
    if (requireRuns) Require(DrawRun::LoweredBatches() > batches, "the accumulating members did not take the lowered batch path");
    Require(std::ranges::all_of(TargetA, [&](std::byte value) { return value == std::byte{0} || value == Sum; }), "a pixel does not hold the sum of every drawable member");
    Require(std::ranges::find(TargetA, Sum) != TargetA.end(), "the accumulating members drew nothing");
}

std::uint64_t DrawRefreshedData(bool requireRuns) {
    constexpr std::array<std::array<std::uint32_t, RecordWords>, 2> Members{{{3, 1, 0, 0, 0}, {3, 1, 0, 0, 0}}};
    RepeatTriangle();
    FeedbackSource = ColorWord.data();
    const auto draw = [&](std::size_t members) {
        std::ranges::fill(TargetA, std::byte{0});
        auto words = BuildMembers(std::span(Members).first(members), true, false);
        Submit(words, "the refreshed data draws");
        Flush(TargetA);
        std::uint32_t pixel = 0;
        std::memcpy(&pixel, TargetA.data(), sizeof(pixel));
        return pixel;
    };
    SetColorWord(1.0f);
    for (int attempt = 0; attempt < 4; ++attempt) Require(draw(1) == 0xff0000ffu, "the warm-up did not draw the color in memory");
    SetColorWord(0.2f);
    const auto batches = DrawRun::LoweredBatches();
    Require(draw(2) == 0x33000033u, "draws whose data words were refreshed did not draw the color in memory");
    if (requireRuns) Require(DrawRun::LoweredBatches() > batches, "draws whose data words were refreshed formed no lowered batch");
    const auto hash = Hash(0xcbf29ce484222325ull, TargetA);
    if (requireRuns) {
        AgcDriver::DriverDetail::Driver::SetCaptureCheckHook(&ChangeColorDuringRun);
        const auto changed = draw(2);
        AgcDriver::DriverDetail::Driver::SetCaptureCheckHook(nullptr);
        Require(changed == 0x66000066u, "a draw joined a run although the data words it reads had changed");
    }
    return hash;
}

void DrawIntoCapture(bool requireRuns) {
    constexpr std::array<std::array<std::uint32_t, RecordWords>, 2> Members{{{3, 1, 0, 0, 0}, {3, 1, 0, 0, 0}}};
    constexpr float Initial = 1.0f;
    constexpr std::uint32_t Stale = 0xff0000ffu;
    RepeatTriangle();
    const auto reset = [&] {
        std::ranges::fill(TargetA, std::byte{0});
        std::memcpy(TargetA.data(), &Initial, sizeof(Initial));
    };
    const auto pixel = [&] {
        std::uint32_t value = 0;
        std::memcpy(&value, TargetA.data(), sizeof(value));
        return value;
    };
    const auto warm = [&](const void* source) {
        FeedbackSource = source;
        for (int attempt = 0; attempt < 4; ++attempt) {
            reset();
            auto words = BuildMembers(std::span(Members).first(1), false, false);
            Submit(words, "the feedback warm-up");
            Flush(TargetA);
            Require(pixel() == Stale, "the feedback warm-up did not write the color it read");
        }
    };
    const auto measure = [&] {
        reset();
        auto words = BuildMembers(Members, false, false);
        Submit(words, "the feedback draws");
        Flush(TargetA);
    };
    warm(ColorWord.data());
    const auto control = DrawRun::RunsFormed();
    measure();
    if (requireRuns) Require(DrawRun::RunsFormed() > control, "the draws whose capture they do not write formed no run");
    Require(pixel() == Stale, "the non-overlapping draws did not write the color they read");
    warm(TargetA.data());
    const auto runs = DrawRun::RunsFormed();
    measure();
    Require(DrawRun::RunsFormed() == runs, "a run formed although its draws write the bytes their capture reads");
    Require(pixel() != Stale, "the second draw reused the capture the first draw overwrote");
}

}

int main(int argc, char** argv) {
    try {
        bool lowered = false;
        bool accumulate = false;
        bool dataHit = false;
        for (int argument = 2; argument < argc; ++argument) {
            const std::string_view flag = argv[argument];
            if (flag == "--data-hit") {
                dataHit = true;
                continue;
            }
            Require(flag == "--lowered" || flag == "--completion" || flag == "--accumulate" || flag == "--feedback", "expected a run mode and optional --lowered, --completion, --accumulate, --feedback or --data-hit");
            (flag == "--lowered" ? lowered : flag == "--completion" ? Completion : flag == "--accumulate" ? accumulate : Feedback) = true;
        }
        Require(!Completion || lowered, "--completion needs --lowered");
        Require(!accumulate || (lowered && !Completion && !Feedback), "--accumulate needs --lowered alone");
        Require(!Feedback || (!lowered && !Completion), "--feedback takes no other flag");
        Require(!dataHit || (lowered && !Completion && !accumulate && !Feedback), "--data-hit needs --lowered alone");
        if (dataHit) Feedback = true;
        {
            const auto device = OpenVulkanTestDevice();
            if (!device) return VulkanTestSkipped;
            if (lowered) {
                const auto target = device->Target();
                if (!device->DrawIndirectSupport().firstInstance || target.spirvVersion < 0x00010300u ||
                    std::ranges::find(target.supportedCapabilities, static_cast<std::uint32_t>(spv::CapabilityDrawParameters)) == target.supportedCapabilities.end()) return VulkanTestSkipped;
            }
        }
        void* const targets = AllocateWatched(4 * TargetBlock, TargetBlock);
        if (targets == nullptr) return VulkanTestSkipped;
        GuestAllocations::Mutation().Add(targets, 4 * TargetBlock, true, true, true);
        struct Release {
            void* block;
            ~Release() {
                GuestAllocations::Mutation().Remove(block);
                ReleaseWatched(block, 4 * TargetBlock);
            }
        } release{targets};
        const auto slice = [&](std::size_t index) { return Target(static_cast<std::byte*>(targets) + index * TargetBlock, TargetBlock); };
        TargetA = slice(0);
        TargetB = slice(1);
        TargetC = slice(2);
        TargetD = slice(3);
        const std::string_view mode = argc >= 2 ? argv[1] : "";
        const auto& vertex = lowered ? LoweredVertexCode : VertexCode;
        Register(VertexHeader, vertex.data(), sizeof(vertex), 2);
        if (Completion) ColorRoot[0] = reinterpret_cast<std::uintptr_t>(ColorWord.data());
        const auto pixel = Feedback ? std::span<const std::uint32_t>(FeedbackPixelCode) : Completion ? std::span<const std::uint32_t>(ChasedPixelCode) : std::span<const std::uint32_t>(PixelCode);
        Register(PixelHeader, pixel.data(), pixel.size_bytes(), 1);
        if (dataHit) {
            const auto pixels = DrawRefreshedData(mode == "--require-runs");
            if (mode == "--forbid-runs") Require(DrawRun::RunsFormed() == 0, "a draw run formed although runs were turned off");
            std::printf("pixels=%016llx runs=%llu\n", static_cast<unsigned long long>(pixels), static_cast<unsigned long long>(DrawRun::RunsFormed()));
            AgcDriverShutdown_nid_postfix();
            return 0;
        }
        if (accumulate || Feedback) {
            if (accumulate) Accumulate(mode == "--require-runs");
            else DrawIntoCapture(mode == "--require-runs");
            if (mode == "--forbid-runs") Require(DrawRun::RunsFormed() == 0, "a draw run formed with APS5_NO_DRAW_RUNS set");
            std::printf("pixels=%016llx runs=%llu\n", static_cast<unsigned long long>(Hash(0xcbf29ce484222325ull, TargetA)), static_cast<unsigned long long>(DrawRun::RunsFormed()));
            AgcDriverShutdown_nid_postfix();
            return 0;
        }
        const std::array<std::array<std::uint16_t, 3>, 6> windows{{{0, 1, 2}, {1, 2, 3}, {0, 2, 3}, {2, 3, 4}, {0, 1, 3}, {1, 3, 4}}};
        for (std::size_t window = 0; window < windows.size(); ++window) std::copy(windows[window].begin(), windows[window].end(), Indices.begin() + static_cast<std::ptrdiff_t>(window * 3));
        std::copy(windows[1].begin(), windows[1].end(), Indices.begin() + IndexLimit);
        Run(TargetA, TargetB, CpuRecords, false, lowered, "the CPU-written records");
        Run(TargetC, TargetD, GpuRecords, true, lowered, "the compute-written records");
        Require(std::ranges::equal(TargetA, TargetC) && std::ranges::equal(TargetB, TargetD), "indirect draws whose arguments a compute dispatch wrote differ from the same draws with the arguments in memory");
        const auto runs = DrawRun::RunsFormed();
        const auto members = DrawRun::RunMembers();
        if (mode == "--require-runs") Require(runs > 0 && members > runs, "no same-key indirect draw run formed (" + std::to_string(runs) + " runs, " + std::to_string(members) + " members)");
        if (mode == "--require-runs" && lowered) Require(DrawRun::LoweredBatches() != 0, "no lowered indexed indirect batch was recorded");
        if (mode == "--require-runs" && Completion) Require(AgcDriver::Graphics::CompletionRunBatches() != 0, "no lowered batch carried completion work");
        if (mode == "--forbid-runs") Require(runs == 0 && DrawRun::LoweredBatches() == 0 && AgcDriver::Graphics::CompletionRunBatches() == 0, "a draw run formed with APS5_NO_DRAW_RUNS set");
        std::uint64_t hash = 0xcbf29ce484222325ull;
        for (const auto* target : {&TargetA, &TargetB, &TargetC, &TargetD}) hash = Hash(hash, *target);
        char text[96];
        std::snprintf(text, sizeof(text), "pixels=%016llx", static_cast<unsigned long long>(hash));
        std::cout << text << " runs=" << runs << " members=" << members << '\n';
        AgcDriverShutdown_nid_postfix();
        std::puts("draw indirect run tests passed");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        try { AgcDriverShutdown_nid_postfix(); } catch (const std::exception&) {}
        return 1;
    }
}
