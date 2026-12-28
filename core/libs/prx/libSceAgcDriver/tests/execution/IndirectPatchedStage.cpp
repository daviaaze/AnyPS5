#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Draw.hpp"
#include "prx/libSceAgcDriver/Submit/include/Dcb.hpp"
#include "VulkanTestDevice.hpp"
#include "../WatchedBlock.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <initializer_list>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using AgcDriver::Graphics::Require;

constexpr std::byte Kept{0x40};
constexpr std::uint32_t BaseVertexLocation = 0x8c;
constexpr std::uint32_t OtherLocation = 0x8d;
constexpr std::uint32_t Clipped = 0x40000000u;

alignas(256) constexpr std::array<std::uint32_t, 20> VertexCode{
    0x7e000d05u, 0x080200f4u, 0x10020300u, 0x100202f4u, 0x060202f3u, 0x060400f3u, 0x10040500u, 0x060404f3u,
    0x7e060208u, 0x7e0802f2u, 0x7e0a02ffu, 0x44800000u, 0xf80000d1u, 0x00000005u, 0xf80008cfu, 0x04030201u, 0xbf810000u, 0xbf810000u, 0xbf810000u, 0xbf810000u,
};
alignas(256) constexpr std::array<std::uint32_t, 8> PixelCode{0x7e000200u, 0x7e020280u, 0xf800180fu, 0x00010100u, 0xbf810000u, 0xbf810000u, 0xbf810000u, 0xbf810000u};
alignas(256) constexpr std::array<std::uint32_t, 7> RecordWriterCode{0x7e000202u, 0x7e020203u, 0x7e040204u, 0x7e060280u, 0xdc7c8000u, 0x00000003u, 0xbf810000u};
alignas(256) std::array<std::byte, 1024> ColorMemory{};
alignas(256) std::array<std::uint32_t, 4> Record{3, 1, 0, 0};

struct Header {
    Shader shader{};
    ShaderUserData userData{};
};

alignas(8) Header VertexHeader{};
alignas(8) Header PixelHeader{};

void Registered(Header& header, const std::uint32_t* code, std::size_t bytes, std::uint8_t type) {
    header.shader.file_header = 0x34333231u;
    header.shader.version = 0x18u;
    header.shader.header_size = sizeof(Header);
    header.shader.shader_size = static_cast<std::uint32_t>(bytes);
    header.shader.code = code;
    header.shader.type = type;
    header.shader.user_data = &header.userData;
    AgcDriverRegisterShader_nid_postfix(&header.shader);
}

void Append(std::vector<std::uint32_t>& commands, std::uint32_t opcode, std::initializer_list<std::uint32_t> payload) {
    commands.push_back(0xc0000000u | (static_cast<std::uint32_t>(payload.size() - 1) << 16u) | (opcode << 8u));
    commands.insert(commands.end(), payload);
}

