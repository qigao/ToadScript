#ifndef TOAD_TYPES_H
#define TOAD_TYPES_H

#include "memory/buffer.h"
#include "datetime_parser.h"
#include "core/vstr.h"
#include "core/uuid.h"
#include <stddef.h>
#include <stdint.h>

/* Engine is embedded as a static library; no DLL import/export decoration is needed. */
#ifndef TOAD_C_API
#define TOAD_C_API
#endif

#ifdef __cplusplus
extern "C" {
#endif
// Token types (used by Lexer -> Parser).
// Public token IDs are declared in toad/detail/grammar_gen.h and retained for ABI compatibility;
// the active frontend is the handwritten recursive-descent/Pratt parser.

typedef enum {
  TOAD_NODE_NUMBER,
  TOAD_NODE_INTEGER,
  TOAD_NODE_VARIABLE,
  TOAD_NODE_BINARY_OP,
  TOAD_NODE_FUNCTION_CALL,
  TOAD_NODE_ASSIGNMENT,
  TOAD_NODE_IF,
  TOAD_NODE_WHILE,
  TOAD_NODE_FOR,
  TOAD_NODE_SPREAD,
  TOAD_NODE_BLOCK,
  TOAD_NODE_FLOW,
  TOAD_NODE_STRING,
  TOAD_NODE_VECTOR,
  TOAD_NODE_INDEX,
  TOAD_NODE_SLICE,
  TOAD_NODE_FUNCTION_DEFINITION,
  TOAD_NODE_MEMBER_CALL,
  TOAD_NODE_CONSTANT_DECL,
  TOAD_NODE_SWITCH,
  TOAD_NODE_DO_WHILE,
  TOAD_NODE_MAP_LITERAL,
  TOAD_NODE_MEMBER_ACCESS,
  TOAD_NODE_MEMBER_SET,
  TOAD_NODE_FOR_IN,
  TOAD_NODE_NULL,
  TOAD_NODE_TEMPLATE_STRING,
  TOAD_NODE_DESTRUCTURING_ASSIGNMENT,
  TOAD_NODE_REST_PARAMETER,
  TOAD_NODE_TRY_CATCH,
  TOAD_NODE_THROW,
  TOAD_NODE_FUNCTION_EXPRESSION,
  TOAD_NODE_YIELD,              // yield 表达式
  TOAD_NODE_GENERATOR_FUNCTION, // function* 生成器函数定义
  // OOP nodes
  TOAD_NODE_CLASS_DEF,          // class 定义
  TOAD_NODE_METHOD,             // 方法定义
  TOAD_NODE_FIELD_DECL,         // 字段声明
  TOAD_NODE_NEW,                // new 表达式 (实例化)
  TOAD_NODE_THIS,               // this 关键字
  TOAD_NODE_SUPER,              // super 关键字
  TOAD_NODE_INSTANCEOF,         // instanceof 操作符
  TOAD_NODE_INDEX_SET,
  TOAD_NODE_INVOKE,
  TOAD_NODE_TYPE_ALIAS,
  TOAD_NODE_TYPE_ASSERTION
} toad_node_type_t;

typedef struct toad_node_s toad_node_t;
struct toad_bc_chunk_s;

/* Type expressions use the syntax arena. Children describe union alternatives,
 * tuple entries, record fields, type arguments or callable parameters. */
typedef enum {
  TOAD_TYPE_NAME,
  TOAD_TYPE_UNION,
  TOAD_TYPE_ARRAY,
  TOAD_TYPE_RECORD,
  TOAD_TYPE_TUPLE,
  TOAD_TYPE_CALLABLE,
  TOAD_TYPE_PARAMETER,
  TOAD_TYPE_LITERAL
} toad_type_kind_t;

enum {
  TOAD_READONLY_FIELD = 1, /* The parent record cannot replace this property. */
  TOAD_READONLY_ITEMS = 2  /* The array, tuple or record cannot edit its own entries. */
};

typedef struct toad_type_s {
  toad_type_kind_t kind;
  const char *name;
  const char *key;
  int optional;
  unsigned qualifiers;
  struct toad_type_s *children;
  struct toad_type_s *result;
  struct toad_type_s *next;
  /* Literal names carry the base scalar type. Text is length-delimited
   * and lives in the same arena as the type. */
  union {
    vstr text;
    int64_t integer;
    double number;
  } literal;
} toad_type_t;

typedef enum {
  TOAD_UPDATE_NONE,
  TOAD_UPDATE_PREFIX,
  TOAD_UPDATE_POSTFIX,
  TOAD_UPDATE_NULLISH,
  TOAD_UPDATE_AND,
  TOAD_UPDATE_OR
} toad_update_t;

typedef enum {
  TOAD_ASSERT_AS,
  TOAD_ASSERT_SATISFIES,
  TOAD_ASSERT_CONST,
  TOAD_ASSERT_NON_NULL
} toad_assertion_kind_t;

struct toad_node_s {
  toad_node_type_t type;
  uint16_t slot_depth; // 0 = unresolved; >= 1 = walk (slot_depth - 1) parent scopes
  uint16_t slot_index; // index into target scope's inline slot array
  mem_pool_t *arena;
  int line;
  int column;
  int inferred_type; // Type inference result: TOAD_VAL_* or -1 if unknown
  unsigned char optional_chain;
  unsigned char grouped;
  unsigned char update;
  unsigned char optional_parameter;
  toad_type_t *annotation;
  toad_type_t *type_args;
  union {
    double number;
    int64_t integer;
    struct {
      char *name;
    } variable;
    struct {
      toad_assertion_kind_t kind;
      toad_node_t *expression;
    } type_assertion;
    struct {
      int op; // Token ID
      toad_node_t *left;
      toad_node_t *right;
    } binary;
    struct {
      char *name;
      toad_node_t **args;
      size_t arg_count;
      toad_node_t *callee; // expression for TOAD_NODE_INVOKE
    } function;
    struct {
      char *name;
      toad_node_t *value;
      int declaration; // 0 for assignment, otherwise the declaration keyword
    } assignment;
    struct {
      toad_node_t *condition;
      toad_node_t *if_branch;
      toad_node_t *else_branch;
    } if_stmt;
    struct {
      toad_node_t *condition;
      toad_node_t *body;
      struct toad_bc_chunk_s *bytecode;
    } while_loop;
    struct {
      toad_node_t *init;
      toad_node_t *condition;
      toad_node_t *post;
      toad_node_t *body;
      struct toad_bc_chunk_s *bytecode;
    } for_loop;
    struct {
      toad_node_t **statements;
      size_t count;
      int has_lexical_declarations;
      int has_named_functions;
      int has_var;
      int is_program;
      int check_types;
      int types_checked;
      int is_async_body;
      int is_generator;
      int bind_receiver;
      int is_readonly_body;
      struct toad_bc_chunk_s *bytecode;
    } block;
    struct {
      int type;             // toad_TOKEN_BREAK, _CONTINUE, _RETURN
      toad_node_t *value; // for return
    } flow;
    struct {
      vstr value;
    } string;
    struct {
      toad_node_t **elements;
      size_t count;
    } vector;
    struct {
      toad_node_t *array;
      toad_node_t *index;
      toad_node_t *value;
      int op;
    } index_access;
    struct {
      toad_node_t *array;
      toad_node_t *start;
      toad_node_t *end;
    } slice;
    struct {
      char *name;
      toad_node_t **arg_params;
      size_t arg_count;
      toad_node_t *body;
    } func_def;
    struct {
      toad_node_t *object;
      char *method;
      toad_node_t **args;
      size_t arg_count;
    } member_call;
    struct {
      toad_node_t *value;
      toad_node_t **cases; // format: [case_val1, body1, case_val2, body2, ...]
      size_t case_count;     // number of cases * 2 == length of cases array
      toad_node_t *default_case;
    } switch_stmt;
    struct {
      toad_node_t *body;
      toad_node_t *condition;
    } do_while;
    struct {
      char **keys;
      toad_node_t **values;
      size_t count;
      int has_binding_default;
    } map_literal;
    struct {
      toad_node_t *object;
      char *member;
      int optional; // 1 for optional chaining (?.)
    } member_access;
    struct {
      toad_node_t *object;
      char *member;
      toad_node_t *value;
    } member_set;
    struct {
      char *var_name;
      int declaration;
      int of_values;
      toad_node_t *collection;
      toad_node_t *body;
      struct toad_bc_chunk_s *bytecode;
    } for_in;
    struct {
      char *template_str;
      size_t len;
      toad_node_t **parts;      /* Arena-owned text nodes and interpolation blocks. */
      size_t part_count;
    } template_string;
    struct {
      toad_node_t *child;
    } spread;
    struct {
      toad_node_t *targets; // TOAD_NODE_VECTOR or TOAD_NODE_MAP_LITERAL
      toad_node_t *value;
      int is_constant;
      int declaration;
    } destructuring;
    struct {
      toad_node_t *try_body;
      char *catch_var; // variable name for the caught error
      toad_node_t *catch_body;
      toad_node_t *finally_body;
    } try_catch;
    struct {
      toad_node_t *value; // expression to throw
    } throw_stmt;
    struct {
      toad_node_t *value; // yield 的值（可为 NULL）
      int delegate;
    } yield_expr;
    struct {
      char *name;
      toad_node_t **arg_params;
      size_t arg_count;
      toad_node_t *body;
    } generator_def;
    // OOP node data
    struct {
      char *name;                      // 类名
      toad_node_t *constructor;      // 构造函数节点 (TOAD_NODE_FUNCTION_DEFINITION)
      toad_node_t **methods;         // 方法节点数组
      size_t method_count;
      toad_node_t **static_methods;  // 静态方法数组
      size_t static_method_count;
      char *parent_name;               // 父类名 (extends 后的类名, NULL = 无继承)
      char **interface_names;          // implements 后的接口名数组
      size_t interface_count;
      int is_abstract;                 // 是否为 abstract class
      int is_interface;                // 是否为 interface
      int is_final;                    // 是否禁止继承
    } class_def;
    struct {
      char *name;                      // 方法名
      toad_node_t **arg_params;      // 参数
      size_t arg_count;
      toad_node_t *body;             // 方法体
      int is_static;                   // 是否为静态方法
      int is_abstract;                 // 是否为 abstract method
      int access_level;                // public/protected/private
      int is_override;                 // 是否要求重写父类方法
      int is_final;                    // 是否禁止子类重写
    } method;
    struct {
      char *name;                      // 字段名
      char *declared_type;             // 声明类型；NULL 表示动态字段
      toad_node_t *initializer;      // 初始值表达式，可为 NULL
      int is_static;                   // 是否为静态字段
      int access_level;                // public/protected/private
    } field_decl;
    struct {
      char *class_name;                // 要实例化的类名
      toad_node_t **args;            // 构造函数参数
      size_t arg_count;
    } new_expr;
    struct {
      char *member;                    // super 后的成员名 (NULL 表示 super())
      toad_node_t **args;            // 参数 (仅用于 super())
      size_t arg_count;
      int is_call;                     // 是否为 super.method(...) 调用
    } super_expr;
    struct {
      toad_node_t *object;           // instanceof 左侧对象
      char *class_name;                // instanceof 右侧类名
      toad_node_t *class_expr;       // instanceof 右侧 class value 表达式
    } instanceof_expr;
  } data;
};

typedef struct {
  double *data;
  size_t size;
} toad_vector_t;

typedef struct {
  int32_t year;
  int16_t millisecond;
  int16_t tz_offset;
  int8_t month;
  int8_t day;
  int8_t hour;
  int8_t minute;
  int8_t second;
  int8_t has_tz;
  int8_t day_of_week;
  int8_t reserved;
} toad_datetime_t;

typedef struct {
  int year;
  int month;
  int day;
} toad_date_t;

typedef struct {
  int hour;
  int minute;
  int second;
  int millisecond;
} toad_time_t;

typedef struct {
  int64_t mantissa;
  int32_t scale;
} toad_decimal_t;

typedef struct {
  vstr text;
} toad_bigint_t;

typedef struct {
  toad_decimal_t amount;
  char currency[4];
} toad_money_t;

typedef struct {
  const char *type_name;
  const char *symbol;
  uint32_t type_name_len;
  uint32_t symbol_len;
  int64_t value;
} toad_enum_value_t;

typedef struct {
  toad_datetime_t datetime;
  int32_t offset_minutes;
} toad_offset_datetime_t;

typedef enum {
  TOAD_TYPED_I32 = 1,
  TOAD_TYPED_I64 = 2,
  TOAD_TYPED_F32 = 3,
  TOAD_TYPED_F64 = 4
} toad_typed_array_kind_t;

typedef struct {
  void *data;
  size_t count;
  toad_typed_array_kind_t kind;
  int heap_owned;
} toad_typed_array_t;

// Forward declaration for map
struct toad_map_entry_s;
struct toad_map_s;

typedef enum {
  TOAD_VAL_NUMBER,
  TOAD_VAL_STRING,
  TOAD_VAL_INTEGER,
  TOAD_VAL_BOOL,
  TOAD_VAL_BYTES,
  TOAD_VAL_VECTOR,
  TOAD_VAL_MAP,
  TOAD_VAL_OBJECT,        // Plain object (JS/TS-style dynamic object)
  TOAD_VAL_NULL,
  TOAD_VAL_LIST,
  TOAD_VAL_FUNCTION,
  TOAD_VAL_COROUTINE,     // 协程对象
  // OOP value types
  TOAD_VAL_CLASS,         // 类对象
  TOAD_VAL_INSTANCE,      // 实例对象
  TOAD_VAL_BOUND_METHOD,  // 绑定了 this 的方法
  TOAD_VAL_UUID,
  TOAD_VAL_DATETIME,
  TOAD_VAL_DATE,
  TOAD_VAL_TIME,
  TOAD_VAL_DURATION,
  TOAD_VAL_DECIMAL,
  TOAD_VAL_BIGINT,
  TOAD_VAL_MONEY,
  TOAD_VAL_ENUM,
  TOAD_VAL_FLAGS,
  TOAD_VAL_SET,
  TOAD_VAL_OFFSET_DATETIME,
  TOAD_VAL_TYPED_ARRAY
} toad_value_type_t;

typedef enum {
  TOAD_VALUE_BORROWED = 0,
  TOAD_VALUE_OWNED = 1
} toad_value_ownership_t;

typedef enum {
  TOAD_ACCESS_PUBLIC = 0,
  TOAD_ACCESS_PROTECTED = 1,
  TOAD_ACCESS_PRIVATE = 2
} toad_access_level_t;

enum {
  TOAD_FUNC_FLAG_ACCESS_MASK = 0x03u,
  TOAD_FUNC_FLAG_STATIC = 0x04u,
  TOAD_FUNC_FLAG_PROMISE_SETTLER = 0x08u,
  TOAD_FUNC_FLAG_PROMISE_REJECT = 0x10u
};

// Evaluation result type (ABI v4: compact 48-byte layout on 64-bit)
typedef struct toad_value_s {
  toad_value_type_t type;
  uint8_t ownership;
  uint8_t flags;
  uint16_t aux16;
  /*
   * Optional retained storage for strings, bytes, bigint, enum/flags (packed
   * type_name + symbol), vectors, typed arrays, and OOP objects. A non-empty
   * payload with a NULL handle is borrowed and must not cross an owner
   * boundary without being copied.
   */
  mem_buffer_t *storage;
  union {
    double number;
    vstr string;
    int64_t integer;
    int boolean;
    vstr bytes;
    uuid_t uuid;
    toad_datetime_t datetime;
    toad_date_t date;
    toad_time_t time;
    int64_t duration_ms;
    toad_decimal_t decimal;
    toad_bigint_t bigint;
    toad_money_t money;
    toad_enum_value_t enum_val;
    toad_offset_datetime_t offset_datetime;
    toad_typed_array_t typed_array;
    toad_vector_t vector;
    struct {
      void *htab; // engine map storage backed by Salts::Core hash map
    } map;
    struct {
      struct toad_value_s *items;
      mem_pool_t *value_pool;
      uint32_t count;
      uint32_t capacity : 31;
      uint32_t heap_owned : 1;
    } list;
    struct {
      toad_node_t **arg_params; // parameter nodes
      toad_node_t *body;
      struct toad_env_s *closure_env; // captured scope
      union {
        struct toad_class_s *owner_class;
        int64_t promise_ticket;
      };
    } function;
    struct {
      struct toad_coroutine_s *coro; // 协程实例指针
    } coroutine;
    // OOP value data
    struct {
      struct toad_class_s *klass;    // 类对象指针
    } class_val;
    struct {
      struct toad_instance_s *instance; // 实例对象指针
    } instance_val;
    struct {
      struct toad_instance_s *instance; // this 对象
      struct toad_func_s *method;       // 方法函数
    } bound_method_val;
  } data;
} toad_value_t;

#if defined(__SIZEOF_POINTER__) && __SIZEOF_POINTER__ == 8
#ifdef __cplusplus
static_assert(sizeof(toad_value_t) == 48, "toad_value_t ABI v4 must stay 48 bytes on 64-bit");
#else
_Static_assert(sizeof(toad_value_t) == 48, "toad_value_t ABI v4 must stay 48 bytes on 64-bit");
#endif
#endif

static inline size_t toad_func_arg_count(toad_value_t value) {
  return (size_t)value.aux16;
}

static inline int toad_func_access_level(toad_value_t value) {
  return (int)(value.flags & TOAD_FUNC_FLAG_ACCESS_MASK);
}

static inline int toad_func_is_static(toad_value_t value) {
  return (int)((value.flags & TOAD_FUNC_FLAG_STATIC) != 0);
}

static inline void toad_func_set_meta(toad_value_t *value, size_t arg_count,
                                      int access_level, int is_static) {
  value->aux16 = arg_count <= UINT16_MAX ? (uint16_t)arg_count : UINT16_MAX;
  value->flags = (uint8_t)(((unsigned)access_level & TOAD_FUNC_FLAG_ACCESS_MASK) |
                           (is_static ? TOAD_FUNC_FLAG_STATIC : 0u));
}

static inline vstr toad_enum_type_name(toad_value_t value) {
  return vstr_from_buf(value.data.enum_val.type_name ? value.data.enum_val.type_name : "",
                       value.data.enum_val.type_name_len);
}

static inline vstr toad_enum_symbol(toad_value_t value) {
  return vstr_from_buf(value.data.enum_val.symbol ? value.data.enum_val.symbol : "",
                       value.data.enum_val.symbol_len);
}

static inline toad_datetime_t toad_datetime_from_c(datetime_t dt) {
  toad_datetime_t out = {0};
  out.year = (int32_t)dt.year;
  out.millisecond = (int16_t)dt.millisecond;
  out.tz_offset = (int16_t)dt.tz_offset;
  out.month = (int8_t)dt.month;
  out.day = (int8_t)dt.day;
  out.hour = (int8_t)dt.hour;
  out.minute = (int8_t)dt.minute;
  out.second = (int8_t)dt.second;
  out.has_tz = (int8_t)(dt.has_tz != 0);
  out.day_of_week = (int8_t)dt.day_of_week;
  return out;
}

static inline datetime_t toad_datetime_to_c(toad_datetime_t dt) {
  datetime_t out;
  out.year = (int)dt.year;
  out.month = (int)dt.month;
  out.day = (int)dt.day;
  out.hour = (int)dt.hour;
  out.minute = (int)dt.minute;
  out.second = (int)dt.second;
  out.millisecond = (int)dt.millisecond;
  out.tz_offset = (int)dt.tz_offset;
  out.has_tz = (int)dt.has_tz;
  out.day_of_week = (int)dt.day_of_week;
  return out;
}

// Map entry (key-value pair) — defined after toad_value_t
typedef struct toad_map_entry_s {
  char *key;
  toad_value_t value;
} toad_map_entry_t;

typedef toad_value_t (*toad_native_fn)(size_t arg_count, toad_value_t *args,
                                          struct toad_env_s *env, void *user_data);

typedef uint32_t toad_native_flags_t;
enum {
  TOAD_NATIVE_FLAG_NONE = 0u,
  /*
   * Preserve the exact script value tags presented by the evaluator.
   * Canonical reflected native bindings use this when integer/bool identity
   * is part of their ABI contract. Legacy native functions keep the existing
   * INTEGER -> NUMBER compatibility normalization by leaving this flag clear.
   */
  TOAD_NATIVE_PRESERVE_VALUE_TYPES = 1u << 0,
  TOAD_NATIVE_FLAG_MASK = TOAD_NATIVE_PRESERVE_VALUE_TYPES
};

typedef struct toad_func_s {
  char *name;
  int is_script;
  struct toad_class_s *owner_class;
  struct toad_env_s *closure_env;
  int is_static_method;
  int access_level;
  int is_override;
  int is_final;
  union {
    struct {
      toad_native_fn fn;
      void *user_data;
      toad_native_flags_t flags;
    } native;
    struct {
      toad_node_t **arg_params;
      size_t arg_count;
      toad_node_t *body;
    } script;
  } data;
  struct toad_func_s *next;
} toad_func_t;

typedef enum {
  toad_FLOW_NORMAL,
  toad_FLOW_BREAK,
  toad_FLOW_CONTINUE,
  toad_FLOW_RETURN,
  toad_FLOW_THROW,
  toad_FLOW_YIELD      // 协程 yield - 暂停执行并返回
} toad_flow_t;

typedef struct toad_module_s toad_module_t;
struct toad_env_s;
struct toad_func_s;
typedef toad_value_t (*toad_eval_node_fn)(const toad_node_t *node,
                                              struct toad_env_s *env);
typedef int (*toad_exec_script_body_fn)(struct toad_func_s *func,
                                          struct toad_env_s *local_env,
                                          struct toad_env_s *caller_env,
                                          toad_value_t *out);
/* Optional host-installed fast path for statement/expression nodes. The hook
 * sets *handled to nonzero when it produced the node result. */
typedef toad_value_t (*toad_try_fast_expr_fn)(const toad_node_t *node,
                                              struct toad_env_s *env, int *handled);

typedef enum toad_safe_point_kind_e {
  TOAD_SAFE_POINT_STEP = 1,
  TOAD_SAFE_POINT_LOOP = 2,
  TOAD_SAFE_POINT_CALLBACK_BEFORE = 3,
  TOAD_SAFE_POINT_CALLBACK_AFTER = 4,
  TOAD_SAFE_POINT_FUNCTION_ENTER = 5,
  TOAD_SAFE_POINT_FUNCTION_LEAVE = 6,
  TOAD_SAFE_POINT_RETAINED_BYTES = 7,
} toad_safe_point_kind_t;

typedef int (*toad_safe_point_fn)(void *user_data, toad_safe_point_kind_t kind,
                                    size_t cost);

typedef struct toad_env_s {
  void *vars; // Hash table for variables (opaque pointer to HTAB(toad_var_entry_t)*)
  toad_func_t *funcs;
  toad_flow_t flow;
  toad_value_t return_value;
  struct toad_env_s *parent;

  // Per-env static modules (mounted via toad_env_add_module)
  const toad_module_t **modules;
  size_t module_count;
  struct toad_class_s *current_class;
  int current_method_is_static;
  int current_method_is_constructor;

  // Sorted cache of all module entries (built on first call, O(log n) lookup)
  void *mod_cache; // toad_func_entry_t* sorted array (opaque)
  size_t mod_cache_count;

  // User data pointer for custom context (e.g., universe_t, strategy state)
  void *user_data;
  void *regex_ctx;
  toad_eval_node_fn eval_node;
  toad_exec_script_body_fn exec_script_body;
  toad_try_fast_expr_fn try_fast_expr;
  void *try_fast_expr_user_data;

  // Safety Limits
  uint32_t max_recursion;
  uint32_t curr_recursion;
  uint32_t max_loop_iterations;
  uint32_t curr_loop_iterations;
  uint32_t max_nodes; // Max nodes to evaluate per expression
  uint32_t curr_nodes;
  int aborted;                       // Set to 1 if any safety limit is exceeded
  int last_line;                     // Line of last evaluated node
  int last_column;                   // Column of last evaluated node
  size_t max_external_value_bytes;   // Maximum one-shot external/network value
  mem_pool_t arena;                // For persistent data like script function bodies
  toad_value_t error_value;        // Value thrown by throw statement
  struct toad_env_s *next_closure; // linked list of captured snapshot scopes
  struct toad_env_s *closure_root; // root scope owning the closure chain (snapshot scopes only)
  int ref_count;                     // snapshot scopes only: 1 = owned by the root closure chain
  int is_class_closure;              // snapshot created for a class definition
  uintptr_t closure_owner_tid;       // thread that created this snapshot (for thread-local sweeping)

  // Error reporting (Phase 2)
  char error_msg[256]; // Last error message
  int error_line;      // Line where error occurred
  int error_column;    // Column where error occurred
  /* Appended to preserve the offsets of the established environment ABI. */
  toad_safe_point_fn safe_point;
  void *safe_point_user_data;
  /* Monotonic structural version bumped on function/class/module mutation so
   * compiled caches can detect invalidated environment bindings. */
  uint64_t structure_epoch;
} toad_env_t;

// Simple context for parser
typedef struct {
  toad_node_t *root;
  int error;
  int fatal_error;
  char error_msg[256];
  mem_pool_t *arena;
} toad_parse_ctx_t;

// Token structure passed from Lexer to Parser
typedef struct {
  int type; // Stable SDK token ID from the recursive-descent lexer
  const char *start;
  size_t length;
  double num_value;  // For floating-point numbers
  int64_t int_value; // Exact 64-bit integer value for INTEGER tokens
  int line;
  int column;
} toad_token_t;

/* =========================================================================
 * Coroutine Support
 * ========================================================================= */

typedef enum {
  TOAD_CORO_CREATED,   // 已创建，未启动
  TOAD_CORO_RUNNING,   // 正在运行
  TOAD_CORO_SUSPENDED, // 已挂起（yield）
  TOAD_CORO_DONE       // 已完成
} toad_coro_state_t;

/**
 * @brief 协程栈帧（用于保存/恢复执行状态）
 */
typedef struct toad_coro_frame_s {
  toad_node_t *node;           // 当前执行节点
  size_t block_index;            // 块内语句索引
  size_t loop_iteration;         // 循环迭代计数
  struct toad_coro_frame_s *next; // 链表下一个
} toad_coro_frame_t;

/**
 * @brief 协程实例
 */
typedef struct toad_coroutine_s {
  // 协程状态
  toad_coro_state_t state;

  // 执行上下文
  toad_env_t *env;              // 协程的环境（变量作用域）
  toad_node_t *body;            // 函数体
  toad_coro_frame_t *frames;    // 调用栈帧链表

  // 值传递
  toad_value_t yielded_value;   // yield 的值
  toad_value_t sent_value;      // send() 传入的值
  int has_sent_value;             // 是否有 send 值

  // 内存管理
  mem_pool_t arena;               // 协程私有内存池

  // 引用计数（用于自动释放）
  int ref_count;
} toad_coroutine_t;

#ifdef __cplusplus
}
#endif

#endif // TOAD_TYPES_H
