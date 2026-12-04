/**
 * @file grammar.h
 * @brief Public wrapper for the stable grammar token definitions.
 *
 * This file is a stable public interface that includes the generated
 * token definitions. External modules (like toad_script JIT compiler)
 * should include this file. The token definitions live in the shipped header.
 */

#ifndef TOAD_GRAMMAR_H
#define TOAD_GRAMMAR_H

#ifdef __cplusplus
extern "C" {
#endif

/* Always include the generated token definitions */
#include <toad/detail/grammar_gen.h>

#ifdef __cplusplus
}
#endif

#endif /* TOAD_GRAMMAR_H */