std::vector<std::uint32_t> DrawCommands(std::uint64_t records) {
    const auto vertex = reinterpret_cast<std::uintptr_t>(VertexCode.data());
    const auto pixel = reinterpret_cast<std::uintptr_t>(PixelCode.data());
    const std::vector<std::pair<std::uint32_t, std::uint32_t>> context{
        {0x2d5, 0x2000},
        {0x1b6, 0}, {0x207, 0x01200000}, {0x200, 0}, {0x203, 0x800},
        {0x2dc, 0xaa00}, {0x2f8, 0}, {0x292, 2}, {0x293, 0},
        {0x80, 0}, {0x8d, 0}, {0x83, 0xffff}, {0x8c, 0xa},
        {0x2f9, 0x2d}, {0x313, 0x6000}, {0x30e, 0xffffffff}, {0x30f, 0xffffffff},
        {0x206, 0x43f}, {0x204, 0x80000}, {0x205, 0x240},
        {0x8e, 0xf}, {0x8f, 0xf}, {0x202, 0xcc0010},
        {0x1c4, 0}, {0x1c5, 9}, {0x1c3, 4}, {0x31c, 0x28028},
        {0x31b, 0}, {0x31d, 0}, {0x3b0, (63u << 14u) | 3u},
        {0x3b8, 0x9000000}, {0x1e0, 0},
        {0xc, 0}, {0xd, 0x40040},
        {0x81, 0x80000000}, {0x82, 0x40040},
        {0x90, 0x80000000}, {0x91, 0x40040},
        {0x94, 0x80000000}, {0x95, 0x40040},
        {0x10f, std::bit_cast<std::uint32_t>(32.0f)}, {0x110, std::bit_cast<std::uint32_t>(32.0f)},
        {0x111, std::bit_cast<std::uint32_t>(-2.0f)}, {0x112, std::bit_cast<std::uint32_t>(2.0f)},
        {0x113, std::bit_cast<std::uint32_t>(1.0f)}, {0x114, 0},
        {0xb4, 0}, {0xb5, std::bit_cast<std::uint32_t>(1.0f)},
        {0x2fe, 0}, {0x302, 0}, {0x306, 0}, {0x30a, 0},
    };
    const std::vector<std::pair<std::uint32_t, std::uint32_t>> shader{
        {0xc8, static_cast<std::uint32_t>(vertex >> 8u)}, {0xc9, static_cast<std::uint32_t>(vertex >> 40u)}, {0x8b, 2u << 1u}, {OtherLocation, 0},
        {0x008, static_cast<std::uint32_t>(pixel >> 8u)}, {0x009, static_cast<std::uint32_t>(pixel >> 40u)}, {0x00b, 1u << 1u}, {0x00c, std::bit_cast<std::uint32_t>(1.0f)},
    };
    std::vector<std::uint32_t> commands;
    Append(commands, 0x79, {0x242, 4});
    Append(commands, 0x79, {0x24a, 0});
    for (const auto& [offset, value] : context) Append(commands, 0x69, {offset, value});
    for (const auto& [offset, value] : shader) Append(commands, 0x76, {offset, value});
    Append(commands, 0x11, {1, static_cast<std::uint32_t>(records), static_cast<std::uint32_t>(records >> 32u)});
    const auto color = reinterpret_cast<std::uintptr_t>(ColorMemory.data());
    Append(commands, 0x69, {0x318, static_cast<std::uint32_t>(color >> 8u)});
    Append(commands, 0x69, {0x390, static_cast<std::uint32_t>(color >> 40u)});
    return commands;
}

auto Capture(std::vector<std::uint32_t>& commands) {
    ColorMemory.fill(Kept);
    Packet packet{commands.data(), static_cast<std::uint32_t>(commands.size()), 0, {}};
    Require(sceAgcDriverSubmitDcb(&packet) == 0, "the draw submission failed");
    AgcDriverWaitIdle_nid_postfix();
    AgcDriver::GuestMemory::FlushGpuWrites(reinterpret_cast<std::uintptr_t>(ColorMemory.data()), ColorMemory.size());
    return ColorMemory;
}

std::size_t Covered(const std::array<std::byte, 1024>& memory) {
    return static_cast<std::size_t>(std::count_if(memory.begin(), memory.end(), [](std::byte value) { return value != Kept; }));
}

void DrawsUseThePacketsWords() {
    const auto capture = [](std::uint32_t live, bool indirect, std::uint32_t baseLocation, std::uint32_t instanceLocation,
                            std::uint32_t firstVertex, std::uint32_t firstInstance) {
        Record = {3, 1, firstVertex, firstInstance};
        auto commands = DrawCommands(reinterpret_cast<std::uintptr_t>(Record.data()));
        Append(commands, 0x76, {BaseVertexLocation, live});
        if (indirect) Append(commands, 0x24, {0, baseLocation, instanceLocation, 2});
        else Append(commands, 0x2d, {3, 2});
        return Capture(commands);
    };
    const auto visible = capture(0, false, 0, 0, 0, 0);
    const auto covered = Covered(visible);
    Require(covered != 0 && covered != visible.size(), "the direct draw with depth 0 did not leave an edge through the target");
    const auto clipped = capture(Clipped, false, 0, 0, 0, 0);
    Require(Covered(clipped) == 0, "the direct draw at the clipped depth did not leave the target untouched");

    for (const auto& [base, instance] : {std::pair{BaseVertexLocation, OtherLocation}, std::pair{OtherLocation, BaseVertexLocation}}) {
        const bool usesVertex = base == BaseVertexLocation;
        const auto layout = usesVertex ? "base vertex" : "start instance";
        for (int draw = 0; draw < 3; ++draw) {
            Require(capture(0, true, base, instance, 0, 0) == visible, std::string(layout) + " did not reproduce the visible reference");
        }
        Require(capture(0, true, base, instance, usesVertex ? Clipped : 0, usesVertex ? 0 : Clipped) == clipped,
                std::string(layout) + " reused the old record's value for the same state");
        Require(capture(Clipped, true, base, instance, 0, 0) == visible, std::string(layout) + " used the live clipped value instead of the record");
        Require(capture(Clipped, false, 0, 0, 0, 0) == clipped, "a direct draw reused the preceding indirect variant");
    }
    Require(capture(Clipped, true, BaseVertexLocation, BaseVertexLocation, Clipped, 0) == visible,
            "a record writing the same SGPR twice did not draw with the last write");
    Require(capture(0, true, BaseVertexLocation, BaseVertexLocation, 0, Clipped) == clipped,
            "a record writing the same SGPR twice ignored the clipped last write");
    Require(capture(0, true, BaseVertexLocation, OtherLocation, 0, 0) == visible,
            "the first indirect layout did not draw after the aliased records");
}

