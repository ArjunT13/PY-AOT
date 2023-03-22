// sema.cpp — semantic analysis: name resolution, type inference and checking, definite assignment, and the range analysis of array indices.
#include <set>
#include <string>

#include "ast.h"

const char* tyName(Ty t) {
    switch (t) {
        case Ty::Int:   return "int";
        case Ty::Float: return "float";
        case Ty::Bool:  return "bool";
        case Ty::Str:   return "str";
        case Ty::Unknown: break;
    }
    return "<unknown>";
}

namespace {

using NameSet = std::set<std::string>;

Ty join(Ty a, Ty b) {
    if (a == Ty::Unknown) return b;
    if (b == Ty::Unknown || a == b) return a;
    if (isNumeric(a) && isNumeric(b)) return Ty::Float;
    return a;  // incompatible: the checking pass reports it
}

bool assignable(Ty value, Ty target) { return value == target || (value == Ty::Int && target == Ty::Float); }

NameSet intersect(const NameSet& a, const NameSet& b) {
    NameSet both;
    for (const auto& name : a)
        if (b.count(name)) both.insert(name);
    return both;
}

}

class Sema {
public:
    explicit Sema(VarTable& vars) : vars_(vars) {}
    bool run(BlockStmt& program);
    bool checking() const { return checking_; }
    void error(int line, const std::string& message) {
        if (checking_) diag::error(line, message);
    }
    VarInfo* lookup(const std::string& name) {
        auto it = vars_.find(name);
        return it == vars_.end() ? nullptr : &it->second;
    }

    void defineScalar(const std::string& name, Ty valueType, int line);
    void defineArray(const std::string& name, Ty elemType, int line);
    void defineLoopVariable(const std::string& name, int line);

    NameSet assigned;
    bool needsCheck(const std::string& name);

    NameSet nonNegative;
    bool indexIsNonNegative(const Expr& index) const;

private:
    void update(VarInfo& v, Ty t) {
        Ty joined = join(v.type, t);
        if (joined != v.type) {
            v.type = joined;
            changed_ = true;
        }
    }

    VarTable& vars_;
    bool checking_ = false;
    bool changed_ = false;
};

bool analyzeProgram(BlockStmt& program, VarTable& vars) {
    Sema sema(vars);
    return sema.run(program);
}

bool Sema::run(BlockStmt& program) {
    for (int round = 0; round < 64; ++round) {
        changed_ = false;
        program.analyze(*this);
        if (!changed_) break;
    }

    checking_ = true;
    assigned.clear();
    nonNegative.clear();
    const int errorsBefore = diag::errorCount();
    program.analyze(*this);
    if (diag::errorCount() == errorsBefore) {
        for (const auto& [name, v] : vars_)
            if (v.type == Ty::Unknown)
                diag::error(v.firstLine, "cannot infer a type for '" + name +
                                             "': it is only ever assigned values computed from itself");
    }
    return diag::errorCount() == 0;
}

void Sema::defineScalar(const std::string& name, Ty valueType, int line) {
    VarInfo* v = lookup(name);
    if (!checking_) {
        if (!v) {
            VarInfo info;
            info.firstLine = line;
            info.type = valueType;
            vars_.emplace(name, info);
            changed_ = true;
        } else if (!v->isArray) {
            update(*v, valueType);
        }
        return;
    }
    if (v->isArray) {
        error(line, "'" + name + "' is an array; it can only be reassigned with [v] * n");
        return;
    }
    if (valueType != Ty::Unknown && v->type != Ty::Unknown && !assignable(valueType, v->type))
        error(line, std::string("cannot assign a value of type ") + tyName(valueType) + " to '" + name +
                        "', which also holds values of type " + tyName(v->type) + " (line " +
                        std::to_string(v->firstLine) + ")");
    assigned.insert(name);
    nonNegative.erase(name);  // the new value may be negative
}

void Sema::defineArray(const std::string& name, Ty elemType, int line) {
    VarInfo* v = lookup(name);
    const bool numeric = isNumeric(elemType);
    if (!checking_) {
        if (!v) {
            VarInfo info;
            info.isArray = true;
            info.firstLine = line;
            info.type = numeric ? elemType : Ty::Unknown;
            vars_.emplace(name, info);
            changed_ = true;
        } else if (v->isArray && numeric) {
            update(*v, elemType);
        }
        return;
    }
    if (elemType != Ty::Unknown && !numeric) {
        error(line, std::string("array elements must be int or float, not ") + tyName(elemType));
        return;
    }
    if (!v->isArray) {
        error(line, "'" + name + "' is a scalar of type " + tyName(v->type) + " and cannot be redefined as an array");
        return;
    }
    assigned.insert(name);
}

