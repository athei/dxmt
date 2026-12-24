#include "drop_texture_fences.hpp"
#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/Analysis/CFG.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/ScalarEvolutionExpressions.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/Support/raw_ostream.h"
#include "../nt/air_builder.hpp"
#include <map>

namespace llvm::air {

using namespace PatternMatch;

static constexpr const char *StoreFenceMetadata = "dxmt.store_fence";

/* Before an atomic only: the metadata holds a string. */
void
MarkStoreFence(CallInst *Fence, StoreFence Kind) {
  auto &Context = Fence->getContext();
  SmallVector<Metadata *, 1> Only;
  if (Kind == StoreFence::BeforeAtomic)
    Only.push_back(MDString::get(Context, "atomic"));
  Fence->setMetadata(StoreFenceMetadata, MDNode::get(Context, Only));
}

static StringRef
Callee(const CallInst &Call) {
  auto *F = Call.getCalledFunction();
  return F ? F->getName() : "";
}

static bool
IsStore(const CallInst &Call) {
  return Callee(Call).startswith("air.write_texture") || Callee(Call).startswith("air.atomic_store_");
}

static bool
IsRead(const CallInst &Call) {
  return Callee(Call).startswith("air.read_texture");
}

/* The fence that StoreFence::AfterAtomic is for. */
static bool
IsMemoryFence(const CallInst &Call) {
  return Callee(Call) == "air.atomic.fence";
}

/* A store or an atomic. Those of buffers are store instructions and air.atomic.* */
static bool
IsWrite(const CallInst &Call) {
  return IsStore(Call) || Callee(Call).startswith("air.atomic_");
}

/* What the call stores, or null if it is an atomic with a result. */
static Value *
StoredValue(const CallInst &Write) {
  if (!IsStore(Write))
    return nullptr;
  if (Callee(Write).startswith("air.atomic_store_"))
    return Write.getArgOperand(1);
  return Write.getArgOperand(Callee(Write).contains("_array") ? 3 : 2);
}

/**
 * Whether the value is the same in each turn of the loops it is computed in: made of values from outside of them and of
 * constant memory, as the converter loads a constant buffer again at each use. Depth bounds the search.
 */
static bool
Fixed(const Value *V, const LoopInfo &LI, unsigned Depth = 0) {
  auto *Def = dyn_cast<Instruction>(V);
  if (!Def || !LI.getLoopFor(Def->getParent()))
    return true;
  auto *Load = dyn_cast<LoadInst>(Def);
  if (Depth == 16 || isa<PHINode>(Def) || isa<CallBase>(Def) ||
      (Load ? Load->getPointerAddressSpace() != 2 : Def->mayReadOrWriteMemory()))
    return false;
  return all_of(Def->operands(), [&](const Use &Operand) { return Fixed(Operand, LI, Depth + 1); });
}

/**
 * Whether the two store one value, as a loop that clears a list of texels does. Then it does not matter which of them
 * Metal keeps.
 */
static bool
SameValue(const CallInst &A, const CallInst &B, const LoopInfo &LI) {
  auto *Value = StoredValue(A);
  return Value && Value == StoredValue(B) && Fixed(Value, LI);
}

/**
 * Whether the later access cannot start before the read is done, as it uses the read's result. A value that only some
 * ways to it take from the read does not count. Seen breaks cycles.
 */
static bool
Uses(const Value *V, const CallInst &Read, SmallPtrSetImpl<const Value *> &Seen) {
  if (V == &Read)
    return true;
  auto *Def = dyn_cast<Instruction>(V);
  if (!Def || isa<LoadInst>(Def) || !Seen.insert(Def).second)
    return false;
  auto From = [&](const Value *Operand) { return Uses(Operand, Read, Seen); };
  if (auto *Choice = dyn_cast<SelectInst>(Def))
    return From(Choice->getCondition()) || (From(Choice->getTrueValue()) && From(Choice->getFalseValue()));
  if (isa<PHINode>(Def))
    return all_of(Def->operand_values(), From);
  return any_of(Def->operand_values(), From);
}

/**
 * Whether a function the shader calls stores to a texture or does an atomic on one, or may, as through a pointer to a
 * function. Seen holds the functions already searched.
 */
static bool
WritesTexture(const Function &F, SmallPtrSetImpl<const Function *> &Seen) {
  if (!Seen.insert(&F).second)
    return false;
  return any_of(instructions(F), [&](const Instruction &I) {
    auto *Call = dyn_cast<CallInst>(&I);
    if (!Call || isa<IntrinsicInst>(Call))
      return false;
    auto *Called = Call->getCalledFunction();
    return !Called || IsWrite(*Call) || WritesTexture(*Called, Seen);
  });
}

/**
 * Where a texture handle comes from: an argument of the shader and the constant offsets of the loads from the constant
 * address space that lead to it. A handle with a slot is the same each time it is loaded. One without, such as an
 * element of a table at a variable index, may be of any texture.
 */
struct Slot {
  const Argument *Root = nullptr;
  SmallVector<int64_t, 4> Offsets;

