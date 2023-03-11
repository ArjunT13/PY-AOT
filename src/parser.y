%{
// parser.y — grammar. Builds the tree declared in ast.h; LALR(1) with no conflicts.
#include <cstdlib>
#include <string>
#include <vector>

#include "ast.h"

extern int yylex();
void yyerror(const char* message);

BlockStmt* root_node = nullptr;

namespace {
std::string take(char* s) {  // copy a string allocated by the lexer and free it
    std::string out(s);
    std::free(s);
    return out;
}
}
%}

%code requires {
#include <vector>
class Expr;
class Stmt;
class BlockStmt;
}

%locations
%define parse.error verbose

%union {
    long long ival;
    double fval;
    char* str;
    Expr* expr;
    Stmt* stmt;
    BlockStmt* block;
    std::vector<Stmt*>* stmts;
    std::vector<Expr*>* exprs;
}

%token <ival> INT_LITERAL "integer literal"
%token <fval> FLOAT_LITERAL "float literal"
%token <str> ID "identifier"
%token <str> STRING_LITERAL "string literal"
%token INDENT "indent" DEDENT "dedent" NEWLINE "end of line"
%token IF "if" ELIF "elif" ELSE "else" FOR "for" WHILE "while" IN "in" RANGE "range"
%token PRINT "print" PASS "pass"
%token TRUE_LITERAL "True" FALSE_LITERAL "False" AND "and" OR "or" NOT "not"
%token ASSIGN "=" EQ "==" NEQ "!=" LT "<" GT ">" LTE "<=" GTE ">="
%token PLUS "+" MINUS "-" MUL "*" DIV "/"
%token LPAREN "(" RPAREN ")" LBRACK "[" RBRACK "]" COLON ":" COMMA ","

%type <stmt> statement simple_stmt compound_stmt assignment if_stmt while_stmt for_stmt
%type <block> block if_tail
%type <stmts> statements
%type <expr> expression size_expr
%type <exprs> arg_list

%destructor { std::free($$); } <str>
%destructor { delete $$; } <expr> <stmt> <block>
%destructor { if ($$) { for (auto* p : *$$) delete p; delete $$; } } <stmts> <exprs>


%left OR
%left AND
%precedence NOT
%nonassoc EQ NEQ LT GT LTE GTE
%left PLUS MINUS
%left MUL DIV
%precedence UMINUS

%%

program:
    %empty            { root_node = new BlockStmt(1, new std::vector<Stmt*>()); }
  | statements        { root_node = new BlockStmt(1, $1); }
  ;

statements:
    statement             { $$ = new std::vector<Stmt*>(); $$->push_back($1); }
  | statements statement  { $$ = $1; $$->push_back($2); }
  ;

statement:
    simple_stmt NEWLINE   { $$ = $1; }
  | compound_stmt         { $$ = $1; }
  ;

simple_stmt:
    assignment                          { $$ = $1; }
  | PRINT LPAREN RPAREN                 { $$ = new PrintStmt(@1.first_line, new std::vector<Expr*>()); }
  | PRINT LPAREN arg_list RPAREN        { $$ = new PrintStmt(@1.first_line, $3); }
  | PASS                                { $$ = new BlockStmt(@1.first_line, new std::vector<Stmt*>()); }
  | expression                          { $$ = new ExprStmt(@1.first_line, $1); }
  ;

arg_list:
    expression                    { $$ = new std::vector<Expr*>(); $$->push_back($1); }
  | arg_list COMMA expression     { $$ = $1; $$->push_back($3); }
  ;

assignment:
    ID ASSIGN expression
        { $$ = new AssignStmt(@1.first_line, take($1), $3); }
  | ID ASSIGN LBRACK expression RBRACK MUL size_expr
        { $$ = new ArrayAllocStmt(@1.first_line, take($1), $4, $7); }
  | ID LBRACK expression RBRACK ASSIGN expression
        { $$ = new ArrayStoreStmt(@1.first_line, take($1), $3, $6); }
  ;

/* The length in [v] * n is an atom, so that [v] * n + 1 is a syntax error
   (Python raises TypeError) rather than meaning [v] * (n + 1). */
