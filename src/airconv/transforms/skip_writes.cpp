#include "skip_writes.hpp"
#include "drop_texture_fences.hpp"
#include "../nt/air_builder.hpp"
#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/ADT/Sequence.h"
#include "llvm/Analysis/CFG.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/PostDominators.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/PromoteMemToReg.h"

namespace llvm::air {

using namespace PatternMatch;

static constexpr const char *WritingRunMetadata = "dxmt.writing_run";
static constexpr const char *UnlessWaitingMetadata = "dxmt.unless_waiting";

void
MarkWritingRun(Function &F, uint32_t SampleMask, ArrayRef<unsigned> Arguments) {
  SmallVector<Metadata *, 3> Operands;
  auto Add = [&](uint32_t Value) {
    Operands.push_back(ConstantAsMetadata::get(ConstantInt::get(Type::getInt32Ty(F.getContext()), Value)));
  };
  Add(SampleMask);
  for (unsigned Argument : Arguments)
    Add(Argument);
  F.setMetadata(WritingRunMetadata, MDNode::get(F.getContext(), Operands));
}

void
MarkUnlessWaiting(Function &F) {
  F.setMetadata(UnlessWaitingMetadata, MDNode::get(F.getContext(), None));
}

bool
MayWait(const Module &M) {
  return any_of(M, [](const Function &F) { return F.getMetadata(UnlessWaitingMetadata); });
}

static uint32_t
Marked(const MDNode &Mark, unsigned At) {
  return mdconst::extract<ConstantInt>(Mark.getOperand(At))->getZExtValue();
}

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

/* The addresses and texture handles through which the instruction can read what the shader writes. */
static SmallVector<Value *, 2>
ReadFrom(Instruction &I) {
  SmallVector<Value *, 2> Found;
  if (!I.mayReadFromMemory())
    return Found;
  auto Name = Callee(I);
  if (Name.startswith("air.read_texture") && !Name.contains(".device_coherent")) {
    auto *Access = dyn_cast<ConstantInt>(I.getOperand(cast<CallInst>(I).arg_size() - 1));
    if (Access && !Access->equalsInt(Texture::acesss_readwrite))
      return Found;
  }
  for (Value *Operand : I.operands())
    if (Operand->getType()->isPointerTy() && Operand->getType()->getPointerAddressSpace() == 1)
      Found.push_back(Operand);
  return Found;
}

/* The address, or the texture's handle and coordinates, that the instruction reads or writes. */
static SmallVector<Value *, 3>
Word(Instruction &I) {
  if (auto *Store = dyn_cast<StoreInst>(&I))
    return {Store->getPointerOperand()};
  auto Name = Callee(I);
  if (Name.startswith("air.store."))
    return {I.getOperand(1)};
  SmallVector<Value *, 3> Found{I.getOperand(0)};
  if (Name.contains("_texture_")) {
    const unsigned First = Name.startswith("air.atomic_store_") ? 2 : 1;
    for (unsigned At = First; At <= First + Name.contains("_array") && At < I.getNumOperands(); At++)
      Found.push_back(I.getOperand(At));
  }
  return Found;
}

/* An element of a vector and its place, or a scalar and 0. */
using Element = std::pair<Value *, unsigned>;

/* What the element was made of, through the instructions that put vectors together and take them apart. */
static Element
Origin(Element Of) {
  while (true) {
    auto *Extract = dyn_cast<ExtractElementInst>(Of.first);
    auto *Insert = dyn_cast<InsertElementInst>(Of.first);
    auto *Shuffle = dyn_cast<ShuffleVectorInst>(Of.first);
    auto *Whole = dyn_cast<Constant>(Of.first);
    auto *Index = Extract  ? dyn_cast<ConstantInt>(Extract->getIndexOperand())
                  : Insert ? dyn_cast<ConstantInt>(Insert->getOperand(2))
                           : nullptr;
    if (Index && Extract) {
      Of = {Extract->getVectorOperand(), Index->getZExtValue()};
    } else if (Index) {
      Of = Index->equalsInt(Of.second) ? Element(Insert->getOperand(1), 0) : Element(Insert->getOperand(0), Of.second);
    } else if (Shuffle && Shuffle->getMaskValue(Of.second) >= 0) {
      const unsigned At = Shuffle->getMaskValue(Of.second);
      const unsigned Width = cast<FixedVectorType>(Shuffle->getOperand(0)->getType())->getNumElements();
      Of = {Shuffle->getOperand(At >= Width), At % Width};
    } else {
      auto *Part = Whole && Whole->getType()->isVectorTy() ? Whole->getAggregateElement(Of.second) : nullptr;
      return Part ? Element(Part, 0) : Of;
    }
  }
}

namespace {
/**
 * Tells whether two values are the same: one instruction that is a leaf, or the same computation from leaves,
 * constants, constant memory and arguments. Steps bounds the search.
 */
class Comparer {
public:
  using IsLeaf = function_ref<bool(const Instruction &)>;

