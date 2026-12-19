#ifndef TOAD_GRAMMAR_TOKENS_H
#define TOAD_GRAMMAR_TOKENS_H

/* Stable SDK token numbers; historical values are retained for ABI compatibility. */
#define toad_TOKEN_SPREAD                           1
#define toad_TOKEN_ASYNC                            2
#define toad_TOKEN_AWAIT                            3
#define toad_TOKEN_REGEX                            4
#define toad_TOKEN_STRUCT                           5 /* ABI-reserved; lexer no longer emits */
#define toad_TOKEN_CLASS                            6
#define toad_TOKEN_CONSTRUCTOR                      7
#define toad_TOKEN_THIS                             8
#define toad_TOKEN_STATIC                           9
#define toad_TOKEN_EXTENDS                         10
#define toad_TOKEN_IMPLEMENTS                      11
#define toad_TOKEN_INTERFACE                       12
#define toad_TOKEN_SUPER                           13
#define toad_TOKEN_NEW                             14
#define toad_TOKEN_INSTANCEOF                      15
#define toad_TOKEN_ABSTRACT                        16
#define toad_TOKEN_OVERRIDE                        17
#define toad_TOKEN_FINAL                           18
#define toad_TOKEN_PUBLIC                          19
#define toad_TOKEN_PROTECTED                       20
#define toad_TOKEN_PRIVATE                         21
#define toad_TOKEN_SEMICOLON                       22
#define toad_TOKEN_RETURN                          23
#define toad_TOKEN_BREAK                           24
#define toad_TOKEN_CONTINUE                        25
#define toad_TOKEN_FUNC                            26
#define toad_TOKEN_MAP                             27
#define toad_TOKEN_TRY                             28
#define toad_TOKEN_CATCH                           29
#define toad_TOKEN_THROW                           30
#define toad_TOKEN_EQUAL                           31
#define toad_TOKEN_ASSIGN_ADD                      32
#define toad_TOKEN_ASSIGN_SUB                      33
#define toad_TOKEN_ASSIGN_MUL                      34
#define toad_TOKEN_ASSIGN_DIV                      35
#define toad_TOKEN_ARROW                           36
#define toad_TOKEN_QUESTION                        37
#define toad_TOKEN_LOWER_THAN_ELSE                 38
#define toad_TOKEN_ELSE                            39
#define toad_TOKEN_ELIF                            40 /* ABI-reserved; spelling is rejected */
#define toad_TOKEN_PIPE                            41
#define toad_TOKEN_OR                              42
#define toad_TOKEN_AND                             43
#define toad_TOKEN_EQ                              44
#define toad_TOKEN_NE                              45
#define toad_TOKEN_LT                              46
#define toad_TOKEN_LE                              47
#define toad_TOKEN_GT                              48
#define toad_TOKEN_GE                              49
#define toad_TOKEN_PLUS                            50
#define toad_TOKEN_MINUS                           51
#define toad_TOKEN_MULTIPLY                        52
#define toad_TOKEN_DIVIDE                          53
#define toad_TOKEN_MOD                             54
#define toad_TOKEN_POWER                           55
#define toad_TOKEN_NOT                             56
#define toad_TOKEN_MEMBER_PREC                     57
#define toad_TOKEN_LPAREN                          58
#define toad_TOKEN_LBRACKET                        59
#define toad_TOKEN_DOT                             60
#define toad_TOKEN_QUESTION_DOT                    61
#define toad_TOKEN_LBRACE                          62
#define toad_TOKEN_RBRACE                          63
#define toad_TOKEN_IF                              64
#define toad_TOKEN_RPAREN                          65
#define toad_TOKEN_COLON                           66
#define toad_TOKEN_WHILE                           67
#define toad_TOKEN_FOR                             68
#define toad_TOKEN_VARIABLE                        69
#define toad_TOKEN_IN                              70
#define toad_TOKEN_VAR                             71
#define toad_TOKEN_DO                              72
#define toad_TOKEN_SWITCH                          73
#define toad_TOKEN_CASE                            74
#define toad_TOKEN_DEFAULT                         75
#define toad_TOKEN_RBRACKET                        76
#define toad_TOKEN_CONST                           77
#define toad_TOKEN_NUMBER                          78
#define toad_TOKEN_INTEGER                         79
#define toad_TOKEN_STRING                          80
#define toad_TOKEN_TEMPLATE                        81
#define toad_TOKEN_NULL                            82
#define toad_TOKEN_COMMA                           83
#define toad_TOKEN_DOTDOT                          84
/* Appended without renumbering the SDK token IDs above. */
#define toad_TOKEN_NULLISH                         85
#define toad_TOKEN_FINALLY                         86
#define toad_TOKEN_LET                             87
#define toad_TOKEN_STRICT_EQ                       88
#define toad_TOKEN_STRICT_NE                       89
#define toad_TOKEN_INCREMENT                       90
#define toad_TOKEN_DECREMENT                       91
#define toad_TOKEN_UNION                           92
#define toad_TOKEN_ASSIGN_MOD                      93
#define toad_TOKEN_ASSIGN_POWER                    94
#define toad_TOKEN_ASSIGN_NULLISH                  95
#define toad_TOKEN_ASSIGN_AND                      96
#define toad_TOKEN_ASSIGN_OR                       97
#define toad_TOKEN_INTERSECTION                    98

/* Internal call name emitted by the parser. It is not a source identifier. */
#define TOAD_MODULE_IMPORT_NAME "@module.import"
#define TOAD_ASYNC_SUBMIT_NAME "@async.submit"
#define TOAD_ASYNC_PROMISE_NAME "@async.promise"
#define TOAD_ASYNC_SETTLE_NAME "@async.settle"
#define TOAD_ASYNC_GENERATOR_NAME "@async.generator"
/* for_in.of_values is zero for keys, one for values and two for awaited values. */
#define TOAD_FOR_AWAIT 2
#define TOAD_ASYNC_HANDLE_TYPE "AsyncHandle"
#define TOAD_ASYNC_THEN_NAME "@async.then"
#define TOAD_ASYNC_CATCH_NAME "@async.catch"
#define TOAD_ASYNC_FINALLY_NAME "@async.finally"

#endif /* TOAD_GRAMMAR_TOKENS_H */
