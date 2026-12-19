//===-- Verification/Plasma/Domain/Numeric/BitVector/BitVectorDomains.h -------------===//
//
// Umbrella header for the bit-vector numerical domain family from
// "An Abstract Domain for Bit-Vector Inequalities" (TR-1789) and
// "Sound Bit-Precise Numerical Domains" (VMCAI 2017).
//
// Prefer including the specific domain header you use; include this umbrella
// when registering or testing several of the domains together.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorEqualityDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorInequalityDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorIntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorMemoryDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorMemoryEqualityDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorMemoryInequalityDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorReinterpretation.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorSmithNormalForm.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorSoundDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorSoundFiniteDisjunctiveDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/FiniteDisjunctiveDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/ViewProductDomain.h"
