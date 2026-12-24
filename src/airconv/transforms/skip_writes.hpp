#pragma once
#include "llvm/IR/PassManager.h"

namespace llvm::air {

/**
 * Lets SkipWritesPass keep the writes of the first covered sample's run alone. Metal runs a fragment function that writes
 * memory once per covered sample, Direct3D a pixel shader once per pixel (D3D11.3 16.2). The arguments are the function's
 * sample index and the mask of the covered samples.
 */
void MarkFirstSample(Function &F, unsigned Sample, unsigned Coverage);

/**
 * Skips what a fragment function writes to device memory after a discard. Direct3D changes nothing there then (D3D11.3
 * 16.13), but Metal keeps such writes. Also what a run of another sample than the first one writes, if the function is
 * marked.
 *
 * An atomic whose result the shader uses stays, with an operand that does not change the word.
 *
 * Changes nothing unless each loop of the function is known to end without the run's own writes. A loop that waits for
 * memory the shader writes can wait for what its own write brings about, as one that waits for the turn of a ticket it
 * drew. Of these only a loop that repeats a compare-exchange until no other run comes between is known to end. A shader
 * with another one, also a spin lock, writes in the run of each sample and after a discard, which is wrong.
 *
 * Runs after DropTextureFencesPass, which looks for a fence next to its write.
 */
class SkipWritesPass : public PassInfoMixin<SkipWritesPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};

} // namespace llvm::air
