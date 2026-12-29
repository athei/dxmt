#include "release_in_loop.hpp"
#include "drop_texture_fences.hpp"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/PostDominators.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/PromoteMemToReg.h"

namespace llvm::air {

static constexpr unsigned Device = 1, Threadgroup = 3;

static StringRef
Callee(const Instruction &I) {
  auto *Call = dyn_cast<CallInst>(&I);
  return Call && Call->getCalledFunction() ? Call->getCalledFunction()->getName() : StringRef();
}

static bool
IsAtomic(StringRef Name) {
  return Name.startswith("air.atomic_") ||
         (Name.startswith("air.atomic.global.") && !Name.startswith("air.atomic.global.load.")) ||
         Name.startswith("air.atomic.local.");
}

/* The address or the texture's handle that the instruction writes to, or null if it writes nothing that other threads
 * see. A compare-exchange of groupshared memory is an instruction. */
static Value *
Written(Instruction &I) {
  if (auto *Store = dyn_cast<StoreInst>(&I))
    return Store->getPointerAddressSpace() == Device || Store->getPointerAddressSpace() == Threadgroup
               ? Store->getPointerOperand()
               : nullptr;
  if (auto *Exchange = dyn_cast<AtomicCmpXchgInst>(&I))
    return Exchange->getPointerOperand();
  auto Name = Callee(I);
  if (Name.startswith("air.store.device_coherent"))
    return I.getOperand(1);
  return IsAtomic(Name) || Name.startswith("air.write_texture") ? I.getOperand(0) : nullptr;
}

/* The same of an atomic that can be an attempt to take a lock, made again in each turn until it succeeds, or of a load
 * that can wait for the thread's turn to have it. */
static Value *
Attempted(Instruction &I) {
  if (isa<AtomicCmpXchgInst>(I))
    return Written(I);
  if (auto *Load = dyn_cast<LoadInst>(&I))
    return Load->getPointerAddressSpace() == Threadgroup ? Load->getPointerOperand() : nullptr;
  auto Name = Callee(I);
  if (Name.startswith("air.atomic.global.load.") || Name.startswith("air.load.device_coherent") ||
      (Name.startswith("air.read_texture") && Name.contains(".device_coherent")))
    return I.getOperand(0);
  if (!IsAtomic(Name) || I.getType()->isVoidTy() ||
      any_of(ArrayRef{".add.", ".sub.", "_fetch_add_", "_fetch_sub_"}, [&](auto *Kind) { return Name.contains(Kind); }))
    return nullptr;
  return I.getOperand(0);
}

/* Whether what the attempt returned decides the branch at the end of the loop's block. */
static bool
Decides(Instruction *Attempt, const Instruction *Branch, const Loop &L) {
  SmallPtrSet<Instruction *, 16> Seen{Attempt};
  SmallVector<Instruction *, 16> Next{Attempt};
  /* The compare-exchange of a texture leaves what it found in a variable of the thread. */
  for (auto &Operand : Attempt->operands())
    if (auto *Variable = dyn_cast<AllocaInst>(getUnderlyingObject(Operand)))
      Next.push_back(Variable);
  while (!Next.empty())
    for (auto *User : Next.pop_back_val()->users()) {
      auto *I = cast<Instruction>(User);
      if (I == Branch)
        return true;
      auto *Load = dyn_cast<LoadInst>(I);
      const bool Follows =
          !I->mayReadOrWriteMemory() || (Load && isa<AllocaInst>(getUnderlyingObject(Load->getPointerOperand())));
      if (L.contains(I) && Follows && Seen.insert(I).second)
        Next.push_back(I);
    }
  return false;
}

/* Whether the call does something with the other threads of the SIMD-group or quad, which can still be in the loop. */
static bool
NeedsOthers(const Instruction &I) {
  auto *Call = dyn_cast<CallInst>(&I);
  if (!Call || isa<IntrinsicInst>(Call))
    return false;
  auto *Called = Call->getCalledFunction();
  if (!Called || Call->isConvergent())
    return true;
  return Called->isDeclaration() ? Called->getName().startswith("air.discard")
                                 : any_of(instructions(*Called), NeedsOthers);
}

/**
 * The instruction before which each thread that leaves the loop through Exit has written to the lock's memory for the
 * last time, or null if there is none. It can be in a block that others come to as well.
 */
static Instruction *
AfterRelease(BasicBlock *Exit, Value *Lock, DominatorTree &DT, PostDominatorTree &PDT) {
  auto &DL = Exit->getModule()->getDataLayout();
  SmallVector<Instruction *, 4> Releases;
  auto *End = Exit;
  for (auto &Block : *Exit->getParent())
    for (auto &I : Block)
      if (auto *Memory = Written(I); Memory && DT.dominates(Exit, &Block) && MayShareMemory(Memory, Lock, DL)) {
        Releases.push_back(&I);
        End = End ? PDT.findNearestCommonDominator(End, &Block) : nullptr;
      }
  if (Releases.empty() || !End)
    return nullptr;
  auto *After = &*End->getFirstInsertionPt();
  for (auto *Release : Releases)
    if (Release->getParent() == End)
      After = Release->getNextNode();

  SmallPtrSet<BasicBlock *, 8> Seen{Exit};
  SmallVector<BasicBlock *, 8> Next{Exit};
  while (!Next.empty()) {
    auto *Block = Next.pop_back_val();
    const bool Last = Block == End;
    if (Last && !DT.dominates(Exit, End))
      continue;
    if (any_of(make_range(Block->begin(), Last ? After->getIterator() : Block->end()), NeedsOthers))
      return nullptr;
    if (!Last)
      for (auto *To : successors(Block))
        if (Seen.insert(To).second)
          Next.push_back(To);
  }
  return After;
}

/**
 * Lets the thread go on in the loop from before the instruction, as if Branch had not taken it out. No thread does: an
 * active one is in the mask, and a helper is told apart. One that has discarded its pixel can be neither, but has Live
 * unset. Live is null if the function discards nothing.
 */
static void
StayInLoop(
    BranchInst *Branch, BasicBlock *Exit, Instruction *After, AllocaInst *Live, DominatorTree &DT, LoopInfo &LI
) {
  auto *Last = After->getParent(), *Stay = Branch->getSuccessor(Branch->getSuccessor(0) == Exit);
  if (!DT.dominates(Exit, Last)) {
    SmallVector<BasicBlock *, 4> Before;
    for (auto *Block : predecessors(Last))
      if (DT.dominates(Exit, Block))
        Before.push_back(Block);
    Last = SplitBlockPredecessors(Last, Before, ".released", &DT, &LI);
    After = Last->getTerminator();
  }
  auto *Rest = SplitBlock(Last, After, &DT, &LI);
  auto &Module = *Last->getModule();
  auto &Context = Module.getContext();
  IRBuilder<> Builder(Last->getTerminator());
  auto Attributes = AttributeList()
                        .addFnAttribute(Context, Attribute::Convergent)
                        .addFnAttribute(Context, Attribute::NoUnwind)
                        .addFnAttribute(Context, Attribute::WillReturn);
  auto Ask = [&](StringRef Name, Type *Returned) {
    auto *Call = Builder.CreateCall(Module.getOrInsertFunction(Name, FunctionType::get(Returned, false), Attributes));
    Call->setAttributes(Attributes);
    return Call;
  };
  auto *Leaves =
      Builder.CreateICmpNE(Ask("air.simd_active_threads_mask.i64", Builder.getInt64Ty()), Builder.getInt64(0));
  if (Module.getNamedMetadata("air.fragment"))
    Leaves = Builder.CreateOr(Leaves, Ask("air.simd_is_helper_thread", Builder.getInt1Ty()));
  if (Live)
    Leaves = Builder.CreateOr(Leaves, Builder.CreateNot(Builder.CreateLoad(Builder.getInt1Ty(), Live)));
  for (auto &Phi : Stay->phis())
    Phi.addIncoming(Phi.getIncomingValueForBlock(Branch->getParent()), Last);
  Builder.CreateCondBr(Leaves, Rest, Stay);
  Last->getTerminator()->eraseFromParent();
}

/* Does so for one branch out of the loop, if it has one that needs it. */
static bool
KeepRelease(Function &F, const Loop &L, AllocaInst *Live, FunctionAnalysisManager &AM) {
  SmallVector<Instruction *, 4> Attempts;
  for (auto *Block : L.blocks())
    for (auto &I : *Block)
      if (Attempted(I))
        Attempts.push_back(&I);
  SmallVector<Loop::Edge, 4> Edges;
  L.getExitEdges(Edges);
  for (auto [From, Exit] : Edges) {
    auto *Branch = dyn_cast<BranchInst>(From->getTerminator());
    /* A block that others come to is not the thread's own way out. */
    if (!Branch || !Exit->getSinglePredecessor() || !L.contains(Branch->getSuccessor(Branch->getSuccessor(0) == Exit)))
      continue;
    for (auto *Attempt : Attempts) {
      if (!Decides(Attempt, Branch, L))
        continue;
      auto &LI = AM.getResult<LoopAnalysis>(F);
      auto &DT = AM.getResult<DominatorTreeAnalysis>(F);
      auto *After = AfterRelease(Exit, Attempted(*Attempt), DT, AM.getResult<PostDominatorTreeAnalysis>(F));
      if (!After || LI.getLoopFor(After->getParent()) != LI.getLoopFor(Exit))
        continue;
      StayInLoop(Branch, Exit, After, Live, DT, LI);
      return true;
    }
  }
  return false;
}

PreservedAnalyses
ReleaseInLoopPass::run(Function &F, FunctionAnalysisManager &AM) {
  if (F.size() == 1 || !(F.getParent()->getNamedMetadata("air.kernel") || F.getParent()->getNamedMetadata("air.fragment")))
    return PreservedAnalyses::all();
  if (AM.getResult<LoopAnalysis>(F).empty())
    return PreservedAnalyses::all();
  SmallVector<Instruction *, 2> Discards;
  for (auto &I : instructions(F))
    if (Callee(I) == "air.discard_fragment")
      Discards.push_back(&I);
  AllocaInst *Live = nullptr;
  if (!Discards.empty()) {
    IRBuilder<> Entry(&F.getEntryBlock(), F.getEntryBlock().getFirstInsertionPt());
    Live = Entry.CreateAlloca(Entry.getInt1Ty());
    Entry.CreateStore(Entry.getTrue(), Live);
  }
  for (auto *Discard : Discards)
    new StoreInst(ConstantInt::getFalse(F.getContext()), Live, Discard);

  bool Changed = Live;
  auto Keep = [&] {
    auto &LI = AM.getResult<LoopAnalysis>(F);
    return any_of(LI.getLoopsInPreorder(), [&](Loop *L) { return KeepRelease(F, *L, Live, AM); });
  };
  while (Keep()) {
    Changed = true;
    AM.invalidate(F, PreservedAnalyses::none());
  }
  if (Live) {
    DominatorTree Tree(F);
    PromoteMemToReg(Live, Tree);
  }
  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}

} // namespace llvm::air