  Slot(const Value *Handle, const DataLayout &DL) {
    while (auto *Load = dyn_cast<LoadInst>(Handle)) {
      if (Load->getPointerAddressSpace() != 2)
        return;
      int64_t Offset = 0;
      Handle = GetPointerBaseWithConstantOffset(Load->getPointerOperand(), Offset, DL);
      Offsets.push_back(Offset);
    }
    Root = dyn_cast<Argument>(Handle);
  }

  bool
  Same(const Slot &Other) const {
    return Root && Root == Other.Root && Offsets == Other.Offsets;
  }

  /* Different descriptors are taken for different textures, as the converter takes two UAVs of a shader. */
  bool
  Different(const Slot &Other) const {
    return Root && Other.Root && !Same(Other);
  }
};

/**
 * The stores, atomics and reads one thread can run after the store, atomic or read. With StoreFence, only those with no
 * other fence of the texture in between.
 */
static SmallPtrSet<CallInst *, 8>
AccessesAfter(CallInst *Access, Optional<unsigned> StoreFence, const DataLayout &DL) {
  SmallPtrSet<CallInst *, 8> Found;
  SmallPtrSet<BasicBlock *, 16> Seen;
  SmallVector<BasicBlock *, 8> Next;
  Slot Texture(Access->getArgOperand(0), DL);

  auto Scan = [&](BasicBlock &Block, BasicBlock::iterator From) {
    for (auto &I : make_range(From, Block.end())) {
      auto *Call = dyn_cast<CallInst>(&I);
      if (!Call)
        continue;
      if (IsWrite(*Call) || IsRead(*Call))
        Found.insert(Call);
      else if (StoreFence && Callee(*Call).startswith("air.fence_texture") && !Call->getMetadata(*StoreFence) &&
               Texture.Same(Slot(Call->getArgOperand(0), DL)))
        return;
    }
    for (auto *Successor : successors(&Block))
      if (Seen.insert(Successor).second)
        Next.push_back(Successor);
  };

  Scan(*Access->getParent(), std::next(Access->getIterator()));
  while (!Next.empty()) {
    auto *Block = Next.pop_back_val();
    Scan(*Block, Block->begin());
  }
  return Found;
}

namespace {
class Texels {
public:
  Texels(ScalarEvolution &SE, LoopInfo &LI, const DataLayout &DL) : SE(SE), LI(LI), DL(DL) {}

  ~Texels() {
    for (auto *Element : Elements)
      Element->eraseFromParent();
  }

  /* Whether B's texel is another than A's each time B runs after A. */
  bool
  Apart(CallInst *A, CallInst *B) {
    SmallVector<Loop *, 4> Common, Other;
    for (auto *L = LI.getLoopFor(A->getParent()); L; L = L->getParentLoop())
      (L->contains(B->getParent()) ? Common : Other).push_back(L);
    for (auto *L = LI.getLoopFor(B->getParent()); L; L = L->getParentLoop())
      if (!L->contains(A->getParent()))
        Other.push_back(L);
    if (A == B && Common.empty())
      return false;

    /* The coordinates that stay the same in the loops only one of the two is in. */
    SmallVector<std::pair<const SCEV *, const SCEV *>, 4> Pairs;
    for (auto [CoordA, CoordB] : zip(Coordinates(A), Coordinates(B)))
      if (CoordA && CoordB && FixedIn(CoordA, Other) && FixedIn(CoordB, Other))
        Pairs.push_back({CoordA, CoordB});

    /* A coordinate differs in one turn of the loops they share. */
    if (A != B && none_of(Pairs, [&](auto &Pair) { return Unequal(Pair.first, Pair.second); }))
      return false;
    /* One that no loop changes differs in any two turns. */
    if (any_of(Pairs, [&](auto &Pair) {
          return FixedIn(Pair.first, Common) && FixedIn(Pair.second, Common) && Unequal(Pair.first, Pair.second);
        }))
      return true;
    if (Common.size() == 1 && ApartInEachTurn(Common[0], Pairs))
      return true;
    /* Or two turns differ in one of the loops, and a coordinate that only this loop changes differs with it. */
    return all_of(Common, [&](Loop *L) {
      return any_of(Pairs, [&](auto &Pair) {
        auto *StepA = Step(Pair.first, L, Common), *StepB = Step(Pair.second, L, Common);
        if (!StepA || StepA != StepB)
          return false;
        auto *Distance = dyn_cast<SCEVConstant>(SE.getMinusSCEV(Pair.first, Pair.second));
        return Distance && (Distance->isZero() || Distance->getAPInt().srem(StepA->getAPInt()) != 0);
      });
    });
  }

private:
  ScalarEvolution &SE;
  LoopInfo &LI;
  const DataLayout &DL;
  std::map<std::pair<Value *, unsigned>, const SCEV *> Components;
  SmallVector<Instruction *, 8> Elements;

