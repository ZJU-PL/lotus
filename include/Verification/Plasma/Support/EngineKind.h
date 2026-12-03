//===-- Verification/Plasma/Support/EngineKind.h ------------------------------------===//
//
// Explicit fixpoint engine selection for Plasma (no implicit fallback/mixing).
//
//===----------------------------------------------------------------------===//

#pragma once

namespace lotus {
namespace plasma {

enum class PlasmaEngineKind {
  Regex,
  Wto,
};

} // namespace plasma
} // namespace lotus
