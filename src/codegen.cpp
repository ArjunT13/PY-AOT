// codegen.cpp — lowers the checked tree to LLVM IR.
#include <cstdint>
#include <limits>
#include <map>
#include <string>

#include <llvm/IR/Constants.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/Casting.h>

#include "ast.h"

class CodeGen {
public:
    CodeGen(llvm::Module& module, const VarTable& vars, llvm::DISubprogram* debugScope)
        : ctx_(module.getContext()), module_(module), b_(ctx_), vars_(vars), debugScope_(debugScope) {}

    void emitProgram(BlockStmt& program);

    llvm::IRBuilder<>& b() { return b_; }
    llvm::Type* llvmType(Ty t);
    llvm::Value* convert(llvm::Value* v, Ty from, Ty to);
    llvm::Value* truth(llvm::Value* v, Ty t);

    struct Storage {
        const VarInfo* info;
        llvm::AllocaInst* value;    // scalar value, or pointer to the array data
        llvm::AllocaInst* length;   // arrays: element count
        llvm::AllocaInst* defined;  // only if some read is checked at run time
    };
    Storage& var(const std::string& name) { return storage_.at(name); }
    void markDefined(const std::string& name);
    void checkDefined(const std::string& name, int line);

    llvm::Value* elementPointer(const std::string& name, llvm::Value* index, bool nonNegative);

    llvm::FunctionCallee runtimeFunction(const char* name, llvm::Type* ret, llvm::ArrayRef<llvm::Type*> params,
                                         bool noReturn = false);
    
    void emitFatal(const std::string& message, int line);
    llvm::BasicBlock* newBlock(const char* name) { return llvm::BasicBlock::Create(ctx_, name, fn_); }
    void setLocation(int line);

private:
    llvm::AllocaInst* createSlot(llvm::Type* type, const std::string& name);

    llvm::LLVMContext& ctx_;
    llvm::Module& module_;
    llvm::IRBuilder<> b_;
    const VarTable& vars_;
    llvm::DISubprogram* debugScope_;
    std::map<std::string, Storage> storage_;
    llvm::Function* fn_ = nullptr;
    llvm::BasicBlock* entryBlock_ = nullptr;
};

void generateIR(BlockStmt& program, const VarTable& vars, llvm::Module& module, llvm::DISubprogram* debugScope) {
    CodeGen cg(module, vars, debugScope);
    cg.emitProgram(program);
}

llvm::Type* CodeGen::llvmType(Ty t) {
    switch (t) {
        case Ty::Int:   return b_.getInt64Ty();
        case Ty::Float: return b_.getDoubleTy();
        case Ty::Bool:  return b_.getInt1Ty();
        case Ty::Str:   return b_.getPtrTy();
        case Ty::Unknown: break;
    }
    return nullptr;
}

void CodeGen::setLocation(int line) {
    if (debugScope_)
        b_.SetCurrentDebugLocation(llvm::DILocation::get(ctx_, static_cast<unsigned>(line), 0, debugScope_));
}

llvm::AllocaInst* CodeGen::createSlot(llvm::Type* type, const std::string& name) {
    llvm::IRBuilder<> entry(entryBlock_, entryBlock_->getTerminator()->getIterator());
    llvm::AllocaInst* slot = entry.CreateAlloca(type, nullptr, name);
    entry.CreateStore(llvm::Constant::getNullValue(type), slot);
    return slot;
}

void CodeGen::markDefined(const std::string& name) {
    Storage& s = var(name);
    if (s.defined) b_.CreateStore(b_.getTrue(), s.defined);
}

void CodeGen::checkDefined(const std::string& name, int line) {
    Storage& s = var(name);
    llvm::BasicBlock* fail = newBlock("undefined");
    llvm::BasicBlock* ok = newBlock("defined");
    b_.CreateCondBr(b_.CreateLoad(b_.getInt1Ty(), s.defined, name + ".isdef"), ok, fail);
    b_.SetInsertPoint(fail);
    emitFatal("NameError: name '" + name + "' is not defined", line);
    b_.SetInsertPoint(ok);
}

