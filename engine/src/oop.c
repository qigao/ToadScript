/**
 * @file oop.c
 * @brief OOP access control, class definition/instantiation, properties, and call wrappers
 */

#include <toad/engine.h>
#include <toad/detail/grammar_gen.h>
#include "internal.h"
#include "grammar/accessor.h"
#include <toad/class.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int is_private_member_name(const char *member) {
    return member && member[0] == '_';
}

toad_class_t *eval_current_class(toad_env_t *env);
static int can_access_private_member(toad_env_t *env,
                                     const toad_node_t *object_node);

static int toad_class_is_subclass_of(toad_class_t *klass, toad_class_t *base) {
    for (toad_class_t *curr = klass; curr; curr = curr->prototype) {
        if (curr == base) return 1;
    }
    return 0;
}

static int can_access_declared_member(toad_env_t *env, toad_class_t *owner_class,
                                      int access_level) {
    if (access_level == TOAD_ACCESS_PUBLIC) return 1;
    if (!owner_class) return 0;

    toad_class_t *current_class = eval_current_class(env);
    if (!current_class) return 0;
    if (current_class == owner_class) return 1;
    if (access_level == TOAD_ACCESS_PROTECTED) {
        return toad_class_is_subclass_of(current_class, owner_class);
    }
    return 0;
}

int can_access_method(toad_env_t *env, toad_func_t *method,
                             const toad_node_t *object_node) {
    if (!method) return 0;
    if (is_private_member_name(method->name) &&
        !can_access_private_member(env, object_node)) {
        return 0;
    }
    return can_access_declared_member(env, method->owner_class, method->access_level);
}

toad_value_t throw_method_access_error(toad_env_t *env, const toad_node_t *node,
                                                const char *method_name,
                                                toad_func_t *method) {
    if ((method_name && is_private_member_name(method_name)) ||
        (method && method->access_level == TOAD_ACCESS_PRIVATE)) {
        return throw_error(env, node, "Private method '%s' is not accessible", method_name);
    }
    if (method && method->access_level == TOAD_ACCESS_PROTECTED) {
        return throw_error(env, node, "Protected method '%s' is not accessible", method_name);
    }
    return throw_error(env, node, "Method '%s' is not accessible", method_name);
}

toad_value_t throw_field_access_error(toad_env_t *env, const toad_node_t *node,
                                               const char *field_name, int access_level) {
    if ((field_name && is_private_member_name(field_name)) ||
        access_level == TOAD_ACCESS_PRIVATE) {
        return throw_error(env, node, "Private field '%s' is not accessible", field_name);
    }
    if (access_level == TOAD_ACCESS_PROTECTED) {
        return throw_error(env, node, "Protected field '%s' is not accessible", field_name);
    }
    return throw_error(env, node, "Field '%s' is not accessible", field_name);
}

int can_access_declared_field(toad_env_t *env, toad_class_t *owner_class,
                                     int access_level,
                                     const toad_node_t *object_node,
                                     const char *field_name) {
    if (is_private_member_name(field_name) &&
        !can_access_private_member(env, object_node)) {
        return 0;
    }
    return can_access_declared_member(env, owner_class, access_level);
}

static int can_access_private_member(toad_env_t *env,
                                     const toad_node_t *object_node) {
    if (!object_node) return 0;
    if (object_node->type == TOAD_NODE_THIS) return 1;
    if (object_node->type != TOAD_NODE_VARIABLE) return 0;

    toad_class_t *current_class = eval_current_class(env);
    const char *name = object_node->data.variable.name;
    if (!current_class || !name) return 0;

    if (current_class->name && strcmp(current_class->name, name) == 0) return 1;

    toad_value_t value = toad_env_get(env, name);
    return value.type == TOAD_VAL_CLASS &&
           value.data.class_val.klass == current_class;
}

toad_class_t *eval_current_class(toad_env_t *env) {
    while (env) {
        if (env->current_class) return env->current_class;
        env = env->parent;
    }
    return NULL;
}

static toad_func_t *eval_find_constructor(toad_class_t *klass) {
    while (klass) {
        if (klass->constructor) return klass->constructor;
        klass = klass->prototype;
    }
    return NULL;
}

toad_func_t *eval_find_constructor_typed(toad_class_t *klass, size_t argc,
                                                  toad_value_t *args) {
    toad_func_t *constructor = toad_class_lookup_constructor_typed(klass, argc, args);
    return constructor ? constructor : eval_find_constructor(klass);
}

