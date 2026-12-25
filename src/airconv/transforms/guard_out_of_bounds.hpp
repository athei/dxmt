#pragma once
#include "llvm/IR/PassManager.h"

namespace llvm::air {

/**
 * Drops writes past the end of a buffer view.
 *
 * The converters give an access outside its view the pointer `select(inside, pointer, null)`. D3D writes nothing there
 * (D3D11.3 22.17), but Metal keeps what a store or an atomic writes through a null pointer, and later loads through one
 * return it until the command buffer ends. Each write through such a pointer runs under `if (inside)`, and an atomic
 * returns 0 outside. Loads stay as they are: with nothing written they return 0.
 */
class GuardOutOfBoundsPass : public PassInfoMixin<GuardOutOfBoundsPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};
} // namespace llvm::air
