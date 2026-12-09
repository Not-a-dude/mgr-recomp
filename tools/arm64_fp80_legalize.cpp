// Lower numeric x87 extended80 operations to integer-ABI SoftFloat adapters.
#include <llvm/IR/Constants.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/IRReader/IRReader.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/raw_ostream.h>

#include <map>
#include <string>
#include <vector>
#include "../runtime/arm64/x87_tags.h"

static llvm::Value *Bits(llvm::IRBuilder<> &ir, llvm::Value *value) {
  return ir.CreateZExt(ir.CreateBitCast(value, ir.getIntNTy(80)), ir.getInt128Ty());
}

static llvm::Value *Extended(llvm::IRBuilder<> &ir, llvm::Value *value) {
  return ir.CreateBitCast(ir.CreateTrunc(value, ir.getIntNTy(80)),
                          llvm::Type::getX86_FP80Ty(ir.getContext()));
}

static llvm::Value *State(llvm::IRBuilder<> &ir, llvm::Function *function) {
  if (function->getName().starts_with("sub_") && !function->arg_empty() &&
      function->getArg(0)->getType()->isPointerTy()) return function->getArg(0);
  return llvm::ConstantPointerNull::get(ir.getPtrTy());
}

static llvm::Value *Call(llvm::IRBuilder<> &ir, llvm::Module &module,
                         llvm::StringRef name, llvm::Type *result,
                         llvm::ArrayRef<llvm::Value *> arguments) {
  std::vector<llvm::Type *> types;
  for (auto argument : arguments) types.push_back(argument->getType());
  auto function = module.getOrInsertFunction(name,
      llvm::FunctionType::get(result, types, false));
  return ir.CreateCall(function, arguments);
}