  bool
  FixedIn(const SCEV *S, ArrayRef<Loop *> Loops) {
    return all_of(Loops, [&](Loop *L) { return SE.isLoopInvariant(S, L); });
  }

  /**
   * What each turn of L adds to the coordinate, a constant, or null where another of the loops changes it as well.
   * 32 bits come around to a texel again after 2^32 / step turns, or half as many if the two start apart. A thread does
   * not take that many with a step of 16, and with a longer one the loop has to be known to take fewer.
   */
  const SCEVConstant *
  Step(const SCEV *S, Loop *L, ArrayRef<Loop *> Loops) {
    auto *Sum = dyn_cast<SCEVAddRecExpr>(S);
    if (!Sum || Sum->getLoop() != L || !Sum->isAffine())
      return nullptr;
    auto *Each = dyn_cast<SCEVConstant>(Sum->getStepRecurrence(SE));
    if (!Each || Each->isZero())
      return nullptr;
    const uint64_t Size = Each->getAPInt().abs().getZExtValue(), Turns = SE.getSmallConstantMaxTripCount(L);
    if (Size > 16 && (!Turns || Size * Turns > INT32_MAX))
      return nullptr;
    for (auto *Outer : Loops)
      if (Outer != L && !SE.isLoopInvariant(Sum->getStart(), Outer))
        return nullptr;
    return Each;
  }

  /**
   * Whether a coordinate differs in any two turns of a loop of few turns, told by its value in each. This is for texels
   * that no fixed step leads to, as the four that FidelityFX SPD takes with `uint2(i & 1, i >> 1) * 8`.
   */
  bool
  ApartInEachTurn(Loop *L, ArrayRef<std::pair<const SCEV *, const SCEV *>> Pairs) {
    unsigned Turns = SE.getSmallConstantMaxTripCount(L);
    if (!Turns || Turns > 16)
      return false;
    auto In = [&](const SCEV *S, unsigned Turn) {
      LoopToScevMapT Map;
      Map[L] = SE.getConstant(APInt(32, Turn));
      return SCEVLoopAddRecRewriter::rewrite(S, Map, SE);
    };
    for (unsigned Later = 1; Later < Turns; Later++)
      for (unsigned Turn = 0; Turn < Later; Turn++)
        if (none_of(Pairs, [&](auto &Pair) {
              auto *First = In(Pair.first, Turn), *Second = In(Pair.second, Later);
              return SE.isLoopInvariant(First, L) && SE.isLoopInvariant(Second, L) && Unequal(First, Second);
            }))
          return false;
    return true;
  }

  /* InstCombine writes a sum without a carry as an or, which ScalarEvolution follows only below the lowest set bit. */
  bool
  IsSum(Value *V, Value *&A, Value *&B) {
    return match(V, m_Add(m_Value(A), m_Value(B))) ||
           (match(V, m_Or(m_Value(A), m_Value(B))) && haveNoCommonBitsSet(A, B, DL));
  }

  /* ScalarEvolution does not look into the elements a sum takes from a vector, nor out of the loop they are taken
     in. */
  const SCEV *
  Scalar(Value *V) {
    auto Seen = Components.find({V, 0});
    if (Seen != Components.end())
      return Seen->second;
    Value *A, *B;
    ConstantInt *At;
    const SCEV *Found = nullptr;
    if (match(V, m_ExtractElt(m_Value(A), m_ConstantInt(At))) && !isa<Constant>(A))
      Found = Component(A, At->getZExtValue());
    else if (IsSum(V, A, B))
      Found = SE.getAddExpr(Scalar(A), Scalar(B));
    if (!Found)
      Found = SE.getSCEV(V);
    Components[{V, 0}] = Found;
    return Found;
  }

