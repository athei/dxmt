#pragma once
#include "llvm/IR/PassManager.h"

namespace llvm::air {

/* The later accesses of a thread to the texture for which a store has a fence after it. */
enum class StoreFence {
  BeforeAtomic,
  BeforeWrite, // a store or an atomic
};

/* Lets DropTextureFencesPass drop the fence, which directly follows the store. */
void MarkStoreFence(CallInst *Fence, StoreFence Kind);

/**
 * Drops the marked fences that no later access needs: one after a store stays only if a later access of its kind by the
 * same thread can name the same texel, or if the pass cannot tell. The converter has one after each store that such an
 * access can follow (find_store_fences), but most threads take texels of their own, as a downsampler does, and a fence
 * makes the thread wait for the store.
 *
 * The converter's other fences stay, and a marked one is not needed where one of those follows before the texture's
 * next store or atomic. The marks are removed.
 */
class DropTextureFencesPass : public PassInfoMixin<DropTextureFencesPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};
} // namespace llvm::air
