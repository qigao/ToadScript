/**
 * @file class.c
 * @brief Toad OOP - Class and Instance Runtime Implementation
 */

#include "internal.h"
#include <toad/detail/grammar_gen.h>
#include <cstl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ========================================================================
 * Hash Table Definitions for Methods and Fields
 * ======================================================================== */

// Hash table entry for method lookup (name -> func)
typedef struct {
    char *name;
    toad_func_t *func;
} method_entry_t;

// Hash table entry for field storage (name -> value)
typedef struct {
    char *name;
    toad_value_t value;
    int access_level;
    toad_class_t *owner_class;
    const char *declared_type;
    /* Shape versions protect caches. A selected nested write needs to know
     * when the value of this particular field was replaced. */
    uint64_t revision;
} field_entry_t;

/* ========================================================================
 * Internal Helpers
 * ======================================================================== */

static atomic_uint_fast64_t next_class_type_id = 1;

static void class_invalidate_cmeta(toad_class_t *klass) {
    if (klass) {
        klass->cmeta_ready = 0;
        klass->cmeta_data_ready = 0;
    }
}

static uint64_t class_cmeta_hash_byte(uint64_t hash, unsigned char byte) {
    hash ^= (uint64_t)byte;
    return hash * UINT64_C(1099511628211);
}

static uint64_t class_cmeta_hash_u64(uint64_t hash, uint64_t value) {
    for (unsigned int shift = 0; shift < 64; shift += 8)
        hash = class_cmeta_hash_byte(
            hash, (unsigned char)((value >> shift) & UINT64_C(0xff)));
    return hash;
}

static uint64_t class_cmeta_hash_string(uint64_t hash, const char *text) {
    if (text) {
        for (const unsigned char *p = (const unsigned char *)text; *p; ++p)
            hash = class_cmeta_hash_byte(hash, *p);
    }
    /* Delimit adjacent strings so ["ab","c"] != ["a","bc"]. */
    return class_cmeta_hash_byte(hash, 0xffu);
}

/*
 * The class runtime keeps its public storage opaque, but owns the raw CSTL
 * maps below.  Keys are borrowed `char *` values whose lifetime is owned by
 * the class/instance arena; values are byte-copied by HashMap.  No pointer
 * returned by a map is kept across a put/remove operation.
 */
static atomic_uint_fast64_t toad_class_method_epoch = 1;
static atomic_uint_fast64_t toad_class_field_epoch = 1;

enum { TOAD_METHOD_CACHE_SIZE = 4 };
typedef struct {
    const char *key;
    toad_func_t *method;
    uint64_t epoch;
    uint16_t argc;
    unsigned char typed;
} method_cache_slot_t;

typedef struct {
    hash_map_t map;
    int has_overloads;
    /* The class arena owns both the index and the referenced methods. */
    toad_property_t *properties;
    method_cache_slot_t cache[TOAD_METHOD_CACHE_SIZE];
} method_table_t;

/* A derived instance holds one projection for each generic class in
 * its prototype chain. Only the instance owns this list. */
typedef struct instance_types_s {
    const toad_class_t *owner;
    toad_type_t *arguments;
    toad_type_t *fields;
    toad_type_t *contract;
    struct instance_types_s *next;
} instance_types_t;

typedef struct {
    hash_map_t map;
    mem_buffer_t *storage; /* Borrowed from the script object's owning scope. */
    /* Only the class table links types from the class-owned syntax copy.
     * Plain named fields already have a native layout and need no entry. */
    toad_type_t *instance_types;
    toad_type_t *static_types;
    toad_type_t *contract;
    /* A class borrows its definition. */
    toad_node_t *definition;
    toad_func_t *initializers;
    int may_have_callables;
    uint64_t field_sync_epoch;
} field_table_t;

/* Every instance field (declared or dynamic) is indexed in klass->instance_field_names
 * and stored directly in instance->field_slots[]. Up to TOAD_INST_INLINE_SLOTS fields
 * live inline inside the arena-allocated instance_meta_t with zero heap allocations. */
enum { TOAD_INST_INLINE_SLOTS = 4 };
typedef struct {
    mem_buffer_t *storage;
    instance_types_t *specializations;
    uint64_t *slot_revisions;
    int may_have_callables;
    unsigned char heap_slots;
    toad_value_t inline_slots[TOAD_INST_INLINE_SLOTS];
    unsigned char inline_used[TOAD_INST_INLINE_SLOTS];
    bool inline_bools[TOAD_INST_INLINE_SLOTS];
    toad_cmeta_string_slot_t inline_strings[TOAD_INST_INLINE_SLOTS];
    uint64_t inline_revs[TOAD_INST_INLINE_SLOTS];
} instance_meta_t;

/* Receiver-dependent fields borrow their declaring method scope. Wrap
 * the expression in a return node so its own annotation (for example,
 * a generic call signature) remains separate from the field contract. */
int toad_class_add_initializer(toad_class_t *klass, toad_node_t *field, toad_env_t *scope) {
    field_table_t *table = klass->static_fields;
    toad_func_t *fn = MEM_ALLOC(klass->arena, toad_func_t);
    if (!fn) return 0;
    *fn = (toad_func_t){.name = field->data.field_decl.name, .is_script = 1,
                        .owner_class = klass, .closure_env = scope, .next = table->initializers};
    toad_node_t *body = MEM_ALLOC(klass->arena, toad_node_t);
    if (!body) return 0;
    *body = (toad_node_t){.type = TOAD_NODE_FLOW, .line = field->line, .column = field->column,
                          .annotation = field->annotation};
    body->data.flow.type = toad_TOKEN_RETURN;
    body->data.flow.value = field->data.field_decl.initializer;
    fn->data.script.body = body;
    table->initializers = fn;
    return 1;
}

toad_func_t *toad_class_initializers(const toad_class_t *klass) {
    const field_table_t *table = klass->static_fields;
    return table ? table->initializers : NULL;
}

static int callable_field_type(toad_value_type_t type) {
    return type == TOAD_VAL_FUNCTION || type == TOAD_VAL_BOUND_METHOD || type == TOAD_VAL_CLASS;
}

/* Ordinary method calls skip field lookups until the first callable is
 * stored. A stale positive only costs a lookup. The actual slot decides. */
int toad_callable_field(toad_class_t *klass, toad_instance_t *instance, const char *name,
                        toad_value_t *callee) {
    if (instance) {
        const instance_meta_t *meta = (const instance_meta_t *)instance->fields;
        if (!meta || !meta->may_have_callables || !toad_instance_get_field(instance, name, callee))
            return 0;
    } else {
        toad_class_t *owner = klass;
        while (owner && !((field_table_t *)owner->static_fields)->may_have_callables)
            owner = owner->prototype;
        if (!owner || !toad_class_get_static_field(klass, name, callee)) return 0;
    }
    return callable_field_type(callee->type) && !toad_class_lookup_method(klass, name, !instance);
}

void toad_class_link_definition(toad_class_t *klass, toad_node_t *definition) {
    field_table_t *table = klass->static_fields;
    table->definition = definition;
}

toad_node_t *toad_class_type_definition(const toad_class_t *klass) {
    const field_table_t *table = klass ? klass->static_fields : NULL;
    return table ? table->definition : NULL;
}

static const instance_types_t *instance_types_for(const toad_instance_t *instance,
                                                   const toad_class_t *owner) {
    if (!instance || !owner) return NULL;
    const instance_meta_t *meta = (const instance_meta_t *)instance->fields;
    for (const instance_types_t *p = meta ? meta->specializations : NULL; p; p = p->next)
        if (p->owner == owner || (owner->type_id && p->owner->type_id == owner->type_id)) return p;
    return NULL;
}

const toad_type_t *toad_instance_arguments_for(const toad_instance_t *instance,
                                              const toad_class_t *owner) {
    const instance_types_t *types = instance_types_for(instance, owner);
    return types ? types->arguments : NULL;
}

const toad_type_t *toad_instance_type_arguments(const toad_instance_t *instance) {
    return instance ? toad_instance_arguments_for(instance, instance->klass) : NULL;
}

const toad_type_t *toad_instance_contract(const toad_instance_t *instance, const toad_class_t *owner) {
    const instance_types_t *types = instance_types_for(instance, owner);
    return types ? types->contract : toad_class_contract(owner);
}

int toad_bind_instance_types(toad_instance_t *instance, const toad_type_t *arguments,
                             toad_env_t *env) {
    instance_meta_t *meta = (instance_meta_t *)instance->fields;
    instance_types_t *head = NULL;
    toad_type_t *actuals = arguments ? toad_copy_type_arguments(arguments, env, instance->arena) : NULL;
    if (arguments && !actuals) goto fail;
    for (toad_class_t *owner = instance->klass; owner; owner = owner->prototype) {
        field_table_t *source = owner->static_fields;
        toad_node_t *definition = toad_class_type_definition(owner);
        if (!definition || !definition->type_args) {
            if (actuals) {
                throw_error(env, definition, "Class '%s' takes no type arguments", owner->name);
                return 0;
            }
            const toad_type_t *base = toad_class_base_type(definition);
            if (base && base->children) {
                actuals = toad_copy_type_arguments(base->children, env, instance->arena);
                if (!actuals) goto fail;
            }
            continue;
        }
        if (!actuals) {
            throw_error(env, definition, "Missing type arguments for '%s'", owner->name);
            return 0;
        }
        instance_types_t *types = MEM_ALLOC(instance->arena, instance_types_t);
        if (!types) goto fail;
        toad_type_t declarations = {.kind = TOAD_TYPE_RECORD, .name = owner->name,
                                    .children = source->instance_types, .result = source->contract};
        toad_type_t *next = NULL;
        toad_type_t *applied = toad_specialize_instance_types(instance, owner, actuals, &declarations,
                                                              &next, env);
        if (!applied) return 0;
        *types = (instance_types_t){.owner = owner, .arguments = actuals, .fields = applied->children,
                                    .contract = applied->result, .next = head};
        head = types;
        actuals = next;
    }
    meta->specializations = head;
    return 1;
fail:
    throw_error(env, NULL, "Cannot resolve or retain class type arguments for '%s'",
                instance->klass->name);
    return 0;
}

void toad_class_link_contract(toad_class_t *klass, toad_type_t *contract) {
    field_table_t *fields = klass->static_fields;
    fields->contract = contract;
}

const toad_type_t *toad_class_contract(const toad_class_t *klass) {
    const field_table_t *fields = klass->static_fields;
    return fields ? fields->contract : NULL;
}

int toad_class_link_field_type(toad_class_t *klass, toad_node_t *field) {
    const toad_type_t *declared = field->annotation;
    if (!declared || (declared->kind == TOAD_TYPE_NAME && !declared->qualifiers && !declared->children))
        return 1;
    /* Do not turn a standalone annotation into the head of a field list.
     * Copying that syntax later would copy every preceding field as well. */
    toad_type_t *type = MEM_ALLOC(klass->arena, toad_type_t);
    if (!type) return 0;
    *type = *declared;
    field_table_t *fields = klass->static_fields;
    toad_type_t **head = field->data.field_decl.is_static ? &fields->static_types : &fields->instance_types;
    type->key = field->data.field_decl.name;
    type->optional = field->optional_parameter;
    type->next = *head;
    *head = type;
    return 1;
}

static const toad_type_t *class_field_type(const toad_class_t *owner, const toad_instance_t *instance,
                                            const char *name, int is_static) {
    if (!owner || !owner->static_fields) return NULL;
    const field_table_t *fields = owner->static_fields;
    const instance_types_t *types = instance_types_for(instance, owner);
    const toad_type_t *type = is_static ? fields->static_types
                                       : types ? types->fields : fields->instance_types;
    for (; type; type = type->next)
        if (!strcmp(name, type->key)) return type;
    if (!is_static) {
        for (const toad_class_t *k = owner; k; k = k->prototype) {
            const toad_type_t *shape = toad_instance_contract(instance, k);
            for (type = shape ? shape->children : NULL; type; type = type->next)
                if (!strcmp(name, type->key)) return type;
        }
    }
    return NULL;
}

const toad_type_t *toad_member_type(const toad_class_t *owner, const toad_instance_t *instance,
                                    const char *name) {
    return class_field_type(owner, instance, name, !instance);
}

mem_buffer_t *toad_object_storage(toad_value_t value) {
    if (value.type == TOAD_VAL_CLASS) {
        toad_class_t *klass = value.data.class_val.klass;
        field_table_t *fields = klass ? (field_table_t *)klass->static_fields : NULL;
        return fields ? fields->storage : NULL;
    }
    toad_instance_t *instance = value.type == TOAD_VAL_BOUND_METHOD
        ? value.data.bound_method_val.instance
        : value.type == TOAD_VAL_INSTANCE ? value.data.instance_val.instance : NULL;
    instance_meta_t *meta = instance ? (instance_meta_t *)instance->fields : NULL;
    return meta ? meta->storage : NULL;
}

void toad_object_set_storage(toad_value_t value, mem_buffer_t *storage) {
    if (value.type == TOAD_VAL_CLASS) {
        toad_class_t *klass = value.data.class_val.klass;
        if (klass && klass->static_fields)
            ((field_table_t *)klass->static_fields)->storage = storage;
        return;
    }
    toad_instance_t *instance = value.type == TOAD_VAL_BOUND_METHOD
        ? value.data.bound_method_val.instance
        : value.type == TOAD_VAL_INSTANCE ? value.data.instance_val.instance : NULL;
    if (instance && instance->fields)
        ((instance_meta_t *)instance->fields)->storage = storage;
}

/* Count storage outside the owning scope's arena. Inline slots live in
 * the arena; heap-grown slot arrays and owned CMeta string buffers do not. */
static size_t add_storage(size_t total, size_t count, size_t stride) {
    if (stride && count > (SIZE_MAX - total) / stride) return SIZE_MAX;
    return total + count * stride;
}

size_t toad_object_storage_bytes(toad_value_t value) {
    if (value.type == TOAD_VAL_INSTANCE) {
        toad_instance_t *obj = value.data.instance_val.instance;
        instance_meta_t *meta = obj ? (instance_meta_t *)obj->fields : NULL;
        if (!meta) return 0;
        size_t bytes = 0;
        if (meta->heap_slots) {
            size_t stride = sizeof(*obj->field_slots) + sizeof(*obj->field_slot_used) +
                            sizeof(*obj->cmeta_bool_slots) + sizeof(*obj->cmeta_string_slots) +
                            sizeof(*meta->slot_revisions);
            bytes = add_storage(bytes, obj->field_slot_capacity, stride);
        }
        for (size_t i = 0; i < obj->field_slot_count; ++i)
            if (obj->cmeta_string_slots && obj->cmeta_string_slots[i].owned)
                bytes = add_storage(bytes, obj->cmeta_string_slots[i].length, 1);
        return bytes;
    }
    if (value.type == TOAD_VAL_CLASS) {
        toad_class_t *k = value.data.class_val.klass;
        field_table_t *fields = k ? (field_table_t *)k->static_fields : NULL;
        if (!fields) return 0;
        size_t bytes = add_storage(sizeof(*fields), 1, toad_table_storage_bytes(&fields->map));
        method_table_t *tables[] = {k->constructors, k->methods, k->static_methods, k->abstract_methods};
        for (size_t i = 0; i < sizeof(tables) / sizeof(tables[0]); ++i) {
            if (!tables[i]) continue;
            bytes = add_storage(bytes, 1, sizeof(*tables[i]));
            bytes = add_storage(bytes, 1, toad_table_storage_bytes(&tables[i]->map));
        }
        size_t stride = sizeof(*k->instance_field_names) + sizeof(*k->instance_field_types) +
                        sizeof(*k->instance_field_access_levels) + sizeof(*k->instance_field_owners) +
                        sizeof(*k->instance_field_defaults) + sizeof(*k->instance_field_has_default);
        bytes = add_storage(bytes, k->instance_field_capacity, stride);
        bytes = add_storage(bytes, k->interface_capacity, sizeof(*k->interfaces));
        return bytes;
    }
    return 0;
}