int main(int argc, char **argv) {
  if (argc != 3) {
    llvm::errs() << "Usage: arm64-fp80-legalize input.bc output.bc\n";
    return 1;
  }
  llvm::LLVMContext context;
  llvm::SMDiagnostic diagnostic;
  auto module = llvm::parseIRFile(argv[1], diagnostic, context);
  if (!module) { diagnostic.print(argv[0], llvm::errs()); return 1; }
  std::vector<llvm::Instruction *> instructions;
  for (auto &function : *module) for (auto &block : function) for (auto &instruction : block) {
    instructions.push_back(&instruction);
  }
  unsigned changed = 0, tag_updates = 0;
  for (auto instruction : instructions) {
    llvm::IRBuilder<> ir(instruction);
    auto state = State(ir, instruction->getFunction());
    if (auto store = llvm::dyn_cast<llvm::StoreInst>(instruction)) {
      int64_t offset = 0;
      auto base = llvm::GetPointerBaseWithConstantOffset(
          store->getPointerOperand(), offset, module->getDataLayout());
      auto opcode = llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand());
      if (base == state && offset == 2774 && opcode &&
          store->getValueOperand()->getType()->isIntegerTy(16) &&
          mgr::arm64::x87_tag_action(uint16_t(opcode->getZExtValue())) !=
              mgr::arm64::X87TagAction::None) {
        llvm::IRBuilder<> after(store->getNextNode());
        Call(after, *module, "__mgr_x87_instruction_tags", after.getVoidTy(),
             {state, after.getInt32(uint32_t(opcode->getZExtValue()))});
        ++tag_updates;
      }
    }
    llvm::Value *replacement = nullptr;
    const bool result80 = instruction->getType()->isX86_FP80Ty();
    auto first80 = instruction->getNumOperands() && instruction->getOperand(0)->getType()->isX86_FP80Ty();
    if (auto operation = llvm::dyn_cast<llvm::BinaryOperator>(instruction); operation && result80) {
      const std::map<unsigned, std::string> names = {
          {llvm::Instruction::FAdd, "add"}, {llvm::Instruction::FSub, "sub"},
          {llvm::Instruction::FMul, "mul"}, {llvm::Instruction::FDiv, "div"},
          {llvm::Instruction::FRem, "rem"}};
      auto found = names.find(operation->getOpcode());
      if (found != names.end()) replacement = Extended(ir, Call(ir, *module,
          "__mgr_ext80_" + found->second, ir.getInt128Ty(),
          {state, Bits(ir, operation->getOperand(0)), Bits(ir, operation->getOperand(1))}));
    } else if (auto comparison = llvm::dyn_cast<llvm::FCmpInst>(instruction); comparison && first80) {
      replacement = ir.CreateICmpNE(Call(ir, *module, "__mgr_ext80_cmp", ir.getInt32Ty(),
          {state, Bits(ir, comparison->getOperand(0)), Bits(ir, comparison->getOperand(1)),
           ir.getInt32(comparison->getPredicate())}), ir.getInt32(0));
    } else if (instruction->getOpcode() == llvm::Instruction::FNeg && result80) {
      auto bits = ir.CreateBitCast(instruction->getOperand(0), ir.getIntNTy(80));
      replacement = ir.CreateBitCast(ir.CreateXor(bits,
          llvm::ConstantInt::get(context, llvm::APInt::getOneBitSet(80, 79))), instruction->getType());
    } else if (auto conversion = llvm::dyn_cast<llvm::CastInst>(instruction)) {
      auto value = conversion->getOperand(0);
      if (conversion->getOpcode() == llvm::Instruction::FPTrunc && first80) {
        auto name = conversion->getType()->isFloatTy() ? "__mgr_ext80_to_f32" :
                    conversion->getType()->isDoubleTy() ? "__mgr_ext80_to_f64" : nullptr;
        if (name) replacement = Call(ir, *module, name, conversion->getType(), {state, Bits(ir, value)});
      } else if (conversion->getOpcode() == llvm::Instruction::FPExt && result80) {
        auto name = value->getType()->isFloatTy() ? "__mgr_f32_to_ext80" :
                    value->getType()->isDoubleTy() ? "__mgr_f64_to_ext80" : nullptr;
        if (name) replacement = Extended(ir, Call(ir, *module, name, ir.getInt128Ty(), {state, value}));
      } else if ((conversion->getOpcode() == llvm::Instruction::SIToFP ||
                  conversion->getOpcode() == llvm::Instruction::UIToFP) && result80 &&
                 value->getType()->getIntegerBitWidth() <= 64) {
        bool signed_value = conversion->getOpcode() == llvm::Instruction::SIToFP;
        auto wide = signed_value ? ir.CreateSExtOrTrunc(value, ir.getInt64Ty()) :
                                   ir.CreateZExtOrTrunc(value, ir.getInt64Ty());
        replacement = Extended(ir, Call(ir, *module,
            signed_value ? "__mgr_i64_to_ext80" : "__mgr_u64_to_ext80", ir.getInt128Ty(), {state, wide}));
      } else if ((conversion->getOpcode() == llvm::Instruction::FPToSI ||
                  conversion->getOpcode() == llvm::Instruction::FPToUI) && first80 &&
                 conversion->getType()->getIntegerBitWidth() <= 64) {
        auto wide = Call(ir, *module, conversion->getOpcode() == llvm::Instruction::FPToSI ?
            "__mgr_ext80_to_i64" : "__mgr_ext80_to_u64", ir.getInt64Ty(), {state, Bits(ir, value)});
        replacement = ir.CreateTruncOrBitCast(wide, conversion->getType());
      }
    } else if (auto call = llvm::dyn_cast<llvm::CallInst>(instruction); call && (result80 || first80)) {
      auto function = call->getCalledFunction();
      if (function && function->getName() == "llvm.is.fpclass.f80") {
        replacement = ir.CreateICmpNE(Call(ir, *module, "__mgr_ext80_class", ir.getInt32Ty(),
            {Bits(ir, call->getArgOperand(0)), call->getArgOperand(1)}), ir.getInt32(0));
      } else if (function && (function->getName() == "llvm.fabs.f80" || function->getName() == "fabsl")) {
        auto bits = ir.CreateBitCast(call->getArgOperand(0), ir.getIntNTy(80));
        replacement = ir.CreateBitCast(ir.CreateAnd(bits,
            llvm::ConstantInt::get(context, llvm::APInt::getLowBitsSet(80, 79))), call->getType());
      } else if (function && (function->getName() == "llvm.sqrt.f80" || function->getName() == "sqrtl")) {
        replacement = Extended(ir, Call(ir, *module, "__mgr_ext80_sqrt", ir.getInt128Ty(),
            {state, Bits(ir, call->getArgOperand(0))}));
      } else if (function) {
        const std::map<std::string, unsigned> rounds = {{"llvm.ceil.f80", 1}, {"llvm.floor.f80", 2},
            {"llvm.trunc.f80", 3}, {"llvm.round.f80", 4}, {"llvm.roundeven.f80", 5},
            {"llvm.rint.f80", 0}, {"llvm.nearbyint.f80", 0}, {"ceill", 1}, {"floorl", 2},
            {"truncl", 3}, {"roundl", 4}, {"rintl", 0}, {"nearbyintl", 0}};
        if (auto found = rounds.find(function->getName().str()); found != rounds.end()) {
          replacement = Extended(ir, Call(ir, *module, "__mgr_ext80_round", ir.getInt128Ty(),
              {state, Bits(ir, call->getArgOperand(0)), ir.getInt32(found->second)}));
        } else {
          const std::map<std::string, std::string> math = {
              {"atanl", "atan"}, {"asinl", "asin"}, {"acosl", "acos"}, {"tanl", "tan"},
              {"sinl", "sin"}, {"cosl", "cos"}, {"sinhl", "sinh"}, {"coshl", "cosh"},
              {"tanhl", "tanh"}, {"expl", "exp"}, {"exp2l", "exp2"}, {"logl", "log"},
              {"log2l", "log2"}, {"log10l", "log10"}, {"atan2l", "atan2"}, {"powl", "pow"},
              {"hypotl", "hypot"}, {"fmodl", "rem"}, {"remainderl", "remainder"},
              {"llvm.sin.f80", "sin"}, {"llvm.cos.f80", "cos"},
              {"llvm.exp.f80", "exp"}, {"llvm.exp2.f80", "exp2"}, {"llvm.log.f80", "log"},
              {"llvm.log2.f80", "log2"}, {"llvm.log10.f80", "log10"}, {"llvm.pow.f80", "pow"}};
          if (auto found = math.find(function->getName().str()); found != math.end()) {
            std::vector<llvm::Value *> arguments{state};
            for (auto &argument : call->args()) arguments.push_back(Bits(ir, argument));
            replacement = Extended(ir, Call(ir, *module, "__mgr_ext80_" + found->second,
                                             ir.getInt128Ty(), arguments));
          }
        }
      }
    }
    if (replacement) {
      instruction->replaceAllUsesWith(replacement);
      instruction->eraseFromParent();
      ++changed;
    }
  }
  // Reject unsupported numerical operations rather than losing precision.
  for (auto &function : *module) for (auto &block : function) for (auto &instruction : block) {
    bool fp80 = instruction.getType()->isX86_FP80Ty();
    for (auto &operand : instruction.operands()) fp80 |= operand->getType()->isX86_FP80Ty();
    if (!fp80) continue;
    switch (instruction.getOpcode()) {
      case llvm::Instruction::Load: case llvm::Instruction::Store:
      case llvm::Instruction::BitCast: case llvm::Instruction::PHI:
      case llvm::Instruction::Select: case llvm::Instruction::Freeze: break;
      default:
        llvm::errs() << "Unsupported extended80 operation remains: " << instruction << '\n';
        return 1;
    }
  }
  if (llvm::verifyModule(*module, &llvm::errs())) return 1;
  std::error_code error;
  llvm::raw_fd_ostream output(argv[2], error, llvm::sys::fs::OF_None);
  if (error) { llvm::errs() << error.message() << '\n'; return 1; }
  llvm::WriteBitcodeToFile(*module, output);
  llvm::outs() << "Legalized " << changed << " extended80 operations; "
               << tag_updates << " x87 physical-tag updates\n";
}