  Comparer(const Argument *Sample, IsLeaf Leaf) : Sample(Sample), Leaf(Leaf) {}

  bool
  Same(Value *A, Value *B) {
    auto *Vector = dyn_cast<FixedVectorType>(A->getType());
    return A->getType() == B->getType() && all_of(seq(0u, Vector ? Vector->getNumElements() : 1), [&](unsigned At) {
             return SameElement({A, At}, {B, At});
           });
  }

  bool
  SameWord(Instruction &A, Instruction &B) {
    auto InA = Word(A), InB = Word(B);
    return InA.size() == InB.size() &&
           all_of(zip(InA, InB), [&](auto Part) { return Same(std::get<0>(Part), std::get<1>(Part)); });
  }

private:
  const Argument *Sample;
  IsLeaf Leaf;
  unsigned Steps = 0;

  /* KeepReadsInLoopsPass adds a 0 to the coordinate of a read. */
  Element
  Made(Element Of) {
    Value *Position;
    Of = Origin(Of);
    return match(Of.first, m_c_Add(m_Value(Position), m_LShr(m_Specific(Sample), m_SpecificInt(8))))
               ? Origin({Position, 0})
               : Of;
  }

  bool
  SameElement(Element A, Element B) {
    A = Made(A);
    B = Made(B);
    auto *DefA = dyn_cast<Instruction>(A.first), *DefB = dyn_cast<Instruction>(B.first);
    if (!DefA || !DefB || (DefA == DefB && Leaf(*DefA)))
      return A == B;
    auto *Load = dyn_cast<LoadInst>(DefA);
    if (++Steps > 1000 || A.second != B.second || !DefA->isSameOperationAs(DefB) || isa<PHINode>(DefA) ||
        (Load ? Load->getPointerAddressSpace() != 2 : DefA->mayReadOrWriteMemory()))
      return false;
    const bool ByElement = DefA->getType()->isVectorTy() && isa<BinaryOperator>(DefA);
    return all_of(zip(DefA->operands(), DefB->operands()), [&](auto Operands) {
      Value *OfA = std::get<0>(Operands), *OfB = std::get<1>(Operands);
      return ByElement ? SameElement({OfA, A.second}, {OfB, B.second}) : Same(OfA, OfB);
    });
  }
};

/* A read or write, together with the converter's bounds check around it if there is one. */
struct Access {
  Instruction *At;
  Value *Result;          // behind the check, which makes it 0 if it fails
  BasicBlock *From;       // where the check is, or the access
  Value *Check = nullptr; // the condition