static int initialize_instance_fields(toad_instance_t *instance, toad_env_t *env) {
    toad_func_t *local[8], **fields = local;
    size_t count = 0;
    for (toad_class_t *k = instance->klass; k; k = k->prototype) {
        for (toad_func_t *fn = toad_class_initializers(k); fn; fn = fn->next) {
            if (count == SIZE_MAX / sizeof(*fields)) {
                throw_error(env, fn->data.script.body, "Too many field initializers");
                return 0;
            }
            if (count < sizeof(local) / sizeof(*local)) local[count] = fn;
            ++count;
        }
    }
    if (count > sizeof(local) / sizeof(*local)) {
        fields = malloc(count * sizeof(*fields));
        if (!fields) {
            throw_error(env, NULL, "Cannot allocate field initializer list");
            return 0;
        }
        size_t i = 0;
        for (toad_class_t *k = instance->klass; k; k = k->prototype)
            for (toad_func_t *fn = toad_class_initializers(k); fn; fn = fn->next)
                fields[i++] = fn;
    }
    int ok = 1;
    while (count && ok) {
        toad_func_t *fn = fields[--count];
        toad_class_t *owner = NULL;
        toad_class_get_instance_field_access(instance->klass, fn->name, &owner);
        if (owner != fn->owner_class) continue;
        toad_value_t value = eval_instance_script_method(instance, fn, 0, NULL, env);
        ok = !env->aborted && env->flow == toad_FLOW_NORMAL;
        if (ok) {
            char error[256];
            ok = toad_instance_set_field_checked(instance, fn->name, value, error, sizeof(error));
            if (!ok) throw_error(env, fn->data.script.body, "%s", error);
        }
        toad_value_destroy(&value);
    }
    if (fields != local) free(fields);
    return ok;
}

static toad_instance_t *new_script_instance(toad_env_t *env, toad_class_t *klass,
                                            const toad_type_t *arguments) {
    /* A native class still follows the native arena contract. */
    if (!toad_object_storage(toad_val_class(klass))) {
        toad_instance_t *instance = toad_instance_create(klass, &env->arena);
        if (instance && (!toad_bind_instance_types(instance, arguments, env) ||
                         !initialize_instance_fields(instance, env))) {
            toad_instance_destroy(instance);
            return NULL;
        }
        return instance;
    }
    toad_env_t *scope = toad_env_new_capture_scope(env);
    if (scope && toad_env_retain_class(scope, klass)) {
        toad_instance_t *instance = toad_instance_create(klass, &scope->arena);
        if (instance && toad_env_attach_object(scope, toad_val_instance(instance)))
            return toad_bind_instance_types(instance, arguments, env) &&
                   initialize_instance_fields(instance, env) ? instance : NULL;
        if (instance) toad_instance_destroy(instance);
    }
    throw_error(env, NULL, "Cannot allocate instance of '%s'", klass->name);
    return NULL;
}

static toad_func_t *eval_make_class_func(toad_node_t *method_node,
                                           toad_class_t *klass,
                                           toad_env_t *class_closure) {
    if (!method_node || !klass || !class_closure) return NULL;

    toad_func_t *method_func =
        (toad_func_t *)mem_alloc(&class_closure->arena, sizeof(toad_func_t));
    if (!method_func) return NULL;

    method_func->name = method_node->data.method.name;
    method_func->is_script = 1;
    method_func->owner_class = klass;
    method_func->closure_env = class_closure;
    method_func->is_static_method = method_node->data.method.is_static;
    method_func->access_level = method_node->data.method.access_level;
    method_func->is_override = method_node->data.method.is_override;
    method_func->is_final = method_node->data.method.is_final;
    method_func->data.script.arg_params = method_node->data.method.arg_params;
    method_func->data.script.arg_count = method_node->data.method.arg_count;
    method_func->data.script.body = method_node->data.method.body;
    method_func->next = NULL;
    return method_func;
}

static int check_parent_method(toad_class_t *parent, toad_node_t *method_node,
                               toad_class_t *owner_class, toad_env_t *class_closure,
                               toad_env_t *env) {
    if (!parent && !method_node->data.method.is_override) return 1;

    toad_func_t signature;
    memset(&signature, 0, sizeof(signature));
    signature.name = method_node->data.method.name;
    signature.is_script = 1;
    signature.owner_class = owner_class;
    signature.closure_env = class_closure;
    signature.is_static_method = method_node->data.method.is_static;
    signature.data.script.arg_params = method_node->data.method.arg_params;
    signature.data.script.arg_count = method_node->data.method.arg_count;

    toad_func_t *target = toad_class_lookup_method_signature(parent, &signature);
    const char *name = signature.name;
    if (toad_accessor_kind(name)) name += TOAD_ACCESSOR_PREFIX_SIZE;
    if (method_node->data.method.is_override && !target &&
        !toad_class_declares_abstract(parent, &signature)) {
        throw_error(env, method_node, "Method '%s' is marked override but no parent method matches", name);
        return 0;
    }
    if (target && target->is_final) {
        throw_error(env, method_node, "Cannot override final method '%s'", name);
        return 0;
    }
    return 1;
}

