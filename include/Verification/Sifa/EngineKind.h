//===-- Verification/Sifa/EngineKind.h ------------------------------------===//
//
// Explicit fixpoint engine selection for Sifa (no implicit fallback/mixing).
//
//===----------------------------------------------------------------------===//

#pragma once

namespace lotus {
namespace sifa {

enum class SifaEngineKind {
  Regex,
  Wto,
};

} // namespace sifa
} // namespace lotus
