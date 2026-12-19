// re2c $INPUT -o $OUTPUT
/**
 * @file lexer.re
 * @brief engine Lexer using re2c
 */

#include "lexer.h"
#include <toad/detail/grammar_gen.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include <errno.h>
#include <math.h>

static int parse_number(const char *start, const char *end, double *out_value) {
    char buf[128];
    size_t len = (size_t)(end - start);
    if (len == 0 || len >= sizeof(buf)) return 0;
    memcpy(buf, start, len);
    buf[len] = '\0';
    errno = 0;
    char *parse_end = NULL;
    double val = strtod(buf, &parse_end);
    if (parse_end != buf + len) return 0;
    if (errno == ERANGE && (val == HUGE_VAL || val == -HUGE_VAL)) return 0;
    *out_value = val;
    return 1;
}

static int parse_integer(const char *start, const char *end, int64_t *out_value) {
    char buf[32];
    size_t len = (size_t)(end - start);
    if (len == 0 || len >= sizeof(buf)) return 0;
    memcpy(buf, start, len);
    buf[len] = '\0';
    errno = 0;
    char *parse_end = NULL;
    long long val = strtoll(buf, &parse_end, 10);
    if (parse_end != buf + len) return 0;
    if (errno == ERANGE) {
        static const char min_magnitude[] = "9223372036854775808";
        if (len != sizeof(min_magnitude) - 1 || memcmp(buf, min_magnitude, len) != 0) return 0;
        /* An unsigned digit token cannot have a negative value. The parser
         * accepts this marker only as the operand of a prefix minus. */
        *out_value = INT64_MIN;
        return 1;
    }
    *out_value = (int64_t)val;
    return 1;
}

static void lexer_advance_span(toad_lexer_t *lexer, const char *start, const char *end) {
    for (const char *p = start; p < end; ++p) {
        if (*p == '\n') {
            lexer->line++;
            lexer->column = 1;
        } else {
            lexer->column++;
        }
    }
}

static int regex_can_start_after(int token_type) {
    switch (token_type) {
        case 0:
        case toad_TOKEN_EQUAL:
        case toad_TOKEN_ASSIGN_ADD:
        case toad_TOKEN_ASSIGN_SUB:
        case toad_TOKEN_ASSIGN_MUL:
        case toad_TOKEN_ASSIGN_DIV:
        case toad_TOKEN_ASSIGN_MOD:
        case toad_TOKEN_ASSIGN_POWER:
        case toad_TOKEN_ASSIGN_NULLISH:
        case toad_TOKEN_ASSIGN_AND:
        case toad_TOKEN_ASSIGN_OR:
        case toad_TOKEN_LPAREN:
        case toad_TOKEN_LBRACKET:
        case toad_TOKEN_LBRACE:
        case toad_TOKEN_COMMA:
        case toad_TOKEN_COLON:
        case toad_TOKEN_SEMICOLON:
        case toad_TOKEN_RETURN:
        case toad_TOKEN_THROW:
        case toad_TOKEN_CASE:
        case toad_TOKEN_ELSE:
        case toad_TOKEN_DO:
        case toad_TOKEN_IN:
        case toad_TOKEN_AWAIT:
        case toad_TOKEN_QUESTION:
        case toad_TOKEN_NULLISH:
        case toad_TOKEN_ARROW:
        case toad_TOKEN_PLUS:
        case toad_TOKEN_MINUS:
        case toad_TOKEN_MULTIPLY:
        case toad_TOKEN_DIVIDE:
        case toad_TOKEN_MOD:
        case toad_TOKEN_POWER:
        case toad_TOKEN_STRICT_EQ:
        case toad_TOKEN_STRICT_NE:
        case toad_TOKEN_EQ:
        case toad_TOKEN_NE:
        case toad_TOKEN_LT:
        case toad_TOKEN_LE:
        case toad_TOKEN_GT:
        case toad_TOKEN_GE:
        case toad_TOKEN_AND:
        case toad_TOKEN_OR:
        case toad_TOKEN_NOT:
        case toad_TOKEN_PIPE:
            return 1;
        default:
            return 0;
    }
}