/* Constructors can populate fields dynamically. Validate the final public
 * shape only once the most derived constructor and its super calls return. */
static toad_value_t checked_instance(toad_instance_t *instance, toad_env_t *env) {
    toad_value_t value = toad_val_instance(instance);
    for (toad_class_t *k = instance->klass; k; k = k->prototype) {
        const toad_type_t *shape = toad_instance_contract(instance, k);
        if (shape && !toad_check_value(shape, value, env, NULL, k->name))
            return (toad_value_t){.type = TOAD_VAL_NULL};
    }
    return value;
}

toad_value_t eval_class_value_instantiation(toad_class_t *klass, const char *class_name,
                                             toad_node_t **arg_nodes, size_t arg_count,
                                             const toad_node_t *site, toad_env_t *env) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    if (!klass || !env) return zero;

    if (toad_class_is_interface(klass)) {
        return throw_error(env, NULL, "Cannot instantiate interface '%s'", class_name);
    }
    if (toad_class_is_abstract(klass)) {
        return throw_error(env, NULL, "Cannot instantiate abstract class '%s'", class_name);
    }

    size_t actual_count = 0;
    const toad_type_t *signature = site->annotation;
    toad_value_t buffer[TOAD_INLINE_ARGS];
    toad_value_t *args = eval_call_args(arg_nodes, arg_count, env, &actual_count, buffer);
    if (!args || env->flow != toad_FLOW_NORMAL || env->aborted ||
        (signature && !eval_checked_arguments(site, env, args, actual_count))) {
        toad_values_destroy(args, actual_count);
        if (args != buffer) free(args);
        return zero;
    }

    const toad_type_t *actuals = signature && signature->result ? signature->result->children : NULL;
    toad_instance_t *instance = new_script_instance(env, klass, actuals);
    if (!instance) {
        toad_values_destroy(args, actual_count);
        if (args != buffer) free(args);
        return zero;
    }

    toad_func_t *constructor = eval_find_constructor_typed(klass, actual_count, args);
    if (constructor) {
        toad_value_t result = eval_instance_script_method(instance, constructor, actual_count, args, env);
        toad_value_destroy(&result);

        if (env->flow != toad_FLOW_NORMAL || env->aborted) {
            toad_values_destroy(args, actual_count);
            if (args != buffer) free(args);
            return zero;
        }
    }

    toad_values_destroy(args, actual_count);
    if (args != buffer) free(args);
    return checked_instance(instance, env);
}

/* A resolver may escape the executor. Carry only its immutable ticket and
 * reject bit in the function value itself, avoiding per-Promise capture scopes
 * and AST allocation while preserving full first-class function behavior. */
static toad_node_t promise_settler_param = {
    .type = TOAD_NODE_VARIABLE,
    .optional_parameter = 1,
    .data.variable.name = "@value"
};
static toad_node_t *promise_settler_params[1] = { &promise_settler_param };
static toad_node_t promise_settler_body = {
    .type = TOAD_NODE_BLOCK
};

toad_value_t toad_promise_settler(toad_env_t *env, int64_t ticket, int reject) {
    if (!eval_node_tick(env)) return toad_val_num(0);
    toad_value_t result = {.type = TOAD_VAL_FUNCTION, .ownership = TOAD_VALUE_BORROWED};
    result.data.function.arg_params = promise_settler_params;
    result.data.function.body = &promise_settler_body;
    result.data.function.closure_env = NULL;
    result.data.function.promise_ticket = ticket;
    toad_func_set_meta(&result, 1, TOAD_ACCESS_PUBLIC, 0);
    result.flags |= (uint8_t)(TOAD_FUNC_FLAG_PROMISE_SETTLER |
                              (reject ? TOAD_FUNC_FLAG_PROMISE_REJECT : 0u));
    return result;
}

