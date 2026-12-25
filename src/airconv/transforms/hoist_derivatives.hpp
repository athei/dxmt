#pragma once
#include "llvm/IR/PassManager.h"

namespace llvm::air {

/**
 * Takes the derivatives of a pixel shader's inputs where the whole quad runs:
 *
 *   if (leaves)
 *     return 0;
 *   return ddx(input);
 *
 * Direct3D defines the derivatives of inputs in any flow control (D3D11.3 16.8.2) and leaves those of values that the
 * shader computes open. Metal's derivative reads the other lanes of the quad, and one that has returned gives it no
 * value. The pass takes both kinds, as an input can also reach the derivative through instructions of the converter. It
 * moves the derivative and what computes its operand to the end of the entry block, and leaves one where it is
 * if its operand reads memory outside the entry block, or if it is in a block that every path runs once.
 */
class HoistDerivativesPass : public PassInfoMixin<HoistDerivativesPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};
} // namespace llvm::air
