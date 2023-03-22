// ast.h — syntax tree, types, symbol table
#ifndef PYAOT_AST_H
#define PYAOT_AST_H

#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace llvm {
class DISubprogram;
class Module;
class Value;
}

class CodeGen;
class Sema;
class BlockStmt;

constexpr const char* kEntryFunction = "pyaot_main";

namespace diag {
    void setSourceName(const std::string& name);
    void error(int line, const std::string& message);
    [[noreturn]] void fatal(int line, const std::string& message);
    int errorCount();
}

// Types and symbol table
enum class Ty { Unknown, Int, Float, Bool, Str };

const char* tyName(Ty t);
inline bool isNumeric(Ty t) { return t == Ty::Int || t == Ty::Float; }

struct VarInfo {
    bool isArray = false;
    Ty type = Ty::Unknown;          // scalar type, or element type of an array
    int firstLine = 0;
    bool needsDefinedFlag = false;
};

using VarTable = std::map<std::string, VarInfo>;

bool analyzeProgram(BlockStmt& program, VarTable& vars);

void generateIR(BlockStmt& program, const VarTable& vars, llvm::Module& module,
                llvm::DISubprogram* debugScope);

// Expressions
class Node {
public:
    explicit Node(int line) : line_(line) {}
    virtual ~Node() = default;
    Node(const Node&) = delete;
    Node& operator=(const Node&) = delete;
    int line() const { return line_; }

private:
    int line_;
};

class VariableRef;

class Expr : public Node {
public:
    using Node::Node;
    virtual Ty analyze(Sema& sema) = 0;
    virtual llvm::Value* codegen(CodeGen& cg) = 0;
    virtual VariableRef* asVariableRef() { return nullptr; }
    virtual bool nonNegativeSum(const Sema&, int&, int64_t&) const { return false; }
    Ty type() const { return type_; }

protected:
    Ty type_ = Ty::Unknown;
};

using ExprPtr = std::unique_ptr<Expr>;

class IntLiteral : public Expr {
public:
    IntLiteral(int line, int64_t value) : Expr(line), value_(value) {}
    Ty analyze(Sema& sema) override;
    llvm::Value* codegen(CodeGen& cg) override;
    bool nonNegativeSum(const Sema& sema, int& variables, int64_t& constant) const override;

private:
    int64_t value_;
};

class FloatLiteral : public Expr {
public:
    FloatLiteral(int line, double value) : Expr(line), value_(value) {}
    Ty analyze(Sema& sema) override;
    llvm::Value* codegen(CodeGen& cg) override;

private:
    double value_;
};

class BoolLiteral : public Expr {
public:
    BoolLiteral(int line, bool value) : Expr(line), value_(value) {}
    Ty analyze(Sema& sema) override;
    llvm::Value* codegen(CodeGen& cg) override;

private:
    bool value_;
};

class StringLiteral : public Expr {
public:
    StringLiteral(int line, std::string value) : Expr(line), value_(std::move(value)) {}
    Ty analyze(Sema& sema) override;
    llvm::Value* codegen(CodeGen& cg) override;

private:
    std::string value_;
};

class VariableRef : public Expr {
public:
    VariableRef(int line, std::string name) : Expr(line), name_(std::move(name)) {}
    Ty analyze(Sema& sema) override;
    llvm::Value* codegen(CodeGen& cg) override;
    VariableRef* asVariableRef() override { return this; }
    bool nonNegativeSum(const Sema& sema, int& variables, int64_t& constant) const override;
    const std::string& name() const { return name_; }

private:
    std::string name_;
    bool checkDefined_ = false;
};

class ArrayIndex : public Expr {
public:
    ArrayIndex(int line, std::string name, Expr* index)
        : Expr(line), name_(std::move(name)), index_(index) {}
    Ty analyze(Sema& sema) override;
    llvm::Value* codegen(CodeGen& cg) override;

private:
    std::string name_;
    ExprPtr index_;
    bool checkDefined_ = false;
    bool indexNonNegative_ = false;
};

// input(), int(x), float(x) or len(A).
class CallExpr : public Expr {
public:
    enum class Builtin { None, Input, Int, Float, Len };
    CallExpr(int line, std::string name, std::vector<Expr*>* args) : Expr(line), name_(std::move(name)) {
        for (Expr* e : *args) args_.emplace_back(e);
        delete args;
    }
    Ty analyze(Sema& sema) override;
    llvm::Value* codegen(CodeGen& cg) override;

private:
    std::string name_;
    std::vector<ExprPtr> args_;
    Builtin builtin_ = Builtin::None;
    bool checkDefined_ = false;  // len(A) before A may be assigned
};

class UnaryMinus : public Expr {
public:
    UnaryMinus(int line, Expr* operand) : Expr(line), operand_(operand) {}
    Ty analyze(Sema& sema) override;
    llvm::Value* codegen(CodeGen& cg) override;

private:
    ExprPtr operand_;
};

class NotExpr : public Expr {
public:
    NotExpr(int line, Expr* operand) : Expr(line), operand_(operand) {}
    Ty analyze(Sema& sema) override;
    llvm::Value* codegen(CodeGen& cg) override;

private:
    ExprPtr operand_;
};

enum class ArithOp { Add, Sub, Mul, Div };

