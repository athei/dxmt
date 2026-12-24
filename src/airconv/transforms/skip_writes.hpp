#pragma once
#include "llvm/IR/PassManager.h"

namespace llvm::air {

/**
 * Skips what a fragment function writes to device memory after a discard. Direct3D changes nothing there then (D3D11.3
 * 16.13), but Metal keeps such writes.
 *
 * An atomic whose result the shader uses stays, with an operand that does not change the word. What it returns is
 * undefined in Direct3D, but a loop that waits for the word, as for a lock, has to end.
 *
 * Runs after DropTextureFencesPass, which looks for a fence next to its write.
 */
class SkipWritesPass : public PassInfoMixin<SkipWritesPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};

} // namespace llvm::air