  explicit Access(Instruction &I) : At(&I), Result(&I), From(I.getParent()) {
    auto *Before = From->getSinglePredecessor();
    auto *Branch = Before ? dyn_cast<BranchInst>(Before->getTerminator()) : nullptr;
    if (!Branch || !Branch->isConditional() || Branch->getSuccessor(0) != From ||
        From->getSingleSuccessor() != Branch->getSuccessor(1))
      return;
    for (auto *User : I.users())
      if (auto *Phi = dyn_cast<PHINode>(User); Phi && Phi->getParent() == Branch->getSuccessor(1) &&
                                               Phi->getNumIncomingValues() == 2 &&
                                               match(Phi->getIncomingValueForBlock(Before), m_Zero()))
        Result = Phi;
    if (Result == &I && !I.use_empty())
      return;
    From = Before;
    Check = Branch->getCondition();
  }

  /* Whether both have the same check, or none. */
  bool
  CheckedAs(const Access &Other, Comparer Compare) const {
    return Check && Other.Check ? Compare.Same(Check, Other.Check) : Check == Other.Check;
  }
};
} // namespace

/* The variable in which a compare-exchange has the compared value, and afterwards what it returned. */
static Value *
Variable(const Instruction &Exchange) {
  return getUnderlyingObject(Exchange.getOperand(OperandAt(cast<CallInst>(Exchange)) - 1));
}

/* What the condition is if the comparison has the outcome, or none if that does not decide it. */
static Optional<bool>
Implied(Value *Condition, const Value *Comparison, bool Outcome) {
  if (Condition == Comparison)
    return Outcome;
  Value *A, *B;
  if (match(Condition, m_Not(m_Value(A)))) {
    auto Inner = Implied(A, Comparison, Outcome);
    return Inner ? Optional<bool>(!*Inner) : None;
  }
  const bool Or = match(Condition, m_LogicalOr(m_Value(A), m_Value(B)));
  if (!Or && !match(Condition, m_LogicalAnd(m_Value(A), m_Value(B))))
    return None;
  for (auto *Part : {A, B})
    if (auto Inner = Implied(Part, Comparison, Outcome); Inner && *Inner == Or)
      return Or;
  return None;
}

namespace {
/**
 * Tells whether the loops of a fragment function end also in a run whose writes are skipped. Such a run sees what other
 * runs write, but nothing of its own. A loop with a branch that depends on memory the shader writes, also by what was
 * read before the loop, is not known to end. What cannot be followed counts as such a branch. The one exception is a
 * loop that repeats a compare-exchange. Behind the exchange of each turn, or at the start of the next, it leaves if the
 * exchange returned the value it was given, and that is what it returned in the turn before, or what the turn read from
 * the same word. So it ends once no other run writes the word.
 */
class Loops {
public:
  Loops(Function &F, const Argument *Sample, const LoopInfo &LI) : F(F), Sample(Sample), LI(LI), DT(F), PDT(F) {
    for (auto &I : instructions(F))
      if (WritesDeviceMemory(I))
        Writes.push_back(&I);
    auto &DL = F.getParent()->getDataLayout();
    for (auto &I : instructions(F))
      if (any_of(ReadFrom(I), [&](Value *From) {
            return any_of(Writes, [&](Instruction *Write) { return MayShareMemory(From, Word(*Write)[0], DL); });
          }))
        Reads.push_back(&I);
  }

  /* The loops that are not known to end, inner ones first, or none if what the function does cannot be followed. */
  Optional<SmallVector<Loop *, 4>>
  Waiting() {
    SmallVector<Loop *, 4> Found;
    if (Reads.empty())
      return Found;
    /* An irreducible cycle is no loop to LoopInfo, and a function of the shader can have loops and read memory. */
    ReversePostOrderTraversal<Function *> Order(&F);
    if (containsIrreducibleCFG<BasicBlock *>(Order, LI) || any_of(instructions(F), [](const Instruction &I) {
          auto *Call = dyn_cast<CallInst>(&I);
          auto *Called = Call ? Call->getCalledFunction() : nullptr;
          return Call && (!Called || !Called->isDeclaration()) && !Call->doesNotAccessMemory();
        }))
      return None;
    if (!LI.empty())
      FindDependent();
    auto All = LI.getLoopsInPreorder();
    for (auto *L : reverse(All))
      if (DependsOnMemory(*L) && !RepeatsExchange(*L))
        Found.push_back(L);
    return Found;
  }

