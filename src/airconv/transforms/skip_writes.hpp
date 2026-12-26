#pragma once
#include "llvm/IR/PassManager.h"

namespace llvm::air {

/**
 * Lets SkipWritesPass keep only the writes of the runs that Direct3D has too. It does not run a pixel shader for what the
 * sample mask excludes, which Metal does not know. The arguments are those of the function:
 *
 * - None: it runs once per pixel, with one sample.
 * - The sample index: it runs for each covered sample, in Direct3D too.
 * - The sample index and the mask of the covered samples: Metal runs a function that writes memory for each covered sample,
 *   Direct3D once per pixel (D3D11.3 16.2). The run of the first one in the sample mask writes.
 */
void MarkWritingRun(Function &F, uint32_t SampleMask, ArrayRef<unsigned> Arguments);

/**
 * Marks a function whose stores Metal would lose if it was converted as the shader says. SkipWritesPass removes the mark
 * if each loop is known to end without the run's own writes.
 */
void MarkUnlessWaiting(Function &F);

/**
 * Whether a function still has that mark. A loop of it can wait for good for what its own store changes, which it does
 * not while the store is lost.
 */
bool MayWait(const Module &M);

/**
 * Skips what a fragment function writes to device memory after a discard. Direct3D changes nothing there then (D3D11.3
 * 16.13), but Metal keeps such writes. Also what a run writes that Direct3D does not have, if the function is marked.
 *
 * An atomic whose result the shader uses stays, with an operand that does not change the word.
 *
 * A loop that waits for memory the shader writes can wait for what its own write brings about, as one that waits for the
 * turn of a ticket it drew. Of these only a loop that repeats a compare-exchange until no other run comes between is
 * known to end without the run's own writes. In a shader with another one, also a spin lock, a run that is discarded or
 * whose sample the mask excludes leaves these loops, as its color is dropped. The color of the other samples can come from
 * the loop, so there each sample's run stays and writes, which is wrong. Metal does not run the samples of a pixel side by
 * side, so none can write for the others.
 *
 * Changes nothing if the way out of such a loop or the function's calls cannot be followed.
 *
 * Runs after DropTextureFencesPass, which looks for a fence next to its write.
 */
class SkipWritesPass : public PassInfoMixin<SkipWritesPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};

} // namespace llvm::air