void Sema::defineLoopVariable(const std::string& name, int line) {
    VarInfo* v = lookup(name);
    if (!checking_) {
        if (!v) {
            VarInfo info;
            info.firstLine = line;
            info.type = Ty::Int;
            vars_.emplace(name, info);
            changed_ = true;
        } else if (!v->isArray) {
            update(*v, Ty::Int);
        }
        return;
    }
    if (v->isArray)
        error(line, "loop variable '" + name + "' must be an int, but '" + name + "' is an array");
    else if (v->type != Ty::Int && v->type != Ty::Unknown)
        error(line, "loop variable '" + name + "' must be an int, but '" + name + "' also holds values of type " +
                        tyName(v->type));
}

bool Sema::needsCheck(const std::string& name) {
    if (!checking_ || assigned.count(name)) return false;
    if (VarInfo* v = lookup(name)) v->needsDefinedFlag = true;
    return true;
}


// Index range analysis
bool Sema::indexIsNonNegative(const Expr& index) const {
    int variables = 0;
    int64_t constant = 0;
    return index.nonNegativeSum(*this, variables, constant) && variables <= 1;
}

bool IntLiteral::nonNegativeSum(const Sema&, int&, int64_t& constant) const {
    constexpr int64_t kLimit = int64_t(1) << 61;
    if (value_ < 0 || value_ >= kLimit - constant) return false;
    constant += value_;
    return true;
}

bool VariableRef::nonNegativeSum(const Sema& sema, int& variables, int64_t&) const {
    if (!sema.nonNegative.count(name_)) return false;
    ++variables;
    return true;
}

bool BinaryArith::nonNegativeSum(const Sema& sema, int& variables, int64_t& constant) const {
    return op_ == ArithOp::Add && type_ == Ty::Int && lhs_->nonNegativeSum(sema, variables, constant) &&
           rhs_->nonNegativeSum(sema, variables, constant);
}

void BlockStmt::collectScalarWrites(std::set<std::string>& out) const {
    for (const auto& s : stmts_) s->collectScalarWrites(out);
}

void IfStmt::collectScalarWrites(std::set<std::string>& out) const {
    then_->collectScalarWrites(out);
    if (else_) else_->collectScalarWrites(out);
}

void ForRangeStmt::collectScalarWrites(std::set<std::string>& out) const {
    out.insert(var_);
    body_->collectScalarWrites(out);
}

// Expressions
Ty IntLiteral::analyze(Sema&) { return type_ = Ty::Int; }
Ty FloatLiteral::analyze(Sema&) { return type_ = Ty::Float; }
Ty BoolLiteral::analyze(Sema&) { return type_ = Ty::Bool; }
Ty StringLiteral::analyze(Sema&) { return type_ = Ty::Str; }

Ty VariableRef::analyze(Sema& sema) {
    VarInfo* v = sema.lookup(name_);
    if (!v) {
        sema.error(line(), "name '" + name_ + "' is not defined");
        return type_ = Ty::Unknown;
    }
    if (v->isArray) {
        sema.error(line(), "'" + name_ + "' is an array; read its elements as " + name_ + "[i]");
        return type_ = Ty::Unknown;
    }
    if (sema.checking()) checkDefined_ = sema.needsCheck(name_);
    return type_ = v->type;
}

Ty ArrayIndex::analyze(Sema& sema) {
    Ty index = index_->analyze(sema);
    VarInfo* v = sema.lookup(name_);
    if (!v) {
        sema.error(line(), "name '" + name_ + "' is not defined");
        return type_ = Ty::Unknown;
    }
    if (!v->isArray) {
        sema.error(line(), "'" + name_ + "' is not an array and cannot be indexed");
        return type_ = Ty::Unknown;
    }
    if (index != Ty::Int && index != Ty::Unknown)
        sema.error(line(), std::string("array indices must be int, not ") + tyName(index));
    if (sema.checking()) {
        checkDefined_ = sema.needsCheck(name_);
        indexNonNegative_ = sema.indexIsNonNegative(*index_);
    }
    return type_ = v->type;
}