  /**
   * ScalarEvolution knows no vectors: an element of one that is not followed further is the value that extracts it, or
   * one that does while the analysis runs. ScalarEvolution takes a value outside a loop for one the loop does not
   * change, so an extract after the loop V is in does not stand for V.
   */
  const SCEV *
  Element(Value *V, unsigned I) {
    auto *Def = dyn_cast<Instruction>(V);
    auto *Home = Def ? LI.getLoopFor(Def->getParent()) : nullptr;
    for (auto *User : V->users())
      if (match(User, m_ExtractElt(m_Specific(V), m_SpecificInt(I))) &&
          LI.getLoopFor(cast<Instruction>(User)->getParent()) == Home)
        return SE.getSCEV(User);
    auto &Block = Def ? *Def->getParent() : cast<Argument>(V)->getParent()->getEntryBlock();
    auto *Before = Def && !isa<PHINode>(Def) ? Def->getNextNode() : &*Block.getFirstInsertionPt();
    Elements.push_back(
        ExtractElementInst::Create(V, ConstantInt::get(Type::getInt32Ty(V->getContext()), I), "", Before)
    );
    return SE.getSCEV(Elements.back());
  }

  const SCEV *
  Component(Value *V, unsigned I) {
    auto Seen = Components.find({V, I});
    if (Seen != Components.end())
      return Seen->second;
    auto *Found = Follow(V, I);
    Components[{V, I}] = Found;
    return Found;
  }

  const SCEV *
  Follow(Value *V, unsigned I) {
    if (auto *C = dyn_cast<Constant>(V)) {
      auto *Element = C->getAggregateElement(I);
      return Element ? SE.getSCEV(Element) : nullptr;
    }
    Value *A, *B;
    ConstantInt *At;
    if (match(V, m_InsertElt(m_Value(A), m_Value(B), m_ConstantInt(At))))
      return At->equalsInt(I) ? Scalar(B) : Component(A, I);
    if (auto *Shuffle = dyn_cast<ShuffleVectorInst>(V)) {
      int From = Shuffle->getMaskValue(I);
      int Size = cast<FixedVectorType>(Shuffle->getOperand(0)->getType())->getNumElements();
      if (From < 0)
        return nullptr;
      return From < Size ? Component(Shuffle->getOperand(0), From) : Component(Shuffle->getOperand(1), From - Size);
    }
    bool Sum = IsSum(V, A, B);
    if (Sum || match(V, m_Mul(m_Value(A), m_Value(B))) || match(V, m_Shl(m_Value(A), m_Value(B)))) {
      auto *Left = Component(A, I), *Right = Component(B, I);
      if (!Left || !Right)
        return nullptr;
      if (Sum)
        return SE.getAddExpr(Left, Right);
      if (cast<BinaryOperator>(V)->getOpcode() == Instruction::Mul)
        return SE.getMulExpr(Left, Right);
      /* InstCombine writes a product with a power of two as a shift. */
      if (auto *Bits = dyn_cast<SCEVConstant>(Right); Bits && Bits->getAPInt().ult(32))
        return SE.getMulExpr(Left, SE.getConstant(APInt(32, 1) << Bits->getAPInt()));
    }
    if (auto *Masked = LowBits(V, I))
      return Masked;
    return Element(V, I);
  }

  /**
   * LowBits and Unequal are for a thread that takes its texels from masked coordinates, as FidelityFX SPD does with
   * `group * 32 | (x & 31)` and `group * 32 | ((x + 16) & 31)`.
   *
   * LowBits is an element of x & (2^n - 1), as ScalarEvolution writes that of a scalar, or of an or with bits above it.
   * IsSum does not see such an or where another element of the vector is unused.
   */
  const SCEV *
  LowBits(Value *V, unsigned I) {
    Value *A, *B;
    if (match(V, m_Or(m_Value(A), m_Value(B)))) {
      auto *Left = Component(A, I), *Right = Component(B, I);
      auto Below = [&](const SCEV *Low, const SCEV *High) {
        return SE.getUnsignedRangeMax(Low).getActiveBits() <= SE.GetMinTrailingZeros(High);
      };
      if (Left && Right && (Below(Left, Right) || Below(Right, Left)))
        return SE.getAddExpr(Left, Right);
    } else if (match(V, m_And(m_Value(A), m_Value(B)))) {
      auto *Left = Component(A, I);
      auto *Mask = dyn_cast_or_null<SCEVConstant>(Component(B, I));
      if (Left && Mask && Mask->getAPInt().isMask() && !Mask->getAPInt().isAllOnes())
        return SE.getZeroExtendExpr(
            SE.getTruncateExpr(Left, IntegerType::get(V->getContext(), Mask->getAPInt().countTrailingOnes())),
            Mask->getType()
        );
    }
    return nullptr;
  }

