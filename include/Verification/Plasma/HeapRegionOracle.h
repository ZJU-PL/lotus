#pragma once

#include "Verification/SymAbsAI/Core/Integration/HeapRegionOracle.h"

namespace lotus {
namespace plasma {
using ::symabs_ai::AccessResolutionKind;
using ::symabs_ai::CallModRefEffect;
using ::symabs_ai::ConstantScalarInit;
using ::symabs_ai::DynamicAllocSizeArgs;
using ::symabs_ai::HeapRegionOracle;
using ::symabs_ai::PointerObjectFacts;
using ::symabs_ai::RegionMeta;
using ::symabs_ai::ResolvedAccess;
using ::symabs_ai::ResolvedCallTargets;
} // namespace plasma
} // namespace lotus
