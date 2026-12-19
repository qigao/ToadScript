#ifndef TOAD_GRAMMAR_ACCESSOR_H
#define TOAD_GRAMMAR_ACCESSOR_H

#include <string.h>
#include <toad/types.h>

/* A colon cannot occur in a method identifier. Reusing the regular
 * method payload preserves the AST layout, clone rules and ownership. */
#define TOAD_GET_PREFIX "get:"
#define TOAD_SET_PREFIX "set:"
enum { TOAD_ACCESSOR_PREFIX_SIZE = sizeof(TOAD_GET_PREFIX) - 1 };
/* A generic callable stores its locally bound type parameter declarations
 * after the single return type. Normal syntax copies own that entire list. */
enum {
    TOAD_WRITEONLY_FIELD = 4, TOAD_CLASS_PARAMETER = 8,
    TOAD_REMOVE_READONLY = 16, TOAD_GENERIC_CALLABLE = 32,
    TOAD_TYPE_PREDICATE = 64, TOAD_DEFERRED_TYPE = 128,
    TOAD_DISTRIBUTIVE_TYPE = 256, TOAD_MAPPED_COPY = 512,
    TOAD_CONST_ENUM = 1024, TOAD_TYPE_ASSERTS = 2048,
    TOAD_AMBIENT_FUNCTION = 4096,
    /* 8192 is reserved for TOAD_RECURSIVE_REFERENCE. */
    TOAD_PROMISE_BATCH = 16384, TOAD_SEQUENCE_CONTRACT = 32768,
    TOAD_AMBIENT_CONSTANT = 65536
};

/* Per-element input and output contracts run inside the iterator loop.
 * Generic callback bindings remain on the call site's type_args. */
static inline const toad_type_t *toad_sequence_contract(const toad_node_t *site) {
    const toad_type_t *type = site ? site->annotation : NULL;
    return type && (type->qualifiers & TOAD_SEQUENCE_CONTRACT) ? type : NULL;
}

/* A const enum owns only a type-level list of keyed literal members. */
static inline int toad_is_const_enum(const toad_node_t *node) {
    return node && node->type == TOAD_NODE_TYPE_ALIAS && node->annotation &&
           (node->annotation->qualifiers & TOAD_CONST_ENUM);
}

static inline int toad_ambient_signature(const toad_type_t *type) {
    return type && type->kind == TOAD_TYPE_CALLABLE && (type->qualifiers & TOAD_AMBIENT_FUNCTION);
}

/* The declaration is erased. Reads carry their own copy of the contract
 * so that a retained function need not keep the declaring program alive. */
static inline int toad_ambient_constant(const toad_node_t *node) {
    return node && node->type == TOAD_NODE_TYPE_ALIAS && node->annotation &&
           (node->annotation->qualifiers & TOAD_AMBIENT_CONSTANT);
}

static inline int toad_ambient_read(const toad_node_t *node) {
    return node && node->type == TOAD_NODE_VARIABLE && node->annotation &&
           (node->annotation->qualifiers & TOAD_AMBIENT_CONSTANT);
}

static inline int toad_ambient_declaration(const toad_node_t *node) {
    return node && node->type == TOAD_NODE_TYPE_ALIAS &&
           (toad_ambient_signature(node->annotation) || toad_ambient_constant(node));
}

static inline int toad_erased_binding(const toad_node_t *node) {
    return toad_is_const_enum(node) || toad_ambient_declaration(node);
}

typedef enum { TOAD_PLAIN_METHOD, TOAD_GETTER, TOAD_SETTER } toad_accessor_kind_t;

static inline toad_accessor_kind_t toad_accessor_kind(const char *name) {
    if (name && !strncmp(name, TOAD_GET_PREFIX, TOAD_ACCESSOR_PREFIX_SIZE)) return TOAD_GETTER;
    if (name && !strncmp(name, TOAD_SET_PREFIX, TOAD_ACCESSOR_PREFIX_SIZE)) return TOAD_SETTER;
    return TOAD_PLAIN_METHOD;
}

#endif