  /* Whether the values are a constant other than 0 apart, or equal but for low bits of values that are. */
  bool
  Unequal(const SCEV *A, const SCEV *B) {
    auto *Distance = SE.getMinusSCEV(A, B);
    if (auto *C = dyn_cast<SCEVConstant>(Distance))
      return !C->isZero();
    auto *Sum = dyn_cast<SCEVAddExpr>(Distance);
    if (!Sum || Sum->getNumOperands() != 2)
      return false;
    const SCEVZeroExtendExpr *Low[2] = {};
    for (auto *Part : Sum->operands()) {
      auto *Negative = dyn_cast<SCEVMulExpr>(Part);
      if (Negative && Negative->getNumOperands() == 2 && Negative->getOperand(0)->isAllOnesValue())
        Low[1] = dyn_cast<SCEVZeroExtendExpr>(Negative->getOperand(1));
      else
        Low[0] = dyn_cast<SCEVZeroExtendExpr>(Part);
    }
    return Low[0] && Low[1] && Low[0]->getOperand()->getType() == Low[1]->getOperand()->getType() &&
           Unequal(Low[0]->getOperand(), Low[1]->getOperand());
  }

  /**
   * The index the shader gives for a typed buffer. The converter adds the view's first element, the low half of the
   * metadata after the handle, and passes -1 for an index past the view, where there is no texel. Two accesses through
   * one register have the same first element, so they are on the same texel only if their indices are equal.
   */
  Value *
  ElementIndex(const Value *Handle, Value *Position) {
    Value *Inside, *A, *B, *Metadata;
    if (match(Position, m_Select(m_Value(), m_Value(Inside), m_AllOnes())))
      Position = Inside;
    if (!IsSum(Position, A, B))
      return Position;
    Slot Texture(Handle, DL);
    auto IsFirst = [&](Value *V) {
      if (!match(V, m_Trunc(m_Value(Metadata))) || !isa<LoadInst>(Metadata) || !Texture.Root)
        return false;
      Slot Other(Metadata, DL);
      if (!Other.Root)
        return false;
      Other.Offsets[0] -= sizeof(uint64_t);
      return Other.Same(Texture);
    };
    return IsFirst(B) ? A : IsFirst(A) ? B : Position;
  }