  /* The branches that lead from the loop's header out of it, each with the successor to take, or none. */
  static SmallVector<std::pair<BranchInst *, unsigned>, 4>
  WayOut(const Loop &L) {
    DenseMap<BasicBlock *, std::pair<BranchInst *, unsigned>> From;
    SmallVector<BasicBlock *, 16> Blocks{L.getHeader()};
    std::pair<BranchInst *, unsigned> Exit{nullptr, 0};
    for (unsigned At = 0; At < Blocks.size() && !Exit.first; At++) {
      auto *Branch = dyn_cast<BranchInst>(Blocks[At]->getTerminator());
      for (unsigned To = 0; Branch && To < Branch->getNumSuccessors(); To++) {
        auto *Next = Branch->getSuccessor(To);
        if (!L.contains(Next))
          Exit = {Branch, To};
        else if (Next != L.getHeader() && From.try_emplace(Next, Branch, To).second)
          Blocks.push_back(Next);
      }
    }
    SmallVector<std::pair<BranchInst *, unsigned>, 4> Way;
    while (Exit.first) {
      Way.push_back(Exit);
      Exit = From.lookup(Exit.first->getParent());
    }
    return Way;
  }

private:
  Function &F;
  const Argument *Sample;
  const LoopInfo &LI;
  DominatorTree DT;
  PostDominatorTree PDT;
  SmallVector<Instruction *, 16> Reads, Writes;
  SmallPtrSet<Value *, 32> Dependent; // what the reads can decide: values, variables of the thread and branches
  SmallVector<Value *, 32> Next;      // those whose users are still to be added
  bool Lost = false;                  // a value went where it cannot be followed

  /* Whether each turn of the loop comes through the block. */
  bool
  InEachTurn(const BasicBlock *Block, const Loop &L) {
    SmallVector<BasicBlock *, 4> Latches;
    L.getLoopLatches(Latches);
    return all_of(Latches, [&](BasicBlock *Latch) { return DT.dominates(Block, Latch); });
  }

  void
  Depend(Value *V) {
    if (Dependent.insert(V).second)
      Next.push_back(V);
  }

  /* Adds the variables of the thread that the instruction can write, each as a whole. */
  void
  DependVariablesOf(Instruction &I) {
    auto *Call = dyn_cast<CallInst>(&I);
    if (!I.mayWriteToMemory())
      return;
    for (Value *Operand : Call ? Call->args() : I.operands()) {
      constexpr unsigned Device = 1, Constant = 2;
      const unsigned Space = Operand->getType()->isPointerTy() ? Operand->getType()->getPointerAddressSpace() : Constant;
      if (Space == Device || Space == Constant)
        continue;
      auto *Variable = getUnderlyingObject(Operand, 0);
      Lost |= !isa<AllocaInst>(Variable);
      Depend(Variable);
    }
  }

  /**
   * Adds what depends on the way that the branch takes: the values and variables that its ways bring together or set,
   * the exits of its loops on them, and what a loop that it leaves changes in each turn.
   */
  void
  DependOnWayOf(Instruction &Branch) {
    auto *Block = Branch.getParent();
    auto *Node = PDT.getNode(Block);
    auto *Behind = Node && Node->getIDom() ? Node->getIDom()->getBlock() : nullptr;
    SmallPtrSet<BasicBlock *, 16> OnOne, OnSeveral;
    for (auto *Successor : successors(Block)) {
      SmallPtrSet<BasicBlock *, 16> Way{Successor};
      SmallVector<BasicBlock *, 16> Blocks{Successor};
      while (!Blocks.empty())
        if (auto *Reached = Blocks.pop_back_val(); Reached != Behind)
          for (auto *Following : successors(Reached))
            if (Way.insert(Following).second)
              Blocks.push_back(Following);
      for (auto *Reached : Way)
        if (!OnOne.insert(Reached).second)
          OnSeveral.insert(Reached);
    }
    for (auto *Reached : OnSeveral)
      for (auto &Phi : Reached->phis())
        Depend(&Phi);
    for (auto *Reached : OnOne) {
      if (Reached == Behind)
        continue;
      for (auto &I : *Reached)
        DependVariablesOf(I);
      for (auto *L = LI.getLoopFor(Reached); L; L = L->getParentLoop())
        if (L->contains(Block) && L->isLoopExiting(Reached))
          Depend(Reached->getTerminator());
    }
    for (auto *L = LI.getLoopFor(Block); L; L = L->getParentLoop())
      if (L->isLoopExiting(Block))
        for (auto &Phi : L->getHeader()->phis())
          Depend(&Phi);
  }