typedef enum { TABLE_FIND, TABLE_INSERT, TABLE_REPLACE, TABLE_DELETE } table_operation_t;

static size_t toad_name_hash(const void *key, size_t key_size, void *context) {
    const char *const *name = (const char *const *)key;
    size_t hash = 5381u;
    (void)key_size;
    (void)context;
    if (!name || !*name) return 0u;
    for (const unsigned char *p = (const unsigned char *)*name; *p; ++p)
        hash = ((hash << 5u) + hash) ^ *p;
    return hash;
}

static bool toad_name_equal(const void *left, const void *right,
                              size_t key_size, void *context) {
    const char *const *lhs = (const char *const *)left;
    const char *const *rhs = (const char *const *)right;
    (void)key_size;
    (void)context;
    return lhs && rhs && *lhs && *rhs && strcmp(*lhs, *rhs) == 0;
}

/* A table has one set of entries. Replacing an existing field only
 * updates its slot, so hot writes need no allocation or table scan. */
#define TOAD_DEFINE_TABLE(prefix, T) \
static prefix##_t *prefix##_new(size_t entry_limit) { \
    prefix##_t *table = calloc(1, sizeof(*table)); \
    if (!table) return NULL; \
    if (hash_map_init_bytes(&table->map, sizeof(char *), _Alignof(char *), \
                            sizeof(T), _Alignof(T), entry_limit, \
                            toad_name_hash, toad_name_equal, NULL) != STL_OK) { \
        free(table); \
        return NULL; \
    } \
    return table; \
} \
static void prefix##_destroy(prefix##_t **table) { \
    if (!table || !*table) return; \
    hash_map_raw_destroy_storage(&(*table)->map); \
    free(*table); \
    *table = NULL; \
} \
static int prefix##_apply(prefix##_t *table, T entry, table_operation_t operation, T *result) { \
    if (!table || !entry.name) return 0; \
    T *stored = hash_map_get(&table->map, &entry.name); \
    if (operation == TABLE_FIND) { \
        if (!stored) return 0; \
        if (result) *result = *stored; \
        return 1; \
    } \
    if (operation == TABLE_DELETE) \
        return stored && hash_map_remove(&table->map, &entry.name, result) == STL_OK; \
    if (stored) { \
        if (operation != TABLE_REPLACE) return 0; \
        *stored = entry; \
    } else if (hash_map_put(&table->map, &entry.name, &entry) != STL_OK) return 0; \
    if (result) *result = entry; \
    return 1; \
}

TOAD_DEFINE_TABLE(method_table, method_entry_t)
TOAD_DEFINE_TABLE(field_table, field_entry_t)
#undef TOAD_DEFINE_TABLE

static char *method_arity_key(const char *name, size_t argc) {
    if (!name) return NULL;
    int needed = snprintf(NULL, 0, "%s@%zu", name, argc);
    if (needed < 0) return NULL;

    char *key = (char *)malloc((size_t)needed + 1);
    if (!key) return NULL;
    snprintf(key, (size_t)needed + 1, "%s@%zu", name, argc);
    return key;
}

static const char *value_signature_type(toad_value_t value) {
    switch (value.type) {
        case TOAD_VAL_NUMBER:
        case TOAD_VAL_INTEGER:
            return "number";
        case TOAD_VAL_STRING:
            return "string";
        case TOAD_VAL_VECTOR:
            return "vector";
        case TOAD_VAL_MAP:
            return "map";
        case TOAD_VAL_OBJECT:
            return "object";
        case TOAD_VAL_NULL:
            return "null";
        case TOAD_VAL_LIST:
            return "list";
        case TOAD_VAL_FUNCTION:
        case TOAD_VAL_BOUND_METHOD:
            return "function";
        case TOAD_VAL_CLASS:
            return "class";
        case TOAD_VAL_INSTANCE:
            return "instance";
        default:
            return "unknown";
    }
}

const char *toad_method_parameter_type(const toad_node_t *param) {
    if (!param || !param->annotation) return NULL;
    const toad_type_t *type = param->annotation;
    if (type->kind == TOAD_TYPE_NAME ||
        (type->kind == TOAD_TYPE_RECORD && type->name && strcmp(type->name, "object")))
        return type->name;
    return NULL;
}

static int method_has_full_type_signature(toad_func_t *method) {
    if (!method || !method->is_script || method->data.script.arg_count == 0) return 0;
    for (size_t i = 0; i < method->data.script.arg_count; ++i) {
        if (!toad_method_parameter_type(method->data.script.arg_params[i])) return 0;
    }
    return 1;
}

static toad_class_t *method_resolve_declared_class(toad_func_t *method,
                                                     const char *declared_type);

static char *method_decl_type_key(const char *name, toad_func_t *method) {
    if (!name || !method_has_full_type_signature(method)) return NULL;

    size_t len = strlen(name) + 32;
    for (size_t i = 0; i < method->data.script.arg_count; ++i) {
        len += strlen(toad_method_parameter_type(method->data.script.arg_params[i])) + 1;
    }

    char *key = (char *)malloc(len);
    if (!key) return NULL;

    int written = snprintf(key, len, "%s@%zu", name, method->data.script.arg_count);
    for (size_t i = 0; i < method->data.script.arg_count; ++i) {
        written += snprintf(key + written, len - (size_t)written, "@%s",
                            toad_method_parameter_type(method->data.script.arg_params[i]));
    }
    return key;
}

static char *method_decl_identity_key(const char *name, toad_func_t *method) {
    if (!name || !method_has_full_type_signature(method)) return NULL;

    size_t len = strlen(name) + 32;
    for (size_t i = 0; i < method->data.script.arg_count; ++i) {
        const char *declared_type = toad_method_parameter_type(method->data.script.arg_params[i]);
        toad_class_t *declared_class =
            method_resolve_declared_class(method, declared_type);
        len += declared_class ? 32 : strlen(declared_type) + 1;
    }

    char *key = (char *)malloc(len);
    if (!key) return NULL;

    int written = snprintf(key, len, "%s@%zu", name, method->data.script.arg_count);
    for (size_t i = 0; i < method->data.script.arg_count; ++i) {
        const char *declared_type = toad_method_parameter_type(method->data.script.arg_params[i]);
        toad_class_t *declared_class =
            method_resolve_declared_class(method, declared_type);
        if (declared_class) {
            written += snprintf(key + written, len - (size_t)written, "@#%llu",
                                (unsigned long long)declared_class->type_id);
        } else {
            written += snprintf(key + written, len - (size_t)written, "@%s",
                                declared_type);
        }
    }
    return key;
}

/* Use the narrow runtime tag for a direct hit. The scoring pass still
 * admits an integer where the only numeric declaration is number. */
static const char *exact_signature_type(toad_value_t value) {
    if (value.type == TOAD_VAL_INTEGER) return "int64";
    if (value.type == TOAD_VAL_BOOL) return "boolean";
    return value_signature_type(value);
}

static int class_name_match_depth(toad_class_t *klass, const char *name) {
    int depth = 0;
    for (toad_class_t *current = klass; current; current = current->prototype) {
        if (current->name && strcmp(current->name, name) == 0) return depth;
        int best_interface_depth = -1;
        for (size_t i = 0; i < current->interface_count; ++i) {
            int interface_depth = class_name_match_depth(current->interfaces[i], name);
            if (interface_depth >= 0 &&
                (best_interface_depth < 0 || interface_depth < best_interface_depth)) {
                best_interface_depth = interface_depth;
            }
        }
        /* Crossing into an implemented interface is one inheritance edge.
         * Preserve that cost so a directly implemented derived interface
         * outranks one of its ancestor interfaces during overload dispatch. */
        if (best_interface_depth >= 0) return depth + 1 + best_interface_depth;
        depth++;
    }
    return -1;
}

static int class_identity_match_depth(toad_class_t *klass, toad_class_t *target) {
    int depth = 0;
    if (!klass || !target) return -1;

    for (toad_class_t *current = klass; current; current = current->prototype) {
        if (current == target ||
            (current->type_id != 0 && current->type_id == target->type_id)) {
            return depth;
        }
        int best_interface_depth = -1;
        for (size_t i = 0; i < current->interface_count; ++i) {
            int interface_depth =
                class_identity_match_depth(current->interfaces[i], target);
            if (interface_depth >= 0 &&
                (best_interface_depth < 0 || interface_depth < best_interface_depth)) {
                best_interface_depth = interface_depth;
            }
        }
        /* See class_name_match_depth: interface edges contribute to the
         * distance used to choose the most specific typed overload. */
        if (best_interface_depth >= 0) return depth + 1 + best_interface_depth;
        depth++;
    }

    return -1;
}

static int instance_value_matches_field_type(toad_class_t *klass,
                                              toad_value_t value,
                                              const char *declared_type);

static toad_class_t *method_resolve_declared_class(toad_func_t *method,
                                                     const char *declared_type) {
    if (!method || !declared_type) return NULL;

    if (method->owner_class && method->owner_class->name &&
        strcmp(method->owner_class->name, declared_type) == 0) {
        return method->owner_class;
    }

    if (method->closure_env) {
        toad_value_t type_value = toad_env_get(method->closure_env, declared_type);
        if (type_value.type == TOAD_VAL_CLASS && type_value.data.class_val.klass) {
            return type_value.data.class_val.klass;
        }
    }

    return NULL;
}

static int value_matches_declared_type(toad_value_t value, const char *declared_type,
                                       toad_func_t *method) {
    if (!declared_type) return 0;

    if (value.type == TOAD_VAL_INTEGER && (strcmp(declared_type, "int64") == 0 ||
        strcmp(declared_type, "int") == 0 || strcmp(declared_type, "integer") == 0)) return 11;
    if (value.type == TOAD_VAL_BOOL && (strcmp(declared_type, "boolean") == 0 ||
        strcmp(declared_type, "bool") == 0)) return 10;
    if (strcmp(declared_type, value_signature_type(value)) == 0) return 10;

    toad_class_t *declared_class = method_resolve_declared_class(method, declared_type);
    if (declared_class) {
        toad_class_t *value_class = NULL;
        if (value.type == TOAD_VAL_INSTANCE && value.data.instance_val.instance) {
            value_class = value.data.instance_val.instance->klass;
        } else if (value.type == TOAD_VAL_CLASS && value.data.class_val.klass) {
            value_class = value.data.class_val.klass;
        }

        int depth = class_identity_match_depth(value_class, declared_class);
        return depth >= 0 ? 100 - depth : 0;
    }

    if (value.type == TOAD_VAL_INSTANCE && value.data.instance_val.instance) {
        toad_instance_t *instance = value.data.instance_val.instance;
        int depth = class_name_match_depth(instance->klass, declared_type);
        if (depth >= 0) return 100 - depth;
    }

    if (value.type == TOAD_VAL_CLASS && value.data.class_val.klass) {
        int depth = class_name_match_depth(value.data.class_val.klass, declared_type);
        if (depth >= 0) return 100 - depth;
    }

    return 0;
}

static int method_match_type_score(toad_func_t *method, const char *name,
                                   size_t argc, const toad_value_t *args) {
    if (!method || !name || !args || !method_has_full_type_signature(method)) return 0;
    if (!method->name || strcmp(method->name, name) != 0) return 0;
    if (method->data.script.arg_count != argc) return 0;

    int score = 0;
    for (size_t i = 0; i < argc; ++i) {
        const char *declared_type = toad_method_parameter_type(method->data.script.arg_params[i]);
        int param_score = value_matches_declared_type(args[i], declared_type, method);
        if (param_score <= 0) return 0;
        score += param_score;
    }
    return score;
}

static toad_func_t *method_table_find_typed_match(void *table, const char *name,
                                                    size_t argc,
                                                    const toad_value_t *args) {
    if (!table || !name || (argc > 0 && !args)) return NULL;

    method_table_t *htab = table;
    size_t bound = hash_map_capacity(&htab->map);
    toad_func_t *best = NULL;
    int best_score = 0;

    for (size_t i = 0; i < bound; ++i) {
        method_entry_t *item = hash_map_value_at(&htab->map, i);
        if (!item) continue;
        toad_func_t *method = item->func;
        int score = method_match_type_score(method, name, argc, args);
        if (score > best_score) {
            best_score = score;
            best = method;
        }
    }

    return best;
}

/* Exact typed and positional overloads win before defaults or rest.
 * Validate optional arity without evaluating default expressions here. */
static toad_func_t *method_table_find_flexible(method_table_t *table, const char *name,
                                                size_t argc, const toad_value_t *args) {
    if (!table || !name || (argc && !args)) return NULL;
    toad_func_t *best = NULL;
    size_t best_score = 0;
    size_t bound = hash_map_capacity(&table->map);
    for (size_t i = 0; i < bound; ++i) {
        method_entry_t *item = hash_map_value_at(&table->map, i);
        toad_func_t *fn = item ? item->func : NULL;
        if (!fn || fn == best || !fn->is_script || !fn->name || strcmp(fn->name, name)) continue;
        size_t count = fn->data.script.arg_count;
        toad_node_t **params = fn->data.script.arg_params;
        if (!count || !params) continue;
        int rest = params[count - 1] && params[count - 1]->type == TOAD_NODE_SPREAD;
        size_t positional = count - rest;
        if (argc > positional && !rest) continue;
        size_t j = argc;
        for (; j < positional; ++j) {
            toad_node_t *param = params[j];
            if (!param || (!param->optional_parameter && param->type != TOAD_NODE_ASSIGNMENT &&
                           param->type != TOAD_NODE_DESTRUCTURING_ASSIGNMENT)) break;
        }
        if (j < positional) continue;
        size_t score = 1;
        for (j = 0; j < argc; ++j) {
            toad_node_t *param = params[j < positional ? j : positional];
            const toad_type_t *type = param ? param->annotation : NULL;
            if (!type) continue;
            if (j >= positional) type = type->children;
            if (param->optional_parameter && args[j].type == TOAD_VAL_NULL) continue;
            if (type && type->kind == TOAD_TYPE_NAME &&
                method_resolve_declared_class(fn, type->name)) {
                if (!value_matches_declared_type(args[j], type->name, fn)) break;
            } else if (!toad_type_accepts(type, args[j], fn->closure_env)) break;
            score += type && type->kind == TOAD_TYPE_NAME &&
                     !strcmp(type->name, exact_signature_type(args[j])) ? 2 : 1;
        }
        if (j == argc && score > best_score) {
            best = fn;
            best_score = score;
        }
    }
    return best;
}

/* The key has the same prefix as the arity entry. Build it once per
 * dispatch and reuse the prefix after checking exact and nominal types.
 * No table operation takes ownership of this temporary key. */