static int scan_regex_literal(const char *start, const char *limit, const char **end) {
    const char *p = start + 1;
    int escaped = 0;
    int in_class = 0;

    while (p < limit) {
        unsigned char c = (unsigned char)*p;
        if (c == '\n' || c == '\r') return -1;
        if (escaped) {
            escaped = 0;
            ++p;
            continue;
        }
        if (c == '\\') {
            escaped = 1;
            ++p;
            continue;
        }
        if (c == '[') {
            in_class = 1;
            ++p;
            continue;
        }
        if (c == ']' && in_class) {
            in_class = 0;
            ++p;
            continue;
        }
        if (c == '/' && !in_class) {
            ++p;
            while (p < limit && isalpha((unsigned char)*p)) ++p;
            *end = p;
            return 1;
        }
        ++p;
    }
    return -1;
}

static void lexer_note_token(toad_lexer_t *lexer, int token_type) {
    /* A same-line postfix ! still ends an expression. Keep division distinct
     * from a regex operand following a prefix !, including after a newline. */
    if (token_type == toad_TOKEN_NOT && lexer->last_token_line == lexer->line &&
        !regex_can_start_after(lexer->last_token)) return;
    lexer->last_token = token_type;
    lexer->last_token_line = lexer->line;
}

int toad_lexer_next(toad_lexer_t *lexer, toad_token_t *token) {
    if (!lexer || !token) return -1;

    const char *YYCURSOR = lexer->cursor;
    const char *YYMARKER;
    const char *YYLIMIT = lexer->limit;
    const char *token_start;

    token->type = 0;

    #define RET(t) do { \
        token->type = t; \
        token->start = token_start; \
        token->length = (size_t)(YYCURSOR - token_start); \
        lexer->cursor = YYCURSOR; \
        lexer->column += (int)(YYCURSOR - token_start); \
        lexer_note_token(lexer, t); \
        return t; \
    } while(0)