  void
  FindDependent() {
    for (auto *Read : Reads) {
      Depend(Read);
      DependVariablesOf(*Read);
    }
    while (!Next.empty()) {
      auto *V = Next.pop_back_val();
      if (auto *I = dyn_cast<Instruction>(V); I && I->isTerminator())
        DependOnWayOf(*I);
      for (auto *User : V->users())
        if (auto *I = dyn_cast<Instruction>(User)) {
          Depend(I);
          DependVariablesOf(*I);
        }
    }
  }

  /* Any branch of the loop counts: it can also skip an exit and go on with the next turn. */
  bool
  DependsOnMemory(const Loop &L) {
    return Lost || any_of(L.blocks(), [&](BasicBlock *Block) { return Dependent.contains(Block->getTerminator()); });
  }

  /* The value that a compare-exchange gets to compare with, or null. */
  Element
  Given(const Access &Exchange) {
    StoreInst *Only = nullptr;
    if (!IsCompareExchange(Callee(*Exchange.At)))
      return {nullptr, 0};
    for (auto *User : Variable(*Exchange.At)->users()) {
      auto *Store = dyn_cast<StoreInst>(User);
      if (Store ? Only != nullptr : !isa<LoadInst>(User) && User != Exchange.At)
        return {nullptr, 0};
      if (Store)
        Only = Store;
    }
    return Only && DT.dominates(Only, Exchange.At) ? Origin({Only->getValueOperand(), 0}) : Element(nullptr, 0);
  }

  bool
  IsReturned(Value *V, const Access &Exchange) {
    auto Of = Origin({V, 0});
    auto *Load = dyn_cast<LoadInst>(Of.first);
    return Of == Element(Exchange.Result, 0) ||
           (Load && Of.second == 0 && Given(Exchange).first && Load->getPointerOperand() == Variable(*Exchange.At) &&
            DT.dominates(Exchange.At, Load));
  }

  /* The loop's value that is one of the turn before, or null. */
  static PHINode *
  Carried(Value *V, const Loop &L) {
    auto *Phi = dyn_cast<PHINode>(V);
    return Phi && Phi->getParent() == L.getHeader() ? Phi : nullptr;
  }

  /* Whether the value is what the exchange returned in the turn before. */
  bool
  CarriesReturned(PHINode &Phi, const Access &Exchange, const Loop &L) {
    return all_of(Phi.blocks(), [&](BasicBlock *From) {
      return !L.contains(From) || IsReturned(Phi.getIncomingValueForBlock(From), Exchange);
    });
  }