size_expr:
    INT_LITERAL                   { $$ = new IntLiteral(@1.first_line, $1); }
  | ID                            { $$ = new VariableRef(@1.first_line, take($1)); }
  | LPAREN expression RPAREN      { $$ = $2; }
  | ID LPAREN RPAREN              { $$ = new CallExpr(@1.first_line, take($1), new std::vector<Expr*>()); }
  | ID LPAREN arg_list RPAREN     { $$ = new CallExpr(@1.first_line, take($1), $3); }
  | MINUS size_expr %prec UMINUS  { $$ = new UnaryMinus(@1.first_line, $2); }
  ;

compound_stmt:
    if_stmt     { $$ = $1; }
  | while_stmt  { $$ = $1; }
  | for_stmt    { $$ = $1; }
  ;

if_stmt:
    IF expression COLON NEWLINE block if_tail
        { $$ = new IfStmt(@1.first_line, $2, $5, $6); }
  ;

if_tail:
    %empty
        { $$ = nullptr; }
  | ELSE COLON NEWLINE block
        { $$ = $4; }
  | ELIF expression COLON NEWLINE block if_tail
        {
            auto* stmts = new std::vector<Stmt*>();
            stmts->push_back(new IfStmt(@1.first_line, $2, $5, $6));
            $$ = new BlockStmt(@1.first_line, stmts);
        }
  ;

while_stmt:
    WHILE expression COLON NEWLINE block
        { $$ = new WhileStmt(@1.first_line, $2, $5); }
  ;

for_stmt:
    FOR ID IN RANGE LPAREN expression RPAREN COLON NEWLINE block
        { $$ = new ForRangeStmt(@1.first_line, take($2), $6, $10); }
  ;

block:
    INDENT statements DEDENT   { $$ = new BlockStmt(@1.first_line, $2); }
  ;

expression:
    expression PLUS expression    { $$ = new BinaryArith(@2.first_line, ArithOp::Add, $1, $3); }
  | expression MINUS expression   { $$ = new BinaryArith(@2.first_line, ArithOp::Sub, $1, $3); }
  | expression MUL expression     { $$ = new BinaryArith(@2.first_line, ArithOp::Mul, $1, $3); }
  | expression DIV expression     { $$ = new BinaryArith(@2.first_line, ArithOp::Div, $1, $3); }
  | expression EQ expression      { $$ = new Compare(@2.first_line, CmpOp::Eq, $1, $3); }
  | expression NEQ expression     { $$ = new Compare(@2.first_line, CmpOp::Ne, $1, $3); }
  | expression LT expression      { $$ = new Compare(@2.first_line, CmpOp::Lt, $1, $3); }
  | expression GT expression      { $$ = new Compare(@2.first_line, CmpOp::Gt, $1, $3); }
  | expression LTE expression     { $$ = new Compare(@2.first_line, CmpOp::Le, $1, $3); }
  | expression GTE expression     { $$ = new Compare(@2.first_line, CmpOp::Ge, $1, $3); }
  | expression AND expression     { $$ = new Logical(@2.first_line, LogicOp::And, $1, $3); }
  | expression OR expression      { $$ = new Logical(@2.first_line, LogicOp::Or, $1, $3); }
  | NOT expression                { $$ = new NotExpr(@1.first_line, $2); }
  | MINUS expression %prec UMINUS { $$ = new UnaryMinus(@1.first_line, $2); }
  | TRUE_LITERAL                  { $$ = new BoolLiteral(@1.first_line, true); }
  | FALSE_LITERAL                 { $$ = new BoolLiteral(@1.first_line, false); }
  | INT_LITERAL                   { $$ = new IntLiteral(@1.first_line, $1); }
  | FLOAT_LITERAL                 { $$ = new FloatLiteral(@1.first_line, $1); }
  | STRING_LITERAL                { $$ = new StringLiteral(@1.first_line, take($1)); }
  | ID LBRACK expression RBRACK   { $$ = new ArrayIndex(@1.first_line, take($1), $3); }
  | ID LPAREN RPAREN              { $$ = new CallExpr(@1.first_line, take($1), new std::vector<Expr*>()); }
  | ID LPAREN arg_list RPAREN     { $$ = new CallExpr(@1.first_line, take($1), $3); }
  | ID                            { $$ = new VariableRef(@1.first_line, take($1)); }
  | LPAREN expression RPAREN      { $$ = $2; }
  ;

%%

void yyerror(const char* message) {
    diag::error(yylloc.first_line, message);
}