static toad_func_t *method_table_resolve(method_table_t *table, const char *name,
                                         size_t argc, const toad_value_t *args) {
    enum { INLINE_CALL_KEY_BYTES = 128 };
    char local[INLINE_CALL_KEY_BYTES], digits[3 * sizeof(size_t)];
    if (!table || !name || (argc && !args)) return NULL;
    size_t n = argc, count = 0;
    do {
        digits[count++] = (char)('0' + n % 10);
        n /= 10;
    } while (n);
    size_t name_len = strlen(name);
    if (name_len > SIZE_MAX - count - 2) return NULL;
    size_t prefix = name_len + 1 + count;
    size_t size = prefix + 1;
    for (size_t i = 0; i < argc; ++i) {
        size_t extra = 1 + strlen(exact_signature_type(args[i]));
        if (size > SIZE_MAX - extra) return NULL;
        size += extra;
    }
    char *key = size <= sizeof(local) ? local : malloc(size);
    if (!key) return NULL;
    memcpy(key, name, name_len);
    char *cursor = key + name_len;
    *cursor++ = '@';
    while (count) *cursor++ = digits[--count];
    for (size_t i = 0; i < argc; ++i) {
        const char *tag = exact_signature_type(args[i]);
        size_t len = strlen(tag);
        *cursor++ = '@';
        memcpy(cursor, tag, len);
        cursor += len;
    }
    *cursor = 0;
    method_entry_t search = {.name = key}, result;
    toad_func_t *method = method_table_apply(table, search, TABLE_FIND, &result) ? result.func : NULL;
    if (!method && argc) {
        method = method_table_find_typed_match(table, name, argc, args);
        if (!method) {
            key[prefix] = 0;
            if (method_table_apply(table, search, TABLE_FIND, &result)) method = result.func;
        }
    }
    if (key != local) free(key);
    return method ? method : method_table_find_flexible(table, name, argc, args);
}

static int method_entry_is_for_func(method_entry_t entry) {
    if (!entry.name || !entry.func || !entry.func->name) return 0;
    if (strcmp(entry.name, entry.func->name) == 0) return 1;

    char *arity_key =
        method_arity_key(entry.func->name, entry.func->data.script.arg_count);
    if (!arity_key) return 0;
    int matches = strcmp(entry.name, arity_key) == 0;
    free(arity_key);
    if (matches) return 1;

    char *type_key = method_decl_type_key(entry.func->name, entry.func);
    if (!type_key) return 0;
    matches = strcmp(entry.name, type_key) == 0;
    free(type_key);
    return matches;
}

static int field_table_find(void *table, const char *name, field_entry_t *out_entry) {
    if (!table || !name) return 0;

    field_table_t *htab = table;
    field_entry_t search;
    field_entry_t result;
    search.name = (char *)name;

    if (!field_table_apply(htab, search, TABLE_FIND, &result)) return 0;
    if (out_entry) *out_entry = result;
    return 1;
}

static toad_value_t *field_table_find_slot(void *table, const char *name) {
    if (!table || !name) return NULL;

    field_table_t *htab = table;
    char *key = (char *)name;
    field_entry_t *entry = (field_entry_t *)hash_map_get(&htab->map, &key);
    return entry ? &entry->value : NULL;
}

static int method_table_find(void *table, const char *name, method_entry_t *out_entry) {
    if (!table || !name) return 0;

    method_table_t *htab = table;
    method_entry_t search;
    method_entry_t result;
    search.name = (char *)name;

    if (!method_table_apply(htab, search, TABLE_FIND, &result)) return 0;
    if (out_entry) *out_entry = result;
    return 1;
}

static int method_parse_arity_requirement(const char *name, size_t *out_name_len,
                                          size_t *out_argc) {
    if (!name) return 0;

    const char *at = strchr(name, '@');
    if (!at || at == name || !at[1]) return 0;

    size_t argc = 0;
    for (const char *p = at + 1; *p; ++p) {
        if (*p < '0' || *p > '9') return 0;
        argc = argc * 10 + (size_t)(*p - '0');
    }

    if (out_name_len) *out_name_len = (size_t)(at - name);
    if (out_argc) *out_argc = argc;
    return 1;
}

static int method_table_has_func_with_arity(void *table, const char *name,
                                            size_t name_len, size_t argc) {
    if (!table || !name) return 0;

    method_table_t *htab = table;
    size_t bound = hash_map_capacity(&htab->map);

    for (size_t i = 0; i < bound; ++i) {
        method_entry_t *item = hash_map_value_at(&htab->map, i);
        if (!item) continue;

        toad_func_t *func = item->func;
        if (!func || !func->is_script || !func->name) continue;
        if (func->data.script.arg_count != argc) continue;
        if (strlen(func->name) != name_len) continue;
        if (strncmp(func->name, name, name_len) == 0) return 1;
    }

    return 0;
}

static int method_classes_same(toad_class_t *left, toad_class_t *right) {
    if (!left || !right) return 0;
    return left == right || (left->type_id != 0 && left->type_id == right->type_id);
}

static int method_signatures_exactly_match(toad_func_t *requirement,
                                           toad_func_t *candidate) {
    if (!requirement || !candidate || !requirement->name || !candidate->name) return 0;
    if (strcmp(requirement->name, candidate->name) != 0) return 0;
    if (requirement->is_static_method != candidate->is_static_method) return 0;
    if (requirement->data.script.arg_count != candidate->data.script.arg_count) return 0;

    if (!method_has_full_type_signature(requirement)) return 1;
    if (!method_has_full_type_signature(candidate)) return 0;

    for (size_t i = 0; i < requirement->data.script.arg_count; ++i) {
        const char *required_type =
            toad_method_parameter_type(requirement->data.script.arg_params[i]);
        const char *candidate_type =
            toad_method_parameter_type(candidate->data.script.arg_params[i]);
        if (!required_type || !candidate_type) return 0;

        toad_class_t *required_class =
            method_resolve_declared_class(requirement, required_type);
        toad_class_t *candidate_class =
            method_resolve_declared_class(candidate, candidate_type);
        if (required_class || candidate_class) {
            if (!method_classes_same(required_class, candidate_class)) return 0;
            continue;
        }

        if (strcmp(required_type, candidate_type) != 0) return 0;
    }

    return 1;
}

static int method_requirement_satisfied_by_func(const char *requirement_name,
                                                toad_func_t *requirement,
                                                toad_func_t *candidate) {
    if (!requirement_name || !candidate || !candidate->name) return 0;

    if (requirement) return method_signatures_exactly_match(requirement, candidate);

    if (strcmp(requirement_name, candidate->name) == 0) {
        return candidate->data.script.arg_count == 0;
    }

    size_t method_name_len = 0;
    size_t argc = 0;
    if (method_parse_arity_requirement(requirement_name, &method_name_len, &argc)) {
        return strlen(candidate->name) == method_name_len &&
               strncmp(candidate->name, requirement_name, method_name_len) == 0 &&
               candidate->data.script.arg_count == argc;
    }

    char *type_key = method_decl_type_key(candidate->name, candidate);
    int matches = type_key && strcmp(requirement_name, type_key) == 0;
    free(type_key);
    return matches;
}

static int method_table_has_func_satisfying(void *table, const char *requirement_name,
                                            toad_func_t *requirement) {
    if (!table || !requirement_name) return 0;

    method_table_t *htab = table;
    size_t bound = hash_map_capacity(&htab->map);

    for (size_t i = 0; i < bound; ++i) {
        method_entry_t *item = hash_map_value_at(&htab->map, i);
        if (!item) continue;
        if (!method_entry_is_for_func(*item)) continue;
        if (method_requirement_satisfied_by_func(
                requirement_name, requirement, item->func)) {
            return 1;
        }
    }

    return 0;
}

/* An abstract declaration is a valid override target, but never a
 * callable method for normal lookup or super dispatch. */
int toad_class_declares_abstract(toad_class_t *klass, toad_func_t *signature) {
    if (!klass || !klass->abstract_methods || !signature) return 0;
    method_table_t *table = klass->abstract_methods;
    size_t count = hash_map_capacity(&table->map);
    for (size_t i = 0; i < count; ++i) {
        method_entry_t *item = hash_map_value_at(&table->map, i);
        if (item && method_requirement_satisfied_by_func(item->name, item->func, signature))
            return 1;
    }
    return 0;
}

static int class_has_own_concrete_method(toad_class_t *klass, const char *name) {
    method_entry_t entry;
    if (!klass || !name) return 0;

    if (method_table_find(klass->methods, name, &entry) && entry.func) return 1;

    size_t method_name_len = 0;
    size_t argc = 0;
    if (!method_parse_arity_requirement(name, &method_name_len, &argc)) return 0;

    return method_table_has_func_with_arity(
        klass->methods, name, method_name_len, argc);
}

static int class_has_own_concrete_method_signature(toad_class_t *klass,
                                                   const char *name,
                                                   toad_func_t *signature) {
    if (!klass || !name) return 0;
    if (!signature) return class_has_own_concrete_method(klass, name);
    return method_table_has_func_satisfying(
        signature->is_static_method ? klass->static_methods : klass->methods,
        name, signature);
}

static int class_has_concrete_method_signature(toad_class_t *klass,
                                               const char *name,
                                               toad_func_t *signature) {
    for (toad_class_t *current = klass; current; current = current->prototype) {
        if (class_has_own_concrete_method_signature(current, name, signature)) return 1;
    }
    return 0;
}

static void class_remove_abstract_method(toad_class_t *klass, const char *name) {
    if (!klass || !klass->abstract_methods || !name) return;

    method_table_t *htab = klass->abstract_methods;
    method_entry_t search;
    method_entry_t result;
    search.name = (char *)name;

    if (method_table_apply(htab, search, TABLE_FIND, &result)) {
        method_table_apply(htab, search, TABLE_DELETE, &result);
    }
}

static void class_remove_satisfied_abstract_methods(toad_class_t *klass,
                                                    toad_func_t *method_func) {
    if (!klass || !klass->abstract_methods || !method_func) return;

    method_table_t *htab = klass->abstract_methods;
    size_t bound = hash_map_capacity(&htab->map);
    const char **satisfied = (const char **)calloc(bound, sizeof(*satisfied));
    size_t satisfied_count = 0;
    if (!satisfied && bound != 0) return;

    for (size_t i = 0; i < bound; ++i) {
        method_entry_t *item = hash_map_value_at(&htab->map, i);
        if (!item || !item->name) continue;
        if (!method_requirement_satisfied_by_func(
                item->name, item->func, method_func)) {
            continue;
        }

        satisfied[satisfied_count++] = item->name;
    }

    for (size_t i = 0; i < satisfied_count; ++i) {
        method_entry_t search = { .name = (char *)satisfied[i] };
        method_entry_t result;
        method_table_apply(htab, search, TABLE_DELETE, &result);
    }
    free(satisfied);
}

static char *class_copy_string(mem_pool_t *arena, const char *value) {
    if (!arena || !value) return NULL;

    size_t len = strlen(value);
    char *copy = (char *)mem_alloc(arena, len + 1);
    if (!copy) return NULL;
    memcpy(copy, value, len + 1);
    return copy;
}

static int class_find_instance_field_index(toad_class_t *klass, const char *name,
                                           size_t *out_index) {
    if (!klass || !name) return 0;

    const char c0 = name[0];
    for (size_t i = 0; i < klass->instance_field_count; ++i) {
        if (klass->instance_field_names[i] &&
            klass->instance_field_names[i][0] == c0 &&
            strcmp(klass->instance_field_names[i], name) == 0) {
            if (out_index) *out_index = i;
            return 1;
        }
    }
    return 0;
}

static int class_append_instance_field(toad_class_t *klass, const char *name,
                                       toad_class_t *owner_class,
                                       int access_level,
                                       const char *declared_type,
                                       toad_value_t default_value,
                                       int has_default,
                                       int update_existing,
                                       size_t *out_index) {
    size_t index = 0;
    if (!klass || !name) return 0;
    if (class_find_instance_field_index(klass, name, &index)) {
        if (!update_existing) {
            if (out_index) *out_index = index;
            return 1;
        }
        class_invalidate_cmeta(klass);
        atomic_fetch_add_explicit(&toad_class_field_epoch, 1, memory_order_release);
        if (klass->instance_field_access_levels)
            klass->instance_field_access_levels[index] = access_level;
        if (klass->instance_field_owners)
            klass->instance_field_owners[index] = owner_class ? owner_class : klass;
        if (klass->instance_field_types) {
            klass->instance_field_types[index] = declared_type
                ? class_copy_string(klass->arena, declared_type)
                : NULL;
        }
        if (klass->instance_field_defaults && klass->instance_field_has_default) {
            toad_value_t stored_default = { .type = TOAD_VAL_NULL };
            if (has_default && toad_value_copy_to_pool(
                                   toad_value_borrow(default_value), klass->arena,
                                   &stored_default) != 0)
                return 0;
            if (klass->instance_field_has_default[index])
                toad_value_destroy(&klass->instance_field_defaults[index]);
            klass->instance_field_defaults[index] = stored_default;
            klass->instance_field_has_default[index] = has_default ? 1 : 0;
        }
        if (out_index) *out_index = index;
        return 1;
    }
    class_invalidate_cmeta(klass);

    if (klass->instance_field_count >= klass->instance_field_capacity) {
        if (klass->instance_field_capacity > SIZE_MAX / 2 / sizeof(toad_value_t)) return 0;
        size_t new_capacity =
            klass->instance_field_capacity > 0 ? klass->instance_field_capacity * 2 : 8;
        char **new_names =
            (char **)realloc(klass->instance_field_names, new_capacity * sizeof(*new_names));
        if (!new_names) return 0;
        int *new_access = (int *)realloc(klass->instance_field_access_levels,
                                         new_capacity * sizeof(*new_access));
        if (!new_access) {
            klass->instance_field_names = new_names;
            return 0;
        }
        toad_class_t **new_owners =
            (toad_class_t **)realloc(klass->instance_field_owners,
                                       new_capacity * sizeof(*new_owners));
        if (!new_owners) {
            klass->instance_field_names = new_names;
            klass->instance_field_access_levels = new_access;
            return 0;
        }
        char **new_types =
            (char **)realloc(klass->instance_field_types, new_capacity * sizeof(*new_types));
        if (!new_types) {
            klass->instance_field_names = new_names;
            klass->instance_field_access_levels = new_access;
            klass->instance_field_owners = new_owners;
            return 0;
        }
        toad_value_t *new_defaults =
            (toad_value_t *)realloc(klass->instance_field_defaults,
                                      new_capacity * sizeof(*new_defaults));
        if (!new_defaults) {
            klass->instance_field_names = new_names;
            klass->instance_field_access_levels = new_access;
            klass->instance_field_owners = new_owners;
            klass->instance_field_types = new_types;
            return 0;
        }
        unsigned char *new_has_default =
            (unsigned char *)realloc(klass->instance_field_has_default,
                                     new_capacity * sizeof(*new_has_default));
        if (!new_has_default) {
            klass->instance_field_names = new_names;
            klass->instance_field_access_levels = new_access;
            klass->instance_field_owners = new_owners;
            klass->instance_field_types = new_types;
            klass->instance_field_defaults = new_defaults;
            return 0;
        }
        for (size_t i = klass->instance_field_capacity; i < new_capacity; ++i) {
            new_access[i] = TOAD_ACCESS_PUBLIC;
            new_owners[i] = NULL;
            new_types[i] = NULL;
            memset(&new_defaults[i], 0, sizeof(new_defaults[i]));
            new_has_default[i] = 0;
        }
        klass->instance_field_names = new_names;
        klass->instance_field_access_levels = new_access;
        klass->instance_field_owners = new_owners;
        klass->instance_field_types = new_types;
        klass->instance_field_defaults = new_defaults;
        klass->instance_field_has_default = new_has_default;
        klass->instance_field_capacity = new_capacity;
    }

    char *field_name = class_copy_string(klass->arena, name);
    if (!field_name) return 0;

    toad_value_t stored_default = { .type = TOAD_VAL_NULL };
    if (has_default && toad_value_copy_to_pool(
                           toad_value_borrow(default_value), klass->arena,
                           &stored_default) != 0)
        return 0;

    index = klass->instance_field_count++;
    klass->instance_field_names[index] = field_name;
    klass->instance_field_access_levels[index] = access_level;
    klass->instance_field_owners[index] = owner_class ? owner_class : klass;
    klass->instance_field_types[index] = declared_type
        ? class_copy_string(klass->arena, declared_type)
        : NULL;
    klass->instance_field_defaults[index] = stored_default;
    klass->instance_field_has_default[index] = has_default ? 1 : 0;
    atomic_fetch_add_explicit(&toad_class_field_epoch, 1, memory_order_release);
    if (out_index) *out_index = index;
    return 1;
}

