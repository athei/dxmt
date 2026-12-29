#include "hoist_derivatives.hpp"
#include "../nt/air_builder.hpp"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/PostDominators.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"

namespace llvm::air {

/* As AIRBuilder::CreateDerivative makes one. */
static bool
IsDerivative(const CallInst &Call) {
  auto *Callee = Call.getCalledFunction();
  return Callee && (Callee->getName().startswith("air.dfdx.") || Callee->getName().startswith("air.dfdy."));
}

/* A call that takes its LOD from the differences of its address between the lanes of a quad */
struct ImplicitLOD {
  unsigned Address = 0; // the operand, 0 for any other call
  bool IsQuery = false;
};

static ImplicitLOD
GetImplicitLOD(const CallInst &Call) {
  auto *Callee = Call.getCalledFunction();
  if (!Callee)
    return {};
  auto Name = Callee->getName();
  if (Name.startswith("air.calculate_clamped_lod_") || Name.startswith("air.calculate_unclamped_lod_"))
    return {2, true};
  if (!Name.startswith("air.sample_") || Name.contains("_grad."))
    return {};
  // ..., whether the next one is a level, the bias or level, the MinLOD clamp, the access
  auto *IsLevel = dyn_cast<ConstantInt>(Call.getArgOperand(Call.arg_size() - 4));
  if (!IsLevel || !IsLevel->isZero())
    return {};
  // a depth texture has one operand more in front of the address
  return {Name.startswith("air.sample_texture_") ? 2u : 3u, false};
}

/* Whether V has the value of a shader input, or of components of inputs */
static bool
IsInput(const Value *V) {
  if (isa<Constant>(V))
    return true;
  if (isa<Argument>(V))
    return !V->getType()->isPointerTy();
  if (isa<ExtractElementInst>(V) || isa<InsertElementInst>(V) || isa<ShuffleVectorInst>(V) || isa<BitCastInst>(V))
    return all_of(cast<Instruction>(V)->operands(), [](const Use &Op) { return IsInput(Op.get()); });
  if (auto *Call = dyn_cast<CallInst>(V)) {
    auto *Callee = Call->getCalledFunction();
    return Callee && Callee->getName().startswith("air.interpolate_");
  }
  if (auto *Select = dyn_cast<SelectInst>(V)) {
    // AIRBuilder::CreateInterpolateAtCentroid
    if (isa<CallInst>(Select->getTrueValue()) && isa<CallInst>(Select->getFalseValue()))
      return IsInput(Select->getTrueValue()) && IsInput(Select->getFalseValue());
    // AIRBuilder::getNaNToZero
    auto *IsNaN = dyn_cast<FCmpInst>(Select->getCondition());
    return IsNaN && (IsNaN->getPredicate() == CmpInst::FCMP_UNO || IsNaN->getPredicate() == CmpInst::FCMP_ORD) &&
           (isa<Constant>(Select->getTrueValue()) || isa<Constant>(Select->getFalseValue())) &&
           IsInput(Select->getTrueValue()) && IsInput(Select->getFalseValue());
  }
  return false;
}

/* Whether it loads a field of the function's constant arguments, as a handle of the binding table is one */
static bool
LoadsConstantArgument(const Instruction &I) {
  auto *Load = dyn_cast<LoadInst>(&I);
  return Load && Load->isSimple() && Load->getPointerAddressSpace() == 2 &&
         isa<Argument>(Load->getPointerOperand()->stripInBoundsConstantOffsets());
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
    SmallPtrSetImpl<Instruction *> &Open, bool WithHandles
) {
  auto *I = dyn_cast<Instruction>(V);
  if (!I || I->getParent() == &Entry || Seen.contains(I))
    return true;
  if (!(IsPure(*I) || (WithHandles && LoadsConstantArgument(*I))) || !Open.insert(I).second)
    return false;
  for (auto &Op : I->operands())
    if (!IsAvailable(Op.get(), Entry, Moved, Seen, Open, WithHandles))
      return false;
  Seen.insert(I);
  Moved.push_back(I);
  return true;
}

/* Moves what computes the operands to the end of the entry block, if they can be computed there. */
static bool
HoistOperands(ArrayRef<Value *> Operands, BasicBlock &Entry, bool WithHandles = false) {
  SmallVector<Instruction *, 8> Moved;
  SmallPtrSet<Instruction *, 8> Seen, Open;
  for (auto *Operand : Operands)
    if (!IsAvailable(Operand, Entry, Moved, Seen, Open, WithHandles))
      return false;
  for (auto *I : Moved)
    I->moveBefore(Entry.getTerminator());
  return true;
}

/* Moves the derivative or LOD query to the end of the entry block, if its operands can be computed there. */
static bool
Hoist(CallInst &Call, BasicBlock &Entry, bool WithHandles) {
  SmallVector<Value *, 4> Operands(Call.args());
  if (!HoistOperands(Operands, Entry, WithHandles))
    return false;
  Call.moveBefore(Entry.getTerminator());
  return true;
}

/* The derivatives of addresses at the end of the entry block. Samples often share an address. */
class AddressGradients {
public:
  AddressGradients(BasicBlock &Entry) : Entry(Entry) {}