void ProduceRecord(std::vector<std::uint32_t>& commands, std::uint64_t records, std::uint32_t firstIndex) {
    const auto kernel = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(RecordWriterCode.data()));
    Append(commands, 0x76, {0x20c, static_cast<std::uint32_t>(kernel >> 8u), static_cast<std::uint32_t>(kernel >> 40u)});
    Append(commands, 0x76, {0x207, 1, 1, 1});
    Append(commands, 0x76, {0x212, 0, 5u << 1u});
    Append(commands, 0x76, {0x240, static_cast<std::uint32_t>(records), static_cast<std::uint32_t>(records >> 32u), 3, 1, firstIndex});
    Append(commands, 0x15, {1, 1, 1, 0x41});
}

void IndexedDrawsRespectTheBufferSize(std::byte* block) {
    constexpr std::array<std::uint16_t, 9> indices{0, 1, 2, 0, 1, 2, 0, 1, 2};
    constexpr std::uint32_t limit = 3;
    auto* record = block + 256;
    std::memcpy(block, indices.data(), sizeof(indices));
    const auto indexAddress = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(block));
    const auto records = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(record));
    auto reference = DrawCommands(records);
    Append(reference, 0x76, {BaseVertexLocation, 0});
    Append(reference, 0x2d, {3, 2});
    const auto visible = Capture(reference);
    const auto covered = Covered(visible);
    Require(covered != 0 && covered != visible.size(), "the in-bounds reference did not leave an edge through the target");

    const auto capture = [&](bool indexed, std::uint32_t firstIndex) {
        const std::array<std::uint32_t, 5> seed{firstIndex == 0 ? 0u : 3u, 1, 0, 0, 0};
        std::memcpy(record, seed.data(), sizeof(seed));
        auto commands = DrawCommands(records);
        Append(commands, 0x76, {BaseVertexLocation, Clipped});
        ProduceRecord(commands, records, firstIndex);
        if (indexed) {
            Append(commands, 0x2a, {0});
            Append(commands, 0x26, {static_cast<std::uint32_t>(indexAddress), static_cast<std::uint32_t>(indexAddress >> 32u)});
            Append(commands, 0x13, {limit});
        }
        Append(commands, indexed ? 0x25 : 0x24, {0, BaseVertexLocation, 0, indexed ? 0u : 2u});
        const auto before = AgcDriver::Graphics::IndirectDrawCounts();
        const auto pixels = Capture(commands);
        if (indexed && firstIndex == 0 && std::getenv("APS5_NO_BASE_VERTEX_BUILTIN") == nullptr) {
            using Path = AgcDriver::Graphics::IndirectDrawPath;
            const auto after = AgcDriver::Graphics::IndirectDrawCounts();
            const auto used = [&](Path path) { return after[static_cast<std::size_t>(path)] != before[static_cast<std::size_t>(path)]; };
            Require(after != before && !used(Path::NotFolded) && !used(Path::Gpu), "the indexed record did not take the bounded lowered route");
        }
        std::array<std::uint32_t, 3> produced{};
        AgcDriver::GuestMemory::Read(records, std::as_writable_bytes(std::span(produced)), 4);
        Require(produced == std::array<std::uint32_t, 3>{3, 1, firstIndex}, "the GPU did not write the requested indirect record");
        return pixels;
    };
    Require(capture(false, 0) == visible, "the GPU-written non-indexed draw did not reproduce the visible reference");
    Require(capture(true, 0) == visible, "the GPU-written indexed draw ending at INDEX_BUFFER_SIZE did not reproduce the visible reference");
    std::string failures;
    if (Covered(capture(true, 1)) != 0) failures += "an indexCount crossing INDEX_BUFFER_SIZE painted a triangle instead of being clamped to two indices\n";
    if (Covered(capture(true, limit)) != 0) failures += "a firstIndex at INDEX_BUFFER_SIZE painted a triangle\n";
    if (Covered(capture(true, 2 * limit)) != 0) failures += "a firstIndex past INDEX_BUFFER_SIZE painted a triangle\n";
    Require(failures.empty(), failures);

    const auto secondBase = indexAddress + 64;
    const std::array<std::uint16_t, 3> degenerate{};
    std::memcpy(block + 64, degenerate.data(), sizeof(degenerate));
    const auto indexState = [&](auto& commands, std::uint64_t base, std::uint32_t size) {
        Append(commands, 0x2a, {0});
        Append(commands, 0x26, {static_cast<std::uint32_t>(base), static_cast<std::uint32_t>(base >> 32u)});
        Append(commands, 0x13, {size});
    };
    auto changed = DrawCommands(records);
    Append(changed, 0x76, {BaseVertexLocation, Clipped});
    ProduceRecord(changed, records, 0);
    indexState(changed, indexAddress, 2);
    Append(changed, 0x25, {0, BaseVertexLocation, 0, 0});
    indexState(changed, secondBase, 3);
    Append(changed, 0x25, {0, BaseVertexLocation, 0, 0});
    Require(Covered(Capture(changed)) == 0, "two draws with different INDEX_BASE and INDEX_BUFFER_SIZE reused the wrong index state");

    const auto countAddress = records + 64;
    const auto countDraw = [&](std::uint32_t count, std::uint32_t secondFirstIndex) {
        const std::array<std::uint32_t, 15> arguments{3, 1, limit, 0, 0, 3, 1, secondFirstIndex, 0, 0, 3, 1, 0, 0, 0};
        std::memcpy(record, arguments.data(), sizeof(arguments));
        std::memcpy(record + 64, &count, sizeof(count));
        auto commands = DrawCommands(records);
        Append(commands, 0x76, {BaseVertexLocation, Clipped});
        indexState(commands, indexAddress, limit);
        Append(commands, 0x38, {0, BaseVertexLocation, 0, 1u << 30u, 2, static_cast<std::uint32_t>(countAddress), static_cast<std::uint32_t>(countAddress >> 32u), 20, 0});
        return Capture(commands);
    };
    Require(Covered(countDraw(1, 0)) == 0, "count-indirect drew a clipped member or a member beyond the count");
    Require(countDraw(2, 0) == visible, "count-indirect did not draw the in-bounds member");
    Require(Covered(countDraw(3, limit)) == 0, "count-indirect drew beyond the packet maximum");
}

}