static int class_import_instance_fields(toad_class_t *klass, toad_class_t *source) {
    if (!klass) return 0;
    if (!source) return 1;

    if (!class_import_instance_fields(klass, source->prototype)) return 0;
    for (size_t i = 0; i < source->instance_field_count; ++i) {
        int access_level = source->instance_field_access_levels
            ? source->instance_field_access_levels[i]
            : TOAD_ACCESS_PUBLIC;
        toad_class_t *owner = source->instance_field_owners
            ? source->instance_field_owners[i]
            : source;
        toad_value_t default_value = source->instance_field_defaults
            ? source->instance_field_defaults[i]
            : (toad_value_t){0};
        int has_default = source->instance_field_has_default
            ? source->instance_field_has_default[i]
            : 0;
        const char *declared_type = source->instance_field_types
            ? source->instance_field_types[i] : NULL;
        if (!class_append_instance_field(klass, source->instance_field_names[i], owner,
                                         access_level, declared_type, default_value,
                                         has_default, 0, NULL)) {
            return 0;
        }
    }
    return 1;
}

static int class_sync_prototype_instance_fields(toad_class_t *klass) {
    if (!klass) return 0;
    if (!klass->prototype) return 1;
    field_table_t *meta = klass->static_fields;
    uint64_t epoch = atomic_load_explicit(&toad_class_field_epoch, memory_order_acquire);
    if (meta && meta->field_sync_epoch == epoch) return 1;
    if (!class_import_instance_fields(klass, klass->prototype)) return 0;
    if (meta)
        meta->field_sync_epoch = atomic_load_explicit(&toad_class_field_epoch, memory_order_acquire);
    return 1;
}

static int class_ensure_instance_field(toad_class_t *klass, const char *name,
                                       size_t *out_index) {
    if (!klass || !name) return 0;
    if (class_find_instance_field_index(klass, name, out_index)) return 1;
    if (!class_sync_prototype_instance_fields(klass)) return 0;
    return class_append_instance_field(klass, name, klass, TOAD_ACCESS_PUBLIC, NULL,
                                       (toad_value_t){0}, 0, 0, out_index);
}

static int instance_ensure_slot_capacity(toad_instance_t *instance, size_t needed) {
    if (!instance || !instance->fields) return 0;
    if (needed <= instance->field_slot_capacity) return 1;

    instance_meta_t *meta = (instance_meta_t *)instance->fields;
    size_t old_capacity = instance->field_slot_capacity;
    size_t new_capacity = old_capacity > 0 ? old_capacity : 8;
    while (new_capacity < needed) {
        if (new_capacity > SIZE_MAX / 2) return 0;
        new_capacity *= 2;
    }
    if (new_capacity > SIZE_MAX / sizeof(toad_value_t) ||
        new_capacity > SIZE_MAX / sizeof(toad_cmeta_string_slot_t) ||
        new_capacity > SIZE_MAX / sizeof(uint64_t))
        return 0;

    toad_value_t *new_slots;
    unsigned char *new_used;
    bool *new_bools;
    toad_cmeta_string_slot_t *new_strings;
    uint64_t *new_revs;

    if (!meta->heap_slots) {
        new_slots = (toad_value_t *)malloc(new_capacity * sizeof(*new_slots));
        new_used = (unsigned char *)malloc(new_capacity * sizeof(*new_used));
        new_bools = (bool *)malloc(new_capacity * sizeof(*new_bools));
        new_strings = (toad_cmeta_string_slot_t *)malloc(new_capacity * sizeof(*new_strings));
        new_revs = (uint64_t *)malloc(new_capacity * sizeof(*new_revs));
        if (!new_slots || !new_used || !new_bools || !new_strings || !new_revs) {
            free(new_slots);
            free(new_used);
            free(new_bools);
            free(new_strings);
            free(new_revs);
            return 0;
        }
        if (old_capacity > 0) {
            memcpy(new_slots, instance->field_slots, old_capacity * sizeof(*new_slots));
            memcpy(new_used, instance->field_slot_used, old_capacity * sizeof(*new_used));
            memcpy(new_bools, instance->cmeta_bool_slots, old_capacity * sizeof(*new_bools));
            memcpy(new_strings, instance->cmeta_string_slots, old_capacity * sizeof(*new_strings));
            memcpy(new_revs, meta->slot_revisions, old_capacity * sizeof(*new_revs));
        }
        meta->heap_slots = 1;
    } else {
        new_slots = (toad_value_t *)realloc(instance->field_slots, new_capacity * sizeof(*new_slots));
        if (!new_slots) return 0;
        instance->field_slots = new_slots;

        new_used = (unsigned char *)realloc(instance->field_slot_used, new_capacity * sizeof(*new_used));
        if (!new_used) return 0;
        instance->field_slot_used = new_used;

        new_bools = (bool *)realloc(instance->cmeta_bool_slots, new_capacity * sizeof(*new_bools));
        if (!new_bools) return 0;
        instance->cmeta_bool_slots = new_bools;

        new_strings = (toad_cmeta_string_slot_t *)realloc(
            instance->cmeta_string_slots, new_capacity * sizeof(*new_strings));
        if (!new_strings) return 0;
        instance->cmeta_string_slots = new_strings;

        new_revs = (uint64_t *)realloc(meta->slot_revisions, new_capacity * sizeof(*new_revs));
        if (!new_revs) return 0;
        meta->slot_revisions = new_revs;
    }

    for (size_t i = old_capacity; i < new_capacity; ++i) {
        memset(&new_slots[i], 0, sizeof(new_slots[i]));
        new_used[i] = 0;
        new_bools[i] = false;
        memset(&new_strings[i], 0, sizeof(new_strings[i]));
        new_revs[i] = 0;
    }

    instance->field_slots = new_slots;
    instance->field_slot_used = new_used;
    instance->cmeta_bool_slots = new_bools;
    instance->cmeta_string_slots = new_strings;
    meta->slot_revisions = new_revs;
    instance->field_slot_capacity = new_capacity;
    return 1;
}

static toad_func_t *class_clone_func(mem_pool_t *arena,
                                       toad_func_t *func,
                                       toad_class_t *owner_class) {
    if (!arena || !func) return NULL;

    toad_func_t *copy = (toad_func_t *)mem_alloc(arena, sizeof(toad_func_t));
    if (!copy) return NULL;

    *copy = *func;
    if (copy->closure_env) toad_env_retain(copy->closure_env);
    copy->name = class_copy_string(arena, func->name ? func->name : "");
    copy->owner_class = owner_class;
    copy->next = NULL;
    return copy;
}

static void class_release_method_closure(toad_func_t *func) {
    if (!func) return;
    if (func->closure_env) {
        toad_env_release(func->closure_env);
        func->closure_env = NULL;
    }
}

static void class_release_method_table_closures(void *table) {
    method_table_t *htab = table;
    if (!htab) return;
    for (size_t i = 0; i < hash_map_capacity(&htab->map); ++i) {
        method_entry_t *item = hash_map_value_at(&htab->map, i);
        if (item)
            class_release_method_closure(item->func);
    }
}

static void class_add_abstract_method_signature_entry(toad_class_t *klass,
                                                      const char *name,
                                                      toad_func_t *signature);

static int class_clone_methods(toad_class_t *dst, void *src_table, int is_static) {
    if (!dst || !src_table) return 0;

    method_table_t *htab = src_table;
    size_t bound = hash_map_capacity(&htab->map);

    for (size_t i = 0; i < bound; ++i) {
        method_entry_t *item = hash_map_value_at(&htab->map, i);
        if (item &&
            method_entry_is_for_func(*item)) {
            toad_func_t *method =
                class_clone_func(dst->arena, item->func, dst);
            if (!method || !toad_class_register_method(dst, method->name, method, is_static))
                return 0;
        }
    }
    return 1;
}

static void class_clone_constructors(toad_class_t *dst, void *src_table) {
    if (!dst || !src_table) return;

    method_table_t *htab = src_table;
    size_t bound = hash_map_capacity(&htab->map);

    for (size_t i = 0; i < bound; ++i) {
        method_entry_t *item = hash_map_value_at(&htab->map, i);
        if (item &&
            method_entry_is_for_func(*item)) {
            toad_func_t *constructor =
                class_clone_func(dst->arena, item->func, dst);
            if (constructor) {
                toad_class_add_constructor(dst, constructor);
            }
        }
    }
}

static void class_clone_abstract_methods(toad_class_t *dst, void *src_table) {
    if (!dst || !src_table) return;

    method_table_t *htab = src_table;
    size_t bound = hash_map_capacity(&htab->map);

    for (size_t i = 0; i < bound; ++i) {
        method_entry_t *item = hash_map_value_at(&htab->map, i);
        if (item) {
            if (item->func) {
                toad_func_t *signature =
                    class_clone_func(dst->arena, item->func, dst);
                if (signature) {
                    class_add_abstract_method_signature_entry(
                        dst, item->name, signature);
                }
            } else {
                toad_class_add_abstract_method(dst, item->name);
            }
        }
    }
}

/* ========================================================================
 * Class Management Implementation
 * ======================================================================== */

toad_class_t *toad_class_create(
    mem_pool_t *arena,
    const char *name,
    toad_node_t *constructor_node,
    toad_node_t **method_nodes,
    size_t method_count)
{
    if (!arena || !name) return NULL;

    toad_class_t *klass = (toad_class_t *)mem_alloc(arena, sizeof(toad_class_t));
    if (!klass) return NULL;

    // Copy name
    size_t name_len = strlen(name);
    klass->name = (char *)mem_alloc(arena, name_len + 1);
    if (!klass->name) return NULL;
    memcpy(klass->name, name, name_len + 1);

    // Constructor (will be created during evaluation)
    klass->constructor = NULL;

    // Class-owned raw CSTL tables: unbounded for source compatibility.
    method_table_t *constructors_htab = method_table_new(SIZE_MAX);
    method_table_t *methods_htab = method_table_new(SIZE_MAX);
    method_table_t *static_methods_htab = method_table_new(SIZE_MAX);
    method_table_t *abstract_methods_htab = method_table_new(SIZE_MAX);
    field_table_t *static_fields_htab = field_table_new(SIZE_MAX);

    if (!constructors_htab || !methods_htab || !static_methods_htab || !abstract_methods_htab ||
        !static_fields_htab) {
        if (constructors_htab) method_table_destroy(&constructors_htab);
        if (methods_htab) method_table_destroy(&methods_htab);
        if (static_methods_htab) method_table_destroy(&static_methods_htab);
        if (abstract_methods_htab) method_table_destroy(&abstract_methods_htab);
        if (static_fields_htab) field_table_destroy(&static_fields_htab);
        return NULL;
    }

    klass->constructors = constructors_htab;
    klass->methods = methods_htab;
    klass->static_methods = static_methods_htab;
    klass->abstract_methods = abstract_methods_htab;
    klass->static_fields = static_fields_htab;
    klass->instance_field_names = NULL;
    klass->instance_field_types = NULL;
    klass->instance_field_access_levels = NULL;
    klass->instance_field_owners = NULL;
    klass->instance_field_defaults = NULL;
    klass->instance_field_has_default = NULL;
    klass->instance_field_count = 0;
    klass->instance_field_capacity = 0;
    klass->interfaces = NULL;
    klass->interface_count = 0;
    klass->interface_capacity = 0;

    // Initialize prototype chain
    klass->prototype = NULL;
    klass->type_id = (uint64_t)atomic_fetch_add_explicit(&next_class_type_id, 1u, memory_order_relaxed);
    klass->static_field_version = 1;
    klass->is_abstract = 0;
    klass->is_interface = 0;
    klass->is_final = 0;
    klass->cmeta_stable_id = NULL;
    memset(&klass->cmeta_identity, 0, sizeof(klass->cmeta_identity));
    memset(&klass->cmeta_type, 0, sizeof(klass->cmeta_type));
    klass->cmeta_ready = 0;
    klass->cmeta_layout_fields = NULL;
    klass->cmeta_data_fields = NULL;
    memset(&klass->cmeta_struct, 0, sizeof(klass->cmeta_struct));
    memset(&klass->cmeta_shape, 0, sizeof(klass->cmeta_shape));
    memset(&klass->cmeta_data, 0, sizeof(klass->cmeta_data));
    memset(&klass->cmeta_field_provider, 0, sizeof(klass->cmeta_field_provider));
    klass->cmeta_data_ready = 0;
    klass->arena = arena;

    return klass;
}

toad_class_t *toad_class_clone_to_arena(toad_class_t *klass, mem_pool_t *arena) {
    if (!klass || !arena) return NULL;
    if (klass->arena == arena) return klass;

    toad_class_t *copy = toad_class_create(arena, klass->name, NULL, NULL, 0);
    if (!copy) return NULL;

    field_table_t *fields = klass->static_fields;
    field_table_t *cloned = copy->static_fields;
    if ((fields->definition && !(cloned->definition = toad_node_copy(fields->definition, arena))) ||
        (fields->contract && !(cloned->contract = toad_type_copy(fields->contract, arena))) ||
        (fields->instance_types &&
         !(cloned->instance_types = toad_type_copy(fields->instance_types, arena))) ||
        (fields->static_types &&
         !(cloned->static_types = toad_type_copy(fields->static_types, arena)))) {
        toad_class_destroy(copy);
        return NULL;
    }

    toad_func_t **next_initializer = &cloned->initializers;
    for (toad_func_t *fn = fields->initializers; fn; fn = fn->next) {
        *next_initializer = class_clone_func(arena, fn, copy);
        if (!*next_initializer) {
            toad_class_destroy(copy);
            return NULL;
        }
        next_initializer = &(*next_initializer)->next;
    }

    copy->is_abstract = klass->is_abstract;
    copy->is_interface = klass->is_interface;
    copy->is_final = klass->is_final;
    copy->type_id = klass->type_id;
    copy->prototype = toad_class_clone_to_arena(klass->prototype, arena);
    copy->constructor = class_clone_func(arena, klass->constructor, copy);

    class_clone_constructors(copy, klass->constructors);
    if (!class_clone_methods(copy, klass->methods, 0) ||
        !class_clone_methods(copy, klass->static_methods, 1)) {
        toad_class_destroy(copy);
        return NULL;
    }
    class_clone_abstract_methods(copy, klass->abstract_methods);
    for (size_t i = 0; i < klass->instance_field_count; ++i) {
        int access_level = klass->instance_field_access_levels
            ? klass->instance_field_access_levels[i]
            : TOAD_ACCESS_PUBLIC;
        toad_class_t *source_owner = klass->instance_field_owners
            ? klass->instance_field_owners[i]
            : klass;
        toad_class_t *owner = copy;
        if (source_owner == klass) {
            owner = copy;
        } else if (source_owner == klass->prototype) {
            owner = copy->prototype;
        } else if (source_owner) {
            owner = toad_class_clone_to_arena(source_owner, arena);
        }
        toad_value_t default_value = klass->instance_field_defaults
            ? klass->instance_field_defaults[i]
            : (toad_value_t){0};
        int has_default = klass->instance_field_has_default
            ? klass->instance_field_has_default[i]
            : 0;
        const char *declared_type = klass->instance_field_types
            ? klass->instance_field_types[i] : NULL;
        class_append_instance_field(copy, klass->instance_field_names[i], owner,
                                    access_level, declared_type, default_value,
                                    has_default, 1, NULL);
    }
    for (size_t i = 0; i < klass->interface_count; ++i) {
        toad_class_add_interface(copy,
            toad_class_clone_to_arena(klass->interfaces[i], arena));
    }
    copy->is_abstract = klass->is_abstract;
    copy->is_interface = klass->is_interface;
    copy->is_final = klass->is_final;
    copy->type_id = klass->type_id;

    if (!toad_class_finalize_cmeta(copy) ||
        !toad_class_finalize_cmeta_data(copy))
        return NULL;
    return copy;
}

