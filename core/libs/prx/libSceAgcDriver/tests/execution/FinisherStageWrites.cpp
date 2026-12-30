#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Draw/DrawPipeline.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Submit/include/Dcb.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "VulkanTestDevice.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <initializer_list>
#include <iostream>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace {

using AgcDriver::Graphics::Require;

constexpr std::uint32_t ImageSize = 64;
constexpr std::size_t RowBytes = ImageSize * 4u;
constexpr std::size_t ListRow = 32;

alignas(256) constexpr std::array<std::uint32_t, 16> VertexCode{
    0x7e000d05u, 0x080200f4u, 0x10020300u, 0x100202f4u, 0x060202f3u, 0x060400f3u, 0x10040500u, 0x060404f3u,
    0x7e060280u, 0x7e0802f2u, 0xf80008cfu, 0x04030201u, 0xbf810000u,
};
alignas(256) constexpr std::array<std::uint32_t, 18> PixelCode{
    0xf4000100u, 0xfa000000u, 0xf40c0200u, 0xfa000020u, 0xbf8cc07fu,
    0x7e000280u, 0x7e020280u, 0x7e0402f2u, 0x7e0602f2u, 0x7e0802f2u, 0x7e0a02f2u,
    0xf0201f08u, 0x00020200u, 0x7e000204u, 0xf800180fu, 0x01010100u, 0xbf810000u, 0xbf810000u,
};

struct alignas(256) PixelTable {
    float constant = 0.25f;
    std::array<std::uint32_t, 7> unused{};
    std::array<std::uint32_t, 8> image{};
};

PixelTable Table{};
alignas(256) std::array<std::byte, 1024> ColorMemory{};
constexpr std::size_t ImageAlignment = 65536;
std::array<std::byte, ImageSize * RowBytes + ImageAlignment> ImageStorage{};
const std::span<std::uint32_t> ImageMemory(reinterpret_cast<std::uint32_t*>((reinterpret_cast<std::uintptr_t>(ImageStorage.data()) + ImageAlignment - 1u) & ~std::uintptr_t{ImageAlignment - 1u}), ImageSize * ImageSize);
alignas(256) std::array<std::uint32_t, 4> ListMemory{};
alignas(256) std::array<std::uint64_t, 4> ClockMemory{};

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

std::uint32_t Low(const void* pointer) {
    return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(pointer));
}

std::uint32_t High(const void* pointer) {
    return static_cast<std::uint32_t>(static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(pointer)) >> 32u);
}

std::vector<std::uint32_t> Setup() {
    const auto color = reinterpret_cast<std::uintptr_t>(ColorMemory.data());
    const auto vertex = reinterpret_cast<std::uintptr_t>(VertexCode.data());
    const auto pixel = reinterpret_cast<std::uintptr_t>(PixelCode.data());
    const std::vector<std::pair<std::uint32_t, std::uint32_t>> context{
        {0x2d5, 0x2000},
        {0x1b6, 0}, {0x207, 0}, {0x200, 0}, {0x203, 0x800},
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
        {0x318, static_cast<std::uint32_t>(color >> 8u)}, {0x390, static_cast<std::uint32_t>(color >> 40u)},
        {0x10f, std::bit_cast<std::uint32_t>(32.0f)}, {0x110, std::bit_cast<std::uint32_t>(32.0f)},
        {0x111, std::bit_cast<std::uint32_t>(-2.0f)}, {0x112, std::bit_cast<std::uint32_t>(2.0f)},
        {0x113, std::bit_cast<std::uint32_t>(1.0f)}, {0x114, 0},
        {0xb4, 0}, {0xb5, std::bit_cast<std::uint32_t>(1.0f)},
        {0x2fe, 0}, {0x302, 0}, {0x306, 0}, {0x30a, 0},
    };
    const std::vector<std::pair<std::uint32_t, std::uint32_t>> shader{
        {0xc8, static_cast<std::uint32_t>(vertex >> 8u)}, {0xc9, static_cast<std::uint32_t>(vertex >> 40u)}, {0x8b, 0}, {0x8c, 0},
        {0x008, static_cast<std::uint32_t>(pixel >> 8u)}, {0x009, static_cast<std::uint32_t>(pixel >> 40u)}, {0x00b, 2u << 1u},
        {0x00c, Low(&Table)}, {0x00d, High(&Table)},
    };
    std::vector<std::uint32_t> commands;
    Append(commands, 0x79, {0x242, 4});
    for (const auto& [offset, value] : context) Append(commands, 0x69, {offset, value});
    for (const auto& [offset, value] : shader) Append(commands, 0x76, {offset, value});
    return commands;
}

void Submit(std::vector<std::uint32_t>& commands, const std::string& what) {
    Packet packet{commands.data(), static_cast<std::uint32_t>(commands.size()), 0, {}};
    Require(sceAgcDriverSubmitDcb(&packet) == 0, what + ": the submission failed");
    AgcDriverWaitIdle_nid_postfix();
}

