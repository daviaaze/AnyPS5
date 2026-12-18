#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_DRIVER_MEMORY_WRITTENBUFFERINDEX_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_DRIVER_MEMORY_WRITTENBUFFERINDEX_HPP

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <vector>

namespace AgcDriver::DriverDetail {

inline constexpr std::size_t WrittenBufferRing = 4096;

struct WrittenBuffer {
    std::uint64_t program;
    std::uint64_t begin;
    std::uint64_t end;
    std::uint64_t serial;
    std::uint32_t queue;
    bool atomic;
    std::shared_ptr<const std::vector<std::byte>> value;
    std::uint64_t generation = 0;
};

class WrittenBufferIndex {
public:
    explicit WrittenBufferIndex(std::size_t capacity = WrittenBufferRing);

    void Push(WrittenBuffer buffer);
    std::optional<WrittenBuffer> Newest(std::uint64_t begin, std::uint64_t end) const;
    const std::deque<WrittenBuffer>& Entries() const;

private:
    struct Piece {
        std::uint64_t end;
        std::uint64_t sequence;
    };

    using PieceMap = std::map<std::uint64_t, Piece>;

    std::optional<WrittenBuffer> scan(std::uint64_t begin, std::uint64_t end) const;
    void cover(std::uint64_t begin, std::uint64_t end, std::uint64_t sequence);
    PieceMap::iterator place(PieceMap::iterator hint, std::uint64_t begin, Piece piece);
    PieceMap::iterator release(PieceMap::iterator it);
    void evictOldest();

    std::size_t capacity;
    std::uint64_t evicted = 0;
    std::deque<WrittenBuffer> entries;
    std::deque<std::uint32_t> live;
    PieceMap pieces;
    std::vector<PieceMap::node_type> spare;
    std::map<std::uint64_t, std::deque<std::uint64_t>> degenerate;
};

}

#endif