llvm::Value* CodeGen::convert(llvm::Value* v, Ty from, Ty to) {
    if (from == to) return v;
    if (from == Ty::Bool)
        return to == Ty::Float ? b_.CreateUIToFP(v, b_.getDoubleTy()) : b_.CreateZExt(v, b_.getInt64Ty());
    return b_.CreateSIToFP(v, b_.getDoubleTy(), "itof");  // int -> float
}

llvm::Value* CodeGen::truth(llvm::Value* v, Ty t) {
    if (t == Ty::Bool) return v;
    if (t == Ty::Int) return b_.CreateICmpNE(v, b_.getInt64(0), "tobool");
    return b_.CreateFCmpUNE(v, llvm::ConstantFP::get(v->getType(), 0.0), "tobool");
}

llvm::Value* CodeGen::elementPointer(const std::string& name, llvm::Value* index, bool nonNegative) {
    Storage& s = var(name);
    llvm::Value* position = index;
    if (!nonNegative) {
        llvm::Value* length = b_.CreateLoad(b_.getInt64Ty(), s.length, name + ".len");
        llvm::Value* isNegative = b_.CreateICmpSLT(index, b_.getInt64(0), "isneg");
        position = b_.CreateSelect(isNegative, b_.CreateAdd(index, length, "wrapped"), index, "idx");
    }
    llvm::Value* data = b_.CreateLoad(b_.getPtrTy(), s.value, name + ".data");
    return b_.CreateGEP(llvmType(s.info->type), data, position, "elem.addr");
}

llvm::FunctionCallee CodeGen::runtimeFunction(const char* name, llvm::Type* ret, llvm::ArrayRef<llvm::Type*> params,
                                              bool noReturn) {
    llvm::FunctionCallee callee = module_.getOrInsertFunction(name, llvm::FunctionType::get(ret, params, false));
    if (noReturn)
        if (auto* fn = llvm::dyn_cast<llvm::Function>(callee.getCallee())) fn->addFnAttr(llvm::Attribute::NoReturn);
    return callee;
}

void CodeGen::emitFatal(const std::string& message, int line) {
    llvm::FunctionCallee fatal =
        runtimeFunction("rt_fatal", b_.getVoidTy(), {b_.getPtrTy(), b_.getInt64Ty()}, /*noReturn=*/true);
    b_.CreateCall(fatal, {b_.CreateGlobalString(message, "err.msg"), b_.getInt64(line)});
    b_.CreateUnreachable();
}

void CodeGen::emitProgram(BlockStmt& program) {
    fn_ = llvm::Function::Create(llvm::FunctionType::get(b_.getInt32Ty(), false), llvm::Function::ExternalLinkage,
                                 kEntryFunction, module_);
    if (debugScope_) fn_->setSubprogram(debugScope_);
    entryBlock_ = newBlock("entry");
    llvm::BasicBlock* body = newBlock("body");
    b_.SetInsertPoint(entryBlock_);
    b_.CreateBr(body);

    for (const auto& [name, info] : vars_) {
        Storage s{&info, nullptr, nullptr, nullptr};
        if (info.isArray) {
            s.value = createSlot(b_.getPtrTy(), name + ".data");
            s.length = createSlot(b_.getInt64Ty(), name + ".len");
        } else {
            s.value = createSlot(llvmType(info.type), name);
        }
        if (info.needsDefinedFlag) s.defined = createSlot(b_.getInt1Ty(), name + ".defined");
        storage_.emplace(name, s);
    }

    b_.SetInsertPoint(body);
    program.codegen(*this);

    // Free the arrays still allocated when the program ends.
    setLocation(0);
    llvm::FunctionCallee freeFn = runtimeFunction("free", b_.getVoidTy(), {b_.getPtrTy()});
    for (const auto& [name, s] : storage_)
        if (s.info->isArray) b_.CreateCall(freeFn, {b_.CreateLoad(b_.getPtrTy(), s.value, name + ".data")});
    b_.CreateRet(b_.getInt32(0));
}