Ty CallExpr::analyze(Sema& sema) {
    auto arity = [&](size_t lo, size_t hi) {
        if (args_.size() >= lo && args_.size() <= hi) return true;
        sema.error(line(), name_ + "() takes " +
                               (lo == hi ? std::to_string(lo) : std::to_string(lo) + " or " + std::to_string(hi)) +
                               " argument" + (hi == 1 ? "" : "s") + " (" + std::to_string(args_.size()) + " given)");
        return false;
    };

    if (name_ == "len") {
        builtin_ = Builtin::Len;
        if (!arity(1, 1)) return type_ = Ty::Int;
        VariableRef* ref = args_[0]->asVariableRef();
        VarInfo* v = ref ? sema.lookup(ref->name()) : nullptr;
        if (ref && !v) {
            sema.error(line(), "name '" + ref->name() + "' is not defined");
        } else if (!v || !v->isArray) {
            if (!ref) args_[0]->analyze(sema);
            sema.error(line(), "len() is only supported for arrays");
        } else if (sema.checking()) {
            checkDefined_ = sema.needsCheck(ref->name());
        }
        return type_ = Ty::Int;
    }

    std::vector<Ty> types;
    for (auto& a : args_) types.push_back(a->analyze(sema));

    if (name_ == "input") {
        builtin_ = Builtin::Input;
        if (arity(0, 1) && args_.size() == 1 && types[0] != Ty::Str && types[0] != Ty::Unknown)
            sema.error(line(), std::string("input() prompt must be a str, not ") + tyName(types[0]));
        return type_ = Ty::Str;
    }
    if (name_ == "int" || name_ == "float") {
        builtin_ = (name_ == "int") ? Builtin::Int : Builtin::Float;
        arity(1, 1);
        return type_ = (builtin_ == Builtin::Int) ? Ty::Int : Ty::Float;
    }
    sema.error(line(), "unknown function '" + name_ + "' (PY-AOT supports input, int, float and len)");
    return type_ = Ty::Unknown;
}

Ty UnaryMinus::analyze(Sema& sema) {
    Ty t = operand_->analyze(sema);
    if (t == Ty::Unknown || isNumeric(t)) return type_ = t;
    sema.error(line(), std::string("bad operand type for unary -: '") + tyName(t) + "'");
    return type_ = Ty::Unknown;
}

Ty NotExpr::analyze(Sema& sema) {
    if (operand_->analyze(sema) == Ty::Str)
        sema.error(line(), "a value of type str cannot be used as the operand of 'not'");
    return type_ = Ty::Bool;
}

static const char* arithSymbol(ArithOp op) {
    switch (op) {
        case ArithOp::Add: return "+";
        case ArithOp::Sub: return "-";
        case ArithOp::Mul: return "*";
        case ArithOp::Div: return "/";
    }
    return "?";
}

Ty BinaryArith::analyze(Sema& sema) {
    Ty l = lhs_->analyze(sema);
    Ty r = rhs_->analyze(sema);
    if (l == Ty::Unknown || r == Ty::Unknown) return type_ = Ty::Unknown;
    if (!isNumeric(l) || !isNumeric(r)) {
        sema.error(line(), std::string("unsupported operand types for ") + arithSymbol(op_) + ": '" + tyName(l) +
                               "' and '" + tyName(r) + "'");
        return type_ = Ty::Unknown;
    }
    if (l == Ty::Int && r == Ty::Int && op_ != ArithOp::Div) return type_ = Ty::Int;
    return type_ = Ty::Float;  // a float operand, or true division
}

Ty Compare::analyze(Sema& sema) {
    Ty l = lhs_->analyze(sema);
    Ty r = rhs_->analyze(sema);
    type_ = Ty::Bool;
    if (l == Ty::Unknown || r == Ty::Unknown) return type_;
    if (l == Ty::Bool && r == Ty::Bool && (op_ == CmpOp::Eq || op_ == CmpOp::Ne))
        operandType_ = Ty::Bool;
    else if (isNumeric(l) && isNumeric(r))
        operandType_ = (l == Ty::Int && r == Ty::Int) ? Ty::Int : Ty::Float;
    else
        sema.error(line(), std::string("comparison between '") + tyName(l) + "' and '" + tyName(r) +
                               "' is not supported");
    return type_;
}

Ty Logical::analyze(Sema& sema) {
    const char* name = (op_ == LogicOp::And) ? "and" : "or";
    for (Expr* e : {lhs_.get(), rhs_.get()}) {
        Ty t = e->analyze(sema);
        if (t != Ty::Bool && t != Ty::Unknown)
            sema.error(line(), std::string("operands of '") + name + "' must be bool, not " + tyName(t));
    }
    return type_ = Ty::Bool;
}