void CheckResults(const std::uint32_t* list, const std::string& what) {
    AgcDriver::GuestMemory::FlushGpuWrites(reinterpret_cast<std::uintptr_t>(ImageMemory.data()), ImageMemory.size_bytes());
    AgcDriver::GuestMemory::FlushGpuWrites(reinterpret_cast<std::uintptr_t>(ColorMemory.data()), ColorMemory.size());
    Require(ImageMemory[0] == 0xffffffffu, what + ": the pixel shader's image store is missing");
    Require(ImageMemory[1] == 0x10203040u, what + ": the pixel shader's image store changed another texel");
    Require(list[0] == 0x8eu && list[1] == 0xfu && list[2] == 0x8fu && list[3] == 0xfu, what + ": the register list changed");
    unsigned brightest = 0;
    for (const auto value : ColorMemory) brightest = std::max(brightest, static_cast<unsigned>(std::to_integer<std::uint8_t>(value)));
    Require(brightest >= 62 && brightest <= 66, what + ": the draw wrote " + std::to_string(brightest) + ", expected 64");
}

void Run(const std::uint32_t* list, bool written, bool finisher) {
    using AgcDriver::DriverDetail::DrawFinisher;
    const std::string what = written ? "register list inside the stored image" : "register list outside the stored image";
    const bool declares = std::getenv("APS5_NO_HELD_STAGE_WRITES") == nullptr;
    static_cast<void>(DrawFinisher::DrainText());
    DrawFinisher::HoldJobsUntilDrainForTest(true);
    auto commands = Setup();
    Append(commands, 0x2d, {3, 2});
    Append(commands, 0x9f, {Low(list), High(list), 0x80000000u, 2u});
    Append(commands, 0x2d, {3, 2});
    Append(commands, 0x40, {0x10109u, 0, 0, Low(ClockMemory.data()), High(ClockMemory.data())});
    Submit(commands, what);
    DrawFinisher::HoldJobsUntilDrainForTest(false);
    const auto drains = DrawFinisher::DrainText();
    CheckResults(list, what);
    if (!finisher) return;
    const bool drained = drains.find(" 0x9f x") != std::string::npos;
    Require(drained == (written || !declares), what + ": the packet that reads it " + (drained ? "drained" : "did not drain") + " the draw finisher:" + drains);
}

struct GuestImage {
    GuestImage() { GuestAllocations::Mutation().Add(ImageMemory.data(), ImageMemory.size_bytes(), true, true, true); }
    ~GuestImage() { GuestAllocations::Mutation().Remove(ImageMemory.data()); }
    GuestImage(const GuestImage&) = delete;
    GuestImage& operator=(const GuestImage&) = delete;
};

}

int main() {
    const GuestImage registered;
    try {
        bool libraries = false;
        {
            const auto device = OpenVulkanTestDevice();
            if (!device) return VulkanTestSkipped;
            libraries = device->GraphicsPipelineLibraries();
        }
        if (!libraries && std::getenv("APS5_NO_GPL") == nullptr) return VulkanTestSkipped;
        using AgcDriver::DriverDetail::DrawFinisher;
        const bool finisher = DrawFinisher::Enabled() && DrawFinisher::Overlap();
        Registered(VertexHeader, VertexCode.data(), sizeof(VertexCode), 2);
        Registered(PixelHeader, PixelCode.data(), sizeof(PixelCode), 1);
        const auto image = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(ImageMemory.data()));
        Table.image = {static_cast<std::uint32_t>(image >> 8u), static_cast<std::uint32_t>((image >> 40u) & 0xffu) | (56u << 20u) | (((ImageSize - 1u) & 3u) << 30u),
                       ((ImageSize - 1u) >> 2u) | ((ImageSize - 1u) << 14u), 0xfacu | (9u << 28u), 0u, 0u, 0u, 0u};
        std::ranges::fill(ImageMemory, 0x10203040u);
        ListMemory = {0x8eu, 0xfu, 0x8fu, 0xfu};
        auto* const inside = ImageMemory.data() + ListRow * RowBytes / sizeof(std::uint32_t);
        std::copy(ListMemory.begin(), ListMemory.end(), inside);
        for (int warm = 0; warm < 6; ++warm) {
            auto commands = Setup();
            Append(commands, 0x2d, {3, 2});
            Submit(commands, "warm-up draw");
        }
        CheckResults(ListMemory.data(), "warm-up draws");
        Run(ListMemory.data(), false, finisher);
        Run(inside, true, finisher);
        Run(ListMemory.data(), false, finisher);
        AgcDriverShutdown_nid_postfix();
        std::cout << "packets beside a held draw that stores into an image " << (finisher ? "waited only for the stored range" : "ran after the draw") << "\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        AgcDriver::DriverDetail::DrawFinisher::HoldJobsUntilDrainForTest(false);
        AgcDriverShutdown_nid_postfix();
        return 1;
    }
}