// Expressions
llvm::Value* IntLiteral::codegen(CodeGen& cg) { return cg.b().getInt64(static_cast<uint64_t>(value_)); }

llvm::Value* FloatLiteral::codegen(CodeGen& cg) { return llvm::ConstantFP::get(cg.b().getDoubleTy(), value_); }

llvm::Value* BoolLiteral::codegen(CodeGen& cg) { return cg.b().getInt1(value_); }

llvm::Value* StringLiteral::codegen(CodeGen& cg) { return cg.b().CreateGlobalString(value_, "str"); }

llvm::Value* VariableRef::codegen(CodeGen& cg) {
    if (checkDefined_) cg.checkDefined(name_, line());
    return cg.b().CreateLoad(cg.llvmType(type_), cg.var(name_).value, name_);
}

llvm::Value* ArrayIndex::codegen(CodeGen& cg) {
    if (checkDefined_) cg.checkDefined(name_, line());
    llvm::Value* index = index_->codegen(cg);
    return cg.b().CreateLoad(cg.llvmType(type_), cg.elementPointer(name_, index, indexNonNegative_),
                             name_ + ".elem");
}

llvm::Value* CallExpr::codegen(CodeGen& cg) {
    llvm::IRBuilder<>& b = cg.b();
    llvm::Type* ptr = b.getPtrTy();
    llvm::Type* i64 = b.getInt64Ty();
    llvm::Type* f64 = b.getDoubleTy();
    llvm::Value* line64 = b.getInt64(line());

    if (builtin_ == Builtin::Len) {
        const std::string& name = args_[0]->asVariableRef()->name();
        if (checkDefined_) cg.checkDefined(name, line());
        return b.CreateLoad(i64, cg.var(name).length, name + ".len");
    }
    if (builtin_ == Builtin::Input) {
        llvm::Value* prompt =
            args_.empty() ? llvm::ConstantPointerNull::get(b.getPtrTy()) : args_[0]->codegen(cg);
        return b.CreateCall(cg.runtimeFunction("rt_input", ptr, {ptr, i64}), {prompt, line64}, "input");
    }

    Expr& arg = *args_[0];
    llvm::Value* v = arg.codegen(cg);
    const Ty from = arg.type();
    if (builtin_ == Builtin::Int) {
        switch (from) {
            case Ty::Int:  return v;
            case Ty::Bool: return b.CreateZExt(v, i64);
            case Ty::Str:  return b.CreateCall(cg.runtimeFunction("rt_str_to_int", i64, {ptr, i64}), {v, line64});
            default:  // float: truncate toward zero, with Python's errors for nan and inf
                return b.CreateCall(cg.runtimeFunction("rt_float_to_int", i64, {f64, i64}), {v, line64});
        }
    }
    if (from == Ty::Str) return b.CreateCall(cg.runtimeFunction("rt_str_to_float", f64, {ptr, i64}), {v, line64});
    return cg.convert(v, from, Ty::Float);
}

llvm::Value* UnaryMinus::codegen(CodeGen& cg) {
    llvm::Value* v = operand_->codegen(cg);
    return type_ == Ty::Int ? cg.b().CreateNeg(v, "neg") : cg.b().CreateFNeg(v, "fneg");
}

llvm::Value* NotExpr::codegen(CodeGen& cg) {
    llvm::Value* v = operand_->codegen(cg);
    return cg.b().CreateNot(cg.truth(v, operand_->type()), "not");
}