  /* Whether the value is what the exchange returned in the turn before, or what the turn read from the same word. */
  bool
  FollowsWord(Element Value, const Access &Exchange, const Loop &L) {
    if (Value.second != 0)
      return false;
    if (auto *Phi = Carried(Value.first, L)) {
      auto Outside = [&](const Instruction &I) { return !L.contains(&I); };
      Comparer Compare(Sample, Outside);
      return !Phi->getType()->isVectorTy() && Compare.SameWord(*Exchange.At, *Exchange.At) &&
             Exchange.CheckedAs(Exchange, Compare) && CarriesReturned(*Phi, Exchange, L);
    }
    auto *Part = dyn_cast<ExtractValueInst>(Value.first);
    const bool First = Part && Part->getNumIndices() == 1 && *Part->idx_begin() == 0;
    auto *From = First ? Part->getAggregateOperand() : Value.first;
    auto Any = [](const Instruction &) { return true; };
    return any_of(Reads, [&](Instruction *Read) {
      Access In(*Read);
      Comparer Compare(Sample, Any);
      return In.Result == From && !WritesDeviceMemory(*Read) && LI.getLoopFor(Read->getParent()) == &L &&
             Compare.SameWord(*Read, *Exchange.At) && In.CheckedAs(Exchange, Compare);
    });
  }

  /**
   * Whether a turn leaves by the branch if the comparison's operand, which is what the exchange returned in this turn or
   * the one before, is the value it was given.
   */
  bool
  Leaves(ICmpInst &Comparison, bool Second, BranchInst &Branch, const Access &Exchange, const Loop &L) {
    auto Taken = Comparison.isEquality()
                     ? Implied(Branch.getCondition(), &Comparison, Comparison.getPredicate() == CmpInst::ICMP_EQ)
                     : None;
    if (!Taken || L.contains(Branch.getSuccessor(!*Taken)))
      return false;
    auto *Returned = Comparison.getOperand(Second), *With = Comparison.getOperand(!Second);
    auto *Seen = Carried(Returned, L), *WithBefore = Carried(With, L);
    if (Seen ? !CarriesReturned(*Seen, Exchange, L) || !InEachTurn(Exchange.From, L)
             : !IsReturned(Returned, Exchange) || !DT.dominates(Exchange.From, Branch.getParent()))
      return false;
    /* Both are of the turn before then. */
    if (Seen && WithBefore && L.getLoopLatch())
      With = WithBefore->getIncomingValueForBlock(L.getLoopLatch());
    else if (Seen)
      return false;
    auto Other = Origin({With, 0});
    return Other == Given(Exchange) && FollowsWord(Other, Exchange, L);
  }

