#include "hoist_derivatives.hpp"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/PostDominators.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"

namespace llvm::air {

/* As AIRBuilder::CreateDerivative makes one. */
static bool
IsDerivative(const CallInst &Call) {
  auto *Callee = Call.getCalledFunction();
  return Callee && (Callee->getName().startswith("air.dfdx.") || Callee->getName().startswith("air.dfdy."));
}

/* Whether the value comes from the operands alone and every lane may compute it. LLVM does not know that this holds for
   Metal's math functions, like air.fma. A derivative is convergent, as it reads other lanes. */
static bool
IsPure(const Instruction &I) {
  if (isa<PHINode>(I) || I.mayReadOrWriteMemory())
    return false;
  if (auto *Call = dyn_cast<CallInst>(&I)) {
    auto *Callee = Call->getCalledFunction();
    return Callee && Callee->isDeclaration() && Callee->getName().startswith("air.") && Call->doesNotAccessMemory() &&
           !Call->isConvergent();
  }
  return isSafeToSpeculativelyExecute(&I);
}

/* Whether V can be computed at the end of the entry block. The instructions to move there for it go to Moved, each
   behind its operands. Open holds those on the way: in unreachable code an instruction can reach itself. */
static bool
IsAvailable(
    Value *V, BasicBlock &Entry, SmallVectorImpl<Instruction *> &Moved, SmallPtrSetImpl<Instruction *> &Seen,
    SmallPtrSetImpl<Instruction *> &Open
) {
  auto *I = dyn_cast<Instruction>(V);
  if (!I || I->getParent() == &Entry || Seen.contains(I))
    return true;
  if (!IsPure(*I) || !Open.insert(I).second)
    return false;
  for (auto &Op : I->operands())
    if (!IsAvailable(Op.get(), Entry, Moved, Seen, Open))
      return false;
  Seen.insert(I);
  Moved.push_back(I);
  return true;
}

/* Moves the derivative to the end of the entry block, if its operand can be computed there. */
static bool
Hoist(CallInst &Call, BasicBlock &Entry) {
  SmallVector<Instruction *, 8> Moved;
  SmallPtrSet<Instruction *, 8> Seen, Open;
  if (!IsAvailable(Call.getArgOperand(0), Entry, Moved, Seen, Open))
    return false;
  for (auto *I : Moved)
    I->moveBefore(Entry.getTerminator());
  Call.moveBefore(Entry.getTerminator());
  return true;
}

PreservedAnalyses
HoistDerivativesPass::run(Function &F, FunctionAnalysisManager &AM) {
  /* A function of the module's own does not start with the whole quad, but where it is called. */
  if (F.isDeclaration() || F.hasLocalLinkage())
    return PreservedAnalyses::all();
  auto &Entry = F.getEntryBlock();
  SmallVector<CallInst *, 8> Calls;
  for (auto &I : instructions(F))
    if (auto *Call = dyn_cast<CallInst>(&I); Call && Call->getParent() != &Entry && IsDerivative(*Call))
      Calls.push_back(Call);
  if (Calls.empty())
    return PreservedAnalyses::all();
  auto &PostDominators = AM.getResult<PostDominatorTreeAnalysis>(F);
  auto &Loops = AM.getResult<LoopAnalysis>(F);
  bool Changed = false;
  for (auto *Call : Calls) {
    auto *BB = Call->getParent();
    const bool Together = PostDominators.dominates(BB, &Entry) && !Loops.getLoopFor(BB);
    if (!Together && Hoist(*Call, Entry))
      Changed = true;
  }
  if (!Changed)
    return PreservedAnalyses::all();
  PreservedAnalyses Preserved;
  Preserved.preserveSet<CFGAnalyses>();
  return Preserved;
}

} // namespace llvm::air
