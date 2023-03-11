%{
// lexer.l — tokenizer, following Python's rules
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "ast.h"
#include "parser.tab.hpp"

int line_num = 1;

namespace {

std::vector<int> indent_stack = {0};
int pending_indents = 0;
int pending_dedents = 0;
bool at_line_start = true;  // no token yet on the current logical line
bool at_eof = false;

int emit(int token) {
    if (token != NEWLINE && token != INDENT && token != DEDENT) at_line_start = false;
    return token;
}

void set_location(int line) { yylloc.first_line = yylloc.last_line = line; }

// Indentation column of the whitespace that follows a line break.
int measure_indent(const char* s) {
    int col = 0;
    for (; *s; ++s) {
        if (*s == ' ') ++col;
        else if (*s == '\t') col = (col / 8 + 1) * 8;
        else if (*s == '\f') col = 0;
    }
    return col;
}

void apply_indent(int col, int line) {
    if (col > indent_stack.back()) {
        indent_stack.push_back(col);
        pending_indents = 1;
    } else if (col < indent_stack.back()) {
        while (col < indent_stack.back()) {
            indent_stack.pop_back();
            ++pending_dedents;
        }
        if (col != indent_stack.back())
            diag::fatal(line, "unindent does not match any outer indentation level");
    }
}

void close_all_blocks() {
    pending_dedents += static_cast<int>(indent_stack.size()) - 1;
    indent_stack.resize(1);
}

std::string strip_underscores(const char* text) {
    std::string out;
    for (const char* p = text; *p; ++p)
        if (*p != '_') out.push_back(*p);
    return out;
}

std::string decode_string(const char* text, size_t len, int line) {
    std::string out;
    for (size_t i = 1; i + 1 < len; ++i) {  // between the quotes
        char ch = text[i];
        if (ch != '\\') { out.push_back(ch); continue; }
        char next = text[++i];
        switch (next) {
            case 'n':  out.push_back('\n'); break;
            case 't':  out.push_back('\t'); break;
            case 'r':  out.push_back('\r'); break;
            case '0':  diag::fatal(line, "NUL characters are not supported in string literals");
            case '\\': out.push_back('\\'); break;
            case '\'': out.push_back('\''); break;
            case '"':  out.push_back('"'); break;
            default:   out.push_back('\\'); out.push_back(next); break;
        }
    }
    return out;
}

}

#define YY_USER_ACTION set_location(line_num);
%}

%option noyywrap
%option never-interactive

DIGITS    [0-9](_?[0-9])*
EXPONENT  [eE][+-]?{DIGITS}

%%

%{
    if (pending_indents > 0) {
        --pending_indents;
        set_location(line_num);
        return emit(INDENT);
    }
    if (pending_dedents > 0) {
        --pending_dedents;
        set_location(line_num);
        return emit(DEDENT);
    }
    if (at_eof) yyterminate();
%}

^[ \t\f]+ {
    /* Leading whitespace only gets here on the first line: the newline rule
       consumes the indentation of every later line. */
    int c = yyinput();
    bool blank = (c == EOF || c == 0 || c == '\n' || c == '\r' || c == '#');
    if (c != EOF && c != 0) unput(c);
    if (!blank) diag::fatal(line_num, "unexpected indent");
}

\r?\n[ \t\f]* {
    const int ended_line = line_num;
    ++line_num;
    const int col = measure_indent(yytext + (yytext[0] == '\r' ? 2 : 1));

    const int c = yyinput();
    const bool eof = (c == EOF || c == 0);
    if (!eof) unput(c);

    const bool line_had_tokens = !at_line_start;
    at_line_start = true;
    if (eof) {
        at_eof = true;
        close_all_blocks();
    } else if (c != '\n' && c != '\r' && c != '#') {
        apply_indent(col, line_num);
    }

    set_location(ended_line);
    if (line_had_tokens) return emit(NEWLINE);
    set_location(line_num);
    if (pending_indents > 0) { --pending_indents; return emit(INDENT); }
    if (pending_dedents > 0) { --pending_dedents; return emit(DEDENT); }
    if (at_eof) yyterminate();
    /* blank or comment-only line */
}