void toad_class_set_prototype(toad_class_t *klass, toad_class_t *parent) {
    if (!klass) return;
    class_invalidate_cmeta(klass);
    klass->prototype = parent;
    atomic_fetch_add_explicit(&toad_class_method_epoch, 1, memory_order_release);
    atomic_fetch_add_explicit(&toad_class_field_epoch, 1, memory_order_release);
    class_sync_prototype_instance_fields(klass);
}

void toad_class_set_abstract(toad_class_t *klass, int is_abstract) {
    if (!klass) return;
    class_invalidate_cmeta(klass);
    klass->is_abstract = is_abstract ? 1 : 0;
}

void toad_class_set_interface(toad_class_t *klass, int is_interface) {
    if (!klass) return;
    class_invalidate_cmeta(klass);
    klass->is_interface = is_interface ? 1 : 0;
    if (klass->is_interface) klass->is_abstract = 1;
}

void toad_class_set_final(toad_class_t *klass, int is_final) {
    if (!klass) return;
    class_invalidate_cmeta(klass);
    klass->is_final = is_final ? 1 : 0;
}

int toad_class_is_final(toad_class_t *klass) {
    return klass && klass->is_final;
}

void toad_class_add_interface(toad_class_t *klass, toad_class_t *interface_class) {
    if (!klass || !interface_class) return;
    class_invalidate_cmeta(klass);

    for (size_t i = 0; i < klass->interface_count; ++i) {
        if (klass->interfaces[i] == interface_class) return;
    }

    if (klass->interface_count >= klass->interface_capacity) {
        size_t new_capacity = klass->interface_capacity > 0
            ? klass->interface_capacity * 2
            : 4;
        toad_class_t **new_interfaces =
            (toad_class_t **)mem_alloc(klass->arena,
                                         new_capacity * sizeof(*new_interfaces));
        if (!new_interfaces) return;
        if (klass->interfaces && klass->interface_count > 0) {
            memcpy(new_interfaces, klass->interfaces,
                   klass->interface_count * sizeof(*new_interfaces));
        }
        klass->interfaces = new_interfaces;
        klass->interface_capacity = new_capacity;
    }

    klass->interfaces[klass->interface_count++] = interface_class;
}

int toad_class_is_a(toad_class_t *klass, toad_class_t *target) {
    if (!klass || !target) return 0;

    for (toad_class_t *current = klass; current; current = current->prototype) {
        if (current == target ||
            (current->type_id != 0 && current->type_id == target->type_id)) {
            return 1;
        }
        for (size_t i = 0; i < current->interface_count; ++i) {
            if (toad_class_is_a(current->interfaces[i], target)) return 1;
        }
    }

    return 0;
}

const toad_property_t *toad_class_property(const toad_class_t *klass, const char *name, int is_static) {
    for (const toad_class_t *current = klass; current; current = current->prototype) {
        const method_table_t *table = is_static ? current->static_methods : current->methods;
        if (!table) continue;
        for (const toad_property_t *p = table->properties; p; p = p->next)
            if (!strcmp(p->name, name)) return p;
    }
    return NULL;
}

static int index_accessor(toad_class_t *klass, method_table_t *table, toad_func_t *method) {
    toad_accessor_kind_t kind = toad_accessor_kind(method->name);
    if (!kind || !method->is_script) return 1;
    if (!method->data.script.body || method->data.script.arg_count != (size_t)(kind == TOAD_SETTER) ||
        (kind == TOAD_SETTER && (!method->data.script.arg_params || !method->data.script.arg_params[0])))
        return 0;
    const char *name = method->name + TOAD_ACCESSOR_PREFIX_SIZE;
    toad_property_t *property = table->properties;
    while (property && strcmp(property->name, name)) property = property->next;
    if (!property) {
        property = MEM_ALLOC(klass->arena, toad_property_t);
        if (!property) return 0;
        *property = (toad_property_t){.name = name, .next = table->properties};
        table->properties = property;
    }
    if (kind == TOAD_GETTER) property->getter = method;
    else property->setter = method;
    return 1;
}

int toad_class_register_method(toad_class_t *klass, const char *name, toad_func_t *method,
                               int is_static) {
    if (!klass || !name || !method) return 0;
    method_table_t *table = is_static ? klass->static_methods : klass->methods;
    if (!table) return 0;
    char *signature = method_has_full_type_signature(method)
                          ? method_decl_type_key(name, method)
                          : method_arity_key(name, method->data.script.arg_count);
    if (!signature) return 0;

    int ok = 1;
    const char *keys[] = {name, signature};
    for (size_t i = 0; i < 2; ++i) {
        const char *key = keys[i];
        method_entry_t entry;
        if (method_table_find(table, key, &entry)) {
            if (!i && entry.func != method) table->has_overloads = 1;
            entry.func = method;
            ok = method_table_apply(table, entry, TABLE_REPLACE, NULL);
        } else {
            entry.name = class_copy_string(klass->arena, key);
            entry.func = method;
            ok = entry.name && method_table_apply(table, entry, TABLE_INSERT, NULL);
        }
        if (!ok) break;
    }
    free(signature);
    if (!ok || !index_accessor(klass, table, method)) return 0;
    atomic_fetch_add_explicit(&toad_class_method_epoch, 1, memory_order_release);
    class_remove_satisfied_abstract_methods(klass, method);
    return 1;
}

void toad_class_add_method(toad_class_t *klass, const char *name, toad_func_t *method,
                           int is_static) {
    (void)toad_class_register_method(klass, name, method, is_static);
}

void toad_class_add_constructor(
    toad_class_t *klass,
    toad_func_t *constructor_func)
{
    if (!klass || !constructor_func || !klass->constructors) return;
    if (!constructor_func->name) constructor_func->name = "constructor";

    if (!klass->constructor) klass->constructor = constructor_func;

    int has_type_signature = method_has_full_type_signature(constructor_func);
    char *arity_key = method_arity_key("constructor", constructor_func->data.script.arg_count);
    char *type_key = method_decl_type_key("constructor", constructor_func);

    method_table_t *htab = klass->constructors;
    const char *keys[2] = { has_type_signature ? NULL : arity_key, type_key };

    for (size_t i = 0; i < 2; ++i) {
        const char *key = keys[i];
        if (!key) continue;

        method_entry_t search;
        method_entry_t result;
        search.name = (char *)key;
        if (method_table_apply(htab, search, TABLE_FIND, &result)) {
            result.func = constructor_func;
            method_table_apply(htab, result, TABLE_REPLACE, &result);
            continue;
        }

        char *constructor_name = class_copy_string(klass->arena, key);
        if (!constructor_name) continue;

        method_entry_t entry;
        entry.name = constructor_name;
        entry.func = constructor_func;
        method_table_apply(htab, entry, TABLE_INSERT, &result);
    }

    free(arity_key);
    free(type_key);
}

toad_func_t *toad_class_lookup_constructor_typed(
    toad_class_t *klass,
    size_t argc,
    const toad_value_t *args)
{
    if (!klass) return NULL;

    toad_func_t *match = method_table_resolve(klass->constructors, "constructor", argc, args);
    if (match) return match;

    if (klass->constructor && klass->constructor->data.script.arg_count == argc) {
        return klass->constructor;
    }

    if (klass->prototype) {
        return toad_class_lookup_constructor_typed(klass->prototype, argc, args);
    }

    return argc == 0 ? klass->constructor : NULL;
}

void toad_class_add_abstract_method(toad_class_t *klass, const char *name) {
    if (!klass || !name || !klass->abstract_methods) return;
    if (class_has_own_concrete_method(klass, name)) return;

    method_table_t *htab = klass->abstract_methods;
    method_entry_t search;
    method_entry_t result;
    search.name = (char *)name;
    if (method_table_apply(htab, search, TABLE_FIND, &result)) return;

    size_t name_len = strlen(name);
    char *method_name = (char *)mem_alloc(klass->arena, name_len + 1);
    if (!method_name) return;
    memcpy(method_name, name, name_len + 1);

    method_entry_t entry;
    entry.name = method_name;
    entry.func = NULL;
    method_table_apply(htab, entry, TABLE_INSERT, &result);
}

static void class_add_abstract_method_signature_entry(toad_class_t *klass,
                                                      const char *name,
                                                      toad_func_t *signature) {
    if (!klass || !name || !signature || !klass->abstract_methods) return;
    if (class_has_own_concrete_method_signature(klass, name, signature)) return;

    method_table_t *htab = klass->abstract_methods;
    method_entry_t search;
    method_entry_t result;
    search.name = (char *)name;
    if (method_table_apply(htab, search, TABLE_FIND, &result)) return;

    char *method_name = class_copy_string(klass->arena, name);
    if (!method_name) return;

    method_entry_t entry;
    entry.name = method_name;
    entry.func = signature;
    method_table_apply(htab, entry, TABLE_INSERT, &result);
}

void toad_class_add_abstract_method_arity(
    toad_class_t *klass,
    const char *name,
    size_t argc)
{
    char *key = method_arity_key(name, argc);
    toad_class_add_abstract_method(klass, key ? key : name);
    free(key);
}

void toad_class_add_abstract_method_signature(
    toad_class_t *klass,
    const char *name,
    toad_node_t **arg_params,
    size_t argc,
    toad_env_t *closure_env,
    int is_static_method)
{
    toad_func_t method;
    memset(&method, 0, sizeof(method));
    method.name = (char *)name;
    method.is_script = 1;
    method.owner_class = klass;
    method.closure_env = closure_env;
    method.is_static_method = is_static_method ? 1 : 0;
    method.data.script.arg_params = arg_params;
    method.data.script.arg_count = argc;

    char *type_key = method_decl_identity_key(name, &method);
    if (!type_key) type_key = method_decl_type_key(name, &method);
    if (!type_key) type_key = method_arity_key(name, argc);
    if (!type_key) return;

    const char *key_value = type_key;
    char *static_key = NULL;
    if (method.is_static_method) {
        size_t key_len = strlen(type_key);
        static_key = (char *)malloc(key_len + 8);
        if (static_key) {
            memcpy(static_key, "static:", 7);
            memcpy(static_key + 7, type_key, key_len + 1);
            key_value = static_key;
        }
    }

    toad_func_t *signature =
        (toad_func_t *)mem_alloc(klass->arena, sizeof(toad_func_t));
    if (signature) {
        *signature = method;
        if (signature->closure_env && !toad_object_storage(toad_val_class(klass)))
            toad_env_retain(signature->closure_env);
        signature->name = class_copy_string(klass->arena, name);
        signature->next = NULL;
        class_add_abstract_method_signature_entry(klass, key_value, signature);
    }

    free(static_key);
    free(type_key);
}

void toad_class_add_abstract_methods_from(
    toad_class_t *klass,
    toad_class_t *interface_class)
{
    if (!klass || !interface_class || !interface_class->abstract_methods) return;

    method_table_t *htab =
        interface_class->abstract_methods;
    size_t bound = hash_map_capacity(&htab->map);

    for (size_t i = 0; i < bound; ++i) {
        method_entry_t *item = hash_map_value_at(&htab->map, i);
        if (item && item->name) {
            /* A structural instance property may also be implemented by
             * storage. checked_instance validates it after construction. */
            if (item->func && !item->func->is_static_method && toad_class_contract(klass) &&
                toad_accessor_kind(item->func->name) &&
                class_field_type(klass, NULL, item->func->name + TOAD_ACCESSOR_PREFIX_SIZE, 0))
                continue;
            if (class_has_concrete_method_signature(
                    klass, item->name, item->func)) {
                continue;
            }
            if (item->func) {
                class_add_abstract_method_signature_entry(
                    klass, item->name, item->func);
            } else {
                toad_class_add_abstract_method(klass, item->name);
            }
        }
    }
}

toad_func_t *toad_class_lookup_method(
    toad_class_t *klass,
    const char *name,
    int is_static)
{
    if (!klass || !name) return NULL;

    method_table_t *htab = (is_static ? klass->static_methods : klass->methods);
    if (!htab) return NULL;

    // Try current class
    method_entry_t search;
    method_entry_t result;
    search.name = (char *)name;
    if (method_table_apply(htab, search, TABLE_FIND, &result)) {
        return result.func;
    }

    // Try prototype chain
    if (klass->prototype) {
        return toad_class_lookup_method(klass->prototype, name, is_static);
    }

    return NULL;
}

/* The default name entry only represents one overload. Look through the
 * remaining overloads if that entry cannot meet the public contract. */
int toad_instance_matches_method(toad_instance_t *instance, const toad_type_t *requirement,
                                 toad_env_t *env) {
    toad_func_t *named = toad_instance_get_method(instance, requirement->key);
    if (!named) return requirement->optional != 0;
    if (named->access_level == TOAD_ACCESS_PUBLIC &&
        toad_type_accepts(requirement, toad_val_bound_method(instance, named), env)) return 1;
    for (toad_class_t *klass = instance->klass; klass; klass = klass->prototype) {
        method_table_t *table = klass->methods;
        if (!table) continue;
        size_t bound = hash_map_capacity(&table->map);
        for (size_t i = 0; i < bound; ++i) {
            method_entry_t *item = hash_map_value_at(&table->map, i);
            toad_func_t *method = item ? item->func : NULL;
            if (!method || method == named || method->access_level != TOAD_ACCESS_PUBLIC ||
                !method->name || strcmp(method->name, requirement->key)) continue;
            if (toad_type_accepts(requirement, toad_val_bound_method(instance, method), env)) return 1;
        }
    }
    return 0;
}