static toad_value_t construct_promise(const toad_node_t *site, toad_env_t *env) {
    if (!toad_registered_function(env, TOAD_ASYNC_PROMISE_NAME, 0))
        return throw_error(env, site, "Promise: task scheduler is unavailable");
    if (site->type_args && site->type_args->next)
        return throw_error(env, site, "Promise accepts one type argument");
    if (site->data.new_expr.arg_count == 1 && site->data.new_expr.args[0] &&
        site->data.new_expr.args[0]->type == TOAD_NODE_FUNCTION_EXPRESSION &&
        site->data.new_expr.args[0]->data.func_def.body) {
        /* Promise executors run synchronously and never escape construct_promise.
         * Borrow the inline AST node directly against the caller env to skip
         * capture scope allocation, cell promotion, and AST deep copy. */
        const toad_node_t *fn = site->data.new_expr.args[0];
        if (fn->line > 0) {
            env->last_line = fn->line;
            env->last_column = fn->column;
        }
        if (!eval_node_tick(env)) return toad_val_num(0);
        toad_value_t exec_val = {.type = TOAD_VAL_FUNCTION, .ownership = TOAD_VALUE_BORROWED};
        exec_val.data.function.arg_params = fn->data.func_def.arg_params;
        exec_val.data.function.body = fn->data.func_def.body;
        exec_val.data.function.closure_env = NULL;
        exec_val.data.function.owner_class = NULL;
        toad_func_set_meta(&exec_val, fn->data.func_def.arg_count, TOAD_ACCESS_PUBLIC, 0);
        return toad_call_promise(env, site, TOAD_ASYNC_PROMISE_NAME, 1, &exec_val);
    }
    size_t argc = 0;
    toad_value_t buffer[TOAD_INLINE_ARGS];
    toad_value_t *args = eval_call_args(site->data.new_expr.args, site->data.new_expr.arg_count,
                                       env, &argc, buffer);
    if (!args) return toad_val_num(0);
    toad_value_t result = toad_val_num(0);
    if (argc != 1) result = throw_error(env, site, "Promise expects one executor");
    else result = toad_call_promise(env, site, TOAD_ASYNC_PROMISE_NAME, argc, args);
    toad_values_destroy(args, argc);
    if (args != buffer) free(args);
    return result;
}

toad_value_t eval_class_instantiation(const toad_node_t *site, toad_env_t *env) {
    const char *class_name = site->data.new_expr.class_name;
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    if (!class_name || !env) return zero;

    toad_class_t *klass = NULL;
    toad_value_t class_value = zero;
    int found = toad_env_lookup(env, class_name, &class_value);
    if (found > 0 && class_value.type == TOAD_VAL_CLASS) {
        klass = class_value.data.class_val.klass;
    }
    if (!klass) {
        if (found == 0 && !strcmp(class_name, "Promise"))
            return construct_promise(site, env);
        return throw_error(env, NULL, "Undefined class '%s'", class_name);
    }

    return eval_class_value_instantiation(klass, class_name, site->data.new_expr.args,
                                          site->data.new_expr.arg_count, site, env);
}

toad_value_t eval_script_function(toad_func_t *func, size_t argc, toad_value_t *args,
                                   toad_env_t *parent_env, toad_env_t *caller_env) {
    return eval_call_frame(func, argc, args, parent_env, caller_env, NULL, NULL, NULL);
}

toad_value_t eval_instance_script_method(toad_instance_t *instance, toad_func_t *method,
                                          size_t argc, toad_value_t *args, toad_env_t *env) {
    if (!instance) return toad_val_num(0);
    return eval_call_frame(method, argc, args, env, env, instance, NULL, NULL);
}

/* A property can rebind the last script reference to its own receiver.
 * Keep it alive while the accessor runs. The call frame owns its result. */
static toad_value_t call_accessor(const toad_property_t *property, toad_instance_t *instance,
                                  toad_value_t *input, toad_env_t *env, const toad_node_t *receiver) {
    toad_func_t *method = input ? property->setter : property->getter;
    toad_value_t owner = toad_value_retain(instance ? toad_val_instance(instance)
                                                    : toad_val_class(method->owner_class));
    toad_value_t result = instance
        ? eval_instance_script_method(instance, method, input ? 1 : 0, input, env)
        : eval_script_function(method, input ? 1 : 0, input, env, env);
    if (!input && instance && !env->aborted && env->flow == toad_FLOW_NORMAL) {
        /* Admission compares signatures without calling the getter. Validate
         * its actual value while the class still owns the declared shape. */
        const char *key = property->name;
        const toad_type_t *required = toad_member_type(instance->klass, instance, key);
        const toad_type_t *bound = NULL;
        if (receiver && receiver->type == TOAD_NODE_VARIABLE) {
            const char *name = receiver->data.variable.name;
            bound = toad_env_annotation(env, name);
            if (bound) {
                toad_value_t current = toad_env_get(env, name);
                if (current.type != TOAD_VAL_INSTANCE || current.data.instance_val.instance != instance)
                    bound = NULL;
                else if (!toad_project_element(env, receiver, name, &bound, current, key, 0, 0))
                    bound = NULL;
            }
        }
        const toad_type_t *contracts[] = {required, bound};
        for (size_t i = 0; i < 2 && !env->aborted && env->flow == toad_FLOW_NORMAL; ++i) {
            const toad_type_t *type = contracts[i];
            if (!type || (type->optional && result.type == TOAD_VAL_NULL)) continue;
            if (!toad_check_value(type, result, env, receiver, key) ||
                !toad_materialize_elements(type, &result, env)) break;
        }
        if (env->aborted || env->flow != toad_FLOW_NORMAL) {
            toad_value_destroy(&result);
            result = toad_val_num(0);
        }
    }
    toad_value_destroy(&owner);
    return result;
}

