// Background sealing failures are independent of the acknowledged commit.
#pragma once
#include <exception>
#include <gyldan/shared/types.h>

namespace gyldan::shared {
enum class SealingStage { body_or_seal, file_protection };

struct SealingFailure {
    UnitId unit;
    SealingStage stage;
    std::exception_ptr cause;
};
} // namespace gyldan::shared