lex_start:
    token_start = YYCURSOR;
    token->line = lexer->line;
    token->column = lexer->column;

    /*!re2c
        re2c:define:YYCTYPE = "unsigned char";
        re2c:yyfill:enable = 0;
        re2c:eof = 0;

        digit   = [0-9];
        int     = "0" | [1-9] digit*;
        frac    = "." digit+;
        exp     = [eE] [+-]? digit+;
        number  = int frac? exp?;

        ident   = [a-zA-Z_] [a-zA-Z0-9_]*;

        // EOF
        $ {
            token->type = 0;
            token->line = lexer->line;
            token->column = lexer->column;
            lexer->cursor = YYCURSOR;
            return 0;
        }

        // Operators
        "+" { RET(toad_TOKEN_PLUS); }
        "-" { RET(toad_TOKEN_MINUS); }
        "*" { RET(toad_TOKEN_MULTIPLY); }
        "/" {
            if (regex_can_start_after(lexer->last_token)) {
                const char *regex_end = NULL;
                int regex_scan = scan_regex_literal(token_start, YYLIMIT, &regex_end);
                if (regex_scan > 0) {
                    YYCURSOR = regex_end;
                    RET(toad_TOKEN_REGEX);
                }
                if (regex_scan < 0) {
                    snprintf(lexer->error, sizeof(lexer->error),
                             "Unterminated regex literal at line %d", lexer->line);
                    return -1;
                }
            }
            RET(toad_TOKEN_DIVIDE);
        }
        "%" { RET(toad_TOKEN_MOD); }
        "^" | "**" { RET(toad_TOKEN_POWER); }
        "..." { RET(toad_TOKEN_SPREAD); }
        ".." { RET(toad_TOKEN_DOTDOT); }
        "."  { RET(toad_TOKEN_DOT); }
        "?." { RET(toad_TOKEN_QUESTION_DOT); }
        "??" { RET(toad_TOKEN_NULLISH); }
        "?"  { RET(toad_TOKEN_QUESTION); }

        // Comparison
        "===" { RET(toad_TOKEN_STRICT_EQ); }
        "!==" { RET(toad_TOKEN_STRICT_NE); }
        "++"  { RET(toad_TOKEN_INCREMENT); }
        "--"  { RET(toad_TOKEN_DECREMENT); }
        "undefined" { RET(toad_TOKEN_NULL); }
        "==" { RET(toad_TOKEN_EQ); }
        "=>" { RET(toad_TOKEN_ARROW); }
        "="  { RET(toad_TOKEN_EQUAL); }
        "!=" { RET(toad_TOKEN_NE); }
        "<>" {
            snprintf(lexer->error, sizeof(lexer->error),
                     "Removed operator '<>' at line %d, col %d; use '!='",
                     token->line, token->column);
            lexer->cursor = YYCURSOR;
            return -1;
        }
        "<"  { RET(toad_TOKEN_LT); }
        "<=" { RET(toad_TOKEN_LE); }
        ">" / "=>" { RET(toad_TOKEN_GT); }
        ">"  { RET(toad_TOKEN_GT); }
        ">=" { RET(toad_TOKEN_GE); }

        // Assignment

        "+=" { RET(toad_TOKEN_ASSIGN_ADD); }
        "-=" { RET(toad_TOKEN_ASSIGN_SUB); }
        "*=" { RET(toad_TOKEN_ASSIGN_MUL); }
        "/=" { RET(toad_TOKEN_ASSIGN_DIV); }
        "%=" { RET(toad_TOKEN_ASSIGN_MOD); }
        "**=" | "^=" { RET(toad_TOKEN_ASSIGN_POWER); }
        "??=" { RET(toad_TOKEN_ASSIGN_NULLISH); }
        "&&=" { RET(toad_TOKEN_ASSIGN_AND); }
        "||=" { RET(toad_TOKEN_ASSIGN_OR); }

        // Logic
        "and" { RET(toad_TOKEN_AND); }
        "or"  { RET(toad_TOKEN_OR); }
        "not" { RET(toad_TOKEN_NOT); }
        "|>"  { RET(toad_TOKEN_PIPE); }
        "|"   { RET(toad_TOKEN_UNION); }
        "&"   { RET(toad_TOKEN_INTERSECTION); }
        "&&"  { RET(toad_TOKEN_AND); }
        "||"  { RET(toad_TOKEN_OR); }
        "!"   { RET(toad_TOKEN_NOT); }

        // Control Flow
        "if"       { RET(toad_TOKEN_IF); }
        "elif"     {
            snprintf(lexer->error, sizeof(lexer->error),
                     "Removed keyword 'elif' at line %d, col %d; use 'else if'",
                     token->line, token->column);
            lexer->cursor = YYCURSOR;
            return -1;
        }
        "else"     { RET(toad_TOKEN_ELSE); }
        "while"    { RET(toad_TOKEN_WHILE); }
        "do"       { RET(toad_TOKEN_DO); }
        "for"      { RET(toad_TOKEN_FOR); }
        "break"    { RET(toad_TOKEN_BREAK); }
        "continue" { RET(toad_TOKEN_CONTINUE); }
        "return"   { RET(toad_TOKEN_RETURN); }
        "var"      { RET(toad_TOKEN_VAR); }
        "let"      { RET(toad_TOKEN_LET); }
        "const"    { RET(toad_TOKEN_CONST); }

        // OOP Keywords
        "class"       { RET(toad_TOKEN_CLASS); }
        "constructor" { RET(toad_TOKEN_CONSTRUCTOR); }
        "this"        { RET(toad_TOKEN_THIS); }
        "static"      { RET(toad_TOKEN_STATIC); }
        "extends"     { RET(toad_TOKEN_EXTENDS); }
        "implements"  { RET(toad_TOKEN_IMPLEMENTS); }
        "interface"   { RET(toad_TOKEN_INTERFACE); }
        "super"       { RET(toad_TOKEN_SUPER); }
        "new"         { RET(toad_TOKEN_NEW); }
        "instanceof"  { RET(toad_TOKEN_INSTANCEOF); }
        "abstract"    { RET(toad_TOKEN_ABSTRACT); }
        "override"    { RET(toad_TOKEN_OVERRIDE); }
        "final"       { RET(toad_TOKEN_FINAL); }
        "public"      { RET(toad_TOKEN_PUBLIC); }
        "protected"   { RET(toad_TOKEN_PROTECTED); }
        "private"     { RET(toad_TOKEN_PRIVATE); }
        "async"       { RET(toad_TOKEN_ASYNC); }
        "await"       { RET(toad_TOKEN_AWAIT); }
        // TODO: 协程语法暂时禁用
        "function" { RET(toad_TOKEN_FUNC); }
        "func"     {
            snprintf(lexer->error, sizeof(lexer->error),
                     "Removed keyword 'func' at line %d, col %d; use 'function'",
                     token->line, token->column);
            lexer->cursor = YYCURSOR;
            return -1;
        }
        "map"      { RET(toad_TOKEN_MAP); }
        "in"       { RET(toad_TOKEN_IN); }
        "null"     { RET(toad_TOKEN_NULL); }
        "nil"      {
            snprintf(lexer->error, sizeof(lexer->error),
                     "Removed literal 'nil' at line %d, col %d; use 'null'",
                     token->line, token->column);
            lexer->cursor = YYCURSOR;
            return -1;
        }
        "switch"   { RET(toad_TOKEN_SWITCH); }
        "case"     { RET(toad_TOKEN_CASE); }
        "default"  { RET(toad_TOKEN_DEFAULT); }
        "try"      { RET(toad_TOKEN_TRY); }
        "catch"    { RET(toad_TOKEN_CATCH); }
        "finally"  { RET(toad_TOKEN_FINALLY); }
        "throw"    { RET(toad_TOKEN_THROW); }
        // TODO: 协程语法暂时禁用

        // Structure
        "{" { RET(toad_TOKEN_LBRACE); }
        "}" { RET(toad_TOKEN_RBRACE); }
        ";" { RET(toad_TOKEN_SEMICOLON); }
        ":" { RET(toad_TOKEN_COLON); }

        // Punctuation
        "(" { RET(toad_TOKEN_LPAREN); }
        ")" { RET(toad_TOKEN_RPAREN); }
        "[" { RET(toad_TOKEN_LBRACKET); }
        "]" { RET(toad_TOKEN_RBRACKET); }
        "," { RET(toad_TOKEN_COMMA); }

        ("\"" ([^"\\] | "\\" .)* "\"" | "'" ([^'\\] | "\\" .)* "'") {
            token->type = toad_TOKEN_STRING;
            token->start = token_start;
            token->length = (size_t)(YYCURSOR - token_start);
            lexer->cursor = YYCURSOR;
            lexer_advance_span(lexer, token_start, YYCURSOR);
            lexer_note_token(lexer, toad_TOKEN_STRING);
            return toad_TOKEN_STRING;
        }

        "`" { RET(toad_TOKEN_TEMPLATE); }

        "//" [^\n]* {
            lexer->column += (int)(YYCURSOR - token_start);
            lexer->cursor = YYCURSOR;
            goto lex_start;
        }

        "/*" {
            int start_line = lexer->line;
            int start_col = lexer->column;
            int closed = 0;
            lexer->column += 2;
            while (YYCURSOR < YYLIMIT) {
                if (*YYCURSOR == '*' && YYCURSOR + 1 < YYLIMIT && YYCURSOR[1] == '/') {
                    YYCURSOR += 2;
                    lexer->column += 2;
                    closed = 1;
                    break;
                }
                if (*YYCURSOR == '\n') {
                    lexer->line++;
                    lexer->column = 1;
                } else {
                    lexer->column++;
                }
                YYCURSOR++;
            }
            lexer->cursor = YYCURSOR;
            if (!closed) {
                snprintf(lexer->error, sizeof(lexer->error),
                         "Unterminated block comment at line %d, col %d",
                         start_line, start_col);
                return -1;
            }
            goto lex_start;
        }

        "\n" {
            lexer->line++;
            lexer->column = 1;
            lexer->cursor = YYCURSOR;
            goto lex_start;
        }

        [ \t\r]+ {
            lexer->column += (int)(YYCURSOR - token_start);
            lexer->cursor = YYCURSOR;
            goto lex_start;
        }

        "0" digit+ frac? exp? {
            snprintf(lexer->error, sizeof(lexer->error),
                     "Invalid leading-zero numeric literal at line %d, col %d",
                     token->line, token->column);
            lexer->cursor = YYCURSOR;
            return -1;
        }

        number {
            token->start = token_start;
            token->length = (size_t)(YYCURSOR - token_start);
            token->line = lexer->line;
            token->column = lexer->column;

            // Check if it's an integer (no '.' or 'e'/'E')
            int is_integer = 1;
            for (const char *p = token_start; p < YYCURSOR; ++p) {
                if (*p == '.' || *p == 'e' || *p == 'E') {
                    is_integer = 0;
                    break;
                }
            }

            if (is_integer) {
                int64_t ival = 0;
                if (!parse_integer(token_start, YYCURSOR, &ival)) {
                    snprintf(lexer->error, sizeof(lexer->error),
                             "Integer literal overflow at line %d, col %d",
                             token->line, token->column);
                    lexer->cursor = YYCURSOR;
                    return -1;
                }
                token->type = toad_TOKEN_INTEGER;
                token->int_value = ival;
                token->num_value = (double)ival;
            } else {
                double dval = 0.0;
                if (!parse_number(token_start, YYCURSOR, &dval)) {
                    snprintf(lexer->error, sizeof(lexer->error),
                             "Numeric literal overflow at line %d, col %d",
                             token->line, token->column);
                    lexer->cursor = YYCURSOR;
                    return -1;
                }
                token->type = toad_TOKEN_NUMBER;
                token->num_value = dval;
                token->int_value = 0;
            }

            lexer->column += (int)token->length;
            lexer->cursor = YYCURSOR;
            lexer_note_token(lexer, token->type);
            return token->type;
        }

        ident {
            token->type = toad_TOKEN_VARIABLE;
            token->start = token_start;
            token->length = (size_t)(YYCURSOR - token_start);
            token->line = lexer->line;
            token->column = lexer->column;
            lexer->column += (int)token->length;
            lexer->cursor = YYCURSOR;
            lexer_note_token(lexer, toad_TOKEN_VARIABLE);
            return toad_TOKEN_VARIABLE;
        }

        * {
            lexer->cursor = YYCURSOR;
            if (*token_start == '"' || *token_start == '\'') {
                snprintf(lexer->error, sizeof(lexer->error),
                         "Unterminated string literal at line %d, col %d",
                         token->line, token->column);
            } else {
                snprintf(lexer->error, sizeof(lexer->error),
                         "Unexpected character '%c' at line %d, col %d",
                         isprint((unsigned char)*token_start) ? *token_start : '?',
                         token->line, token->column);
            }
            return -1;
        }
    */
}

