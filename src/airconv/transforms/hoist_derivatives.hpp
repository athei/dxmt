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
 *
 * A sample takes its LOD from such derivatives, and Direct3D defines it as well in any flow control if the address is an
 * input alone. Such a sample gets gradients from the entry block where a lane of the quad is missing. A whole quad keeps
 * the implicit LOD, as Metal has another one for gradients: up to a mip with a bilinear or anisotropic filter. An
 * address that the shader computes keeps it in all quads. A LOD query has no form with gradients and moves itself.
 */
class HoistDerivativesPass : public PassInfoMixin<HoistDerivativesPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};
} // namespace llvm::air
