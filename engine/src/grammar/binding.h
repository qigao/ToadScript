#ifndef TOAD_GRAMMAR_BINDING_H
#define TOAD_GRAMMAR_BINDING_H

#include <toad/types.h>
#include <toad/detail/grammar_gen.h>

typedef int (*toad_binding_visitor_t)(void *context, const char *name);

static inline int toad_declaration_kind(const toad_node_t *node) {
    if (!node) return 0;
    if (node->type == TOAD_NODE_DESTRUCTURING_ASSIGNMENT)
        return node->data.destructuring.declaration;
    if (node->type == TOAD_NODE_ASSIGNMENT || node->type == TOAD_NODE_CONSTANT_DECL)
        return node->data.assignment.declaration;
    return 0;
}

static inline int toad_lexical_binding(const toad_node_t *node) {
    int kind = toad_declaration_kind(node);
    return kind == toad_TOKEN_LET || kind == toad_TOKEN_CONST ||
           (node && node->type == TOAD_NODE_CONSTANT_DECL);
}

/* Declaration targets contain nested patterns, defaults and rest bindings.
 * Export collection and loop scopes must visit exactly the same names. */
static inline int toad_visit_pattern_names(const toad_node_t *target, void *context,
                                            toad_binding_visitor_t visit) {
    if (!target) return 1;
    switch (target->type) {
        case TOAD_NODE_ASSIGNMENT:
            return visit(context, target->data.assignment.name);
        case TOAD_NODE_VARIABLE:
            return visit(context, target->data.variable.name);
        case TOAD_NODE_SPREAD:
            return toad_visit_pattern_names(target->data.spread.child, context, visit);
        case TOAD_NODE_VECTOR:
            for (size_t i = 0; i < target->data.vector.count; ++i)
                if (!toad_visit_pattern_names(target->data.vector.elements[i], context, visit)) return 0;
            break;
        case TOAD_NODE_MAP_LITERAL:
            for (size_t i = 0; i < target->data.map_literal.count; ++i)
                if (!toad_visit_pattern_names(target->data.map_literal.values[i], context, visit)) return 0;
            break;
        default: break;
    }
    return 1;
}

static inline int toad_visit_binding_names(const toad_node_t *node, void *context,
                                            toad_binding_visitor_t visit) {
    if (node->type == TOAD_NODE_DESTRUCTURING_ASSIGNMENT)
        return toad_visit_pattern_names(node->data.destructuring.targets, context, visit);
    return visit(context, node->data.assignment.name);
}

#endif
