#pragma once
#include <algorithm>
#include <gyldan/base/byte_quantity.h>

namespace gyldan::shared::stream {
inline constexpr auto default_transaction_memory = base::ByteCount::mebibytes(64);

struct ScratchLimits {
    base::ByteCount quota;
    base::ByteCount window;
    // Scratch bytes, including copy-on-write index pages, not user payload.
    base::ByteCount memory = default_transaction_memory;

    base::ByteCount resident() const noexcept {
        return std::min(memory, quota);
    }
};

} // namespace gyldan::shared::stream
