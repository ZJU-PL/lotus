//===-- Verification/Plasma/Domain/Numeric/BitVector/BitVectorWrap.h ----------------===//
//
// Wrap type and signedness used by bit-vector WRAP operations.
//
//===----------------------------------------------------------------------===//

#pragma once

namespace lotus {
namespace plasma {

/// Signedness and width used by WRAP.  LLVM integer values are signed in the
/// native Plasma carrier, but an unsigned range can be requested explicitly
/// for unsigned casts and comparisons.
struct BitVectorWrapType {
  unsigned bitWidth = 0;
  bool isUnsigned = false;

  static BitVectorWrapType signedType(unsigned width) { return {width, false}; }
  static BitVectorWrapType unsignedType(unsigned width) {
    return {width, true};
  }
};
using WrapType = BitVectorWrapType;

} // namespace plasma
} // namespace lotus
