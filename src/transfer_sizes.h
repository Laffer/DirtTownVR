// transfer_sizes.h - how big the game's transfer buffers are, so that a remembered byte range is never read past the end of one. The
// game frees such buffers and SDL hands the same address out again for a buffer of another size.
#pragma once
#include <cstdint>
#include <unordered_map>

namespace transfer {

class Sizes {
public:
    void created(const void *buffer, std::uint32_t bytes) {
        if (buffer != nullptr) sizes_[buffer] = bytes;
    }
    void released(const void *buffer) { sizes_.erase(buffer); }
    // May bytes lo..hi of this buffer be read? Not of an unknown one.
    bool holds(const void *buffer, std::uint64_t lo, std::uint64_t hi) const {
        const auto it = sizes_.find(buffer);
        return it != sizes_.end() && lo < hi && hi <= it->second;
    }
    std::size_t count() const { return sizes_.size(); }

private:
    std::unordered_map<const void *, std::uint32_t> sizes_;
};

}  // namespace transfer
