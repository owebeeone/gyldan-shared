#pragma once
#include <gyldan/base/uuid.h>

namespace gyldan::shared::detail {
inline void notify_commit(const base::Uuid &) noexcept {}
} // namespace gyldan::shared::detail