// Statements
static void checkCondition(Sema& sema, Ty t, int line, const char* what) {
    if (t == Ty::Str) sema.error(line, std::string("a value of type str cannot be used as ") + what);
}

void BlockStmt::analyze(Sema& sema) {
    for (auto& s : stmts_) s->analyze(sema);
}

void ExprStmt::analyze(Sema& sema) { expr_->analyze(sema); }

void AssignStmt::analyze(Sema& sema) {
    Ty t = value_->analyze(sema);
    if (t == Ty::Str) {
        sema.error(line(), "cannot assign a str to '" + name_ +
                               "': strings can only be printed or converted with int() and float()");
        t = Ty::Unknown;
    }
    sema.defineScalar(name_, t, line());
}

void ArrayAllocStmt::analyze(Sema& sema) {
    Ty init = init_->analyze(sema);
    Ty size = size_->analyze(sema);
    if (size != Ty::Int && size != Ty::Unknown)
        sema.error(line(), std::string("array length must be an int, not ") + tyName(size));
    sema.defineArray(name_, init, line());
}

void ArrayStoreStmt::analyze(Sema& sema) {
    Ty value = value_->analyze(sema);
    Ty index = index_->analyze(sema);
    VarInfo* v = sema.lookup(name_);
    if (!v) {
        sema.error(line(), "name '" + name_ + "' is not defined");
        return;
    }
    if (!v->isArray) {
        sema.error(line(), "'" + name_ + "' is not an array and does not support item assignment");
        return;
    }
    if (index != Ty::Int && index != Ty::Unknown)
        sema.error(line(), std::string("array indices must be int, not ") + tyName(index));
    if (value != Ty::Unknown && v->type != Ty::Unknown && !assignable(value, v->type))
        sema.error(line(), std::string("cannot store a value of type ") + tyName(value) + " into an element of '" +
                               name_ + "' of type " + tyName(v->type));
    if (sema.checking()) {
        checkDefined_ = sema.needsCheck(name_);
        indexNonNegative_ = sema.indexIsNonNegative(*index_);
    }
}

void PrintStmt::analyze(Sema& sema) {
    for (auto& a : args_) a->analyze(sema);
}

void IfStmt::analyze(Sema& sema) {
    checkCondition(sema, cond_->analyze(sema), line(), "an if condition");
    const NameSet assignedBefore = sema.assigned;
    const NameSet nonNegativeBefore = sema.nonNegative;
    then_->analyze(sema);
    const NameSet assignedThen = sema.assigned;
    const NameSet nonNegativeThen = sema.nonNegative;
    sema.assigned = assignedBefore;
    sema.nonNegative = nonNegativeBefore;
    if (else_) else_->analyze(sema);
    sema.assigned = intersect(sema.assigned, assignedThen);
    sema.nonNegative = intersect(sema.nonNegative, nonNegativeThen);
}

void WhileStmt::analyze(Sema& sema) {
    if (sema.checking()) {
        NameSet writes;
        body_->collectScalarWrites(writes);
        for (const auto& name : writes) sema.nonNegative.erase(name);
    }
    checkCondition(sema, cond_->analyze(sema), line(), "a while condition");
    const NameSet assignedBefore = sema.assigned;
    const NameSet nonNegativeBefore = sema.nonNegative;
    body_->analyze(sema);
    sema.assigned = assignedBefore;
    sema.nonNegative = nonNegativeBefore;
}

void ForRangeStmt::analyze(Sema& sema) {
    Ty stop = stop_->analyze(sema);
    if (stop != Ty::Int && stop != Ty::Unknown)
        sema.error(line(), std::string("range() argument must be an int, not ") + tyName(stop));
    sema.defineLoopVariable(var_, line());

    NameSet nonNegativeAfter;
    if (sema.checking()) {
        NameSet writes;
        body_->collectScalarWrites(writes);
        writes.insert(var_);
        for (const auto& name : writes) sema.nonNegative.erase(name);
        nonNegativeAfter = sema.nonNegative;
        const VarInfo* v = sema.lookup(var_);
        if (v && !v->isArray && v->type == Ty::Int) sema.nonNegative.insert(var_);
    }
    const NameSet assignedBefore = sema.assigned;
    sema.assigned.insert(var_);
    body_->analyze(sema);
    sema.assigned = assignedBefore;
    if (sema.checking()) sema.nonNegative = nonNegativeAfter;
}