toad_value_t toad_read_property(const toad_property_t *property, toad_instance_t *instance,
                                toad_env_t *env, const toad_node_t *receiver) {
    toad_func_t *method = property->getter;
    if (!method) return throw_error(env, receiver, "Property '%s' is write-only", property->name);
    if (!can_access_declared_field(env, method->owner_class, method->access_level, receiver,
                                   property->name))
        return throw_field_access_error(env, receiver, property->name, method->access_level);
    return call_accessor(property, instance, NULL, env, receiver);
}

/* Select before the arguments. Returning true means a field or property
 * handled this call, including a failed read. The caller owns the value. */
int toad_select_callable_member(toad_value_t receiver, const char *name, const toad_node_t *site,
                                toad_env_t *env, toad_value_t *callee) {
    toad_instance_t *self = receiver.type == TOAD_VAL_INSTANCE ? receiver.data.instance_val.instance : NULL;
    toad_class_t *klass = self ? self->klass : receiver.data.class_val.klass;
    const toad_property_t *property = toad_class_property(klass, name, !self);
    if (property) {
        *callee = toad_read_property(property, self, env, site);
        return 1;
    }
    if (!toad_callable_field(klass, self, name, callee)) return 0;
    toad_class_t *owner = NULL;
    int access = self ? toad_class_get_instance_field_access(klass, name, &owner)
                      : toad_class_get_static_field_access(klass, name, &owner);
    if (!can_access_declared_field(env, owner, access, site, name))
        *callee = throw_field_access_error(env, site, name, access);
    else *callee = toad_value_retain(*callee);
    return 1;
}

int toad_write_property(const toad_property_t *property, toad_instance_t *instance,
                        toad_value_t *input, toad_env_t *env, const toad_node_t *receiver) {
    toad_func_t *method = property->setter;
    if (!method) {
        throw_error(env, receiver, "Property '%s' is read-only", property->name);
        return 0;
    }
    if (!can_access_declared_field(env, method->owner_class, method->access_level, receiver,
                                   property->name)) {
        throw_field_access_error(env, receiver, property->name, method->access_level);
        return 0;
    }
    toad_value_t result = call_accessor(property, instance, input, env, receiver);
    toad_value_destroy(&result);
    return !env->aborted && env->flow == toad_FLOW_NORMAL;
}

