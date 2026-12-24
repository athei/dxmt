#include "skip_writes.hpp"
#include "llvm/Analysis/CFG.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Module.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/PromoteMemToReg.h"

namespace llvm::air {

static StringRef
Callee(const Instruction &I) {
  auto *Call = dyn_cast<CallInst>(&I);
  return Call && Call->getCalledFunction() ? Call->getCalledFunction()->getName() : StringRef();
}

/* An atomic that returns what the word or texel held. */
static bool
IsAtomic(StringRef Name) {
  return (Name.startswith("air.atomic_") && !Name.startswith("air.atomic_store_")) ||
         (Name.startswith("air.atomic.global.") && !Name.startswith("air.atomic.global.load.") &&
          !Name.startswith("air.atomic.global.store."));
}

static bool
IsCompareExchange(StringRef Name) {
  return Name.startswith("air.atomic.global.cmpxchg.") || Name.startswith("air.atomic_compare_exchange_");
}

static bool
WritesDeviceMemory(const Instruction &I) {
  if (auto *Store = dyn_cast<StoreInst>(&I))
    return Store->getPointerAddressSpace() == 1;
  auto Name = Callee(I);
  return Name.startswith("air.write_") || Name.startswith("air.store.") || Name.startswith("air.atomic_store_") ||
         Name.startswith("air.atomic.global.store.") || IsAtomic(Name);
}

/* Where the call has its operand, or the new value of a compare-exchange. The compared value's place is before that. */
static unsigned
OperandAt(const CallInst &Atomic) {
  auto Name = Callee(Atomic);
  if (Name.startswith("air.atomic.global."))
    return IsCompareExchange(Name) ? 2 : 1;
  return Atomic.arg_size() - (IsCompareExchange(Name) ? 4 : 3);
}

/* The operand with which the atomic does not change the word, or null for an exchange, which has none. */
static Constant *
NeutralOperand(const CallInst &Atomic) {
  auto Name = Callee(Atomic);
  if (!Name.consume_front("air.atomic.global.") && !Name.consume_front("air.atomic_fetch_"))
    return nullptr;
  const unsigned Bits = Atomic.getType()->getScalarSizeInBits();
  const bool Signed = Name.contains(".s.");
  auto Splat = [&](const APInt &Value) { return Constant::getIntegerValue(Atomic.getType(), Value); };
  if (Name.startswith("add") || Name.startswith("sub") || Name.startswith("or") || Name.startswith("xor"))
    return Splat(APInt::getZero(Bits));
  if (Name.startswith("and"))
    return Splat(APInt::getAllOnes(Bits));
  if (Name.startswith("max"))
    return Splat(Signed ? APInt::getSignedMinValue(Bits) : APInt::getZero(Bits));
  if (Name.startswith("min"))
    return Splat(Signed ? APInt::getSignedMaxValue(Bits) : APInt::getAllOnes(Bits));
  return nullptr;
}

/* An atomic add of 0 in place of the exchange, before the instruction: it returns the same. */
static CallInst *
ReadInstead(CallInst *Exchange, Instruction *Before) {
  auto Name = Callee(*Exchange).str();
  for (auto [From, To] : {std::pair("global.xchg.", "global.add.u."), std::pair("_exchange_", "_fetch_add_")})
    if (auto At = Name.find(From); At != std::string::npos)
      Name.replace(At, strlen(From), To);
  auto *Read = cast<CallInst>(Exchange->clone());
  Read->setCalledFunction(Exchange->getModule()->getOrInsertFunction(
      Name, Exchange->getFunctionType(), Exchange->getCalledFunction()->getAttributes()
  ));
  Read->setArgOperand(OperandAt(*Exchange), Constant::getNullValue(Exchange->getType()));
  Read->insertBefore(Before);
  return Read;
}

static void
WriteOnlyIf(Instruction *Write, AllocaInst *Live) {
  IRBuilder<> Builder(Write);
  auto *IsLive = Builder.CreateLoad(Builder.getInt1Ty(), Live);
  auto *Atomic = IsAtomic(Callee(*Write)) ? cast<CallInst>(Write) : nullptr;
  if (Atomic && (!Atomic->use_empty() || IsCompareExchange(Callee(*Atomic)))) {
    const unsigned At = OperandAt(*Atomic);
    auto *Operand = Atomic->getArgOperand(At);
    Value *Neutral = NeutralOperand(*Atomic);
    if (IsCompareExchange(Callee(*Atomic)))
      Neutral = Builder.CreateLoad(Operand->getType(), Atomic->getArgOperand(At - 1));
    if (Neutral) {
      Atomic->setArgOperand(At, Builder.CreateSelect(IsLive, Operand, Neutral));
      return;
    }
    Instruction *Then, *Else;
    SplitBlockAndInsertIfThenElse(IsLive, Atomic, &Then, &Else);
    auto *Result = PHINode::Create(Atomic->getType(), 2, "", Atomic);
    Atomic->replaceAllUsesWith(Result);
    Atomic->moveBefore(Then);
    Result->addIncoming(Atomic, Then->getParent());
    Result->addIncoming(ReadInstead(Atomic, Else), Else->getParent());
    return;
  }
  Write->moveBefore(SplitBlockAndInsertIfThen(IsLive, Write, false));
}

PreservedAnalyses
SkipWritesPass::run(Function &F, FunctionAnalysisManager &) {
  SmallVector<Instruction *, 4> Discards;
  for (auto &I : instructions(F))
    if (Callee(I) == "air.discard_fragment")
      Discards.push_back(&I);
  SmallVector<Instruction *, 16> Writes;
  for (auto &I : instructions(F))
    if (WritesDeviceMemory(I) && any_of(Discards, [&](auto *Discard) { return isPotentiallyReachable(Discard, &I); }))
      Writes.push_back(&I);
  if (Writes.empty())
    return PreservedAnalyses::all();

  IRBuilder<> Entry(&F.getEntryBlock(), F.getEntryBlock().getFirstInsertionPt());
  auto *Live = Entry.CreateAlloca(Entry.getInt1Ty());
  Entry.CreateStore(Entry.getTrue(), Live);
  for (auto *Discard : Discards)
    new StoreInst(ConstantInt::getFalse(F.getContext()), Live, Discard);
  for (auto *Write : Writes)
    WriteOnlyIf(Write, Live);
  DominatorTree Tree(F);
  PromoteMemToReg(Live, Tree);
  return PreservedAnalyses::none();
}

} // namespace llvm::air