toad_func_t *toad_class_lookup_method_arity(
    toad_class_t *klass,
    const char *name,
    int is_static,
    size_t argc)
{
    if (!klass || !name) return NULL;

    method_table_t *htab =
        (is_static ? klass->static_methods : klass->methods);
    if (!htab) return NULL;

    char *key = method_arity_key(name, argc);
    if (key) {
        method_entry_t search;
        method_entry_t result;
        search.name = key;
        if (method_table_apply(htab, search, TABLE_FIND, &result)) {
            free(key);
            return result.func;
        }
        free(key);
    }

    if (klass->prototype) {
        toad_func_t *parent_method =
            toad_class_lookup_method_arity(klass->prototype, name, is_static, argc);
        if (parent_method) return parent_method;
    }

    return NULL;
}

toad_func_t *toad_class_lookup_method_signature(
    toad_class_t *klass,
    toad_func_t *signature)
{
    if (!klass || !signature || !signature->name) return NULL;

    method_table_t *htab =
        (signature->is_static_method ? klass->static_methods : klass->methods);
    if (htab) {
        size_t bound = hash_map_capacity(&htab->map);

        for (size_t i = 0; i < bound; ++i) {
            method_entry_t *item = hash_map_value_at(&htab->map, i);
            if (!item) continue;
            toad_func_t *method = item->func;
            if (method_signatures_exactly_match(signature, method)) return method;
        }
    }

    if (klass->prototype) {
        return toad_class_lookup_method_signature(klass->prototype, signature);
    }

    return NULL;
}

static toad_func_t *class_lookup_method_typed_uncached(
    toad_class_t *klass,
    const char *name,
    int is_static,
    size_t argc,
    const toad_value_t *args,
    int *cacheable)
{
    if (!klass || !name) return NULL;

    method_table_t *htab =
        (is_static ? klass->static_methods : klass->methods);
    if (!htab) return NULL;

    /* A single candidate needs neither a temporary string key nor a scan
     * of the whole table. Keep all type, arity and inherited dispatch rules. */
    if (!htab->has_overloads) {
        method_entry_t entry;
        if (!method_table_find(htab, name, &entry))
            return class_lookup_method_typed_uncached(klass->prototype, name, is_static,
                                                      argc, args, cacheable);
        toad_func_t *single = entry.func;
        if (single && single->is_script && single->data.script.arg_count == argc &&
            (!method_has_full_type_signature(single) ||
             method_match_type_score(single, name, argc, args) > 0)) return single;
        /* A same-name candidate exists on this class but did not match; do not
         * cache a prototype hit that could shadow it for other argument types. */
        *cacheable = 0;
    } else {
        *cacheable = 0;
    }

    toad_func_t *match = method_table_resolve(htab, name, argc, args);
    if (match) return match;

    if (klass->prototype) {
        toad_func_t *parent_method =
            class_lookup_method_typed_uncached(klass->prototype, name, is_static,
                                               argc, args, cacheable);
        if (parent_method) return parent_method;
    }

    return NULL;
}

toad_func_t *toad_class_lookup_method_typed(
    toad_class_t *klass,
    const char *name,
    int is_static,
    size_t argc,
    const toad_value_t *args)
{
    if (!klass || !name) return NULL;

    method_table_t *htab =
        (is_static ? klass->static_methods : klass->methods);
    if (!htab) return NULL;

    uint64_t epoch = atomic_load_explicit(&toad_class_method_epoch, memory_order_acquire);
    size_t idx = (((uintptr_t)name >> 3) ^ ((uintptr_t)name >> 11)) & (TOAD_METHOD_CACHE_SIZE - 1);
    method_cache_slot_t *c = &htab->cache[idx];
    if (c->key == name && c->epoch == epoch && c->argc == argc &&
        c->method->name[0] == name[0] && strcmp(c->method->name, name) == 0) {
        if (!c->typed || method_match_type_score(c->method, name, argc, args) > 0)
            return c->method;
    }

    int cacheable = 1;
    toad_func_t *found = class_lookup_method_typed_uncached(klass, name, is_static,
                                                            argc, args, &cacheable);
    if (found && cacheable && found->name && argc <= UINT16_MAX) {
        c->key = name;
        c->method = found;
        c->epoch = epoch;
        c->argc = (uint16_t)argc;
        c->typed = (unsigned char)method_has_full_type_signature(found);
    }
    return found;
}

/* Read both pieces from the owning table. An inherited static field
 * can acquire a new owner even when the two revision numbers coincide. */
uint64_t toad_read_field_revision(toad_value_t receiver, const char *name,
                                  toad_value_t *value, const void **owner) {
    if (receiver.type == TOAD_VAL_INSTANCE) {
        toad_instance_t *inst = receiver.data.instance_val.instance;
        instance_meta_t *meta = inst ? (instance_meta_t *)inst->fields : NULL;
        size_t index = 0;
        if (inst && meta && inst->klass &&
            class_find_instance_field_index(inst->klass, name, &index) &&
            index < inst->field_slot_count && inst->field_slot_used &&
            inst->field_slot_used[index]) {
            *value = toad_value_borrow(inst->field_slots[index]);
            *owner = meta;
            return meta->slot_revisions[index];
        }
        *owner = NULL;
        return 0;
    }
    toad_class_t *klass = receiver.data.class_val.klass;
    while (klass) {
        field_table_t *fields = klass->static_fields;
        field_entry_t *entry = fields ? hash_map_get(&fields->map, &name) : NULL;
        if (entry) {
            *value = toad_value_borrow(entry->value);
            *owner = fields;
            return entry->revision;
        }
        klass = klass->prototype;
    }
    *owner = NULL;
    return 0;
}

int toad_class_get_static_field(
    toad_class_t *klass,
    const char *name,
    toad_value_t *out_value)
{
    if (!klass || !name || !out_value) return 0;

    field_entry_t entry;
    if (field_table_find(klass->static_fields, name, &entry)) {
        *out_value = toad_value_borrow(entry.value);
        return 1;
    }

    if (klass->prototype) {
        return toad_class_get_static_field(klass->prototype, name, out_value);
    }

    return 0;
}

toad_value_t *toad_class_get_static_field_slot(
    toad_class_t *klass,
    const char *name,
    toad_class_t **owner_class)
{
    if (!klass || !name) return NULL;

    toad_value_t *slot = field_table_find_slot(klass->static_fields, name);
    if (slot) {
        if (owner_class) *owner_class = klass;
        return slot;
    }

    if (klass->prototype) {
        return toad_class_get_static_field_slot(klass->prototype, name, owner_class);
    }

    return NULL;
}

static int store_static_field(toad_class_t *klass, const char *name, const char *declared_type,
                              toad_value_t value, int access, int declare) {
    field_table_t *fields = klass->static_fields;
    if (!fields) return 0;
    toad_value_t stored;
    if (toad_value_copy_to_pool(toad_value_borrow(value), klass->arena, &stored) != 0)
        return 0;
    field_entry_t *slot = hash_map_get(&fields->map, &name);
    if (declared_type && (declare || !slot)) {
        declared_type = class_copy_string(klass->arena, declared_type);
        if (!declared_type) goto fail;
    }
    if (slot) {
        if (slot->revision == UINT64_MAX) goto fail;
        toad_value_t old = slot->value;
        slot->value = stored;
        ++slot->revision;
        if (declare) {
            slot->owner_class = klass;
            slot->access_level = access;
            slot->declared_type = declared_type;
        }
        toad_value_destroy(&old);
    } else {
        if (klass->static_field_version == UINT64_MAX) goto fail;
        field_entry_t entry = {
            .revision = 1,
            .name = class_copy_string(klass->arena, name), .value = stored,
            .access_level = access, .owner_class = klass, .declared_type = declared_type
        };
        if (!entry.name || hash_map_put(&fields->map, &entry.name, &entry) != STL_OK) goto fail;
        ++klass->static_field_version;
    }
    if (callable_field_type(stored.type)) fields->may_have_callables = 1;
    return 1;
fail:
    toad_value_destroy(&stored);
    return 0;
}

void toad_class_set_static_field(toad_class_t *klass, const char *name, toad_value_t value) {
    (void)toad_class_set_static_field_checked(klass, name, value, NULL, 0);
}

void toad_class_declare_static_field(
    toad_class_t *klass,
    const char *name,
    toad_value_t value,
    int access_level)
{
    toad_class_declare_static_field_typed(klass, name, NULL, value, access_level);
}

int toad_class_declare_static_field_typed(
    toad_class_t *klass,
    const char *name,
    const char *declared_type,
    toad_value_t value,
    int access_level)
{
    if (!klass || !name || !klass->static_fields) return 0;
    if (declared_type && !instance_value_matches_field_type(klass, value, declared_type)) return 0;
    return store_static_field(klass, name, declared_type, value, access_level, 1);
}

const char *toad_class_get_static_field_type(
    toad_class_t *klass,
    const char *name)
{
    field_entry_t entry;
    if (!klass || !name) return NULL;
    if (field_table_find(klass->static_fields, name, &entry))
        return entry.declared_type;
    if (klass->prototype)
        return toad_class_get_static_field_type(klass->prototype, name);
    return NULL;
}

int toad_class_set_static_field_checked(
    toad_class_t *klass,
    const char *name,
    toad_value_t value,
    char *error_msg,
    size_t error_msg_len)
{
    const char *declared_type;
    if (!klass || !name) return 0;
    declared_type = toad_class_get_static_field_type(klass, name);
    if (declared_type && !instance_value_matches_field_type(klass, value, declared_type)) {
        if (error_msg && error_msg_len > 0) {
            snprintf(error_msg, error_msg_len,
                     "static field '%s' expects '%s' but received '%s'",
                     name, declared_type, value.type == TOAD_VAL_INTEGER ? "int64" :
                         value.type == TOAD_VAL_BOOL ? "boolean" : value_signature_type(value));
        }
        return 0;
    }
    if (store_static_field(klass, name, declared_type, value, TOAD_ACCESS_PUBLIC, 0)) return 1;
    if (error_msg && error_msg_len)
        snprintf(error_msg, error_msg_len, "Cannot store static field '%s'", name);
    return 0;
}

int toad_class_get_static_field_access(
    toad_class_t *klass,
    const char *name,
    toad_class_t **owner_class)
{
    if (!klass || !name) return TOAD_ACCESS_PUBLIC;

    field_entry_t entry;
    if (field_table_find(klass->static_fields, name, &entry)) {
        if (owner_class) *owner_class = entry.owner_class ? entry.owner_class : klass;
        return entry.access_level;
    }

    if (klass->prototype)
        return toad_class_get_static_field_access(klass->prototype, name, owner_class);

    return TOAD_ACCESS_PUBLIC;
}

int toad_class_declare_instance_field(
    toad_class_t *klass,
    const char *name,
    toad_value_t default_value,
    int has_default,
    int access_level)
{
    return toad_class_declare_instance_field_typed(
        klass, name, NULL, default_value, has_default, access_level);
}

int toad_class_declare_instance_field_typed(
    toad_class_t *klass,
    const char *name,
    const char *declared_type,
    toad_value_t default_value,
    int has_default,
    int access_level)
{
    if (!klass || !name) return 0;
    if (declared_type && has_default &&
        !instance_value_matches_field_type(klass, default_value, declared_type))
        return 0;
    if (!class_sync_prototype_instance_fields(klass)) return 0;
    return class_append_instance_field(klass, name, klass, access_level, declared_type,
                                       default_value, has_default, 1, NULL);
}

const char *toad_class_get_instance_field_type(
    toad_class_t *klass,
    const char *name)
{
    size_t index = 0;
    if (!klass || !name || !class_sync_prototype_instance_fields(klass) ||
        !class_find_instance_field_index(klass, name, &index) ||
        !klass->instance_field_types) {
        return NULL;
    }
    return klass->instance_field_types[index];
}

int toad_class_has_instance_field(toad_class_t *klass, const char *name)
{
    size_t index = 0;
    return klass && name && class_sync_prototype_instance_fields(klass) &&
           class_find_instance_field_index(klass, name, &index);
}

int toad_class_get_instance_field_access(
    toad_class_t *klass,
    const char *name,
    toad_class_t **owner_class)
{
    size_t index = 0;
    if (!klass || !name) return TOAD_ACCESS_PUBLIC;
    if (!class_sync_prototype_instance_fields(klass)) return TOAD_ACCESS_PUBLIC;
    if (!class_find_instance_field_index(klass, name, &index)) return TOAD_ACCESS_PUBLIC;

    if (owner_class) {
        *owner_class = klass->instance_field_owners && klass->instance_field_owners[index]
            ? klass->instance_field_owners[index]
            : klass;
    }
    return klass->instance_field_access_levels
        ? klass->instance_field_access_levels[index]
        : TOAD_ACCESS_PUBLIC;
}

int toad_class_get_instance_field_meta(
    toad_class_t *klass,
    const char *name,
    size_t *out_index,
    int *out_access,
    toad_class_t **out_owner,
    const char **out_declared_type)
{
    size_t index = 0;
    if (out_access) *out_access = TOAD_ACCESS_PUBLIC;
    if (out_owner) *out_owner = NULL;
    if (out_declared_type) *out_declared_type = NULL;
    if (!klass || !name) return 0;
    if (!class_sync_prototype_instance_fields(klass)) return 0;
    if (!class_find_instance_field_index(klass, name, &index)) return 0;

    if (out_index) *out_index = index;
    if (out_access) {
        *out_access = klass->instance_field_access_levels
                          ? klass->instance_field_access_levels[index]
                          : TOAD_ACCESS_PUBLIC;
    }
    if (out_owner) {
        *out_owner = klass->instance_field_owners && klass->instance_field_owners[index]
                         ? klass->instance_field_owners[index]
                         : klass;
    }
    if (out_declared_type) {
        *out_declared_type = klass->instance_field_types
                                 ? klass->instance_field_types[index]
                                 : NULL;
    }
    return 1;
}

void toad_class_finalize_abstract_methods(toad_class_t *klass) {
    if (!klass) return;

    if (klass->prototype && klass->prototype->abstract_methods) {
        method_table_t *parent_htab =
            klass->prototype->abstract_methods;
        size_t bound = hash_map_capacity(&parent_htab->map);

        for (size_t i = 0; i < bound; ++i) {
            method_entry_t *item = hash_map_value_at(&parent_htab->map, i);
            if (item &&
                !class_has_own_concrete_method_signature(
                    klass, item->name, item->func)) {
                if (item->func) {
                    class_add_abstract_method_signature_entry(
                        klass, item->name, item->func);
                } else {
                    toad_class_add_abstract_method(klass, item->name);
                }
            }
        }
    }

    if (klass->abstract_methods) {
        method_table_t *htab = klass->abstract_methods;
        if (hash_map_size(&htab->map) > 0) klass->is_abstract = 1;
    }
}

int toad_class_is_abstract(toad_class_t *klass) {
    return klass && klass->is_abstract;
}

int toad_class_is_interface(toad_class_t *klass) {
    return klass && klass->is_interface;
}