int main(int argc, char** argv) {
    try {
        const bool indexedBounds = argc == 2 && std::string_view(argv[1]) == "--indexed-bounds";
        Require(argc == 1 || indexedBounds, "expected --indexed-bounds or no arguments");
        {
            const auto device = OpenVulkanTestDevice();
            if (!device) return VulkanTestSkipped;
        }
        Registered(VertexHeader, VertexCode.data(), sizeof(VertexCode), 2);
        Registered(PixelHeader, PixelCode.data(), sizeof(PixelCode), 1);
        if (indexedBounds) {
            constexpr std::size_t blockBytes = 65536;
            auto* block = static_cast<std::byte*>(AllocateWatched(blockBytes, blockBytes));
            if (block == nullptr) {
                std::puts("skipped: the indexed bounds fixture needs watched guest memory");
                return VulkanTestSkipped;
            }
            GuestAllocations::Mutation().Add(block, blockBytes, true, true, true);
            IndexedDrawsRespectTheBufferSize(block);
        } else {
            DrawsUseThePacketsWords();
        }
        AgcDriverShutdown_nid_postfix();
        std::puts(indexedBounds ? "GPU-written indexed draw records respect INDEX_BUFFER_SIZE" :
                                  "indirect draw register layouts and changing records match the direct references");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        AgcDriverShutdown_nid_postfix();
        return 1;
    }
}