#[^\r\n]*       { /* comment */ }
[ \t\f\r]+      { /* whitespace inside a line */ }

"if"            { return emit(IF); }
"elif"          { return emit(ELIF); }
"else"          { return emit(ELSE); }
"for"           { return emit(FOR); }
"while"         { return emit(WHILE); }
"in"            { return emit(IN); }
"range"         { return emit(RANGE); }
"print"         { return emit(PRINT); }
"pass"          { return emit(PASS); }
"True"          { return emit(TRUE_LITERAL); }
"False"         { return emit(FALSE_LITERAL); }
"and"           { return emit(AND); }
"or"            { return emit(OR); }
"not"           { return emit(NOT); }

"as"|"assert"|"async"|"await"|"break"|"class"|"continue"|"def"|"del"|"except"|"finally"|"from"|"global"|"import"|"is"|"lambda"|"None"|"nonlocal"|"raise"|"return"|"try"|"with"|"yield" {
    diag::fatal(line_num, std::string("'") + yytext + "' is not supported by PY-AOT");
}

"+"             { return emit(PLUS); }
"-"             { return emit(MINUS); }
"*"             { return emit(MUL); }
"/"             { return emit(DIV); }
"=="            { return emit(EQ); }
"!="            { return emit(NEQ); }
"<="            { return emit(LTE); }
">="            { return emit(GTE); }
"<"             { return emit(LT); }
">"             { return emit(GT); }
"="             { return emit(ASSIGN); }
"("             { return emit(LPAREN); }
")"             { return emit(RPAREN); }
"["             { return emit(LBRACK); }
"]"             { return emit(RBRACK); }
":"             { return emit(COLON); }
","             { return emit(COMMA); }

"**"|"//"|"%"|"+="|"-="|"*="|"/="|"&"|"|"|"^"|"~"|"<<"|">>"|"@" {
    diag::fatal(line_num, std::string("operator '") + yytext + "' is not supported by PY-AOT");
}

{DIGITS}\.{DIGITS}?{EXPONENT}?|\.{DIGITS}{EXPONENT}?|{DIGITS}{EXPONENT} {
    std::string digits = strip_underscores(yytext);
    yylval.fval = std::strtod(digits.c_str(), nullptr);  // overflow gives inf, as in Python
    return emit(FLOAT_LITERAL);
}

{DIGITS} {
    std::string digits = strip_underscores(yytext);
    if (digits.size() > 1 && digits[0] == '0' && digits.find_first_not_of('0') != std::string::npos)
        diag::fatal(line_num, "leading zeros in decimal integer literals are not permitted");
    errno = 0;
    long long value = std::strtoll(digits.c_str(), nullptr, 10);
    if (errno == ERANGE)
        diag::fatal(line_num, "integer literal does not fit in 64 bits");
    yylval.ival = value;
    return emit(INT_LITERAL);
}

\"([^\\\"\r\n]|\\.)*\" |
\'([^\\\'\r\n]|\\.)*\' {
    yylval.str = strdup(decode_string(yytext, yyleng, line_num).c_str());
    return emit(STRING_LITERAL);
}

\"([^\\\"\r\n]|\\.)* |
\'([^\\\'\r\n]|\\.)* {
    diag::fatal(line_num, "unterminated string literal");
}

[A-Za-z_][A-Za-z0-9_]* {
    yylval.str = strdup(yytext);
    return emit(ID);
}

<<EOF>> {
    set_location(line_num);
    if (!at_eof) {
        at_eof = true;
        close_all_blocks();
        if (!at_line_start) {
            at_line_start = true;
            return emit(NEWLINE);
        }
    }
    if (pending_dedents > 0) {
        --pending_dedents;
        return emit(DEDENT);
    }
    yyterminate();
}

. {
    diag::fatal(line_num, std::string("invalid character '") + yytext + "'");
}

%%
