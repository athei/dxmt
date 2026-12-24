#pragma once
#include "llvm/IR/PassManager.h"

namespace llvm {
class DataLayout;
class Loop;
}

namespace llvm::air {

/**
 * Whether what the read returns can decide a branch in the loop, so the loop can wait for it. It can also get there
 * through memory of the thread, which is not followed.
 */
bool DecidesBranch(Instruction *Read, const Loop &L);

/* Whether the two addresses or texture handles can be of one resource: not if they are from different descriptors. */
bool MayShareMemory(Value *A, Value *B, const DataLayout &DL);

/* The fragment function's sample index, or null. */
Argument *SampleIndex(const Function &F);

/* The other accesses of a thread to the texture for which a store or a read has a fence. */
enum class StoreFence {
  BeforeAtomic, // of a read only: an atomic or an atomic store
  BeforeWrite, // a store or an atomic
  AfterAtomic, // an atomic or an atomic store. The fence is one over device memory
};

/**
 * Lets DropTextureFencesPass drop the fence, which directly follows the store or read, or is directly before it if
 * AfterAtomic. Of a read it is then before the texture fence that each read of a UAV has.
 */
void MarkStoreFence(CallInst *Fence, StoreFence Kind);

/**
 * Drops the marked fences that no other access needs: one stays only if a later access of its kind by the same thread, or
 * an earlier one if the fence is before the store, can name the same texel, or if the pass cannot tell. A later store of
 * the same value through the same view needs none, nor does a read whose result the later access uses. The converter
 * has one after each store or read that such an access can follow (find_store_fences, find_atomic_stores), but most
 * threads take texels of their own, as a downsampler does, and a fence makes the thread wait for the store.
 *
 * The converter's other fences stay, and a marked one is not needed where one of those follows before the texture's
 * next store or atomic. The marks are removed.
 */
class DropTextureFencesPass : public PassInfoMixin<DropTextureFencesPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};

/**
 * Keeps a read of a UAV where it is. In a fragment function that runs once per sample Metal does what is the same for all
 * samples once, at the start:
 * - the read of a texel, and with it the texture fence that keeps it in place at one sample. It depends on the sample
 *   here, as far as Metal knows, if it is in a loop that can wait for its value, or follows a write that it can show.
 * - the load of a buffer's word in a loop that can wait for it, also where the loop does an atomic on the buffer. It is an
 *   atomic load there.
 */
class KeepReadsInLoopsPass : public PassInfoMixin<KeepReadsInLoopsPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};
} // namespace llvm::air