class BinaryArith : public Expr {
public:
    BinaryArith(int line, ArithOp op, Expr* lhs, Expr* rhs) : Expr(line), op_(op), lhs_(lhs), rhs_(rhs) {}
    Ty analyze(Sema& sema) override;
    llvm::Value* codegen(CodeGen& cg) override;
    bool nonNegativeSum(const Sema& sema, int& variables, int64_t& constant) const override;

private:
    ArithOp op_;
    ExprPtr lhs_, rhs_;
};

enum class CmpOp { Eq, Ne, Lt, Gt, Le, Ge };

class Compare : public Expr {
public:
    Compare(int line, CmpOp op, Expr* lhs, Expr* rhs) : Expr(line), op_(op), lhs_(lhs), rhs_(rhs) {}
    Ty analyze(Sema& sema) override;
    llvm::Value* codegen(CodeGen& cg) override;

private:
    CmpOp op_;
    ExprPtr lhs_, rhs_;
    Ty operandType_ = Ty::Unknown;
};

enum class LogicOp { And, Or };

// Short-circuit and/or on bool operands.
class Logical : public Expr {
public:
    Logical(int line, LogicOp op, Expr* lhs, Expr* rhs) : Expr(line), op_(op), lhs_(lhs), rhs_(rhs) {}
    Ty analyze(Sema& sema) override;
    llvm::Value* codegen(CodeGen& cg) override;

private:
    LogicOp op_;
    ExprPtr lhs_, rhs_;
};

// Statements
class Stmt : public Node {
public:
    using Node::Node;
    virtual void analyze(Sema& sema) = 0;
    virtual void codegen(CodeGen& cg) = 0;
    virtual void collectScalarWrites(std::set<std::string>&) const {}
};

using StmtPtr = std::unique_ptr<Stmt>;

class BlockStmt : public Stmt {
public:
    BlockStmt(int line, std::vector<Stmt*>* stmts) : Stmt(line) {
        for (Stmt* s : *stmts) stmts_.emplace_back(s);
        delete stmts;
    }
    void analyze(Sema& sema) override;
    void codegen(CodeGen& cg) override;
    void collectScalarWrites(std::set<std::string>& out) const override;

private:
    std::vector<StmtPtr> stmts_;
};

using BlockPtr = std::unique_ptr<BlockStmt>;

class ExprStmt : public Stmt {
public:
    ExprStmt(int line, Expr* expr) : Stmt(line), expr_(expr) {}
    void analyze(Sema& sema) override;
    void codegen(CodeGen& cg) override;

private:
    ExprPtr expr_;
};

// x = expr
class AssignStmt : public Stmt {
public:
    AssignStmt(int line, std::string name, Expr* value) : Stmt(line), name_(std::move(name)), value_(value) {}
    void analyze(Sema& sema) override;
    void codegen(CodeGen& cg) override;
    void collectScalarWrites(std::set<std::string>& out) const override { out.insert(name_); }

private:
    std::string name_;
    ExprPtr value_;
};

// A = [init] * size
class ArrayAllocStmt : public Stmt {
public:
    ArrayAllocStmt(int line, std::string name, Expr* init, Expr* size)
        : Stmt(line), name_(std::move(name)), init_(init), size_(size) {}
    void analyze(Sema& sema) override;
    void codegen(CodeGen& cg) override;

private:
    std::string name_;
    ExprPtr init_, size_;
};

// A[i] = expr
class ArrayStoreStmt : public Stmt {
public:
    ArrayStoreStmt(int line, std::string name, Expr* index, Expr* value)
        : Stmt(line), name_(std::move(name)), index_(index), value_(value) {}
    void analyze(Sema& sema) override;
    void codegen(CodeGen& cg) override;

private:
    std::string name_;
    ExprPtr index_, value_;
    bool checkDefined_ = false;
    bool indexNonNegative_ = false;
};

class PrintStmt : public Stmt {
public:
    PrintStmt(int line, std::vector<Expr*>* args) : Stmt(line) {
        for (Expr* e : *args) args_.emplace_back(e);
        delete args;
    }
    void analyze(Sema& sema) override;
    void codegen(CodeGen& cg) override;

private:
    std::vector<ExprPtr> args_;
};

class IfStmt : public Stmt {
public:
    IfStmt(int line, Expr* cond, BlockStmt* thenBlock, BlockStmt* elseBlock)
        : Stmt(line), cond_(cond), then_(thenBlock), else_(elseBlock) {}
    void analyze(Sema& sema) override;
    void codegen(CodeGen& cg) override;
    void collectScalarWrites(std::set<std::string>& out) const override;

private:
    ExprPtr cond_;
    BlockPtr then_, else_;  // else_ may be null; elif is an else block holding an if
};

class WhileStmt : public Stmt {
public:
    WhileStmt(int line, Expr* cond, BlockStmt* body) : Stmt(line), cond_(cond), body_(body) {}
    void analyze(Sema& sema) override;
    void codegen(CodeGen& cg) override;
    void collectScalarWrites(std::set<std::string>& out) const override { body_->collectScalarWrites(out); }

private:
    ExprPtr cond_;
    BlockPtr body_;
};

// for var in range(stop):
class ForRangeStmt : public Stmt {
public:
    ForRangeStmt(int line, std::string var, Expr* stop, BlockStmt* body)
        : Stmt(line), var_(std::move(var)), stop_(stop), body_(body) {}
    void analyze(Sema& sema) override;
    void codegen(CodeGen& cg) override;
    void collectScalarWrites(std::set<std::string>& out) const override;

private:
    std::string var_;
    ExprPtr stop_;
    BlockPtr body_;
};

#endif