  bool
  RepeatsExchange(const Loop &L) {
    SmallVector<ICmpInst *, 8> Comparisons;
    for (auto *Block : L.blocks())
      for (auto &I : *Block)
        if (auto *Comparison = dyn_cast<ICmpInst>(&I))
          Comparisons.push_back(Comparison);
    SmallVector<BasicBlock *, 4> Exiting;
    L.getExitingBlocks(Exiting);
    for (auto *Read : Reads) {
      if (!IsCompareExchange(Callee(*Read)))
        continue;
      Access Exchange(*Read);
      if (LI.getLoopFor(Exchange.From) != &L)
        continue;
      for (auto *Block : Exiting) {
        auto *Branch = dyn_cast<BranchInst>(Block->getTerminator());
        if (Branch && Branch->isConditional() && InEachTurn(Block, L) &&
            any_of(Comparisons, [&](ICmpInst *Comparison) {
              return Leaves(*Comparison, false, *Branch, Exchange, L) ||
                     Leaves(*Comparison, true, *Branch, Exchange, L);
            }))
          return true;
      }
    }
    return false;
  }
};
} // namespace

/* Whether the run is one of those that MarkWritingRun describes. */
static Value *
IsWritingRun(IRBuilder<> &Builder, Function &F, const MDNode &Mark, bool EachSample) {
  const uint32_t SampleMask = Marked(Mark, 0);
  if (Mark.getNumOperands() == 1)
    return Builder.getInt1(SampleMask & 1);
  auto *Sample = F.getArg(Marked(Mark, 1));
  auto InMask = [&] {
    return Builder.CreateTrunc(Builder.CreateLShr(Builder.getInt32(SampleMask), Sample), Builder.getInt1Ty());
  };
  if (Mark.getNumOperands() == 2 || EachSample)
    return InMask();
  Value *Before = Builder.CreateSub(Builder.CreateShl(Builder.getInt32(1), Sample), Builder.getInt32(1));
  // Nothing simplifies the code after this pass
  if (SampleMask != ~0u)
    Before = Builder.CreateAnd(Before, SampleMask);
  auto *IsFirst = Builder.CreateICmpEQ(Builder.CreateAnd(F.getArg(Marked(Mark, 2)), Before), Builder.getInt32(0));
  return SampleMask != ~0u ? Builder.CreateAnd(InMask(), IsFirst) : IsFirst;
}

/* Makes the branch go to the successor if the run is discarded. */
static void
LeaveUnless(BranchInst *Branch, unsigned Successor, AllocaInst *Live) {
  if (!Branch->isConditional())
    return;
  IRBuilder<> Builder(Branch);
  auto *IsLive = Builder.CreateLoad(Builder.getInt1Ty(), Live);
  Branch->setCondition(Successor ? Builder.CreateAnd(Branch->getCondition(), IsLive)
                                 : Builder.CreateOr(Branch->getCondition(), Builder.CreateNot(IsLive)));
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
SkipWritesPass::run(Function &F, FunctionAnalysisManager &AM) {
  auto *WritingRun = F.getMetadata(WritingRunMetadata);
  F.setMetadata(WritingRunMetadata, nullptr);
  SmallVector<Instruction *, 4> Discards;
  for (auto &I : instructions(F))
    if (Callee(I) == "air.discard_fragment")
      Discards.push_back(&I);
  auto AfterDiscard = [&](Instruction *I) {
    return any_of(Discards, [&](auto *Discard) { return isPotentiallyReachable(Discard, I); });
  };
  SmallVector<Instruction *, 16> Writes;
  for (auto &I : instructions(F))
    if (WritesDeviceMemory(I) && (WritingRun || AfterDiscard(&I)))
      Writes.push_back(&I);
  if (Writes.empty() && !F.getMetadata(UnlessWaitingMetadata))
    return PreservedAnalyses::all();
  Loops All(F, SampleIndex(F), AM.getResult<LoopAnalysis>(F));
  auto Waiting = All.Waiting();
  if (!Waiting)
    return PreservedAnalyses::all();
  if (Waiting->empty()) {
    F.setMetadata(UnlessWaitingMetadata, nullptr);
  } else {
    /* A loop that waits for the turn of another run needs the writes of each run that is in it. A run that is discarded
       or whose sample the mask excludes leaves it instead, as nothing is left of its color. The color of the other
       samples can come from the loop. */
    if (WritingRun && Marked(*WritingRun, 0) == ~0u)
      WritingRun = nullptr;
    if (!WritingRun)
      erase_if(Writes, [&](Instruction *Write) { return !AfterDiscard(Write); });
  }
  if (Writes.empty())
    return PreservedAnalyses::all();
  SmallVector<std::pair<BranchInst *, unsigned>, 8> Leaving;
  for (auto *L : *Waiting) {
    auto Way = All.WayOut(*L);
    if (Way.empty())
      return PreservedAnalyses::all();
    Leaving.append(Way);
  }

  IRBuilder<> Entry(&F.getEntryBlock(), F.getEntryBlock().getFirstInsertionPt());
  auto *Live = Entry.CreateAlloca(Entry.getInt1Ty());
  Entry.CreateStore(WritingRun ? IsWritingRun(Entry, F, *WritingRun, !Waiting->empty()) : Entry.getTrue(), Live);
  for (auto *Discard : Discards)
    new StoreInst(ConstantInt::getFalse(F.getContext()), Live, Discard);
  for (auto [Branch, Successor] : Leaving)
    LeaveUnless(Branch, Successor, Live);
  for (auto *Write : Writes)
    WriteOnlyIf(Write, Live);
  DominatorTree Tree(F);
  PromoteMemToReg(Live, Tree);
  return PreservedAnalyses::none();
}

} // namespace llvm::air