llvm::Value* BinaryArith::codegen(CodeGen& cg) {
    llvm::IRBuilder<>& b = cg.b();
    llvm::Value* l = cg.convert(lhs_->codegen(cg), lhs_->type(), type_);
    llvm::Value* r = cg.convert(rhs_->codegen(cg), rhs_->type(), type_);
    if (type_ == Ty::Int) {  // wraps around on overflow
        switch (op_) {
            case ArithOp::Add: return b.CreateAdd(l, r, "add");
            case ArithOp::Sub: return b.CreateSub(l, r, "sub");
            case ArithOp::Mul: return b.CreateMul(l, r, "mul");
            case ArithOp::Div: break;  // int / int has type float
        }
    }
    switch (op_) {
        case ArithOp::Add: return b.CreateFAdd(l, r, "fadd");
        case ArithOp::Sub: return b.CreateFSub(l, r, "fsub");
        case ArithOp::Mul: return b.CreateFMul(l, r, "fmul");
        case ArithOp::Div: return b.CreateFDiv(l, r, "fdiv");  // x / 0.0 is inf or nan
    }
    return nullptr;
}

llvm::Value* Compare::codegen(CodeGen& cg) {
    llvm::IRBuilder<>& b = cg.b();
    llvm::Value* l = cg.convert(lhs_->codegen(cg), lhs_->type(), operandType_);
    llvm::Value* r = cg.convert(rhs_->codegen(cg), rhs_->type(), operandType_);
    if (operandType_ != Ty::Float) {
        switch (op_) {
            case CmpOp::Eq: return b.CreateICmpEQ(l, r, "cmp");
            case CmpOp::Ne: return b.CreateICmpNE(l, r, "cmp");
            case CmpOp::Lt: return b.CreateICmpSLT(l, r, "cmp");
            case CmpOp::Gt: return b.CreateICmpSGT(l, r, "cmp");
            case CmpOp::Le: return b.CreateICmpSLE(l, r, "cmp");
            case CmpOp::Ge: return b.CreateICmpSGE(l, r, "cmp");
        }
    }
    switch (op_) {
        case CmpOp::Eq: return b.CreateFCmpOEQ(l, r, "fcmp");
        case CmpOp::Ne: return b.CreateFCmpUNE(l, r, "fcmp");
        case CmpOp::Lt: return b.CreateFCmpOLT(l, r, "fcmp");
        case CmpOp::Gt: return b.CreateFCmpOGT(l, r, "fcmp");
        case CmpOp::Le: return b.CreateFCmpOLE(l, r, "fcmp");
        case CmpOp::Ge: return b.CreateFCmpOGE(l, r, "fcmp");
    }
    return nullptr;
}

llvm::Value* Logical::codegen(CodeGen& cg) {
    llvm::IRBuilder<>& b = cg.b();
    const bool isAnd = (op_ == LogicOp::And);
    llvm::Value* l = lhs_->codegen(cg);
    llvm::BasicBlock* lhsEnd = b.GetInsertBlock();
    llvm::BasicBlock* rhsBlock = cg.newBlock(isAnd ? "and.rhs" : "or.rhs");
    llvm::BasicBlock* merge = cg.newBlock(isAnd ? "and.end" : "or.end");
    if (isAnd) b.CreateCondBr(l, rhsBlock, merge);
    else b.CreateCondBr(l, merge, rhsBlock);

    b.SetInsertPoint(rhsBlock);
    llvm::Value* r = rhs_->codegen(cg);
    llvm::BasicBlock* rhsEnd = b.GetInsertBlock();
    b.CreateBr(merge);

    b.SetInsertPoint(merge);
    llvm::PHINode* phi = b.CreatePHI(b.getInt1Ty(), 2, isAnd ? "and" : "or");
    phi->addIncoming(b.getInt1(!isAnd), lhsEnd);
    phi->addIncoming(r, rhsEnd);
    return phi;
}


// Statements
void BlockStmt::codegen(CodeGen& cg) {
    for (auto& s : stmts_) {
        cg.setLocation(s->line());
        s->codegen(cg);
    }
}

void ExprStmt::codegen(CodeGen& cg) { expr_->codegen(cg); }

void AssignStmt::codegen(CodeGen& cg) {
    llvm::Value* v = value_->codegen(cg);
    CodeGen::Storage& s = cg.var(name_);
    cg.b().CreateStore(cg.convert(v, value_->type(), s.info->type), s.value);
    cg.markDefined(name_);
}

