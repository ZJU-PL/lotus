/*
 *
 * Author: rainoftime
 */
#include "Dataflow/NPA/Domains/GenKillDomain.h"
#include "Dataflow/NPA/Solver/NPASolver.h"

namespace npa {

// Share the Newton solver across all clients of this transformer.
template struct NPASolver<GenKillTransformer>;

} // namespace npa
