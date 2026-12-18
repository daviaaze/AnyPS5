#include "prx/libSceAgcDriver/Execution/include/Driver/Memory/WrittenBufferIndex.hpp"
#include <algorithm>
#include <iterator>
#include <utility>

namespace AgcDriver::DriverDetail {

WrittenBufferIndex::WrittenBufferIndex(std::size_t capacity) : capacity(std::max<std::size_t>(capacity, 1)) {}

void WrittenBufferIndex::Push(WrittenBuffer buffer) {
    const auto sequence = evicted + entries.size();
    const auto begin = buffer.begin;
    const auto end = buffer.end;
    entries.push_back(std::move(buffer));
    live.push_back(0);
    if (begin < end) cover(begin, end, sequence);
    else degenerate[begin].push_back(sequence);
    while (entries.size() > capacity) evictOldest();
}

WrittenBufferIndex::PieceMap::iterator WrittenBufferIndex::place(PieceMap::iterator hint, std::uint64_t begin, Piece piece) {
    if (spare.empty()) return pieces.emplace_hint(hint, begin, piece);
    auto node = std::move(spare.back());
    spare.pop_back();
    node.key() = begin;
    node.mapped() = piece;
    return pieces.insert(hint, std::move(node));
}

WrittenBufferIndex::PieceMap::iterator WrittenBufferIndex::release(PieceMap::iterator it) {
    const auto next = std::next(it);
    spare.push_back(pieces.extract(it));
    return next;
}

void WrittenBufferIndex::cover(std::uint64_t begin, std::uint64_t end, std::uint64_t sequence) {
    auto it = pieces.lower_bound(begin);
    if (it != pieces.begin()) {
        const auto before = std::prev(it);
        const auto old = before->second;
        if (old.end > begin) {
            before->second.end = begin;
            if (old.end > end) {
                it = place(it, end, old);
                ++live[static_cast<std::size_t>(old.sequence - evicted)];
            }
        }
    }
    while (it != pieces.end() && it->first < end) {
        const auto old = it->second;
        it = release(it);
        if (old.end > end) it = place(it, end, old);
        else --live[static_cast<std::size_t>(old.sequence - evicted)];
    }
    place(it, begin, Piece{end, sequence});
    ++live[static_cast<std::size_t>(sequence - evicted)];
}

void WrittenBufferIndex::evictOldest() {
    const auto& oldest = entries.front();
    if (oldest.begin < oldest.end) {
        auto remaining = live.front();
        for (auto it = pieces.lower_bound(oldest.begin); remaining != 0;) {
            if (it->second.sequence == evicted) {
                it = release(it);
                --remaining;
            } else {
                ++it;
            }
        }
    } else {
        const auto found = degenerate.find(oldest.begin);
        found->second.pop_front();
        if (found->second.empty()) degenerate.erase(found);
    }
    entries.pop_front();
    live.pop_front();
    ++evicted;
}

std::optional<WrittenBuffer> WrittenBufferIndex::scan(std::uint64_t begin, std::uint64_t end) const {
    for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
        if (begin < it->end && it->begin < end) return *it;
    }
    return std::nullopt;
}

std::optional<WrittenBuffer> WrittenBufferIndex::Newest(std::uint64_t begin, std::uint64_t end) const {
    if (end <= begin) return scan(begin, end);
    std::optional<std::uint64_t> newest;
    const auto consider = [&](std::uint64_t sequence) {
        if (!newest || sequence > *newest) newest = sequence;
    };
    auto it = pieces.upper_bound(begin);
    if (it != pieces.begin()) {
        const auto& before = std::prev(it)->second;
        if (before.end > begin) consider(before.sequence);
    }
    for (; it != pieces.end() && it->first < end; ++it) consider(it->second.sequence);
    for (auto at = degenerate.upper_bound(begin); at != degenerate.end() && at->first < end; ++at) {
        for (auto sequence = at->second.rbegin(); sequence != at->second.rend() && (!newest || *sequence > *newest); ++sequence) {
            if (begin < entries[static_cast<std::size_t>(*sequence - evicted)].end) {
                newest = *sequence;
                break;
            }
        }
    }
    if (!newest) return std::nullopt;
    return entries[static_cast<std::size_t>(*newest - evicted)];
}

const std::deque<WrittenBuffer>& WrittenBufferIndex::Entries() const {
    return entries;
}

}