toad_value_t eval_class_def_node(const toad_node_t *node, toad_env_t *env) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    if (!node || !env || node->type != TOAD_NODE_CLASS_DEF) return zero;

    const char *class_name = node->data.class_def.name;
    if (!class_name) return zero;

    toad_class_t *parent = NULL;
    if (node->data.class_def.parent_name) {
        toad_value_t parent_value = toad_env_get(env, node->data.class_def.parent_name);
        if (parent_value.type == TOAD_VAL_CLASS) {
            parent = parent_value.data.class_val.klass;
        }
        if (!parent) {
            return throw_error(env, node, "Undefined parent class '%s'",
                               node->data.class_def.parent_name);
        }
    }

    toad_env_t *class_closure = toad_capture_function(env, node);
    if (!class_closure) return throw_error(env, node, "Cannot capture class scope");
    class_closure->is_class_closure = 1;
    toad_class_t *klass = toad_class_create(&class_closure->arena, class_name,
                                            node->data.class_def.constructor,
                                            node->data.class_def.methods,
                                            node->data.class_def.method_count);
    if (!klass || !toad_env_attach_object(class_closure, toad_val_class(klass))) {
        if (klass) toad_class_destroy(klass);
        return throw_error(env, node, "Cannot allocate class '%s'", class_name);
    }
    if (!toad_env_bind_constant_borrowed_if_absent(class_closure, class_name,
                                                   toad_val_class(klass)))
        return throw_error(env, node, "Cannot bind class '%s'", class_name);
    toad_class_set_abstract(klass, node->data.class_def.is_abstract);
    toad_class_set_interface(klass, node->data.class_def.is_interface);
    toad_node_t *definition = toad_node_copy(node, &class_closure->arena);
    if (!definition) return throw_error(env, node, "Cannot copy class definition");
    toad_vm_compile_tree(definition);
    toad_class_link_definition(klass, definition);
    node = definition;
    toad_type_t *shape = toad_class_interfaces(node);
    if (!node->data.class_def.is_interface && shape && shape->kind == TOAD_TYPE_RECORD)
        toad_class_link_contract(klass, shape);

    if (parent) {
        const toad_node_t *parent_def = toad_class_type_definition(parent);
        const toad_type_t *base = toad_class_base_type(node);
        const toad_type_t *formal = parent_def ? parent_def->type_args : NULL;
        const toad_type_t *actual = base ? base->children : NULL;
        while (formal && actual) {
            formal = formal->next;
            actual = actual->next;
        }
        if (formal || actual)
            return throw_error(env, node, "Wrong number of type arguments for '%s'", parent->name);
    }

    if (parent && toad_class_is_final(parent)) {
        return throw_error(env, node, "Cannot extend final class '%s'",
                           parent->name ? parent->name : "<class>");
    }

    if (parent) {
        if (!toad_env_bind_constant(class_closure, "@base", toad_val_class(parent)))
            return throw_error(env, node, "Cannot retain parent class");
        toad_class_set_prototype(klass, parent);
    }

    if (node->data.class_def.constructor) {
        toad_node_t *ctor = node->data.class_def.constructor;
        toad_func_t *ctor_func = (toad_func_t *)mem_alloc(&class_closure->arena, sizeof(toad_func_t));
        if (ctor_func) {
            ctor_func->name = "constructor";
            ctor_func->is_script = 1;
            ctor_func->owner_class = klass;
            ctor_func->closure_env = class_closure;
            ctor_func->is_static_method = 0;
            ctor_func->access_level = TOAD_ACCESS_PUBLIC;
            ctor_func->is_override = 0;
            ctor_func->is_final = 0;
            ctor_func->data.script.arg_params = ctor->data.func_def.arg_params;
            ctor_func->data.script.arg_count = ctor->data.func_def.arg_count;
            ctor_func->data.script.body = ctor->data.func_def.body;
            ctor_func->next = NULL;
            klass->constructor = ctor_func;
            toad_class_add_constructor(klass, ctor_func);
        }
    }

    for (size_t i = 0; i < node->data.class_def.method_count; ++i) {
        toad_node_t *method_node = node->data.class_def.methods[i];
        if (method_node->type == TOAD_NODE_FIELD_DECL) {
            if (toad_class_property(parent, method_node->data.field_decl.name,
                                    method_node->data.field_decl.is_static))
                return throw_error(env, method_node, "Field '%s' conflicts with inherited accessor",
                                   method_node->data.field_decl.name);
            toad_node_t *initial = method_node->data.field_decl.initializer;
            int deferred = !method_node->data.field_decl.is_static && initial &&
                           (node->type_args || initial->type == TOAD_NODE_FUNCTION_EXPRESSION ||
                            toad_initializer_uses_receiver(initial));
            if (deferred && !toad_class_add_initializer(klass, method_node, class_closure))
                return throw_error(env, method_node, "Cannot retain field initializer '%s'",
                                   method_node->data.field_decl.name);
            toad_value_t field_value = {.type = TOAD_VAL_NULL};
            if (initial && !deferred) {
                field_value = toad_env_eval_node(initial, env);
                if (env->flow != toad_FLOW_NORMAL || env->aborted) return zero;
            }

            if (method_node->annotation && initial && !deferred &&
                (!toad_check_value(method_node->annotation, field_value, env, method_node,
                                   method_node->data.field_decl.name) ||
                 !eval_preserve_borrowed(&field_value, env) ||
                 !toad_materialize_elements(method_node->annotation, &field_value, env))) {
                toad_value_destroy(&field_value);
                return zero;
            }
            if (method_node->data.field_decl.is_static) {
                if (!toad_class_declare_static_field_typed(
                        klass, method_node->data.field_decl.name,
                        method_node->data.field_decl.declared_type, field_value,
                        method_node->data.field_decl.access_level)) {
                    toad_value_destroy(&field_value);
                    return throw_error(env, method_node,
                                       "Invalid default value for static field '%s'",
                                       method_node->data.field_decl.name);
                }
            } else {
                if (!toad_class_declare_instance_field_typed(
                        klass, method_node->data.field_decl.name,
                        method_node->data.field_decl.declared_type, field_value,
                        initial && !deferred, method_node->data.field_decl.access_level)) {
                    toad_value_destroy(&field_value);
                    return throw_error(env, method_node, "Cannot declare instance field '%s'",
                                       method_node->data.field_decl.name);
                }
            }
            toad_value_destroy(&field_value);
            if (!toad_class_link_field_type(klass, method_node))
                return throw_error(env, method_node, "Cannot retain field type '%s'",
                                   method_node->data.field_decl.name);
            continue;
        }
        if (method_node->type != TOAD_NODE_METHOD) continue;

        if (method_node->data.method.name &&
            strcmp(method_node->data.method.name, "constructor") == 0) {
            if (method_node->data.method.is_abstract) {
                return throw_error(env, method_node, "Constructor cannot be abstract");
            }
            toad_func_t *ctor_func =
                eval_make_class_func(method_node, klass, class_closure);
            if (!ctor_func) return throw_error(env, method_node, "Cannot allocate constructor");
            ctor_func->access_level = TOAD_ACCESS_PUBLIC;
            ctor_func->is_static_method = 0;
            toad_class_add_constructor(klass, ctor_func);
            continue;
        }

        if (parent) {
            const char *name = method_node->data.method.name;
            int is_static = method_node->data.method.is_static;
            if (toad_accessor_kind(name)) {
                name += TOAD_ACCESSOR_PREFIX_SIZE;
                toad_class_t *field_owner = NULL;
                if (is_static) toad_class_get_static_field_access(parent, name, &field_owner);
                else toad_class_get_instance_field_access(parent, name, &field_owner);
                if (field_owner || toad_class_lookup_method(parent, name, is_static))
                    return throw_error(env, method_node,
                                       "Accessor '%s' conflicts with inherited member", name);
            } else if (toad_class_property(parent, name, is_static)) {
                return throw_error(env, method_node,
                                   "Method '%s' conflicts with inherited accessor", name);
            }
        }
        if (!check_parent_method(parent, method_node, klass, class_closure, env)) return zero;

        if (method_node->data.method.is_abstract) {
            if (method_node->optional_parameter) continue;
            toad_class_add_abstract_method_signature(
                klass, method_node->data.method.name,
                method_node->data.method.arg_params,
                method_node->data.method.arg_count,
                class_closure,
                method_node->data.method.is_static);
            continue;
        }

        toad_func_t *method_func =
            eval_make_class_func(method_node, klass, class_closure);
        if (!method_func) return throw_error(env, method_node, "Cannot allocate method");

        if (!toad_class_register_method(klass, method_node->data.method.name, method_func,
                                        method_node->data.method.is_static))
            return throw_error(env, method_node, "Cannot register method '%s'", method_func->name);
    }

    for (size_t i = 0; i < node->data.class_def.interface_count; ++i) {
        const char *interface_name = node->data.class_def.interface_names[i];
        toad_value_t interface_value = interface_name
            ? toad_env_get(env, interface_name)
            : zero;
        if (interface_value.type != TOAD_VAL_CLASS) {
            return throw_error(env, node, "Undefined interface '%s'",
                               interface_name ? interface_name : "<unknown>");
        }

        toad_class_t *interface_class = interface_value.data.class_val.klass;
        if (!toad_class_is_interface(interface_class)) {
            return throw_error(env, node, "Class '%s' is not an interface",
                               interface_name ? interface_name : "<unknown>");
        }
        char dependency[48];
        snprintf(dependency, sizeof(dependency), "@interface.%zu", i);
        if (!toad_env_bind_constant(class_closure, dependency, interface_value))
            return throw_error(env, node, "Cannot retain interface '%s'", interface_name);
        toad_class_add_interface(klass, interface_class);
        toad_class_add_abstract_methods_from(klass, interface_class);
    }
    toad_class_finalize_abstract_methods(klass);
    toad_class_set_final(klass, node->data.class_def.is_final);
    if (!toad_class_finalize_cmeta(klass) ||
        !toad_class_finalize_cmeta_data(klass)) {
        return throw_error(env, node,
                           "Failed to finalize CMeta reflection for class '%s'",
                           class_name);
    }

    toad_env_register_class(env, class_name, klass);
    return zero;
}