  /**
   * The coordinates of a store, an atomic or a read and, of an array, its layer, which AIRBuilder::CreateWrite,
   * CreateRead, CreateAtomicRMW and CreateAtomicCmpXchg pass right after the handle, and CreateAtomicStore after the
   * value. Null is one the analysis does not follow.
   */
  SmallVector<const SCEV *, 4>
  Coordinates(CallInst *Write) {
    SmallVector<const SCEV *, 4> All;
    const unsigned At = Callee(*Write).startswith("air.atomic_store_") ? 2 : 1;
    auto *Position = Write->getArgOperand(At);
    if (Callee(*Write).contains("_texture_buffer"))
      Position = ElementIndex(Write->getArgOperand(0), Position);
    if (auto *Vector = dyn_cast<FixedVectorType>(Position->getType()))
      for (unsigned I = 0; I < Vector->getNumElements(); I++)
        All.push_back(Component(Position, I));
    else
      All.push_back(Scalar(Position));
    if (auto *Layer = Write->getArgOperand(At + 1); Callee(*Write).contains("_array"))
      All.push_back(Scalar(Layer));
    return All;
  }
};
} // namespace

static SmallVector<CallInst *, 8>
NeedlessFences(Function &F, ArrayRef<CallInst *> Fences, unsigned StoreFence, FunctionAnalysisManager &AM) {
  SmallPtrSet<const Function *, 8> Seen;
  SmallVector<CallInst *, 8> Atomics;
  for (auto &I : instructions(F)) {
    auto *Call = dyn_cast<CallInst>(&I);
    if (!Call || isa<IntrinsicInst>(Call))
      continue;
    if (Callee(*Call).startswith("air.atomic_"))
      Atomics.push_back(Call);
    /* Which texels a function of the module writes is not followed. */
    auto *Called = Call->getCalledFunction();
    if (!Called || WritesTexture(*Called, Seen))
      return {};
  }
  auto &LI = AM.getResult<LoopAnalysis>(F);
  /* An irreducible cycle is no loop to LoopInfo. */
  ReversePostOrderTraversal<Function *> Order(&F);
  if (containsIrreducibleCFG<BasicBlock *>(Order, LI))
    return {};

  auto &DL = F.getParent()->getDataLayout();
  Texels Texels(AM.getResult<ScalarEvolutionAnalysis>(F), LI, DL);
  SmallVector<CallInst *, 8> Found;
  for (auto *Fence : Fences) {
    if (IsMemoryFence(*Fence)) {
      auto *Access = dyn_cast_or_null<CallInst>(Fence->getNextNonDebugInstruction());
      if (Access && Callee(*Access).startswith("air.fence_texture"))
        Access = dyn_cast_or_null<CallInst>(Access->getNextNonDebugInstruction());
      if (!Access || !(IsStore(*Access) || IsRead(*Access)))
        continue;
      Slot Texture(Access->getArgOperand(0), DL);
      if (none_of(Atomics, [&](CallInst *Atomic) {
            return AccessesAfter(Atomic, None, DL).contains(Access) &&
                   !Texture.Different(Slot(Atomic->getArgOperand(0), DL)) && !Texels.Apart(Atomic, Access);
          }))
        Found.push_back(Fence);
      continue;
    }
    /* The converter takes a read's value out of its result before the fence. */
    auto *Before = Fence->getPrevNonDebugInstruction();
    while (isa_and_nonnull<ExtractValueInst>(Before))
      Before = Before->getPrevNonDebugInstruction();
    auto *Access = dyn_cast_or_null<CallInst>(Before);
    if (!Access || !(IsStore(*Access) || IsRead(*Access)) || Access->getArgOperand(0) != Fence->getArgOperand(0))
      continue;
    Slot Texture(Access->getArgOperand(0), DL);
    bool AtomicsOnly = Fence->getMetadata(StoreFence)->getNumOperands() != 0;
    /* What the fence is not for. */
    auto Other = [&](const CallInst &Later) {
      if (!IsRead(*Access))
        return !IsWrite(Later);
      SmallPtrSet<const Value *, 16> Seen;
      return !IsWrite(Later) || (AtomicsOnly && Callee(Later).startswith("air.write_texture")) ||
             any_of(Later.args(), [&](const Use &Operand) { return Uses(Operand, *Access, Seen); });
    };
    if (none_of(AccessesAfter(Access, StoreFence, DL), [&](CallInst *Later) {
          /* Through a view of another format the same value can be other bits. */
          Slot Target(Later->getArgOperand(0), DL);
          return !Other(*Later) && !Texture.Different(Target) &&
                 !(Texture.Same(Target) && SameValue(*Access, *Later, LI)) && !Texels.Apart(Access, Later);
        }))
      Found.push_back(Fence);
  }
  return Found;
}

PreservedAnalyses
DropTextureFencesPass::run(Function &F, FunctionAnalysisManager &AM) {
  auto StoreFence = F.getContext().getMDKindID(StoreFenceMetadata);
  SmallVector<CallInst *, 8> Fences;
  for (auto &I : instructions(F))
    if (I.getMetadata(StoreFence))
      Fences.push_back(cast<CallInst>(&I));
  if (Fences.empty())
    return PreservedAnalyses::all();

  auto Needless = NeedlessFences(F, Fences, StoreFence, AM);
  for (auto *Fence : Fences)
    Fence->setMetadata(StoreFence, nullptr);
  for (auto *Fence : Needless)
    Fence->eraseFromParent();

  PreservedAnalyses Preserved;
  Preserved.preserveSet<CFGAnalyses>();
  return Preserved;
}

/* The fragment function's sample index, or null. */
static Argument *
SampleIndex(const Function &F) {
  auto *Entries = F.getParent()->getNamedMetadata("air.fragment");
  if (!Entries)
    return nullptr;
  for (auto *Entry : Entries->operands())
    if (mdconst::dyn_extract_or_null<Function>(Entry->getOperand(0)) == &F)
      for (auto &Input : cast<MDNode>(Entry->getOperand(2))->operands())
        if (any_of(cast<MDNode>(Input)->operands(), [](auto &Part) {
              auto *Name = dyn_cast<MDString>(Part);
              return Name && Name->getString() == "air.sample_id";
            }))
          return F.getArg(mdconst::extract<ConstantInt>(cast<MDNode>(Input)->getOperand(0))->getZExtValue());
  return nullptr;
}

/**
 * Makes the read's first coordinate depend on the sample: the index shifted by 8 is 0 for each, which Metal's compiler
 * does not know.
 */
static void
ReadPerSample(CallInst *Read, Value *Sample) {
  IRBuilder<> Builder(Read);
  auto *Position = Read->getArgOperand(1);
  auto *Nothing = Builder.CreateLShr(Sample, 8);
  if (!Position->getType()->isVectorTy())
    Read->setArgOperand(1, Builder.CreateAdd(Position, Nothing));
  else
    Read->setArgOperand(1, Builder.CreateInsertElement(
                               Position, Builder.CreateAdd(Builder.CreateExtractElement(Position, uint64_t(0)), Nothing),
                               uint64_t(0)
                           ));
}

/**
 * Whether what the read returns can decide a branch in the loop, so the loop can wait for it. It can also get there
 * through memory of the thread, which is not followed.
 */
static bool
DecidesBranch(Instruction *Read, const Loop &L) {
  constexpr unsigned Device = 1;
  SmallPtrSet<Instruction *, 16> Seen{Read};
  SmallVector<Instruction *, 16> Next{Read};
  while (!Next.empty())
    for (auto *User : Next.pop_back_val()->users()) {
      auto *I = cast<Instruction>(User);
      if (!L.contains(I) || !Seen.insert(I).second)
        continue;
      auto *Store = dyn_cast<StoreInst>(I);
      if (I->isTerminator() || (Store && Store->getPointerAddressSpace() != Device))
        return true;
      if (auto *Call = dyn_cast<CallInst>(I); Call && (!Call->getCalledFunction() || !Call->getCalledFunction()->isDeclaration()))
        return true;
      Next.push_back(I);
    }
  return false;
}

/**
 * Whether the thread can have written before the read what the read has to return: an own store to the texture or atomic
 * on it. A coherent read also has to return what another thread stored, once an atomic or a barrier told of it.
 */
static bool
FollowsWrite(CallInst *Read, ArrayRef<CallInst *> Writes, const LoopInfo &LI, const DataLayout &DL) {
  const bool Coherent = Callee(*Read).contains(".device_coherent");
  Slot Texture(Read->getArgOperand(0), DL);
  return any_of(Writes, [&](CallInst *Write) {
    return (Coherent || (IsWrite(*Write) && !Texture.Different(Slot(Write->getArgOperand(0), DL)))) &&
           isPotentiallyReachable(Write, Read, nullptr, nullptr, &LI);
  });
}

/* The arm of a bounds check's select that is not null, or the pointer. */
static Value *
InBounds(Value *Pointer) {
  auto *Check = dyn_cast<SelectInst>(Pointer);
  if (Check && isa<ConstantPointerNull>(Check->getFalseValue()))
    return Check->getTrueValue();
  return Check && isa<ConstantPointerNull>(Check->getTrueValue()) ? Check->getFalseValue() : Pointer;
}

/* Whether the two can be in one buffer: not if they are from different descriptors. */
static bool
MayShareBuffer(Value *A, Value *B, const DataLayout &DL) {
  SmallVector<const Value *, 4> BasesA, BasesB;
  getUnderlyingObjects(InBounds(A), BasesA, nullptr, 0);
  getUnderlyingObjects(InBounds(B), BasesB, nullptr, 0);
  return any_of(BasesA, [&](auto *BaseA) {
    return any_of(BasesB, [&](auto *BaseB) { return !Slot(BaseA, DL).Different(Slot(BaseB, DL)); });
  });
}

/* Whether the address has a term that is another in each turn of the loop. A term of fewer bits comes around. */
static bool
Steps(ScalarEvolution &SE, Value *Pointer, const Loop *L) {
  return SCEVExprContains(SE.getSCEV(InBounds(Pointer)), [&](const SCEV *S) {
    auto *Sum = dyn_cast<SCEVAddRecExpr>(S);
    return Sum && Sum->getLoop() == L && SE.getTypeSizeInBits(Sum->getType()) >= 32 &&
           SE.isKnownNonZero(Sum->getStepRecurrence(SE));
  });
}

static bool
LoadAtomicallyInLoops(
    ArrayRef<LoadInst *> Loads, ArrayRef<CallInst *> Atomics, LoopInfo &LI, ScalarEvolution &SE, const DataLayout &DL
) {
  bool Any = false;
  for (auto *Load : Loads) {
    /* A loop with an atomic on the buffer that can read the word again, and end or not by what it reads. */
    bool Waits = false;
    for (auto *L = LI.getLoopFor(Load->getParent()); L && !Waits; L = L->getParentLoop())
      Waits = !Steps(SE, Load->getPointerOperand(), L) && DecidesBranch(Load, *L) &&
              any_of(Atomics, [&](CallInst *Atomic) {
                return L->contains(Atomic) && MayShareBuffer(Load->getPointerOperand(), Atomic->getArgOperand(0), DL);
              });
    if (!Waits)
      continue;
    IRBuilder<> Builder(Load);
    AIRBuilder Air(Builder, nulls());
    auto *Word = Builder.CreateBitCast(Load->getPointerOperand(), Builder.getInt32Ty()->getPointerTo(1));
    SE.forgetValue(Load);
    Load->replaceAllUsesWith(
        Builder.CreateBitCast(Air.CreateDeviceCoherentLoad(Builder.getInt32Ty(), Word), Load->getType())
    );
    Load->eraseFromParent();
    Any = true;
  }
  return Any;
}

PreservedAnalyses
KeepReadsInLoopsPass::run(Function &F, FunctionAnalysisManager &AM) {
  auto *Sample = SampleIndex(F);
  SmallVector<CallInst *, 8> Reads, Atomics, Writes;
  SmallVector<LoadInst *, 16> Loads;
  for (auto &I : instructions(F)) {
    if (auto *Load = dyn_cast<LoadInst>(&I))
      if (Load->isSimple() && Load->getPointerAddressSpace() == 1 && Load->getType()->getPrimitiveSizeInBits() == 32)
        Loads.push_back(Load);
    auto *Call = dyn_cast<CallInst>(&I);
    if (!Call)
      continue;
    if (Callee(*Call).startswith("air.atomic.global.") && !Callee(*Call).startswith("air.atomic.global.load") &&
        !Callee(*Call).startswith("air.atomic.global.store"))
      Atomics.push_back(Call);
    if (IsWrite(*Call) || IsMemoryFence(*Call))
      Writes.push_back(Call);
    if (!Sample || !IsRead(*Call) || Call->use_empty())
      continue;
    /* The converter has a texture fence before each read of a UAV. */
    auto *Before = dyn_cast_or_null<CallInst>(Call->getPrevNonDebugInstruction());
    if (Before && Callee(*Before).startswith("air.fence_texture"))
      Reads.push_back(Call);
  }
  if (Reads.empty() && (Loads.empty() || Atomics.empty()))
    return PreservedAnalyses::all();

  auto &LI = AM.getResult<LoopAnalysis>(F);
  Writes.append(Atomics);
  const bool Loaded =
      LoadAtomicallyInLoops(Loads, Atomics, LI, AM.getResult<ScalarEvolutionAnalysis>(F), F.getParent()->getDataLayout());
  ReversePostOrderTraversal<Function *> Order(&F);
  /* An irreducible cycle is no loop to LoopInfo. */
  if (!containsIrreducibleCFG<BasicBlock *>(Order, LI)) {
    Texels Texels(AM.getResult<ScalarEvolutionAnalysis>(F), LI, F.getParent()->getDataLayout());
    erase_if(Reads, [&](CallInst *Read) {
      if (FollowsWrite(Read, Writes, LI, F.getParent()->getDataLayout()))
        return false;
      auto *L = LI.getLoopFor(Read->getParent());
      return !L || !DecidesBranch(Read, *L->getOutermostLoop()) || Texels.Apart(Read, Read);
    });
  }
  if (Reads.empty() && !Loaded)
    return PreservedAnalyses::all();
  for (auto *Read : Reads)
    ReadPerSample(Read, Sample);
  PreservedAnalyses Preserved;
  Preserved.preserveSet<CFGAnalyses>();
  return Preserved;
}

} // namespace llvm::air