toad_template_boundary_t toad_lexer_template_text(toad_lexer_t *lexer, toad_token_t *text) {
    const char *start = lexer->cursor;
    const char *end = start;
    toad_template_boundary_t boundary = TOAD_TEMPLATE_UNTERMINATED;

    while (end < lexer->limit) {
        if (*end == '`') {
            boundary = TOAD_TEMPLATE_END;
            break;
        }
        if (lexer->limit - end > 1) {
            if (*end == '\\') {
                end += 2;
                continue;
            }
            if (*end == '$' && end[1] == '{') {
                boundary = TOAD_TEMPLATE_EXPRESSION;
                break;
            }
        }
        ++end;
    }

    *text = (toad_token_t){0};
    text->start = start;
    text->length = (size_t)(end - start);
    text->line = lexer->line;
    text->column = lexer->column;
    lexer->cursor = end;
    if (boundary == TOAD_TEMPLATE_END) {
        ++lexer->cursor;
        lexer_note_token(lexer, toad_TOKEN_TEMPLATE);
    } else if (boundary == TOAD_TEMPLATE_EXPRESSION) {
        lexer->cursor += 2;
        lexer_note_token(lexer, 0);
    }
    lexer_advance_span(lexer, start, lexer->cursor);
    return boundary;
}

void toad_lexer_init(toad_lexer_t *lexer, const char *input, size_t length) {
    if (!lexer) return;
    lexer->input = input;
    lexer->cursor = input;
    lexer->limit = input + length;
    lexer->line = 1;
    lexer->column = 1;
    lexer->last_token = 0;
    lexer->last_token_line = 0;
    lexer->error[0] = '\0';
}