int toad_class_finalize_cmeta(toad_class_t *klass) {
    uint64_t hash = UINT64_C(1469598103934665603);
    int needed;
    char *stable_id;

    if (!klass || !klass->arena || !klass->name) return 0;
    if (klass->cmeta_ready == 1) return 1;
    if (klass->cmeta_ready < 0) return 0; /* inheritance/interface cycle */

    klass->cmeta_ready = -1;
    hash = class_cmeta_hash_string(hash, "toad.class.v1");
    hash = class_cmeta_hash_string(hash, klass->name);
    hash = class_cmeta_hash_u64(hash, (uint64_t)(klass->is_abstract ? 1u : 0u));
    hash = class_cmeta_hash_u64(hash, (uint64_t)(klass->is_interface ? 1u : 0u));
    hash = class_cmeta_hash_u64(hash, (uint64_t)(klass->is_final ? 1u : 0u));

    if (klass->prototype) {
        const cmeta_type_desc *parent_type;
        if (!toad_class_finalize_cmeta(klass->prototype)) goto fail;
        parent_type = toad_class_cmeta_type(klass->prototype);
        if (!parent_type || !parent_type->identity ||
            !parent_type->identity->stable_atom_id) goto fail;
        hash = class_cmeta_hash_string(
            hash, parent_type->identity->stable_atom_id);
    } else {
        hash = class_cmeta_hash_string(hash, NULL);
    }

    hash = class_cmeta_hash_u64(hash, (uint64_t)klass->interface_count);
    for (size_t i = 0; i < klass->interface_count; ++i) {
        const cmeta_type_desc *interface_type;
        if (!toad_class_finalize_cmeta(klass->interfaces[i])) goto fail;
        interface_type = toad_class_cmeta_type(klass->interfaces[i]);
        if (!interface_type || !interface_type->identity ||
            !interface_type->identity->stable_atom_id) goto fail;
        hash = class_cmeta_hash_string(
            hash, interface_type->identity->stable_atom_id);
    }

    hash = class_cmeta_hash_u64(hash, (uint64_t)klass->instance_field_count);
    for (size_t i = 0; i < klass->instance_field_count; ++i) {
        hash = class_cmeta_hash_string(hash, klass->instance_field_names[i]);
        hash = class_cmeta_hash_string(
            hash, klass->instance_field_types
                      ? klass->instance_field_types[i]
                      : NULL);
        hash = class_cmeta_hash_u64(
            hash, (uint64_t)(klass->instance_field_access_levels
                                 ? klass->instance_field_access_levels[i]
                                 : TOAD_ACCESS_PUBLIC));
    }

    needed = snprintf(NULL, 0, "toad.class.%s.%016llx",
                      klass->name, (unsigned long long)hash);
    if (needed < 0) goto fail;
    stable_id = (char *)mem_alloc(klass->arena, (size_t)needed + 1u);
    if (!stable_id) goto fail;
    snprintf(stable_id, (size_t)needed + 1u, "toad.class.%s.%016llx",
             klass->name, (unsigned long long)hash);

    klass->cmeta_stable_id = stable_id;
    klass->cmeta_identity.form = CMETA_TYPE_ATOM;
    klass->cmeta_identity.stable_atom_id = stable_id;
    klass->cmeta_identity.constructor = NULL;
    klass->cmeta_identity.base = NULL;
    klass->cmeta_identity.args = NULL;
    klass->cmeta_identity.arity = 0u;

    klass->cmeta_type.name = klass->name;
    klass->cmeta_type.size = sizeof(toad_instance_t);
    klass->cmeta_type.align = _Alignof(toad_instance_t);
    klass->cmeta_type.kind = CMETA_T_OBJECT;
    klass->cmeta_type.pointee = NULL;
    klass->cmeta_type.traits = NULL;
    klass->cmeta_type.identity = &klass->cmeta_identity;

    if (!cmeta_type_desc_valid(&klass->cmeta_type)) goto fail;
    klass->cmeta_ready = 1;
    return 1;

fail:
    klass->cmeta_ready = 0;
    return 0;
}

const cmeta_type_desc *toad_class_cmeta_type(const toad_class_t *klass) {
    return klass && klass->cmeta_ready == 1 ? &klass->cmeta_type : NULL;
}

void toad_class_destroy(toad_class_t *klass) {
    if (!klass) return;

    /* Script methods and inherited signatures borrow their declaring arena.
     * Native clones independently retain the copied method definitions. */
    if (!toad_object_storage(toad_val_class(klass))) {
        class_release_method_table_closures(klass->constructors);
        class_release_method_table_closures(klass->methods);
        class_release_method_table_closures(klass->static_methods);
        class_release_method_table_closures(klass->abstract_methods);
        for (toad_func_t *fn = toad_class_initializers(klass); fn; fn = fn->next)
            class_release_method_closure(fn);
    }

    // Free hash tables
    if (klass->constructors) {
        method_table_t *constructors_htab = klass->constructors;
        method_table_destroy(&constructors_htab);
    }
    if (klass->methods) {
        method_table_t *methods_htab = klass->methods;
        method_table_destroy(&methods_htab);
    }
    if (klass->static_methods) {
        method_table_t *static_methods_htab = klass->static_methods;
        method_table_destroy(&static_methods_htab);
    }
    if (klass->static_fields) {
        field_table_t *static_fields_htab = klass->static_fields;
        for (size_t i = 0; i < hash_map_capacity(&static_fields_htab->map); ++i) {
            field_entry_t *item = hash_map_value_at(&static_fields_htab->map, i);
            if (item)
                toad_value_destroy(&item->value);
        }
        field_table_destroy(&static_fields_htab);
    }
    if (klass->abstract_methods) {
        method_table_t *abstract_methods_htab = klass->abstract_methods;
        method_table_destroy(&abstract_methods_htab);
    }
    if (klass->instance_field_defaults && klass->instance_field_has_default) {
        for (size_t i = 0; i < klass->instance_field_count; ++i) {
            if (klass->instance_field_has_default[i])
                toad_value_destroy(&klass->instance_field_defaults[i]);
        }
    }
    free(klass->instance_field_names);
    free(klass->instance_field_types);
    free(klass->instance_field_access_levels);
    free(klass->instance_field_owners);
    free(klass->instance_field_defaults);
    free(klass->instance_field_has_default);
    klass->instance_field_names = NULL;
    klass->instance_field_types = NULL;
    klass->instance_field_access_levels = NULL;
    klass->instance_field_owners = NULL;
    klass->instance_field_defaults = NULL;
    klass->instance_field_has_default = NULL;
    klass->instance_field_count = 0;
    klass->instance_field_capacity = 0;

    // Note: klass itself and all strings are arena-allocated,
    // so they will be freed when the arena is destroyed
}

/* ========================================================================
 * Instance Management Implementation
 * ======================================================================== */

typedef struct {
    toad_instance_t *destination;
} instance_clone_fields_ctx_t;

static void instance_clone_field(const char *name, toad_value_t *field, void *user_data) {
    instance_clone_fields_ctx_t *ctx = (instance_clone_fields_ctx_t *)user_data;
    if (ctx && ctx->destination && name && field)
        toad_instance_set_field(ctx->destination, name, *field);
}

static toad_value_t instance_clone_stored_value(toad_instance_t *instance,
                                                   toad_value_t value) {
    mem_pool_t *arena = instance ? instance->arena : NULL;
    if (!arena) return value;
    if ((toad_is_oop_value(value.type) && toad_object_storage(value)) ||
        value.type == TOAD_VAL_FUNCTION || value.type == TOAD_VAL_COROUTINE)
        return toad_value_retain(value);

    switch (value.type) {
        case TOAD_VAL_STRING:
        case TOAD_VAL_BIGINT:
        case TOAD_VAL_ENUM:
        case TOAD_VAL_FLAGS:
        case TOAD_VAL_BYTES:
        case TOAD_VAL_VECTOR:
        case TOAD_VAL_TYPED_ARRAY:
        case TOAD_VAL_LIST:
        case TOAD_VAL_SET:
        case TOAD_VAL_MAP:
        case TOAD_VAL_OBJECT: {
            toad_value_t stored = { .type = TOAD_VAL_NULL };
            if (toad_value_copy_to_pool(toad_value_borrow(value), arena,
                                          &stored) != 0)
                return (toad_value_t){ .type = TOAD_VAL_NULL };
            return stored;
        }
        case TOAD_VAL_CLASS: {
            toad_class_t *klass = value.data.class_val.klass;
            if (!klass || klass->arena == arena) return value;
            return toad_val_class(toad_class_clone_to_arena(klass, arena));
        }
        case TOAD_VAL_INSTANCE: {
            toad_instance_t *source = value.data.instance_val.instance;
            toad_class_t *klass;
            toad_instance_t *copy;
            if (!source || source->arena == arena) return value;
            klass = source->klass;
            if (klass && klass->arena != arena)
                klass = toad_class_clone_to_arena(klass, arena);
            copy = toad_instance_create(klass, arena);
            if (!copy) return (toad_value_t){ .type = TOAD_VAL_NULL };
            const toad_type_t *arguments = toad_instance_type_arguments(source);
            if (!toad_bind_instance_types(copy, arguments, NULL)) {
                toad_instance_destroy(copy);
                return (toad_value_t){ .type = TOAD_VAL_NULL };
            }
            instance_clone_fields_ctx_t clone_ctx = {copy};
            toad_instance_foreach_named_field(source, instance_clone_field, &clone_ctx);
            return toad_val_instance(copy);
        }
        case TOAD_VAL_BOUND_METHOD: {
            toad_instance_t *source = value.data.bound_method_val.instance;
            toad_value_t stored_instance;
            if (!source || source->arena == arena) return value;
            stored_instance = instance_clone_stored_value(instance, toad_val_instance(source));
            if (stored_instance.type != TOAD_VAL_INSTANCE) return stored_instance;
            return toad_val_bound_method(stored_instance.data.instance_val.instance,
                                           value.data.bound_method_val.method);
        }
        case TOAD_VAL_FUNCTION:
        case TOAD_VAL_COROUTINE:
        default:
            return value;
    }
}

toad_instance_t *toad_instance_create(
    toad_class_t *klass,
    mem_pool_t *arena)
{
    if (!klass || !arena) return NULL;

    toad_instance_t *instance = (toad_instance_t *)mem_alloc(arena, sizeof(toad_instance_t));
    if (!instance) return NULL;

    instance_meta_t *meta = (instance_meta_t *)mem_alloc(arena, sizeof(instance_meta_t));
    if (!meta) return NULL;

    meta->storage = NULL;
    meta->specializations = NULL;
    meta->slot_revisions = meta->inline_revs;
    meta->may_have_callables = 0;
    meta->heap_slots = 0;
    memset(meta->inline_used, 0, sizeof(meta->inline_used));
    memset(meta->inline_bools, 0, sizeof(meta->inline_bools));
    memset(meta->inline_strings, 0, sizeof(meta->inline_strings));
    memset(meta->inline_revs, 0, sizeof(meta->inline_revs));

    instance->klass = klass;
    instance->arena = arena;
    instance->fields = meta;
    instance->field_slots = meta->inline_slots;
    instance->field_slot_used = meta->inline_used;
    instance->cmeta_bool_slots = meta->inline_bools;
    instance->cmeta_string_slots = meta->inline_strings;
    instance->field_slot_count = 0;
    instance->field_slot_capacity = TOAD_INST_INLINE_SLOTS;
    instance->field_version = 1;

    if (klass->instance_field_count > 0) {
        if (klass->instance_field_count > TOAD_INST_INLINE_SLOTS &&
            !instance_ensure_slot_capacity(instance, klass->instance_field_count))
            goto fail;
        for (size_t i = 0; i < klass->instance_field_count; ++i) {
            if (!klass->instance_field_names[i]) continue;
            toad_value_t value;
            if (klass->instance_field_has_default &&
                klass->instance_field_has_default[i]) {
                value = klass->instance_field_defaults[i];
            } else {
                memset(&value, 0, sizeof(value));
                value.type = TOAD_VAL_NULL;
            }
            const char *declared_type = klass->instance_field_types
                                            ? klass->instance_field_types[i] : NULL;
            if (!toad_instance_set_field_at_checked(
                    instance, i, 1, klass->instance_field_names[i], declared_type,
                    value, NULL, 0))
                goto fail;
        }
    }
    return instance;
fail:
    toad_instance_destroy(instance);
    return NULL;
}

int toad_instance_get_field(
    toad_instance_t *instance,
    const char *name,
    toad_value_t *out_value)
{
    if (!instance || !name || !out_value) return 0;

    size_t index = 0;
    if (class_find_instance_field_index(instance->klass, name, &index) &&
        index < instance->field_slot_count &&
        instance->field_slot_used && instance->field_slot_used[index]) {
        *out_value = toad_value_borrow(instance->field_slots[index]);
        return 1;
    }
    return 0;
}

int toad_instance_get_field_with_access(
    toad_instance_t *instance,
    const char *name,
    toad_value_t *out_value,
    int *out_access,
    toad_class_t **out_owner)
{
    if (!instance || !name || !out_value) return 0;

    toad_class_t *klass = instance->klass;
    size_t index = 0;
    if (klass && class_sync_prototype_instance_fields(klass) &&
        class_find_instance_field_index(klass, name, &index) &&
        index < instance->field_slot_count &&
        instance->field_slot_used && instance->field_slot_used[index]) {
        *out_value = toad_value_borrow(instance->field_slots[index]);
        if (out_access) {
            *out_access = klass->instance_field_access_levels
                              ? klass->instance_field_access_levels[index]
                              : TOAD_ACCESS_PUBLIC;
        }
        if (out_owner) {
            *out_owner = klass->instance_field_owners && klass->instance_field_owners[index]
                             ? klass->instance_field_owners[index]
                             : klass;
        }
        return 1;
    }
    return 0;
}

toad_value_t *toad_instance_get_field_slot(
    toad_instance_t *instance,
    const char *name)
{
    if (!instance || !name) return NULL;

    size_t index = 0;
    if (class_find_instance_field_index(instance->klass, name, &index) &&
        index < instance->field_slot_count &&
        instance->field_slot_used && instance->field_slot_used[index]) {
        return &instance->field_slots[index];
    }
    return NULL;
}

static int store_instance_field_at(toad_instance_t *instance, size_t index, int has_index,
                                   const char *name, toad_value_t value,
                                   const char *declared_type) {
    if (!instance->fields || !instance->klass) return 0;
    int is_scalar = value.type == TOAD_VAL_INTEGER || value.type == TOAD_VAL_NUMBER ||
                    value.type == TOAD_VAL_BOOL || value.type == TOAD_VAL_NULL;
    toad_value_t stored = is_scalar ? value : instance_clone_stored_value(instance, value);
    if (stored.type != value.type) return 0;
    if (!has_index) {
        if (!class_ensure_instance_field(instance->klass, name, &index) || index == SIZE_MAX)
            goto fail;
    }
    if (!instance_ensure_slot_capacity(instance, index + 1)) goto fail;

    instance_meta_t *meta = (instance_meta_t *)instance->fields;
    if (instance->field_slot_used[index]) {
        if (meta->slot_revisions[index] == UINT64_MAX) goto fail;
        toad_value_t old = instance->field_slots[index];
        instance->field_slots[index] = stored;
        ++meta->slot_revisions[index];
        if (old.type != TOAD_VAL_INTEGER && old.type != TOAD_VAL_NUMBER &&
            old.type != TOAD_VAL_BOOL && old.type != TOAD_VAL_NULL)
            toad_value_destroy(&old);
    } else {
        if (instance->field_version == UINT64_MAX) goto fail;
        instance->field_slots[index] = stored;
        instance->field_slot_used[index] = 1;
        meta->slot_revisions[index] = 1;
        if (index >= instance->field_slot_count) instance->field_slot_count = index + 1;
        ++instance->field_version;
    }
    /* Commit projections only once the owning field is installed. No
     * fallible operations may follow this point. */
    if (!is_scalar && callable_field_type(stored.type)) meta->may_have_callables = 1;
    instance->cmeta_bool_slots[index] = stored.type == TOAD_VAL_BOOL && stored.data.boolean &&
        declared_type && (!strcmp(declared_type, "bool") || !strcmp(declared_type, "boolean"));
    toad_cmeta_string_slot_t *projection = &instance->cmeta_string_slots[index];
    if (projection->owned) {
        free(projection->data);
        *projection = (toad_cmeta_string_slot_t){0};
    } else if (projection->data) {
        *projection = (toad_cmeta_string_slot_t){0};
    }
    if (stored.type == TOAD_VAL_STRING && declared_type && !strcmp(declared_type, "string")) {
        projection->data = (char *)stored.data.string.data;
        projection->length = stored.data.string.len;
    }
    return 1;
fail:
    if (!is_scalar) toad_value_destroy(&stored);
    return 0;
}