TOAD_C_API toad_value_t toad_oop_define_class(const toad_node_t *node, toad_env_t *env) {
    return eval_class_def_node(node, env);
}

TOAD_C_API toad_value_t toad_oop_instantiate_class_value(toad_value_t class_value,
                                                            const char *class_name, size_t argc,
                                                            toad_value_t *args,
                                                            toad_env_t *env) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    if (class_value.type != TOAD_VAL_CLASS || !class_value.data.class_val.klass || !env) {
        return zero;
    }

    toad_class_t *klass = class_value.data.class_val.klass;
    if (toad_class_is_interface(klass)) {
        return throw_error(env, NULL, "Cannot instantiate interface '%s'",
                           class_name ? class_name : "<class>");
    }
    if (toad_class_is_abstract(klass)) {
        return throw_error(env, NULL, "Cannot instantiate abstract class '%s'",
                           class_name ? class_name : "<class>");
    }

    toad_instance_t *instance = new_script_instance(env, klass, NULL);
    if (!instance) return zero;

    toad_func_t *constructor = eval_find_constructor_typed(klass, argc, args);
    if (constructor) {
        toad_value_t result = eval_instance_script_method(instance, constructor, argc, args, env);
        toad_value_destroy(&result);
    }

    if (env->flow != toad_FLOW_NORMAL || env->aborted) return zero;
    return checked_instance(instance, env);
}