  /* X is null if the address cannot be computed there */
  struct Gradient {
    Value *Address, *X, *Y;
  };

  Gradient
  get(Value *Address) {
    for (auto &Known : Gradients)
      if (Known.Address == Address || IsSame(Known.Address, Address))
        return Known;
    if (!HoistOperands(Address, Entry))
      return {Address, nullptr, nullptr};
    IRBuilder<> Builder(Entry.getTerminator());
    AIRBuilder AIR(Builder, nulls());
    return Gradients.emplace_back(
        Gradient{Address, AIR.CreateDerivative(Address, false), AIR.CreateDerivative(Address, true)}
    );
  }

private:
  static bool
  IsSame(Value *A, Value *B) {
    auto *I = dyn_cast<Instruction>(A), *J = dyn_cast<Instruction>(B);
    return I && J && IsPure(*I) && I->isIdenticalTo(J);
  }

  BasicBlock &Entry;
  SmallVector<Gradient, 4> Gradients;
};

/* Whether all four lanes of the quad run the instruction. A helper lane counts as one. */
static Value *
IsWholeQuad(Instruction &I) {
  auto &Context = I.getContext();
  auto Attributes = AttributeList()
                        .addFnAttribute(Context, Attribute::Convergent)
                        .addFnAttribute(Context, Attribute::NoUnwind)
                        .addFnAttribute(Context, Attribute::WillReturn);
  IRBuilder<> Builder(&I);
  auto *Lanes = Builder.CreateCall(I.getModule()->getOrInsertFunction(
      "air.quad_active_threads_mask", FunctionType::get(Builder.getInt16Ty(), false), Attributes
  ));
  Lanes->setAttributes(Attributes);
  return Builder.CreateICmpEQ(Builder.CreateAnd(Lanes, 15), Builder.getInt16(15));
}

/* The same sample with gradients in front of the instruction, as AIRBuilder::CreateSampleGrad makes it. */
static CallInst *
SampleWithGradients(CallInst &Call, Value *X, Value *Y, Instruction *Before) {
  const unsigned Control = Call.arg_size() - 4;
  auto *Bias = Call.getArgOperand(Control + 1), *MinLOD = Call.getArgOperand(Control + 2);
  // in front of the control: whether there is an offset, and the offset. A cube has neither
  const bool HasOffset = Call.getArgOperand(Control - 2)->getType()->isIntegerTy(1);
  const unsigned Offset = HasOffset ? Control - 2 : Control;

  IRBuilder<> Builder(Before);
  AIRBuilder AIR(Builder, nulls());
  if (auto *Constant = dyn_cast<ConstantFP>(Bias); !Constant || !Constant->isZero()) {
    // a LOD is the logarithm of the gradients' length
    auto *Scale = AIR.CreateFPUnOp(AIRBuilder::exp2, Bias);
    if (auto *Vector = dyn_cast<FixedVectorType>(X->getType()))
      Scale = Builder.CreateVectorSplat(Vector->getNumElements(), Scale);
    X = Builder.CreateFMul(X, Scale);
    Y = Builder.CreateFMul(Y, Scale);
  }

  SmallVector<Value *, 12> Ops(Call.arg_begin(), Call.arg_begin() + Offset);
  Ops.append({X, Y, MinLOD});
  Ops.append(Call.arg_begin() + Offset, Call.arg_begin() + Control);
  Ops.push_back(Call.getArgOperand(Control + 3));
  SmallVector<Type *, 12> Tys;
  for (auto *Op : Ops)
    Tys.push_back(Op->getType());

  auto *Callee = Call.getCalledFunction();
  auto [Kind, Suffix] = Callee->getName().drop_front(StringRef("air.").size()).split('.');
  auto Attrs = Callee->getAttributes().removeFnAttribute(Call.getContext(), Attribute::Convergent);
  auto Fn = Call.getModule()->getOrInsertFunction(
      ("air." + Kind + "_grad." + Suffix).str(), FunctionType::get(Call.getType(), Tys, false), Attrs
  );
  return Builder.CreateCall(Fn, Ops);
}

/* Uses gradients for the sample if the quad is not whole, field by field of what a sample returns. */
static void
SampleByQuad(CallInst &Call, Value *IsWhole, Value *X, Value *Y) {
  Instruction *Whole, *Broken;
  SplitBlockAndInsertIfThenElse(IsWhole, &Call, &Whole, &Broken);
  auto *Behind = Call.getParent();
  auto *Gradient = SampleWithGradients(Call, X, Y, Broken);
  Call.moveBefore(Whole);

  SmallVector<ExtractValueInst *, 4> Extracts;
  for (auto *User : Call.users())
    Extracts.push_back(cast<ExtractValueInst>(User));
  for (auto *Extract : Extracts) {
    auto *Result = PHINode::Create(Extract->getType(), 2, "", &Behind->front());
    Extract->replaceAllUsesWith(Result);
    Extract->moveBefore(Whole);
    auto *Other = cast<ExtractValueInst>(Extract->clone());
    Other->setOperand(0, Gradient);
    Other->insertBefore(Broken);
    Result->addIncoming(Extract, Whole->getParent());
    Result->addIncoming(Other, Broken->getParent());
  }
}

PreservedAnalyses
HoistDerivativesPass::run(Function &F, FunctionAnalysisManager &AM) {
  /* A function of the module's own does not start with the whole quad, but where it is called. */
  if (F.isDeclaration() || F.hasLocalLinkage())
    return PreservedAnalyses::all();
  auto &Entry = F.getEntryBlock();
  SmallVector<CallInst *, 8> Calls;
  for (auto &I : instructions(F))
    if (auto *Call = dyn_cast<CallInst>(&I); Call && Call->getParent() != &Entry) {
      auto LOD = GetImplicitLOD(*Call);
      if (IsDerivative(*Call) || (LOD.Address && IsInput(Call->getArgOperand(LOD.Address))))
        Calls.push_back(Call);
    }
  if (Calls.empty())
    return PreservedAnalyses::all();
  auto &PostDominators = AM.getResult<PostDominatorTreeAnalysis>(F);
  auto &Loops = AM.getResult<LoopAnalysis>(F);
  erase_if(Calls, [&](CallInst *Call) {
    auto *BB = Call->getParent();
    return PostDominators.dominates(BB, &Entry) && !Loops.getLoopFor(BB);
  });
  AddressGradients Gradients(Entry);
  bool Changed = false;
  SmallVector<std::tuple<CallInst *, Value *, Value *>, 8> Samples;
  for (auto *Call : Calls) {
    auto LOD = GetImplicitLOD(*Call);
    if (!LOD.Address || LOD.IsQuery) {
      Changed |= Hoist(*Call, Entry, LOD.IsQuery);
      continue;
    }
    if (!all_of(Call->users(), [](User *User) { return isa<ExtractValueInst>(User); }))
      continue;
    if (auto [_, X, Y] = Gradients.get(Call->getArgOperand(LOD.Address)); X)
      Samples.emplace_back(Call, X, Y);
  }
  /* The lanes are the same in all of a block, which each sample splits. */
  DenseMap<BasicBlock *, Value *> WholeIn;
  SmallVector<Value *, 8> Whole;
  for (auto [Call, _, __] : Samples) {
    auto &Known = WholeIn[Call->getParent()];
    if (!Known)
      Known = IsWholeQuad(*Call);
    Whole.push_back(Known);
  }
  for (auto [Sample, IsWhole] : zip(Samples, Whole)) {
    auto [Call, X, Y] = Sample;
    SampleByQuad(*Call, IsWhole, X, Y);
  }
  if (!Samples.empty())
    return PreservedAnalyses::none();
  if (!Changed)
    return PreservedAnalyses::all();
  PreservedAnalyses Preserved;
  Preserved.preserveSet<CFGAnalyses>();
  return Preserved;
}

} // namespace llvm::air