void ArrayAllocStmt::codegen(CodeGen& cg) {
    llvm::IRBuilder<>& b = cg.b();
    CodeGen::Storage& s = cg.var(name_);
    llvm::Type* elemType = cg.llvmType(s.info->type);
    llvm::Type* i64 = b.getInt64Ty();
    const uint64_t elemSize = b.GetInsertBlock()->getModule()->getDataLayout().getTypeAllocSize(elemType);

    llvm::Value* init = cg.convert(init_->codegen(cg), init_->type(), s.info->type);
    llvm::Value* size = size_->codegen(cg);

    llvm::Value* zero = b.getInt64(0);
    llvm::Value* count = b.CreateSelect(b.CreateICmpSLT(size, zero), zero, size, "count");

    llvm::BasicBlock* tooLarge = cg.newBlock("alloc.toolarge");
    llvm::BasicBlock* doAlloc = cg.newBlock("alloc");
    const int64_t maxCount = std::numeric_limits<int64_t>::max() / static_cast<int64_t>(elemSize);
    b.CreateCondBr(b.CreateICmpSGT(count, b.getInt64(maxCount)), tooLarge, doAlloc);
    b.SetInsertPoint(tooLarge);
    cg.emitFatal("MemoryError", line());

    b.SetInsertPoint(doAlloc);
    b.CreateCall(cg.runtimeFunction("free", b.getVoidTy(), {b.getPtrTy()}),
                 {b.CreateLoad(b.getPtrTy(), s.value, name_ + ".old")});
    llvm::Value* bytes = b.CreateMul(count, b.getInt64(elemSize), "bytes", /*HasNUW=*/true);
    llvm::Value* request = b.CreateSelect(b.CreateICmpEQ(bytes, zero), b.getInt64(1), bytes, "request");
    llvm::Value* data = b.CreateCall(cg.runtimeFunction("malloc", b.getPtrTy(), {i64}), {request}, name_ + ".data");

    llvm::BasicBlock* oom = cg.newBlock("alloc.oom");
    llvm::BasicBlock* fillCond = cg.newBlock("fill.cond");
    llvm::BasicBlock* fillBody = cg.newBlock("fill.body");
    llvm::BasicBlock* fillEnd = cg.newBlock("fill.end");
    b.CreateCondBr(b.CreateIsNull(data), oom, fillCond);
    b.SetInsertPoint(oom);
    cg.emitFatal("MemoryError", line());

    b.SetInsertPoint(fillCond);
    llvm::PHINode* j = b.CreatePHI(i64, 2, "j");
    j->addIncoming(zero, doAlloc);
    b.CreateCondBr(b.CreateICmpSLT(j, count), fillBody, fillEnd);
    b.SetInsertPoint(fillBody);
    b.CreateStore(init, b.CreateGEP(elemType, data, j, "fill.addr"));
    // j < count <= INT64_MAX, to avoid overflow.
    j->addIncoming(b.CreateAdd(j, b.getInt64(1), "j.next", /*HasNUW=*/true, /*HasNSW=*/true), fillBody);
    b.CreateBr(fillCond);

    b.SetInsertPoint(fillEnd);
    b.CreateStore(data, s.value);
    b.CreateStore(count, s.length);
    cg.markDefined(name_);
}

void ArrayStoreStmt::codegen(CodeGen& cg) {
    llvm::Value* value = value_->codegen(cg);  // Python evaluates the value first
    if (checkDefined_) cg.checkDefined(name_, line());
    llvm::Value* index = index_->codegen(cg);
    CodeGen::Storage& s = cg.var(name_);
    cg.b().CreateStore(cg.convert(value, value_->type(), s.info->type),
                       cg.elementPointer(name_, index, indexNonNegative_));
}