TOAD_C_API toad_value_t toad_oop_call_bound_method(toad_value_t bound_method, size_t argc,
                                                      toad_value_t *args, toad_env_t *env) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    if (bound_method.type != TOAD_VAL_BOUND_METHOD || !env) return zero;

    return eval_instance_script_method(bound_method.data.bound_method_val.instance,
                                       bound_method.data.bound_method_val.method,
                                       argc, args, env);
}

TOAD_C_API toad_value_t toad_call_script_function(toad_func_t *func, size_t argc,
                                                   toad_value_t *args, toad_env_t *env) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    if (!func || !func->is_script || !func->data.script.body || !env) return zero;
    return eval_script_function(func, argc, args, env, env);
}

toad_value_t eval_function_value(toad_value_t function_value, size_t argc, toad_value_t *args,
                                 toad_env_t *env, const mc_ctx_t *receiver,
                                 const toad_node_t *site) {
    toad_value_t zero = { .type = TOAD_VAL_NUMBER, .data.number = 0.0 };
    if (function_value.type != TOAD_VAL_FUNCTION ||
        !function_value.data.function.body || !env) {
        return zero;
    }

    if (function_value.flags & TOAD_FUNC_FLAG_PROMISE_SETTLER) {
        toad_value_t settle_args[3] = {
            toad_val_int(function_value.data.function.promise_ticket),
            toad_val_int((function_value.flags & TOAD_FUNC_FLAG_PROMISE_REJECT) ? 1 : 0),
            argc > 0 ? args[0] : (toad_value_t){.type = TOAD_VAL_NULL}
        };
        return eval_named_call(TOAD_ASYNC_SETTLE_NAME, 3, settle_args, env, site);
    }

    toad_func_t func;
    memset(&func, 0, sizeof(func));
    func.name = "<function>";
    func.is_script = 1;
    func.owner_class = function_value.data.function.owner_class;
    func.closure_env = function_value.data.function.closure_env;
    func.is_static_method = toad_func_is_static(function_value);
    func.access_level = toad_func_access_level(function_value);
    func.data.script.arg_params = function_value.data.function.arg_params;
    func.data.script.arg_count = toad_func_arg_count(function_value);
    func.data.script.body = function_value.data.function.body;

    toad_env_t *parent_env =
        function_value.data.function.closure_env ? function_value.data.function.closure_env : env;
    return eval_call_frame(&func, argc, args, parent_env, env, NULL, receiver, site);
}

TOAD_C_API toad_value_t toad_call_function_value(toad_value_t function_value, size_t argc,
                                                 toad_value_t *args, toad_env_t *env) {
    return eval_function_value(function_value, argc, args, env, NULL, NULL);
}

/* ========================================================================
 * OOP - Class Registration and Lookup
 * ======================================================================== */

void toad_env_register_class(toad_env_t *env, const char *name, toad_class_t *klass) {
    if (!env || !name || !klass) return;
    toad_env_set_local(env, name, toad_val_class(klass));
    env->structure_epoch++;
}

toad_class_t *toad_env_lookup_class(toad_env_t *env, const char *name) {
    if (!env || !name) return NULL;
    toad_value_t value = toad_env_get(env, name);
    return value.type == TOAD_VAL_CLASS ? value.data.class_val.klass : NULL;
}

