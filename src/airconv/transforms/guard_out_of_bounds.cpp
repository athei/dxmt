#include "guard_out_of_bounds.hpp"
#include "llvm/ADT/SetVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"

namespace llvm::air {

/** The select of a bounds check, which InstCombine can have turned to `select(outside, null, pointer)`. */
static SelectInst *
Bounded(Value *Pointer) {
  auto Check = dyn_cast<SelectInst>(Pointer);
  return Check && (isa<ConstantPointerNull>(Check->getFalseValue()) || isa<ConstantPointerNull>(Check->getTrueValue()))
             ? Check
             : nullptr;
}

/** The bounds check of the pointer an instruction writes through. */
static SelectInst *
CheckOfWrite(Instruction &I) {
  if (auto Store = dyn_cast<StoreInst>(&I))
    return Bounded(Store->getPointerOperand());
  if (auto RMW = dyn_cast<AtomicRMWInst>(&I))
    return Bounded(RMW->getPointerOperand());
  if (auto Exchange = dyn_cast<AtomicCmpXchgInst>(&I))
    return Bounded(Exchange->getPointerOperand());
  auto Call = dyn_cast<CallInst>(&I);
  if (!Call || Call->onlyReadsMemory())
    return nullptr;
  for (auto &Argument : Call->args()) {
    if (auto Check = Bounded(Argument))
      return Check;
  }
  return nullptr;
}

static void
Guard(Instruction *Write, SelectInst *Check) {
  auto Head = Write->getParent();
  bool Inverted = isa<ConstantPointerNull>(Check->getTrueValue());
  auto Inside = Inverted ? BinaryOperator::CreateNot(Check->getCondition(), "", Write) : Check->getCondition();
  auto Then = SplitBlockAndInsertIfThen(Inside, Write, false);
  auto Tail = Write->getParent();
  Write->moveBefore(Then);
  Write->replaceUsesOfWith(Check, Inverted ? Check->getFalseValue() : Check->getTrueValue());
  if (Write->getType()->isVoidTy())
    return;
  auto Result = PHINode::Create(Write->getType(), 2, "", &Tail->front());
  Write->replaceAllUsesWith(Result);
  Result->addIncoming(Write, Then->getParent());
  Result->addIncoming(Constant::getNullValue(Write->getType()), Head);
}

PreservedAnalyses
GuardOutOfBoundsPass::run(Function &F, FunctionAnalysisManager &AM) {
  SmallVector<std::pair<Instruction *, SelectInst *>> Writes;
  SmallSetVector<SelectInst *, 8> Checks;
  for (auto &I : instructions(F)) {
    if (auto Check = CheckOfWrite(I)) {
      Writes.push_back({&I, Check});
      Checks.insert(Check);
    }
  }
  for (auto [Write, Check] : Writes)
    Guard(Write, Check);
  for (auto Check : Checks) {
    if (Check->use_empty())
      Check->eraseFromParent();
  }
  return Writes.empty() ? PreservedAnalyses::all() : PreservedAnalyses::none();
}

} // namespace llvm::air