void PrintStmt::codegen(CodeGen& cg) {
    llvm::IRBuilder<>& b = cg.b();
    llvm::Type* voidTy = b.getVoidTy();
    for (size_t i = 0; i < args_.size(); ++i) {
        llvm::Value* v = args_[i]->codegen(cg);
        if (i > 0) b.CreateCall(cg.runtimeFunction("rt_print_space", voidTy, {}), {});
        switch (args_[i]->type()) {
            case Ty::Int:
                b.CreateCall(cg.runtimeFunction("rt_print_int", voidTy, {b.getInt64Ty()}), {v});
                break;
            case Ty::Float:
                b.CreateCall(cg.runtimeFunction("rt_print_float", voidTy, {b.getDoubleTy()}), {v});
                break;
            case Ty::Bool:
                b.CreateCall(cg.runtimeFunction("rt_print_bool", voidTy, {b.getInt32Ty()}),
                             {b.CreateZExt(v, b.getInt32Ty())});
                break;
            default:
                b.CreateCall(cg.runtimeFunction("rt_print_str", voidTy, {b.getPtrTy()}), {v});
                break;
        }
    }
    b.CreateCall(cg.runtimeFunction("rt_print_newline", voidTy, {}), {});
}

void IfStmt::codegen(CodeGen& cg) {
    llvm::IRBuilder<>& b = cg.b();
    llvm::Value* c = cg.truth(cond_->codegen(cg), cond_->type());
    llvm::BasicBlock* thenBlock = cg.newBlock("if.then");
    llvm::BasicBlock* elseBlock = else_ ? cg.newBlock("if.else") : nullptr;
    llvm::BasicBlock* merge = cg.newBlock("if.end");
    b.CreateCondBr(c, thenBlock, elseBlock ? elseBlock : merge);

    b.SetInsertPoint(thenBlock);
    then_->codegen(cg);
    cg.setLocation(line());
    b.CreateBr(merge);
    if (else_) {
        b.SetInsertPoint(elseBlock);
        else_->codegen(cg);
        cg.setLocation(line());
        b.CreateBr(merge);
    }
    b.SetInsertPoint(merge);
}

void WhileStmt::codegen(CodeGen& cg) {
    llvm::IRBuilder<>& b = cg.b();
    llvm::BasicBlock* condBlock = cg.newBlock("while.cond");
    llvm::BasicBlock* body = cg.newBlock("while.body");
    llvm::BasicBlock* done = cg.newBlock("while.end");
    b.CreateBr(condBlock);

    b.SetInsertPoint(condBlock);
    b.CreateCondBr(cg.truth(cond_->codegen(cg), cond_->type()), body, done);

    b.SetInsertPoint(body);
    body_->codegen(cg);
    cg.setLocation(line());
    b.CreateBr(condBlock);
    b.SetInsertPoint(done);
}

void ForRangeStmt::codegen(CodeGen& cg) {
    llvm::IRBuilder<>& b = cg.b();
    llvm::Value* stop = stop_->codegen(cg);
    CodeGen::Storage& var = cg.var(var_);

    llvm::BasicBlock* preheader = b.GetInsertBlock();
    llvm::BasicBlock* condBlock = cg.newBlock("for.cond");
    llvm::BasicBlock* body = cg.newBlock("for.body");
    llvm::BasicBlock* done = cg.newBlock("for.end");
    b.CreateBr(condBlock);

    b.SetInsertPoint(condBlock);
    llvm::PHINode* counter = b.CreatePHI(b.getInt64Ty(), 2, var_ + ".iv");
    counter->addIncoming(b.getInt64(0), preheader);
    b.CreateCondBr(b.CreateICmpSLT(counter, stop), body, done);

    b.SetInsertPoint(body);
    b.CreateStore(counter, var.value);
    cg.markDefined(var_);
    body_->codegen(cg);
    cg.setLocation(line());
    // counter < stop <= INT64_MAX, to avoid overflow.
    llvm::Value* next = b.CreateAdd(counter, b.getInt64(1), var_ + ".next", /*HasNUW=*/true, /*HasNSW=*/true);
    counter->addIncoming(next, b.GetInsertBlock());
    b.CreateBr(condBlock);

    b.SetInsertPoint(done);
}