static int store_instance_field(toad_instance_t *instance, const char *name, toad_value_t value,
                                const char *declared_type) {
    return store_instance_field_at(instance, 0, 0, name, value, declared_type);
}

void toad_instance_set_field(toad_instance_t *instance, const char *name, toad_value_t value) {
    (void)toad_instance_set_field_checked(instance, name, value, NULL, 0);
}

static int instance_value_matches_field_type(toad_class_t *klass,
                                              toad_value_t value,
                                              const char *declared_type) {
    toad_class_t *value_class = NULL;
    if (!klass || !declared_type) return 1;
    if (value.type == TOAD_VAL_NULL) return 1;
    if (strcmp(declared_type, "any") == 0) return 1;
    if (strcmp(declared_type, "number") == 0)
        return value.type == TOAD_VAL_NUMBER || value.type == TOAD_VAL_INTEGER;
    if (strcmp(declared_type, "float") == 0) return value.type == TOAD_VAL_NUMBER;
    if (strcmp(declared_type, "int") == 0 || strcmp(declared_type, "int64") == 0 ||
        strcmp(declared_type, "integer") == 0)
        return value.type == TOAD_VAL_INTEGER;
    if (strcmp(declared_type, "bool") == 0 || strcmp(declared_type, "boolean") == 0)
        return value.type == TOAD_VAL_BOOL;
    if (strcmp(declared_type, "string") == 0) return value.type == TOAD_VAL_STRING;
    if (strcmp(declared_type, "bytes") == 0) return value.type == TOAD_VAL_BYTES;
    if (strcmp(declared_type, "map") == 0)
        return value.type == TOAD_VAL_MAP || value.type == TOAD_VAL_OBJECT;
    if (strcmp(declared_type, "object") == 0) return value.type == TOAD_VAL_OBJECT;
    if (strcmp(declared_type, "list") == 0 || strcmp(declared_type, "array") == 0)
        return value.type == TOAD_VAL_LIST || value.type == TOAD_VAL_SET ||
               value.type == TOAD_VAL_VECTOR;
    if (strcmp(declared_type, "class") == 0) return value.type == TOAD_VAL_CLASS;
    if (strcmp(declared_type, "instance") == 0) return value.type == TOAD_VAL_INSTANCE;
    if (strcmp(declared_type, "function") == 0)
        return value.type == TOAD_VAL_FUNCTION || value.type == TOAD_VAL_BOUND_METHOD;
    if (strcmp(declared_type, "null") == 0) return value.type == TOAD_VAL_NULL;

    if (value.type == TOAD_VAL_INSTANCE && value.data.instance_val.instance)
        value_class = value.data.instance_val.instance->klass;
    else if (value.type == TOAD_VAL_CLASS && value.data.class_val.klass)
        value_class = value.data.class_val.klass;
    return value_class && class_name_match_depth(value_class, declared_type) >= 0;
}

int toad_instance_set_field_at_checked(
    toad_instance_t *instance,
    size_t index,
    int has_index,
    const char *name,
    const char *declared_type,
    toad_value_t value,
    char *error_msg,
    size_t error_msg_len)
{
    if (!instance || !name) return 0;
    if (declared_type && !instance_value_matches_field_type(
            instance->klass, value, declared_type)) {
        if (error_msg && error_msg_len > 0) {
            snprintf(error_msg, error_msg_len,
                     "field '%s' expects '%s' but received '%s'",
                     name, declared_type, value.type == TOAD_VAL_INTEGER ? "int64" :
                         value.type == TOAD_VAL_BOOL ? "boolean" : value_signature_type(value));
        }
        return 0;
    }
    if (store_instance_field_at(instance, index, has_index, name, value, declared_type)) return 1;
    if (error_msg && error_msg_len)
        snprintf(error_msg, error_msg_len, "Cannot store instance field '%s'", name);
    return 0;
}

int toad_instance_set_field_checked(
    toad_instance_t *instance,
    const char *name,
    toad_value_t value,
    char *error_msg,
    size_t error_msg_len)
{
    const char *declared_type = NULL;
    size_t index = 0;
    int has_index = 0;
    if (!instance || !name) return 0;
    has_index = toad_class_get_instance_field_meta(instance->klass, name, &index,
                                                   NULL, NULL, &declared_type);
    return toad_instance_set_field_at_checked(instance, index, has_index, name,
                                              declared_type, value, error_msg, error_msg_len);
}

void toad_instance_foreach_field(
    toad_instance_t *instance,
    toad_instance_field_visitor_t visitor,
    void *user_data)
{
    if (!instance || !instance->field_slots || !instance->field_slot_used || !visitor) return;

    for (size_t i = 0; i < instance->field_slot_count; ++i) {
        if (instance->field_slot_used[i]) {
            visitor(&instance->field_slots[i], user_data);
        }
    }
}

void toad_instance_foreach_named_field(
    toad_instance_t *instance,
    toad_instance_named_field_visitor_t visitor,
    void *user_data)
{
    if (!instance || !instance->klass || !instance->field_slots ||
        !instance->field_slot_used || !visitor)
        return;

    toad_class_t *klass = instance->klass;
    size_t limit = instance->field_slot_count < klass->instance_field_count
                       ? instance->field_slot_count
                       : klass->instance_field_count;
    for (size_t i = 0; i < limit; ++i) {
        if (instance->field_slot_used[i] && klass->instance_field_names &&
            klass->instance_field_names[i]) {
            visitor(klass->instance_field_names[i], &instance->field_slots[i], user_data);
        }
    }
}

void toad_class_foreach_static_field(
    toad_class_t *klass,
    toad_instance_field_visitor_t visitor,
    void *user_data)
{
    if (!klass || !klass->static_fields || !visitor) return;

    field_table_t *htab = klass->static_fields;
    size_t bound = hash_map_capacity(&htab->map);

    for (size_t i = 0; i < bound; ++i) {
        field_entry_t *item = hash_map_value_at(&htab->map, i);
        if (item) {
            visitor(&item->value, user_data);
        }
    }
}

void toad_class_foreach_named_static_field(
    toad_class_t *klass,
    toad_instance_named_field_visitor_t visitor,
    void *user_data)
{
    if (!klass || !klass->static_fields || !visitor) return;

    field_table_t *htab = klass->static_fields;
    size_t bound = hash_map_capacity(&htab->map);

    for (size_t i = 0; i < bound; ++i) {
        field_entry_t *item = hash_map_value_at(&htab->map, i);
        if (item) {
            visitor(item->name, &item->value, user_data);
        }
    }
}

toad_func_t *toad_instance_get_method(
    toad_instance_t *instance,
    const char *name)
{
    if (!instance || !name) return NULL;

    // Lookup in class (will search prototype chain)
    return toad_class_lookup_method(instance->klass, name, 0);
}

toad_func_t *toad_instance_get_method_arity(
    toad_instance_t *instance,
    const char *name,
    size_t argc)
{
    if (!instance || !name) return NULL;
    return toad_class_lookup_method_arity(instance->klass, name, 0, argc);
}

int toad_instance_of(
    toad_instance_t *instance,
    toad_class_t *klass)
{
    if (!instance || !klass) return 0;
    return toad_class_is_a(instance->klass, klass);
}

void toad_instance_destroy(toad_instance_t *instance) {
    if (!instance) return;

    if (instance->field_slots && instance->field_slot_used) {
        for (size_t i = 0; i < instance->field_slot_count; ++i) {
            if (instance->field_slot_used[i])
                toad_value_destroy(&instance->field_slots[i]);
        }
    }
    if (instance->cmeta_string_slots) {
        for (size_t i = 0; i < instance->field_slot_capacity; ++i) {
            if (instance->cmeta_string_slots[i].owned)
                free(instance->cmeta_string_slots[i].data);
        }
    }
    instance_meta_t *meta = (instance_meta_t *)instance->fields;
    if (meta && meta->heap_slots) {
        free(instance->field_slots);
        free(instance->field_slot_used);
        free(instance->cmeta_bool_slots);
        free(instance->cmeta_string_slots);
        free(meta->slot_revisions);
        meta->slot_revisions = NULL;
        meta->heap_slots = 0;
    }
    instance->fields = NULL;
    instance->field_slots = NULL;
    instance->field_slot_used = NULL;
    instance->cmeta_bool_slots = NULL;
    instance->cmeta_string_slots = NULL;
    instance->field_slot_count = 0;
    instance->field_slot_capacity = 0;

    // Note: instance and instance_meta_t are arena-allocated
}

static int vm_classify_field_declared_type(const char *declared_type, uint8_t *out_prim) {
    if (!declared_type || strcmp(declared_type, "any") == 0) {
        *out_prim = 0; /* VM_PRIM_ANY */
        return 1;
    }
    if (strcmp(declared_type, "number") == 0) { *out_prim = 1; return 1; }
    if (strcmp(declared_type, "int") == 0 || strcmp(declared_type, "int64") == 0 ||
        strcmp(declared_type, "integer") == 0) {
        *out_prim = 2;
        return 1;
    }
    if (strcmp(declared_type, "float") == 0) { *out_prim = 3; return 1; }
    if (strcmp(declared_type, "bool") == 0 || strcmp(declared_type, "boolean") == 0) {
        *out_prim = 4;
        return 1;
    }
    return 0;
}

static int vm_check_oop_access(toad_class_t *current_class, toad_class_t *owner,
                               int access_level, const toad_node_t *receiver_node,
                               const char *member_name) {
    if (member_name && member_name[0] == '_') {
        if (!receiver_node || receiver_node->type != TOAD_NODE_THIS) return 0;
    }
    if (access_level == TOAD_ACCESS_PUBLIC) return 1;
    if (!current_class || !owner) return 0;
    if (current_class == owner) return 1;
    if (access_level == TOAD_ACCESS_PROTECTED)
        return toad_class_is_a(current_class, owner);
    return 0;
}

int toad_instance_bind_vm_scalar_field(
    toad_instance_t *instance,
    const char *name,
    toad_class_t *current_class,
    const toad_node_t *receiver_node,
    int for_write,
    toad_vm_field_binding_t *out)
{
    if (!instance || !instance->klass || !instance->fields || !name || !out) return 0;
    toad_class_t *klass = instance->klass;
    if (toad_class_property(klass, name, 0) != NULL) return 0;
    if (!class_sync_prototype_instance_fields(klass)) return 0;

    size_t index = 0;
    int access = TOAD_ACCESS_PUBLIC;
    toad_class_t *owner = NULL;
    const char *declared_type = NULL;
    if (!toad_class_get_instance_field_meta(klass, name, &index, &access,
                                            &owner, &declared_type))
        return 0;
    if (index >= instance->field_slot_count || !instance->field_slot_used ||
        !instance->field_slot_used[index])
        return 0;
    if (!vm_check_oop_access(current_class, owner ? owner : klass, access,
                             receiver_node, name))
        return 0;

    toad_value_type_t cur_t = instance->field_slots[index].type;
    if (cur_t != TOAD_VAL_INTEGER && cur_t != TOAD_VAL_NUMBER &&
        cur_t != TOAD_VAL_BOOL && cur_t != TOAD_VAL_NULL)
        return 0;

    uint8_t prim = 0;
    instance_meta_t *meta = (instance_meta_t *)instance->fields;
    uint64_t *rev_ptr = NULL;
    if (for_write) {
        if (toad_member_type(owner ? owner : klass, instance, name) != NULL) return 0;
        if (!vm_classify_field_declared_type(declared_type, &prim)) return 0;
        if (instance->cmeta_string_slots && instance->cmeta_string_slots[index].data)
            return 0;
        rev_ptr = &meta->slot_revisions[index];
        if (*rev_ptr == UINT64_MAX) return 0;
    }

    out->slot_val = &instance->field_slots[index];
    out->entry_rev = rev_ptr;
    out->cmeta_bool_slot = instance->cmeta_bool_slots ? &instance->cmeta_bool_slots[index] : NULL;
    out->declared_type = declared_type;
    out->is_cmeta_bool = (uint8_t)(declared_type &&
                                   (!strcmp(declared_type, "bool") || !strcmp(declared_type, "boolean")));
    out->prim = prim;
    return 1;
}

int toad_instance_bind_vm_property(
    toad_instance_t *instance,
    const char *name,
    toad_class_t *current_class,
    const toad_node_t *receiver_node,
    int for_read,
    int for_write,
    toad_func_t **out_getter,
    toad_func_t **out_setter)
{
    if (!instance || !instance->klass || !name || !out_getter || !out_setter) return 0;
    *out_getter = NULL;
    *out_setter = NULL;
    toad_class_t *klass = instance->klass;
    const toad_property_t *prop = toad_class_property(klass, name, 0);
    if (!prop) return 0;
    if (toad_member_type(klass, instance, name) != NULL) return 0;
    if (for_read) {
        toad_func_t *g = prop->getter;
        if (!g || !g->is_script || g->is_static_method) return 0;
        if (!vm_check_oop_access(current_class, g->owner_class, g->access_level,
                                 receiver_node, prop->name))
            return 0;
        *out_getter = g;
    }
    if (for_write) {
        toad_func_t *s = prop->setter;
        if (!s || !s->is_script || s->is_static_method) return 0;
        if (!vm_check_oop_access(current_class, s->owner_class, s->access_level,
                                 receiver_node, prop->name))
            return 0;
        *out_setter = s;
    }
    return 1;
}

toad_func_t *toad_class_resolve_vm_method(
    toad_class_t *start_class,
    toad_instance_t *instance,
    const char *name,
    size_t argc,
    toad_class_t *caller_class,
    const toad_node_t *receiver_node)
{
    if (!start_class || !name) return NULL;
    if (toad_class_property(start_class, name, 0) != NULL) return NULL;

    for (toad_class_t *k = start_class; k; k = k->prototype) {
        const method_table_t *mt = (const method_table_t *)k->methods;
        if (mt && mt->has_overloads) return NULL;
    }

    if (instance) {
        toad_value_t dummy;
        if (toad_callable_field(start_class, instance, name, &dummy)) return NULL;
    }

    toad_func_t *method = toad_class_lookup_method(start_class, name, 0);
    if (!method || !method->is_script || method->is_static_method ||
        method->data.script.arg_count != argc)
        return NULL;
    if (method->owner_class && method->owner_class->prototype &&
        method_has_full_type_signature(method) &&
        toad_class_lookup_method(method->owner_class->prototype, name, 0) != NULL)
        return NULL;
    if (!vm_check_oop_access(caller_class, method->owner_class, method->access_level,
                             receiver_node, name))
        return NULL;
    return method;
}
