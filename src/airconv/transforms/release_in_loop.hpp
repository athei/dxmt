#pragma once
#include "llvm/IR/PassManager.h"

namespace llvm::air {

/**
 * Keeps the release of a lock in the loop that takes it:
 *
 *   for (;;) {
 *     InterlockedCompareExchange(lock[i], 0, 1, old);
 *     if (old == 0) {
 *       ...
 *       lock[i] = 0;
 *       break;
 *     }
 *   }
 *
 * Metal runs a block that only leads out of a loop once every thread of the SIMD-group has left the loop. The threads
 * that wait for the lock never do, as the one that has it does not get to the release. The pass gives the block a way
 * back into the loop behind the release, which no thread takes.
 *
 * It does so where the result of an atomic, a coherent load or a load of groupshared memory in the loop decides the
 * branch out of it, and a block behind that branch writes to the same buffer, texture or groupshared variable. An add or
 * subtract is no such atomic: a shader takes a slot of a list with one, and counts it back where the list is full.
 * Compute and fragment functions only: a lock in a vertex, hull, domain or geometry shader is left as it is.
 */
class ReleaseInLoopPass : public PassInfoMixin<ReleaseInLoopPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};
} // namespace llvm::air
