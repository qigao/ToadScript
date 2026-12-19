#include "internal.h"
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <toad/detail/grammar_gen.h>

/* Inference lives only for a validation pass. Explicit contracts (including
 * expanded aliases) are stored in the syntax arena and copied with functions.
 * Unknown host expressions stay dynamic until their value crosses a contract. */
enum { TC_MAX_DEPTH = 96, TC_MAX_TYPES = 65536 };
static const unsigned TC_FIELD_ACCESS = (unsigned)TOAD_READONLY_FIELD | TOAD_WRITEONLY_FIELD;

typedef struct tc_relation_s {
  const toad_type_t *want, *got;
  const struct tc_relation_s *outer;
} tc_relation_t;

static int tc_revisits(const tc_relation_t *path, const toad_type_t *a, const toad_type_t *b) {
  for (; path; path = path->outer)
    if (path->want == a && path->got == b) return 1;
  return 0;
}

typedef struct {
  toad_type_t *arguments;
  toad_type_t *shape;
  unsigned structural_depth;
  int ready;
} tc_activation_t;

typedef struct tc_symbol_s {
  const char *name;
  toad_type_t *type;
  toad_node_t *definition;
  struct tc_generic_s *receiver;
  struct tc_symbol_s **pending_scope;
  struct tc_symbol_s *declaration_scope;
  int is_type;
  tc_activation_t *activation;
  /* Only flow refinements point back to a declaration. Reads use type,
   * writes must remain valid for the original binding. */
  struct tc_symbol_s *binding;
  int written;
  struct tc_symbol_s *next;
} tc_symbol_t;

typedef struct {
  mem_pool_t *pool;
  mem_pool_t *syntax;
  toad_env_t *env;
  tc_symbol_t *symbols;
  toad_type_t *returns;
  const toad_type_t *constant_result;
  toad_node_t *owner;
  int async_body;
  int getter_body;
  toad_type_t *generator;
  char *error;
  size_t error_size;
  unsigned resolving;
  unsigned checking_alias;
  int has_erased_bindings;
  unsigned structural_depth;
  const toad_type_path_t *specializing;
  const tc_relation_t *inferring;
  unsigned conditional_arm;
  /* Non-null only while resolving the test of a conditional type. */
  toad_type_t **infer_names;
  size_t expanded;
  size_t persisted;
  int failed;
} tc_t;

static toad_type_t number = {.name = "number"};
static toad_type_t integer = {.name = "int64"};
static toad_type_t boolean = {.name = "boolean"};
static toad_type_t string_type = {.name = "string"};
static toad_type_t null_type = {.name = "null"};
static toad_type_t any = {.name = "any"};
static toad_type_t void_type = {.name = "void"};
static toad_type_t never_type = {.name = "never"};
static toad_type_t unknown_type = {.name = "unknown"};

static int named(const toad_type_t *type, const char *name) {
  return type && type->name && strcmp(type->name, name) == 0;
}

/* A void callback may discard the result. An assertion returns void
 * too, but only an implementation that checks its claim can supply it. */
static int tc_ignores_result(const toad_type_t *type) {
  return named(type, "void") && !toad_is_assertion(type);
}

static toad_type_t *tc_signature_parameters(const toad_type_t *type) {
  return type && type->kind == TOAD_TYPE_CALLABLE && (type->qualifiers & TOAD_GENERIC_CALLABLE) &&
         type->result ? type->result->next : NULL;
}

static int numeric(const toad_type_t *type) {
  if (type && type->kind == TOAD_TYPE_UNION) {
    for (const toad_type_t *p = type->children; p; p = p->next)
      if (!numeric(p)) return 0;
    return type->children != NULL;
  }
  return named(type, "number") || named(type, "float") || named(type, "int64") ||
         named(type, "int") || named(type, "integer");
}

static const char *describe_type(const toad_type_t *type) {
  return type && type->name ? type->name : "dynamic";
}

/* Diagnostic text has a fixed budget. Never format runtime values or walk
 * an arbitrarily large type just to print a truncated message. */
enum { TYPE_PREVIEW_BYTES = 72, TYPE_PREVIEW_DEPTH = 6 };
typedef struct {
  char text[TYPE_PREVIEW_BYTES];
  size_t size;
} type_preview_t;

static void preview_add(type_preview_t *out, const char *text) {
  size_t capacity = sizeof(out->text) - 1;
  if (!text || out->size >= capacity) return;
  size_t n = strlen(text);
  if (n > capacity - out->size) {
    n = capacity - out->size;
    memcpy(out->text + out->size, text, n);
    memcpy(out->text + capacity - 3, "...", 3);
    out->size = capacity;
  } else {
    memcpy(out->text + out->size, text, n);
    out->size += n;
  }
  out->text[out->size] = '\0';
}

static void preview_literal(type_preview_t *out, const toad_type_t *type) {
  if (named(type, "boolean")) {
    preview_add(out, type->literal.integer ? "true" : "false");
  } else if (named(type, "string")) {
    vstr value = type->literal.text;
    preview_add(out, "\"");
    for (size_t i = 0; i < value.len && out->size < sizeof(out->text) - 1; ++i) {
      unsigned char ch = (unsigned char)value.data[i];
      if (ch == '"' || ch == '\\') preview_add(out, "\\");
      if (ch < 32 || ch == 127) {
        char escaped[5];
        snprintf(escaped, sizeof(escaped), "\\x%02x", (unsigned)ch);
        preview_add(out, escaped);
      } else {
        char one[] = {(char)ch, 0};
        preview_add(out, one);
      }
    }
    preview_add(out, "\"");
  } else {
    char text[32];
    if (named(type, "number")) snprintf(text, sizeof(text), "%.17g", type->literal.number);
    else snprintf(text, sizeof(text), "%lld", (long long)type->literal.integer);
    preview_add(out, text);
  }
}

static void preview_type(type_preview_t *out, const toad_type_t *type, unsigned depth) {
  if (!type || depth >= TYPE_PREVIEW_DEPTH) {
    preview_add(out, type ? "..." : "dynamic");
    return;
  }
  if (type->qualifiers & TOAD_READONLY_ITEMS) preview_add(out, "readonly ");
  if (toad_is_guard(type)) {
    if (toad_is_assertion(type)) preview_add(out, "asserts ");
    preview_add(out, type->result->key);
    if (!type->children) return;
    preview_add(out, " is ");
    preview_type(out, type->children, depth + 1);
    return;
  }
  if (tc_signature_parameters(type)) {
    preview_add(out, "<");
    for (const toad_type_t *p = tc_signature_parameters(type); p && out->size < sizeof(out->text)-1; p = p->next) {
      preview_add(out, p->name);
      if (p->children) {
        preview_add(out, " extends ");
        preview_type(out, p->children, depth + 1);
      }
      if (p->next) preview_add(out, ", ");
    }
    preview_add(out, ">");
  }
  if (named(type, "@conditional")) {
    const char *joins[] = {"", " extends ", " ? ", " : "};
    const toad_type_t *part = type->children;
    for (size_t i = 0; i < 4 && part; ++i, part = part->next) {
      preview_add(out, joins[i]);
      preview_type(out, part, depth + 1);
    }
    return;
  }
  if (named(type, "@mapped") && type->children && type->children->children) {
    const toad_type_t *param = type->children;
    preview_add(out, "{[");
    preview_add(out, param->name);
    preview_add(out, " in ");
    preview_type(out, param->children, depth + 1);
    if (param->children->next) {
      preview_add(out, " as ");
      preview_type(out, param->children->next, depth + 1);
    }
    preview_add(out, "]: ");
    preview_type(out, param->result, depth + 1);
    preview_add(out, "}");
    return;
  }
  if (named(type, "@infer") && type->children) {
    preview_add(out, "infer ");
    preview_add(out, type->children->name);
    if (type->result) {
      preview_add(out, " extends ");
      preview_type(out, type->result, depth + 1);
    }
    return;
  }
  if (named(type, "@intersection") && type->result) {
    preview_type(out, type->children, depth + 1);
    preview_add(out, " & ");
    preview_type(out, type->result, depth + 1);
    return;
  }
  if (named(type, "@index") || named(type, "@keyof")) {
    if (named(type, "@keyof")) preview_add(out, "keyof ");
    preview_type(out, type->children, depth + 1);
    if (type->result) {
      preview_add(out, "[");
      preview_type(out, type->result, depth + 1);
      preview_add(out, "]");
    }
    return;
  }
  if (named(type, "@template")) {
    preview_add(out, "`");
    int hole = 0;
    for (const toad_type_t *p = type->children; p && out->size < sizeof(out->text) - 1; p = p->next) {
      if (hole) {
        preview_add(out, "${");
        preview_type(out, p, depth + 1);
        preview_add(out, "}");
      } else {
        for (size_t i = 0; i < p->literal.text.len && out->size < sizeof(out->text) - 1; ++i) {
          unsigned char c = (unsigned char)p->literal.text.data[i];
          char one[] = {(char)(c < 32 ? '?' : c), 0};
          preview_add(out, one);
        }
      }
      hole = !hole;
    }
    preview_add(out, "`");
    return;
  }
  if (type->kind == TOAD_TYPE_ARRAY) {
    int group = type->children && (type->children->kind == TOAD_TYPE_UNION ||
                                   type->children->kind == TOAD_TYPE_CALLABLE);
    if (group) preview_add(out, "(");
    preview_type(out, type->children, depth + 1);
    preview_add(out, group ? ")[]" : "[]");
    return;
  }
  const char *open = "", *close = "", *separator = ", ";
  switch (type->kind) {
  case TOAD_TYPE_UNION: separator = " | "; break;
  case TOAD_TYPE_RECORD: open = "{"; close = "}"; break;
  case TOAD_TYPE_TUPLE: open = "["; close = "]"; break;
  case TOAD_TYPE_CALLABLE: open = "("; close = ") => "; break;
  case TOAD_TYPE_LITERAL:
    preview_literal(out, type);
    return;
  default:
    if (type->kind == TOAD_TYPE_PARAMETER && (type->qualifiers & TOAD_CLASS_PARAMETER))
      preview_add(out, "class ");
    preview_add(out, describe_type(type));
    if (!type->children || type->kind == TOAD_TYPE_PARAMETER) return;
    open = "<"; close = ">";
    break;
  }
  if (type->kind == TOAD_TYPE_RECORD && type->result) {
    preview_add(out, "Record<string, ");
    preview_type(out, type->result, depth + 1);
    preview_add(out, ">");
    return;
  }
  preview_add(out, open);
  for (const toad_type_t *p = type->children; p && out->size < sizeof(out->text) - 1; p = p->next) {
    if (p != type->children) preview_add(out, separator);
    if ((type->kind == TOAD_TYPE_RECORD || type->kind == TOAD_TYPE_CALLABLE) && p->key) {
      if (p->qualifiers & TOAD_READONLY_FIELD) preview_add(out, "readonly ");
      if (p->optional == 2) preview_add(out, "...");
      preview_add(out, p->key);
      preview_add(out, p->optional == 1 ? "?: " : ": ");
    }
    preview_type(out, p, depth + 1);
    if (type->kind == TOAD_TYPE_TUPLE && p->optional) preview_add(out, "?");
  }
  if (type->kind == TOAD_TYPE_TUPLE && type->result) {
    preview_add(out, type->children ? ", ..." : "...");
    preview_type(out, type->result, depth + 1);
  }
  if ((type->qualifiers & TOAD_DEFERRED_TYPE) && type->result) {
    preview_add(out, ", ");
    preview_type(out, type->result, depth + 1);
  }
  preview_add(out, close);
  if (type->kind == TOAD_TYPE_CALLABLE) preview_type(out, type->result, depth + 1);
}

static void tc_error(tc_t *ctx, const toad_node_t *node, const char *fmt, ...) {
  if (ctx->failed) return;
  ctx->failed = 1;
  if (!ctx->error || !ctx->error_size) return;
  va_list args;
  char detail[192];
  va_start(args, fmt);
  vsnprintf(detail, sizeof(detail), fmt, args);
  va_end(args);
  snprintf(ctx->error, ctx->error_size, "Type error at line %d, col %d: %s", node ? node->line : 0,
           node ? node->column : 0, detail);
}

static toad_type_t *tc_new(tc_t *ctx, toad_type_kind_t kind, const char *name) {
  toad_type_t *out = MEM_ALLOC(ctx->pool, toad_type_t);
  if (!out) {
    tc_error(ctx, NULL, "Out of memory");
    return NULL;
  }
  *out = (toad_type_t){.kind = kind, .name = name};
  return out;
}

static toad_type_t *tc_item(tc_t *ctx, const toad_type_t *src, const char *key) {
  if (!src) src = &any;
  toad_type_t *item = tc_new(ctx, src->kind, src->name);
  if (!item) return NULL;
  *item = *src;
  /* A default belongs to the parameter declaration, never to a reference
   * retained in an argument, field or return contract. */
  if (item->kind == TOAD_TYPE_PARAMETER) item->result = NULL;
  item->key = key;
  item->next = NULL;
  return item;
}

/* Expose a recursive shape at the point of use. Keep field flags on
 * this projection and leave the canonical target immutable. */
static toad_type_t *tc_shape(tc_t *ctx, toad_type_t *type) {
  if (!toad_type_reference(type)) return type;
  toad_type_t *shape = tc_item(ctx, type->result, type->key);
  if (shape) {
    shape->optional = type->optional;
    shape->qualifiers |= type->qualifiers & ~TOAD_RECURSIVE_REFERENCE;
  }
  return shape;
}

static tc_symbol_t *tc_find(tc_t *ctx, const char *name, int is_type) {
  if (!name) return NULL;
  for (tc_symbol_t *sym = ctx->symbols; sym; sym = sym->next)
    if (sym->is_type == is_type && strcmp(sym->name, name) == 0) return sym;
  return NULL;
}

static tc_symbol_t *tc_bind(tc_t *ctx, const char *name, toad_type_t *type, toad_node_t *definition,
                            int is_type) {
  if (!name) return NULL;
  tc_symbol_t *sym = MEM_ALLOC(ctx->pool, tc_symbol_t);
  if (!sym) {
    tc_error(ctx, definition, "Out of memory");
    return NULL;
  }
  *sym = (tc_symbol_t){.name = name,
                       .type = type,
                       .definition = definition,
                       .is_type = is_type,
                       .next = ctx->symbols};
  return ctx->symbols = sym;
}

static int tc_erased_binding(tc_t *ctx, const toad_node_t *site, const tc_symbol_t *symbol) {
  if (!symbol || !toad_erased_binding(symbol->definition)) return 0;
  if (toad_ambient_constant(symbol->definition)) {
    if (site->type == TOAD_NODE_FUNCTION_CALL) {
      if (symbol->type && symbol->type->kind == TOAD_TYPE_CALLABLE) return 0;
      tc_error(ctx, site, "Declared constant '%s' is not callable", symbol->name);
    } else tc_error(ctx, site, "Cannot reassign declared constant '%s'", symbol->name);
  } else if (toad_ambient_declaration(symbol->definition)) {
    if (site->type == TOAD_NODE_FUNCTION_CALL) return 0;
    tc_error(ctx, site, "Declared function '%s' requires a direct call", symbol->name);
  } else {
    tc_error(ctx, site, "Const enum '%s' requires a literal member read", symbol->name);
  }
  return 1;
}

/* The runtime reserves a lexical name before its initializer and a var
 * before entering the function. Never resolve an outer declaration through either
 * binding, even in a closure defined above the declaration. */
static int tc_shadow_erased(void *context, const char *name) {
  tc_t *ctx = context;
  tc_symbol_t *outer = tc_find(ctx, name, 0);
  if (outer && toad_erased_binding(outer->definition)) tc_bind(ctx, name, NULL, NULL, 0);
  return !ctx->failed;
}

static int same_literal(const toad_type_t *a, const toad_type_t *b) {
  if (!a || !b || a->kind != TOAD_TYPE_LITERAL || b->kind != TOAD_TYPE_LITERAL) return 0;
  if (!named(a, b->name)) return 0;
  if (named(a, "string")) return vstr_eq(a->literal.text, b->literal.text);
  if (named(a, "number")) return a->literal.number == b->literal.number;
  return a->literal.integer == b->literal.integer;
}

static toad_type_t *tc_field(const toad_type_t *type, const char *name);

static toad_type_t *tc_literal(tc_t *ctx, const toad_node_t *node) {
  if (!node) return NULL;
  toad_type_t *type;
  switch (node->type) {
  case TOAD_NODE_MEMBER_ACCESS: {
    const toad_node_t *owner = node->data.member_access.object;
    if (!owner || owner->type != TOAD_NODE_VARIABLE) return NULL;
    tc_symbol_t *symbol = tc_find(ctx, owner->data.variable.name, 0);
    if (!symbol || !symbol->type || symbol->type->kind != TOAD_TYPE_RECORD) return NULL;
    toad_type_t *field = tc_field(symbol->type, node->data.member_access.member);
    return field && field->kind == TOAD_TYPE_LITERAL && !field->optional ? field : NULL;
  }
  case TOAD_NODE_VARIABLE: {
    const char *name = node->data.variable.name;
    if (!name || (strcmp(name, "true") && strcmp(name, "false"))) return NULL;
    type = tc_new(ctx, TOAD_TYPE_LITERAL, "boolean");
    if (type) type->literal.integer = !strcmp(name, "true");
    return type;
  }
  case TOAD_NODE_NUMBER:
    if (node->inferred_type == TOAD_VAL_BOOL) {
      type = tc_new(ctx, TOAD_TYPE_LITERAL, "boolean");
      if (type) type->literal.integer = node->data.number != 0;
    } else {
      type = tc_new(ctx, TOAD_TYPE_LITERAL, "number");
      if (type) type->literal.number = node->data.number;
    }
    return type;
  case TOAD_NODE_INTEGER:
    type = tc_new(ctx, TOAD_TYPE_LITERAL, "int64");
    if (type) type->literal.integer = node->data.integer;
    return type;
  case TOAD_NODE_STRING:
    type = tc_new(ctx, TOAD_TYPE_LITERAL, "string");
    if (type) type->literal.text = node->data.string.value;
    return type;
  case TOAD_NODE_NULL:
    return &null_type;
  default:
    return NULL;
  }
}

static toad_type_t *widen_scalar(toad_type_t *type) {
  if (numeric(type)) return &number;
  if (!type || type->kind != TOAD_TYPE_LITERAL) return type;
  return named(type, "string") ? &string_type : &boolean;
}

static toad_type_t *tc_field(const toad_type_t *type, const char *name) {
  type = toad_type_shape(type);
  if (!type || !name) return NULL;
  toad_type_t *field = NULL;
  for (toad_type_t *p = type->children; p; p = p->next)
    if (p->key && strcmp(p->key, name) == 0) field = p;
  return field;
}

static const toad_type_t *type_argument(const toad_type_t *param, const toad_type_t *args) {
  if (param && param->kind == TOAD_TYPE_PARAMETER) {
    for (; args; args = args->next)
      if (args->key && !((args->qualifiers ^ param->qualifiers) & TOAD_CLASS_PARAMETER) &&
          !strcmp(args->key, param->name)) return args;
  }
  return NULL;
}

static int tc_generator_type(const toad_type_t *type) {
  return named(type, "Generator") || named(type, "AsyncGenerator");
}

/* Case conversion follows the same one-code-point mapping as the string
 * module. Intrinsics on an open string are predicates, so a retained
 * annotation can still validate a dynamic result without allocating. */
typedef enum { TC_NO_CASE, TC_UPPER, TC_LOWER, TC_CAPITALIZE, TC_UNCAPITALIZE } tc_case_t;

static tc_case_t tc_case_kind(const toad_type_t *type) {
  if (!type || type->kind != TOAD_TYPE_NAME || !type->name) return TC_NO_CASE;
  if (*type->name == 'U') {
    if (named(type, "Uppercase")) return TC_UPPER;
    if (named(type, "Uncapitalize")) return TC_UNCAPITALIZE;
  }
  if (*type->name == 'L' && named(type, "Lowercase")) return TC_LOWER;
  if (*type->name == 'C' && named(type, "Capitalize")) return TC_CAPITALIZE;
  return TC_NO_CASE;
}

static int tc_upper(tc_case_t op) {
  return op == TC_UPPER || op == TC_CAPITALIZE;
}

static int tc_first_only(tc_case_t op) {
  return op == TC_CAPITALIZE || op == TC_UNCAPITALIZE;
}

static int tc_matches_case(tc_case_t op, vstr text) {
  while (text.len) {
    uint32_t cp;
    if (!vstr_utf8_next(&text, &cp) || cp != toad_utf8_case_cp(cp, tc_upper(op))) return 0;
    if (tc_first_only(op)) break;
  }
  return 1;
}

/* Parse a bounded slice, which can end in the middle of a larger string.
 * Numeric placeholders accept decimal text, including signed exponents.
 * Integer placeholders additionally enforce the native int64 range. */
static int tc_decimal(vstr text, int integer_only) {
  size_t i = 0, digits = 0;
  int negative = text.len && text.data[0] == '-';
  if (negative || (text.len && text.data[0] == '+')) ++i;
  uint64_t limit = (uint64_t)INT64_MAX + (uint64_t)negative, number = 0;
  for (; i < text.len && text.data[i] >= '0' && text.data[i] <= '9'; ++i) {
    if (integer_only) {
      unsigned digit = (unsigned)(text.data[i] - '0');
      if (number > (limit - digit) / 10) return 0;
      number = 10 * number + digit;
    }
    ++digits;
  }
  if (integer_only) return digits && i == text.len;
  if (i < text.len && text.data[i] == '.') {
    ++i;
    for (; i < text.len && text.data[i] >= '0' && text.data[i] <= '9'; ++i) ++digits;
  }
  if (!digits) return 0;
  if (i < text.len && (text.data[i] == 'e' || text.data[i] == 'E')) {
    ++i;
    if (i < text.len && (text.data[i] == '-' || text.data[i] == '+')) ++i;
    if (i == text.len) return 0;
    while (i < text.len && text.data[i] >= '0' && text.data[i] <= '9') ++i;
  }
  return i == text.len;
}

static int tc_match_pattern(tc_t *ctx, const toad_node_t *site, const toad_type_t *test,
                            const toad_type_t *value, toad_type_t **captures, unsigned depth);
static toad_type_t *tc_text(tc_t *ctx, const toad_node_t *site, vstr a, vstr b, vstr c);

/* A constrained capture is parsed only after its complete text has been
 * checked. Preserve the exact integer tag, including INT64_MIN. */
static int tc_parse_capture(toad_type_t *capture, const toad_type_t *constraint) {
  if (!constraint || constraint->kind != TOAD_TYPE_NAME) return 1;
  vstr part = capture->literal.text;
  if (named(constraint, "boolean")) {
    int truth = vstr_eq(part, vstr_from_cstr("true"));
    if (!truth && !vstr_eq(part, vstr_from_cstr("false"))) return 0;
    capture->name = "boolean";
    capture->literal.integer = truth;
  } else if (numeric(constraint)) {
    if (!tc_decimal(part, named(constraint, "int64"))) return 0;
    char *end;
    errno = 0;
    if (!named(constraint, "float") &&
        !memchr(part.data, '.', part.len) && !memchr(part.data, 'e', part.len) &&
        !memchr(part.data, 'E', part.len)) {
      long long number = strtoll(part.data, &end, 10);
      if (errno == ERANGE || end != part.data + part.len) return 0;
      capture->name = "int64";
      capture->literal.integer = (int64_t)number;
    } else {
      double number = strtod(part.data, &end);
      if (errno == ERANGE || end != part.data + part.len || !isfinite(number)) return 0;
      capture->name = "number";
      capture->literal.number = number;
    }
  }
  return 1;
}

/* Concrete contracts and conditional inference share the same left-to-right
 * split. A final literal is anchored, an interior literal ends the first
 * capture, and adjacent holes take one UTF-8 code point on the left. */
static int tc_match_text(const toad_type_t *type, vstr text, tc_t *ctx,
                         const toad_node_t *site, toad_type_t **captures, unsigned depth) {
  const toad_type_t *first = type->children;
  if (!text.data && !text.len) text.data = "";
  if (!first || !vstr_starts_with(text, first->literal.text)) return 0;
  size_t offset = first->literal.text.len;
  for (const toad_type_t *hole = first->next; hole; hole = hole->next->next) {
    if (!hole->next) return 0;
    vstr rest = vstr_from_buf(text.data + offset, text.len - offset);
    vstr delimiter = hole->next->literal.text;
    size_t n;
    if (!hole->next->next) {
      if (!vstr_ends_with(rest, delimiter)) return 0;
      n = rest.len - delimiter.len;
    } else if (delimiter.len) {
      n = vstr_find(rest, delimiter);
      if (n == VSTR_NPOS) return 0;
    } else {
      uint32_t cp;
      vstr after = rest;
      if (!after.len || !vstr_utf8_next(&after, &cp)) return 0;
      n = rest.len - after.len;
    }
    vstr part = vstr_from_buf(rest.data, n);
    if (hole->kind == TOAD_TYPE_PARAMETER) {
      if (!ctx || !captures) return 0;
      toad_type_t *capture = tc_text(ctx, site, part, (vstr){0}, (vstr){0});
      if (!capture || !tc_parse_capture(capture, hole->children)) return 0;
      capture->key = hole->name;
      capture->qualifiers = hole->qualifiers & TOAD_CLASS_PARAMETER;
      capture->next = *captures;
      *captures = capture;
    } else if (named(hole, "@infer")) {
      if (!ctx || !captures) return 0;
      toad_type_t *capture = tc_text(ctx, site, part, (vstr){0}, (vstr){0});
      if (!capture || !tc_parse_capture(capture, hole->result) ||
          !tc_match_pattern(ctx, site, hole, capture, captures, depth + 1)) return 0;
    } else if (tc_case_kind(hole)) {
      if (!tc_matches_case(tc_case_kind(hole), part)) return 0;
    } else if (numeric(hole)) {
      if (!tc_decimal(part, named(hole, "int64"))) return 0;
    } else if (!named(hole, "string")) return 0;
    offset += n + delimiter.len;
  }
  return offset == text.len;
}

static int tc_dependent(const toad_type_t *type);
static int tc_compare_generics(const toad_type_t *want, const toad_type_t *got,
                                const toad_type_t *required, const toad_type_t *received);
static int tc_compare_projections(const toad_type_t *want, const toad_type_t *got,
                                  const toad_type_t *required, const toad_type_t *received);

static int assignable_visit(const tc_relation_t *path, const toad_type_t *want,
                            const toad_type_t *got, const toad_type_t *required,
                            const toad_type_t *received);

static int assignable_in(const toad_type_t *want, const toad_type_t *got,
                         const toad_type_t *required, const toad_type_t *received) {
  return assignable_visit(NULL, want, got, required, received);
}

static int assignable(const toad_type_t *want, const toad_type_t *got) {
  return assignable_in(want, got, NULL, NULL);
}

/* Mutable class instances are invariant in their type parameters. */
static int matching_arguments(const tc_relation_t *path,
                              const toad_type_t *left, const toad_type_t *right,
                              const toad_type_t *required, const toad_type_t *received) {
  for (; left && right; left = left->next, right = right->next)
    if (!assignable_visit(path, left, right, required, received) ||
        !assignable_visit(path, right, left, received, required)) return 0;
  return !left && !right;
}

/* A deferred operator is compared before either method has actual type
 * arguments. Account for both operands and the lexical scope of mapped
 * keys and inferred names. A renamed binder denotes the same position. */
typedef struct tc_binder_pair_s {
  const toad_type_t *left, *right;
  const struct tc_binder_pair_s *outer;
} tc_binder_pair_t;

static int tc_same_parameter(const tc_binder_pair_t *scope,
                             const toad_type_t *a, const toad_type_t *b) {
  if ((a->qualifiers ^ b->qualifiers) & TOAD_CLASS_PARAMETER) return 0;
  if (!(a->qualifiers & TOAD_CLASS_PARAMETER)) {
    for (; scope; scope = scope->outer) {
      const toad_type_t *left = scope->left, *right = scope->right;
      for (; left && right; left = left->next, right = right->next) {
        int x = named(a, left->name), y = named(b, right->name);
        if (x || y) return x && y;
      }
    }
  }
  return named(a, b->name);
}

static int tc_same_operand(const toad_type_t *a, const toad_type_t *b,
                           const tc_binder_pair_t *scope, unsigned depth, size_t *remaining) {
  if (!a || !b) return a == b;
  if (a->kind != b->kind || depth > TC_MAX_DEPTH || !*remaining) return 0;
  if (toad_type_reference(a) != toad_type_reference(b)) return 0;
  --*remaining;
  if (a->kind == TOAD_TYPE_PARAMETER) return tc_same_parameter(scope, a, b);
  if (a->kind == TOAD_TYPE_LITERAL) return same_literal(a, b);
  if (a->kind == TOAD_TYPE_NAME && !named(a, b->name)) return 0;
  if ((a->qualifiers ^ b->qualifiers) &
      ((unsigned)TOAD_READONLY_ITEMS | TOAD_DISTRIBUTIVE_TYPE | TOAD_DEFERRED_TYPE)) return 0;
  const toad_type_t *x = a->children, *y = b->children;
  if (named(a, "@mapped")) {
    tc_binder_pair_t key = {x, y, scope};
    return x->optional == y->optional && x->qualifiers == y->qualifiers &&
           tc_same_operand(x->children, y->children, scope, depth+1, remaining) &&
           tc_same_operand(x->children->next, y->children->next, &key, depth+1, remaining) &&
           tc_same_operand(x->result, y->result, &key, depth+1, remaining);
  }
  if (named(a, "@conditional")) {
    tc_binder_pair_t names = {a->result, b->result, scope};
    return tc_same_operand(x, y, scope, depth+1, remaining) &&
           tc_same_operand(x->next, y->next, &names, depth+1, remaining) &&
           tc_same_operand(x->next->next, y->next->next, &names, depth+1, remaining) &&
           tc_same_operand(x->next->next->next, y->next->next->next, scope, depth+1, remaining);
  }
  if (named(a, "@infer"))
    return x && y && tc_same_parameter(scope, x, y) &&
           tc_same_operand(a->result, b->result, scope, depth+1, remaining);
  for (; x && y; x = x->next, y = y->next) {
    if (a->kind == TOAD_TYPE_RECORD && (!x->key || !y->key || strcmp(x->key, y->key) ||
        ((x->qualifiers ^ y->qualifiers) & TC_FIELD_ACCESS))) return 0;
    if (x->optional != y->optional || !tc_same_operand(x, y, scope, depth+1, remaining)) return 0;
  }
  return !x && !y && (toad_type_reference(a) ||
                      tc_same_operand(a->result, b->result, scope, depth+1, remaining));
}

/* Structural checks compare two independently bound signatures. Keep their
 * arguments separate when reversing the direction for callable inputs. */
static int assignable_visit(const tc_relation_t *path, const toad_type_t *want,
                            const toad_type_t *got, const toad_type_t *required,
                            const toad_type_t *received) {
  const toad_type_t *bound;
  if (required && (bound = type_argument(want, required))) {
    want = bound;
    required = NULL;
  }
  if (received && (bound = type_argument(got, received))) {
    got = bound;
    received = NULL;
  }
  if (!want || !got || named(want, "any") || named(got, "any") || named(want, "unknown") ||
      named(got, "never"))
    return 1;
  if (toad_type_reference(want) || toad_type_reference(got)) {
    /* Compare each pair of enclosing shapes once along this path.
     * Sibling fields still need to pass, even after a back edge. */
    want = toad_type_shape(want);
    got = toad_type_shape(got);
    if (tc_revisits(path, want, got)) return 1;
    tc_relation_t frame = {want, got, path};
    return assignable_visit(&frame, want, got, required, received);
  }
  if ((required && tc_dependent(want)) || (received && tc_dependent(got)))
    return tc_compare_projections(want, got, required, received);
  if (got->kind == TOAD_TYPE_UNION) {
    for (const toad_type_t *p = got->children; p; p = p->next)
      if (!assignable_visit(path, want, p, required, received)) return 0;
    return 1;
  }
  if (want->kind == TOAD_TYPE_UNION) {
    for (const toad_type_t *p = want->children; p; p = p->next)
      if (assignable_visit(path, p, got, required, received)) return 1;
    return 0;
  }
  if ((want->qualifiers & TOAD_DEFERRED_TYPE) && (got->qualifiers & TOAD_DEFERRED_TYPE)) {
    size_t remaining = TC_MAX_TYPES;
    return tc_same_operand(want, got, NULL, 1, &remaining);
  }
  if (toad_is_guard(want))
    return toad_is_guard(got) && toad_is_assertion(want) == toad_is_assertion(got) &&
           !!want->children == !!got->children &&
           want->result->literal.integer == got->result->literal.integer &&
           assignable_visit(path, want->children, got->children, required, received) &&
           assignable_visit(path, got->children, want->children, received, required);
  if (want->kind == TOAD_TYPE_LITERAL) return same_literal(want, got);
  if (want->kind == TOAD_TYPE_NAME) {
    if (named(want, "string") && (named(got, "@template") || tc_case_kind(got))) return 1;
    if (got->kind == TOAD_TYPE_LITERAL && named(got, "string")) {
      if (named(want, "@template"))
        return tc_match_text(want, got->literal.text, NULL, NULL, NULL, 0);
      tc_case_t op = tc_case_kind(want);
      if (op) return tc_matches_case(op, got->literal.text);
    }
  }
  if (want->kind == TOAD_TYPE_PARAMETER && got->kind == TOAD_TYPE_PARAMETER &&
      named(got, want->name) && !((want->qualifiers ^ got->qualifiers) & TOAD_CLASS_PARAMETER))
    return 1;
  /* U extends T can flow to T. The reverse direction requires the
   * exact binding, even when two parameters have identical bounds. */
  if (got->kind == TOAD_TYPE_PARAMETER)
    return got->children && assignable_visit(path, want, got->children, required, received);
  if (want->kind == TOAD_TYPE_PARAMETER) return 0;
  if (want->kind == TOAD_TYPE_ARRAY) {
    if (got->kind == TOAD_TYPE_TUPLE) {
      for (const toad_type_t *p = got->children; p; p = p->next)
        if (!assignable_visit(path, want->children, p, required, received)) return 0;
      return !got->result || assignable_visit(path, want, got->result, required, received);
    }
    return got->kind == TOAD_TYPE_ARRAY && assignable_visit(path, want->children, got->children, required, received);
  }
  if (want->kind == TOAD_TYPE_RECORD) {
    if (got->kind != TOAD_TYPE_RECORD) return 0;
    if (want->result) {
      if (got->result && !assignable_visit(path, want->result, got->result, required, received)) return 0;
      for (const toad_type_t *p = got->children; p; p = p->next)
        if (!assignable_visit(path, want->result, p, required, received)) return 0;
    }
    for (const toad_type_t *p = want->children; p; p = p->next) {
      const toad_type_t *member = tc_field(got, p->key);
      if (!member) {
        if (p->optional) continue;
        return 0;
      }
      if (!p->optional && member->optional) return 0;
      if (!assignable_visit(path, p, member, required, received)) {
        if (p->kind != TOAD_TYPE_CALLABLE) return 0;
        for (member = got->children; member; member = member->next)
          if (member->key && !strcmp(member->key, p->key) &&
              (p->optional || !member->optional) && assignable_visit(path, p, member, required, received)) break;
        if (!member) return 0;
      }
    }
    return 1;
  }
  if (want->kind == TOAD_TYPE_TUPLE || want->kind == TOAD_TYPE_CALLABLE) {
    if (want->kind == TOAD_TYPE_TUPLE && !want->children && want->result &&
        got->kind == TOAD_TYPE_ARRAY) return assignable_visit(path, want->result, got, required, received);
    if (got->kind != want->kind) return 0;
    const toad_type_t *a = want->children, *b = got->children;
    if (want->kind == TOAD_TYPE_CALLABLE) {
      if (tc_signature_parameters(want))
        return tc_compare_generics(want, got, required, received);
      while (a && b) {
        if ((a->optional && !b->optional) || (a->optional == 2 && b->optional != 2)) return 0;
        const toad_type_t *argument = a->optional == 2 ? a->children : a;
        const toad_type_t *param = b->optional == 2 ? b->children : b;
        if (!assignable_visit(path, param, argument, received, required)) return 0;
        if (b->optional != 2) b = b->next;
        a = a->next;
      }
      for (; b; b = b->next)
        if (!b->optional) return 0;
      if (toad_is_guard(want->result) && !toad_is_guard(got->result)) return 0;
      return tc_ignores_result(want->result) || assignable_visit(path, want->result, got->result, required, received);
    }
    while (a && b) {
      if ((!a->optional && b->optional) || !assignable_visit(path, a, b, required, received)) return 0;
      a = a->next;
      b = b->next;
    }
    for (; a; a = a->next)
      if (!a->optional || (got->result &&
          !assignable_visit(path, a, toad_tuple_tail(got), required, received))) return 0;
    if (!want->result) return !b && !got->result;
    for (; b; b = b->next)
      if (!assignable_visit(path, toad_tuple_tail(want), b, required, received)) return 0;
    return !got->result || assignable_visit(path, want->result, got->result, required, received);
  }
  if (named(want, "@index") && named(got, "@index"))
    return matching_arguments(path, want->children, got->children, required, received) &&
           matching_arguments(path, want->result, got->result, required, received);
  if (named(want, "@template") && named(got, "@template")) {
    const toad_type_t *a = want->children, *b = got->children;
    while (a && b) {
      if (!assignable_visit(path, a, b, required, received)) return 0;
      a = a->next;
      b = b->next;
    }
    return !a && !b;
  }
  if (named(want, "number")) return numeric(got);
  if (named(want, "object")) return got->kind == TOAD_TYPE_RECORD || named(got, "object");
  if (named(want, "list") || named(want, "array"))
    return got->kind == TOAD_TYPE_TUPLE || got->kind == TOAD_TYPE_ARRAY || named(got, "list");
  if (tc_generator_type(want) && named(got, want->name)) {
    const toad_type_t *w = want->children, *g = got->children;
    if (!w || !g) return 1;
    if (!assignable_visit(path, w, g, required, received)) return 0;
    if (!w->next || !g->next) return 1;
    return assignable_visit(path, w->next, g->next, required, received) && assignable_visit(path, g->next->next, w->next->next, received, required);
  }
  if (named(want, "Promise") && named(got, "Promise"))
    return assignable_visit(path, want->children, got->children, required, received);
  return named(got, want->name) &&
         (!want->children || matching_arguments(path, want->children, got->children, required, received));
}

static const toad_type_t *tc_as_base(tc_t *ctx, const toad_node_t *site,
                                    const toad_type_t *value, const char *name);

static int tc_possible_contract(const toad_type_t *want, const toad_type_t *got);

static void tc_require(tc_t *ctx, const toad_node_t *node, const toad_type_t *want,
                       const toad_type_t *got, const char *where) {
  if (want && want->kind == TOAD_TYPE_RECORD && got && got->kind == TOAD_TYPE_NAME) {
    /* An instance may acquire fields inside its constructor. Check the
     * realized shape at the binding/call boundary, after construction. */
    tc_symbol_t *cls = tc_find(ctx, got->name, 1);
    if (cls && cls->definition && cls->definition->type == TOAD_NODE_CLASS_DEF &&
        !cls->definition->data.class_def.is_interface) return;
    if (!cls && ctx->env && toad_env_lookup_class(ctx->env, got->name)) return;
  }
  if (!assignable(want, got)) {
    if (want && (want->qualifiers & TOAD_DEFERRED_TYPE) && tc_possible_contract(want, got)) return;
    if (want && got && want->kind == TOAD_TYPE_NAME && got->kind == TOAD_TYPE_NAME &&
        !named(want, got->name)) {
      const toad_type_t *base = tc_as_base(ctx, node, got, want->name);
      if (base && assignable(want, base)) return;
    }
    type_preview_t expected = {0}, actual = {0};
    preview_type(&expected, want, 0);
    preview_type(&actual, got, 0);
    tc_error(ctx, node, "%s expects '%s' but received '%s'", where, expected.text, actual.text);
  }
}

static int primitive_name(const char *name) {
  static const char *const known[] = {
      "number",   "float",    "int64",           "int",     "integer", "boolean",     "bool",
      "string",   "null",     "undefined",       "any",     "unknown", "never",       "void",
      "vector",   "map",      "object",          "list",    "set",     "function",    "class",
      "instance", "array",    "bytes",           "uuid",    "bigint",  "date",        "time",
      "duration", "datetime", "offset_datetime", "decimal", "money",   "typed_array", "Promise", "Generator", "AsyncGenerator"};
  for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); ++i)
    if (strcmp(known[i], name) == 0) return 1;
  return 0;
}

static toad_type_t *tc_resolve(tc_t *ctx, const toad_node_t *site, const toad_type_t *src);

static toad_type_t *tc_resolve_items(tc_t *ctx, const toad_node_t *site, const toad_type_t *src) {
  toad_type_t *list = NULL, **tail = &list;
  for (; src && !ctx->failed; src = src->next) {
    toad_type_t *p = tc_resolve(ctx, site, src);
    if (!p) return NULL;
    *tail = p;
    tail = &p->next;
  }
  return list;
}

static void tc_inherit(tc_t *ctx, const toad_node_t *definition, toad_type_t *derived) {
  toad_type_t **tail = &derived->children;
  while (*tail) tail = &(*tail)->next;
  for (const toad_type_t *ref = toad_class_interfaces(definition); ref && !ctx->failed; ref = ref->next) {
    const char *name = ref->name;
    tc_symbol_t *sym = tc_find(ctx, name, 1);
    /* A class alias in a runtime module only carries nominal information. */
    if (!sym || !sym->definition || sym->definition->type != TOAD_NODE_CLASS_DEF ||
        !sym->definition->data.class_def.is_interface) {
      if (ref->children) tc_error(ctx, definition, "Unknown generic interface '%s'", name);
      continue;
    }
    toad_type_t *parent = tc_resolve(ctx, definition, ref);
    if (!parent) return;
    for (toad_type_t *p = parent->children; p; p = p->next) {
      toad_type_t *existing = tc_field(derived, p->key);
      if (existing && existing->kind == TOAD_TYPE_CALLABLE && p->kind == TOAD_TYPE_CALLABLE &&
          (!assignable(p, existing) || !assignable(existing, p))) {
        /* Distinct signatures of one public method are overloads. */
        existing = NULL;
      }
      if (existing) {
        if ((!p->optional && existing->optional) || !assignable(p, existing)) {
          tc_error(ctx, definition, "Incompatible inherited member '%s' from '%s'", p->key, name);
          return;
        }
        existing->qualifiers |= p->qualifiers & TOAD_READONLY_FIELD;
        continue;
      }
      *tail = tc_item(ctx, p, p->key);
      if (!*tail) return;
      tail = &(*tail)->next;
    }
  }
}

/* These operators produce ordinary contracts. The executor, retained
 * closures and worker codec all see the same resolved record/union tree. */
typedef enum {
  TC_PLAIN, TC_PARTIAL, TC_REQUIRED, TC_PICK, TC_OMIT, TC_RECORD,
  TC_KEYOF, TC_INDEX, TC_TYPEOF, TC_READONLY, TC_INTERSECTION, TC_CONDITIONAL, TC_MAPPED,
  TC_NON_NULLABLE, TC_EXTRACT, TC_EXCLUDE, TC_AWAITED, TC_PARAMETERS, TC_RETURN_TYPE,
  TC_TEMPLATE, TC_CASE
} tc_operator_t;

static tc_operator_t tc_operator(const toad_type_t *type) {
  if (!type || type->kind != TOAD_TYPE_NAME) return TC_PLAIN;
  if (named(type, "Partial")) return TC_PARTIAL;
  if (named(type, "Required")) return TC_REQUIRED;
  if (named(type, "Pick")) return TC_PICK;
  if (named(type, "Omit")) return TC_OMIT;
  if (named(type, "Record") || named(type, "@dictionary")) return TC_RECORD;
  if (named(type, "@mapped")) return TC_MAPPED;
  if (named(type, "@keyof")) return TC_KEYOF;
  if (named(type, "@index")) return TC_INDEX;
  if (named(type, "@typeof")) return TC_TYPEOF;
  if (named(type, "Readonly")) return TC_READONLY;
  if (named(type, "@intersection")) return TC_INTERSECTION;
  if (named(type, "@conditional")) return TC_CONDITIONAL;
  if (named(type, "NonNullable")) return TC_NON_NULLABLE;
  if (named(type, "Extract")) return TC_EXTRACT;
  if (named(type, "Exclude")) return TC_EXCLUDE;
  if (named(type, "Awaited")) return TC_AWAITED;
  if (named(type, "Parameters")) return TC_PARAMETERS;
  if (named(type, "ReturnType")) return TC_RETURN_TYPE;
  if (named(type, "@template")) return TC_TEMPLATE;
  if (tc_case_kind(type)) return TC_CASE;
  return TC_PLAIN;
}

static toad_type_t *tc_union(tc_t *ctx, toad_type_t *a, toad_type_t *b);

static int tc_key_match(const toad_type_t *keys, const char *name) {
  if (keys->kind == TOAD_TYPE_UNION) {
    for (const toad_type_t *p = keys->children; p; p = p->next)
      if (tc_key_match(p, name)) return 1;
    return 0;
  }
  return keys->kind == TOAD_TYPE_LITERAL && named(keys, "string") &&
         vstr_eq(keys->literal.text, vstr_from_cstr(name));
}

static int tc_record_keys(tc_t *ctx, const toad_node_t *site, const toad_type_t *keys,
                          const toad_type_t *source, toad_type_t *record,
                          const toad_type_t *value) {
  if (keys->kind == TOAD_TYPE_UNION) {
    for (const toad_type_t *p = keys->children; p && !ctx->failed; p = p->next)
      if (!tc_record_keys(ctx, site, p, source, record, value)) return 0;
    return !ctx->failed;
  }
  if (named(keys, "never")) return 1;
  if (keys->kind != TOAD_TYPE_LITERAL || !named(keys, "string") ||
      memchr(keys->literal.text.data, 0, keys->literal.text.len)) {
    tc_error(ctx, site, "Expected string literal property names");
    return 0;
  }
  const char *name = keys->literal.text.data;
  if (source && !tc_field(source, name) && !source->result) {
    tc_error(ctx, site, "Property '%s' does not exist on '%s'", name, describe_type(source));
    return 0;
  }
  if (record && !tc_field(record, name)) {
    toad_type_t *field = tc_item(ctx, value, name);
    if (!field) return 0;
    field->optional = 0;
    field->next = record->children;
    record->children = field;
  }
  return 1;
}

/* Union-distributing operators build one flat list. All generated
 * alternatives, including those of a cross product, share the resolver's
 * expansion budget. No operator remains in the executable value contract. */
typedef struct {
  toad_type_t *first;
  toad_type_t *last;
} tc_variants_t;

static int tc_expand(tc_t *ctx, const toad_node_t *site, unsigned depth) {
  if (ctx->failed) return 0;
  if (depth > TC_MAX_DEPTH || ++ctx->expanded > TC_MAX_TYPES) {
    tc_error(ctx, site, "Type expansion limit exceeded");
    return 0;
  }
  return 1;
}

static void tc_variant(tc_t *ctx, const toad_node_t *site, tc_variants_t *out,
                       const toad_type_t *type) {
  if (!type || named(type, "never") || !tc_expand(ctx, site, 0)) return;
  if (type->kind == TOAD_TYPE_UNION) {
    for (const toad_type_t *p = type->children; p && !ctx->failed; p = p->next)
      tc_variant(ctx, site, out, p);
    return;
  }
  toad_type_t *item = tc_item(ctx, type, NULL);
  if (!item) return;
  item->optional = 0;
  item->qualifiers &= ~TC_FIELD_ACCESS;
  if (out->last) out->last->next = item;
  else out->first = item;
  out->last = item;
}

static toad_type_t *tc_variants(tc_t *ctx, tc_variants_t *out) {
  if (ctx->failed) return NULL;
  if (!out->first) return tc_item(ctx, &never_type, NULL);
  if (out->first == out->last) return out->first;
  toad_type_t *type = tc_new(ctx, TOAD_TYPE_UNION, "union");
  if (type) type->children = out->first;
  return type;
}

/* Charge the actual generated bytes as well as the number of alternatives.
 * Repeating a long literal in many alternatives can dominate the arena. */
static int tc_text_budget(tc_t *ctx, const toad_node_t *site, size_t length) {
  size_t units = length / sizeof(toad_type_t) + 1;
  if (ctx->failed) return 0;
  if (units > TC_MAX_TYPES - ctx->expanded) {
    tc_error(ctx, site, "Type expansion limit exceeded");
    return 0;
  }
  ctx->expanded += units;
  return 1;
}

static toad_type_t *tc_text(tc_t *ctx, const toad_node_t *site, vstr a, vstr b, vstr c) {
  size_t size;
  if (!toad_size_add(a.len, b.len, &size) || !toad_size_add(size, c.len, &size) ||
      size == SIZE_MAX) {
    tc_error(ctx, site, "Template literal type is too large");
    return NULL;
  }
  if (!tc_text_budget(ctx, site, size)) return NULL;
  toad_type_t *result = tc_new(ctx, TOAD_TYPE_LITERAL, "string");
  if (!result) return NULL;
  char *bytes = mem_alloc(ctx->pool, size + 1);
  if (!bytes) {
    tc_error(ctx, site, "Out of memory");
    return NULL;
  }
  if (a.len) memcpy(bytes, a.data, a.len);
  if (b.len) memcpy(bytes + a.len, b.data, b.len);
  if (c.len) memcpy(bytes + a.len + b.len, c.data, c.len);
  bytes[size] = 0;
  result->literal.text = vstr_from_buf(bytes, size);
  return result;
}

static void tc_case_variant(tc_t *ctx, const toad_node_t *site, tc_variants_t *out,
                            const toad_type_t *op, const toad_type_t *source) {
  if (named(source, "never") || !tc_expand(ctx, site, 0)) return;
  if (source->kind == TOAD_TYPE_UNION) {
    for (const toad_type_t *p = source->children; p && !ctx->failed; p = p->next)
      tc_case_variant(ctx, site, out, op, p);
    return;
  }
  if (named(source, "any") || (ctx->checking_alias && source->kind == TOAD_TYPE_PARAMETER)) {
    tc_variant(ctx, site, out, &any);
    return;
  }
  if (!named(source, "string") && !tc_case_kind(source)) {
    tc_error(ctx, site, "%s requires a string type", op->name);
    return;
  }
  if (source->kind != TOAD_TYPE_LITERAL) {
    toad_type_t contract = {.kind = TOAD_TYPE_NAME, .name = op->name, .children = &string_type};
    tc_variant(ctx, site, out, &contract);
    return;
  }
  tc_case_t kind = tc_case_kind(op);
  if (!tc_text_budget(ctx, site, source->literal.text.len)) return;
  toad_value_t value = toad_utf8_map_case(ctx->pool, source->literal.text,
                                         tc_upper(kind), tc_first_only(kind));
  if (value.type != TOAD_VAL_STRING) {
    tc_error(ctx, site, "Could not convert UTF-8 string type");
    return;
  }
  toad_type_t literal = {.kind = TOAD_TYPE_LITERAL, .name = "string"};
  literal.literal.text = value.data.string;
  tc_variant(ctx, site, out, &literal);
}

/* Normalize each placeholder to text literals or single open patterns.
 * Use the evaluator's primitive formatting, including its int64 precision. */
static void tc_text_choices(tc_t *ctx, const toad_node_t *site, tc_variants_t *out,
                            const toad_type_t *type) {
  if (named(type, "never") || !tc_expand(ctx, site, 0)) return;
  if (type->kind == TOAD_TYPE_UNION) {
    for (const toad_type_t *p = type->children; p && !ctx->failed; p = p->next)
      tc_text_choices(ctx, site, out, p);
    return;
  }
  if (named(type, "any")) {
    tc_variant(ctx, site, out, &string_type);
    return;
  }
  if (named(type, "string") || named(type, "@template") || named(type, "@infer") ||
      tc_case_kind(type) || (numeric(type) && type->kind == TOAD_TYPE_NAME)) {
    tc_variant(ctx, site, out, type);
    return;
  }
  if (named(type, "boolean") && type->kind == TOAD_TYPE_NAME) {
    toad_type_t literal = {.kind = TOAD_TYPE_LITERAL, .name = "boolean"};
    tc_text_choices(ctx, site, out, &literal);
    literal.literal.integer = 1;
    tc_text_choices(ctx, site, out, &literal);
    return;
  }
  toad_value_t value = {.type = TOAD_VAL_NULL};
  if (named(type, "boolean")) value = toad_val_bool(type->literal.integer != 0);
  else if (named(type, "number")) value = toad_val_num(type->literal.number);
  else if (named(type, "int64")) value = toad_val_int(type->literal.integer);
  else if (!named(type, "null")) {
    tc_error(ctx, site, "Expected a primitive in a template literal type");
    return;
  }
  char buffer[64];
  const char *data;
  size_t length;
  if (!eval_value_text(value, buffer, sizeof(buffer), &data, &length)) {
    tc_error(ctx, site, "Invalid template literal type value");
    return;
  }
  tc_variant(ctx, site, out, tc_text(ctx, site, vstr_from_buf(data, length), (vstr){0}, (vstr){0}));
}

/* Each partial product ends in a literal. Splice nested patterns by merging
 * adjacent literals so that the runtime never has to recurse or backtrack. */
static toad_type_t *tc_text_product(tc_t *ctx, const toad_node_t *site,
                                    const toad_type_t *prefix, const toad_type_t *choice,
                                    const toad_type_t *suffix) {
  if (prefix->kind == TOAD_TYPE_LITERAL && choice->kind == TOAD_TYPE_LITERAL)
    return tc_text(ctx, site, prefix->literal.text, choice->literal.text, suffix->literal.text);
  toad_type_t *result = tc_new(ctx, TOAD_TYPE_NAME, "@template");
  if (!result) return NULL;
  toad_type_t **tail = &result->children;
  if (named(prefix, "@template")) {
    prefix = prefix->children;
    for (; prefix->next; prefix = prefix->next) {
      if (!tc_expand(ctx, site, 0) || !(*tail = tc_item(ctx, prefix, NULL))) return NULL;
      tail = &(*tail)->next;
    }
  }
  if (choice->kind == TOAD_TYPE_LITERAL) {
    *tail = tc_text(ctx, site, prefix->literal.text, choice->literal.text, suffix->literal.text);
  } else if (named(choice, "@template")) {
    const toad_type_t *p = choice->children;
    *tail = tc_text(ctx, site, prefix->literal.text, p->literal.text, (vstr){0});
    if (!*tail) return NULL;
    tail = &(*tail)->next;
    for (p = p->next; p->next; p = p->next) {
      if (!tc_expand(ctx, site, 0) || !(*tail = tc_item(ctx, p, NULL))) return NULL;
      tail = &(*tail)->next;
    }
    *tail = tc_text(ctx, site, p->literal.text, suffix->literal.text, (vstr){0});
  } else {
    *tail = tc_item(ctx, prefix, NULL);
    if (!*tail || !((*tail)->next = tc_item(ctx, choice, NULL))) return NULL;
    tail = &(*tail)->next->next;
    *tail = tc_item(ctx, suffix, NULL);
  }
  return *tail ? result : NULL;
}

static toad_type_t *tc_template(tc_t *ctx, const toad_node_t *site, toad_type_t *parts) {
  if (!parts || ctx->failed) return NULL;
  if (toad_type_needs_bindings(parts)) {
    if (ctx->checking_alias) return tc_item(ctx, &any, NULL);
    toad_type_t *pattern = tc_new(ctx, TOAD_TYPE_NAME, "@template");
    if (pattern) pattern->children = parts;
    return pattern;
  }
  tc_variants_t prefixes = {0};
  tc_variant(ctx, site, &prefixes, parts);
  for (const toad_type_t *p = parts->next; p && !ctx->failed; p = p->next->next) {
    if (ctx->checking_alias && named(p, "any")) return tc_item(ctx, &any, NULL);
    tc_variants_t choices = {0}, products = {0};
    tc_text_choices(ctx, site, &choices, p);
    for (const toad_type_t *a = prefixes.first; a && !ctx->failed; a = a->next)
      for (const toad_type_t *b = choices.first; b && !ctx->failed; b = b->next)
        tc_variant(ctx, site, &products, tc_text_product(ctx, site, a, b, p->next));
    prefixes = products;
  }
  if (prefixes.first && prefixes.first == prefixes.last && named(prefixes.first, "@template")) {
    const toad_type_t *p = prefixes.first->children;
    if (!p->literal.text.len && !p->next->next->next && !p->next->next->literal.text.len &&
        named(p->next, "string"))
      return tc_item(ctx, &string_type, NULL);
  }
  return tc_variants(ctx, &prefixes);
}

/* keyof on a union exposes only keys that are available on every
 * alternative. A string index signature places no restriction on keys. */
static void tc_common_keys(tc_t *ctx, const toad_node_t *site, const toad_type_t *source,
                           toad_type_t **keys) {
  if (!tc_expand(ctx, site, 0)) return;
  if (source->kind == TOAD_TYPE_UNION) {
    for (const toad_type_t *p = source->children; p && !ctx->failed; p = p->next)
      tc_common_keys(ctx, site, p, keys);
    return;
  }
  if (named(source, "never")) return;
  if (source->kind != TOAD_TYPE_RECORD) {
    tc_error(ctx, site, "keyof requires a record");
    return;
  }
  if (source->result) return;
  if (*keys) {
    toad_type_t **link = &(*keys)->children;
    while (*link && tc_expand(ctx, site, 0)) {
      if (!tc_field(source, (*link)->literal.text.data)) *link = (*link)->next;
      else link = &(*link)->next;
    }
    return;
  }
  *keys = tc_new(ctx, TOAD_TYPE_UNION, "union");
  if (!*keys) return;
  toad_type_t **tail = &(*keys)->children;
  for (toad_type_t *p = source->children; p && tc_expand(ctx, site, 0); p = p->next) {
    if (!p->key || tc_key_match(*keys, p->key)) continue;
    *tail = tc_new(ctx, TOAD_TYPE_LITERAL, "string");
    if (!*tail) return;
    (*tail)->literal.text = vstr_from_cstr(p->key);
    tail = &(*tail)->next;
  }
}

static toad_type_t *tc_keyof(tc_t *ctx, const toad_node_t *site, toad_type_t *source) {
  if (named(source, "any")) return tc_item(ctx, &any, NULL);
  if (named(source, "unknown")) return tc_item(ctx, &never_type, NULL);
  if (source->kind == TOAD_TYPE_ARRAY || source->kind == TOAD_TYPE_TUPLE) {
    if (source->kind == TOAD_TYPE_ARRAY || source->result) return tc_item(ctx, &integer, NULL);
    tc_variants_t indices = {0};
    toad_type_t index = {.kind = TOAD_TYPE_LITERAL, .name = "int64"};
    for (const toad_type_t *p = source->children; p && !ctx->failed; p = p->next) {
      tc_variant(ctx, site, &indices, &index);
      ++index.literal.integer;
    }
    return tc_variants(ctx, &indices);
  }
  toad_type_t *keys = NULL;
  tc_common_keys(ctx, site, source, &keys);
  if (ctx->failed) return NULL;
  if (!keys) return tc_item(ctx, &string_type, NULL);
  if (!keys->children) return tc_item(ctx, &never_type, NULL);
  return keys->children->next ? keys : keys->children;
}

/* Resolve a single key without constructing a union. A numeric type on
 * a tuple selects multiple positions and is handled by tc_index_parts. */
static const toad_type_t *tc_index_item(const toad_type_t *source, const toad_type_t *key) {
  const toad_type_t *item = NULL;
  if (source->kind == TOAD_TYPE_RECORD && named(key, "string")) {
    if (key->kind == TOAD_TYPE_LITERAL &&
        !memchr(key->literal.text.data, 0, key->literal.text.len))
      item = tc_field(source, key->literal.text.data);
    if (!item) item = source->result;
  } else if (source->kind == TOAD_TYPE_ARRAY && numeric(key)) {
    item = source->children;
  } else if (source->kind == TOAD_TYPE_TUPLE && numeric(key)) {
    if (key->kind == TOAD_TYPE_LITERAL && named(key, "int64") && key->literal.integer >= 0) {
      int64_t index = key->literal.integer;
      for (item = source->children; item && index; --index) item = item->next;
      if (!item) item = toad_tuple_tail(source);
    }
  }
  return item;
}

static void tc_index_parts(tc_t *ctx, const toad_node_t *site, tc_variants_t *out,
                           const toad_type_t *source, const toad_type_t *key) {
  source = toad_type_shape(source);
  if (!tc_expand(ctx, site, 0) || named(key, "never") || named(source, "never")) return;
  if (source->kind == TOAD_TYPE_UNION || key->kind == TOAD_TYPE_UNION) {
    int split_source = source->kind == TOAD_TYPE_UNION;
    const toad_type_t *parts = split_source ? source->children : key->children;
    for (const toad_type_t *p = parts; p && !ctx->failed; p = p->next)
      tc_index_parts(ctx, site, out, split_source ? p : source, split_source ? key : p);
    return;
  }
  if (source->kind == TOAD_TYPE_TUPLE && key->kind == TOAD_TYPE_NAME && numeric(key)) {
    int optional = 0;
    for (const toad_type_t *p = source->children; p && !ctx->failed; p = p->next) {
      tc_variant(ctx, site, out, p);
      optional |= p->optional;
    }
    if (optional) tc_variant(ctx, site, out, &null_type);
    tc_variant(ctx, site, out, toad_tuple_tail(source));
    return;
  }
  const toad_type_t *item = tc_index_item(source, key);
  if (!item) {
    tc_error(ctx, site, "Invalid index type for '%s'", describe_type(source));
    return;
  }
  tc_variant(ctx, site, out, item);
  if (item->optional && item != source->result) tc_variant(ctx, site, out, &null_type);
}

static toad_type_t *tc_index_type(tc_t *ctx, const toad_node_t *site,
                                  const toad_type_t *source, const toad_type_t *key) {
  tc_variants_t out = {0};
  tc_index_parts(ctx, site, &out, source, key);
  return tc_variants(ctx, &out);
}

/* A dependent operation owns its operands just like an ordinary contract.
 * They contain resolved parameter references, never unresolved lexical names.
 * Class and method parameters can be supplied in separate passes. */
static int tc_dependent(const toad_type_t *type) {
  if (!type || type->kind != TOAD_TYPE_NAME) return 0;
  if ((type->qualifiers & TOAD_DEFERRED_TYPE) || named(type, "@index") || named(type, "@keyof"))
    return 1;
  return (named(type, "@template") || tc_case_kind(type)) &&
         toad_type_needs_bindings(type->children);
}

/* Keep single operands, never their surrounding argument or field lists.
 * Every lexical reference is already resolved before an operator escapes. */
static toad_type_t *tc_defer(tc_t *ctx, const char *name, const toad_type_t *source,
                             const toad_type_t *other) {
  toad_type_t *op = tc_new(ctx, TOAD_TYPE_NAME, name);
  if (!op) return NULL;
  op->qualifiers = TOAD_DEFERRED_TYPE;
  op->children = tc_item(ctx, source, NULL);
  if (other) op->result = tc_item(ctx, other, NULL);
  return ctx->failed ? NULL : op;
}

/* Reject values impossible for every specialization. The receiving
 * frame checks the exact contract when its arguments are available. */
static int tc_possible_contract(const toad_type_t *want, const toad_type_t *got) {
  if (!got || got->kind == TOAD_TYPE_PARAMETER || tc_dependent(got) || named(got, "any")) return 1;
  if (got->kind == TOAD_TYPE_UNION) {
    for (const toad_type_t *p = got->children; p; p = p->next)
      if (!tc_possible_contract(want, p)) return 0;
    return 1;
  }
  switch (tc_operator(want)) {
    case TC_PARTIAL: case TC_REQUIRED: case TC_PICK: case TC_OMIT: case TC_RECORD:
    case TC_MAPPED:
      return got->kind == TOAD_TYPE_RECORD;
    case TC_INTERSECTION:
      return (toad_type_needs_bindings(want->children) || assignable(want->children, got)) &&
             (toad_type_needs_bindings(want->result) || assignable(want->result, got));
    case TC_CONDITIONAL: {
      const toad_type_t *yes = want->children->next->next;
      const toad_type_t *no = yes->next;
      return yes->kind == TOAD_TYPE_PARAMETER || no->kind == TOAD_TYPE_PARAMETER ||
             tc_dependent(yes) || tc_dependent(no) || assignable(yes, got) || assignable(no, got);
    }
    case TC_NON_NULLABLE: return !named(got, "null") && !named(got, "void");
    case TC_EXTRACT: return toad_type_needs_bindings(want->result) || assignable(want->result, got);
    case TC_EXCLUDE: return toad_type_needs_bindings(want->result) || !assignable(want->result, got);
    case TC_PARAMETERS: return got->kind == TOAD_TYPE_TUPLE || got->kind == TOAD_TYPE_ARRAY;
    case TC_RETURN_TYPE: case TC_AWAITED: return 1;
    default: return 0;
  }
}

static toad_type_t *tc_resolve_projection(tc_t *ctx, const toad_node_t *site, const char *name,
                               toad_type_t *source, toad_type_t *key) {
  if (!source || ctx->failed) return NULL;
  if (!ctx->conditional_arm && key && source->kind == TOAD_TYPE_PARAMETER && !source->children) {
    const toad_type_t *bound = key;
    while (bound && bound->kind == TOAD_TYPE_PARAMETER) bound = bound->children;
    if (!named(bound, "@keyof") || !bound->children ||
        !assignable(source, bound->children) || !assignable(bound->children, source)) {
      tc_error(ctx, site, "Index must be constrained by keyof %s", source->name);
      return NULL;
    }
  }
  if (source->kind == TOAD_TYPE_PARAMETER || tc_dependent(source) ||
      (key && (key->kind == TOAD_TYPE_PARAMETER || tc_dependent(key) ||
               (key->kind == TOAD_TYPE_UNION && toad_type_needs_bindings(key->children))))) {
    toad_type_t *pending = tc_new(ctx, TOAD_TYPE_NAME, name);
    if (!pending) return NULL;
    pending->children = tc_item(ctx, source, NULL);
    if (key) pending->result = tc_item(ctx, key, NULL);
    return pending;
  }
  if (!strcmp(name, "@keyof")) return tc_keyof(ctx, site, source);
  if (!strcmp(name, "@index")) {
    if (named(source, "any") || named(key, "any")) return tc_item(ctx, &any, NULL);
    if (named(source, "unknown")) return tc_item(ctx, &unknown_type, NULL);
    return tc_index_type(ctx, site, source, key);
  }
  toad_type_t op = {.kind = TOAD_TYPE_NAME, .name = name};
  tc_variants_t out = {0};
  tc_case_variant(ctx, site, &out, &op, source);
  return tc_variants(ctx, &out);
}

static toad_type_t *tc_intersect(tc_t *ctx, const toad_node_t *site, const toad_type_t *left,
                                 const toad_type_t *right, unsigned depth) {
  if (!left || !right || !tc_expand(ctx, site, depth)) return NULL;
  if (left->kind == TOAD_TYPE_UNION || right->kind == TOAD_TYPE_UNION) {
    const toad_type_t *parts = left->kind == TOAD_TYPE_UNION ? left : right;
    const toad_type_t *other = parts == left ? right : left;
    tc_variants_t out = {0};
    for (const toad_type_t *p = parts->children; p && !ctx->failed; p = p->next)
      tc_variant(ctx, site, &out, tc_intersect(ctx, site, p, other, depth + 1));
    return tc_variants(ctx, &out);
  }
  if (named(left, "never") || named(right, "never")) return tc_item(ctx, &never_type, NULL);
  if (named(left, "any") || named(left, "unknown")) return tc_item(ctx, right, NULL);
  if (named(right, "any") || named(right, "unknown")) return tc_item(ctx, left, NULL);
  if (left->kind == TOAD_TYPE_PARAMETER || right->kind == TOAD_TYPE_PARAMETER ||
      tc_dependent(left) || tc_dependent(right)) {
    if (ctx->checking_alias) return tc_item(ctx, &any, NULL);
    return tc_defer(ctx, "@intersection", left, right);
  }
  if (left->kind != TOAD_TYPE_RECORD || right->kind != TOAD_TYPE_RECORD) {
    const toad_type_t *part = assignable(left, right) ? right :
                              assignable(right, left) ? left : &never_type;
    toad_type_t *type = tc_item(ctx, part, NULL);
    if (type) type->qualifiers |= (left->qualifiers | right->qualifiers) & TOAD_READONLY_ITEMS;
    return type;
  }

  toad_type_t *record = tc_new(ctx, TOAD_TYPE_RECORD, "object");
  if (!record) return NULL;
  record->qualifiers = (left->qualifiers | right->qualifiers) & TOAD_READONLY_ITEMS;
  if (left->result && right->result)
    record->result = tc_intersect(ctx, site, left->result, right->result, depth + 1);
  else record->result = left->result ? left->result : right->result;
  toad_type_t **tail = &record->children;
  const toad_type_t *sides[] = {left, right};
  for (size_t i = 0; i < 2; ++i) {
    const toad_type_t *other = sides[1 - i];
    for (const toad_type_t *p = sides[i]->children; p && !ctx->failed; p = p->next) {
      if (!tc_expand(ctx, site, depth + 1)) return NULL;
      const toad_type_t *match = tc_field(other, p->key);
      if (i && match) continue;
      if (!match) match = other->result;
      toad_type_t *field = match ? tc_intersect(ctx, site, p, match, depth + 1)
                                 : tc_item(ctx, p, p->key);
      if (!field) return NULL;
      field->key = p->key;
      field->optional = p->optional && (!match || match->optional);
      field->qualifiers |= (p->qualifiers | (match ? match->qualifiers : 0)) &
                           TC_FIELD_ACCESS;
      if (named(field, "never") && !field->optional) return tc_item(ctx, &never_type, NULL);
      *tail = field;
      tail = &field->next;
    }
  }
  return record;
}

static toad_type_t *tc_intersection(tc_t *ctx, const toad_node_t *site, const toad_type_t *items) {
  toad_type_t *result = NULL;
  for (; items && !ctx->failed; items = items->next) {
    toad_type_t *part = tc_resolve(ctx, site, items);
    result = result ? tc_intersect(ctx, site, result, part, 1) : part;
  }
  return result;
}

static void tc_select_types(tc_t *ctx, const toad_node_t *site, tc_variants_t *out,
                            tc_operator_t op, const toad_type_t *type, const toad_type_t *test,
                            unsigned depth) {
  if (!type || !tc_expand(ctx, site, depth)) return;
  if (type->kind == TOAD_TYPE_UNION) {
    for (const toad_type_t *p = type->children; p && !ctx->failed; p = p->next)
      tc_select_types(ctx, site, out, op, p, test, depth + 1);
  } else if (op == TC_AWAITED && named(type, "Promise")) {
    tc_select_types(ctx, site, out, op, type->children, test, depth + 1);
  } else if (op == TC_AWAITED || (op == TC_NON_NULLABLE ? !named(type, "null")
                                 : (op == TC_EXTRACT) == assignable(test, type))) {
    tc_variant(ctx, site, out, type);
  }
}

/* Optional trailing arguments admit every prefix from the minimum arity
 * through the full signature. Each tuple owns its own list of elements. */
static void tc_parameter_tuples(tc_t *ctx, const toad_node_t *site, tc_variants_t *out,
                                const toad_type_t *params) {
  const toad_type_t *end = params, *rest = NULL;
  for (const toad_type_t *p = params; p; p = p->next) {
    if (p->optional == 2) {
      rest = p;
      break;
    }
    if (!p->optional) end = p->next;
  }
  for (;;) {
    toad_type_t tuple = {.kind = TOAD_TYPE_TUPLE, .name = "tuple"};
    toad_type_t **tail = &tuple.children;
    for (const toad_type_t *p = params; p != end; p = p->next) {
      if (!tc_expand(ctx, site, 1)) return;
      *tail = tc_item(ctx, p, NULL);
      if (!*tail) return;
      (*tail)->optional = 0;
      tail = &(*tail)->next;
    }
    if (end && end == rest) {
      toad_type_t *array = rest->kind == TOAD_TYPE_ARRAY ? tc_item(ctx, rest, NULL)
                                                         : tc_new(ctx, TOAD_TYPE_ARRAY, "Array");
      if (!array) return;
      if (!array->children) array->children = &any;
      array->optional = 0;
      tuple.result = array;
      tc_variant(ctx, site, out, tuple.children ? &tuple : array);
      break;
    }
    tc_variant(ctx, site, out, &tuple);
    if (!end || ctx->failed) break;
    end = end->next;
  }
}

static void tc_callable_parts(tc_t *ctx, const toad_node_t *site, tc_variants_t *out,
                              const toad_type_t *type, tc_operator_t op) {
  if (type->kind == TOAD_TYPE_UNION) {
    for (const toad_type_t *p = type->children; p && !ctx->failed; p = p->next)
      tc_callable_parts(ctx, site, out, p, op);
  } else if (named(type, "never")) {
    return;
  } else if (type->kind != TOAD_TYPE_CALLABLE) {
    tc_error(ctx, site, "%s requires a callable", op == TC_RETURN_TYPE ? "ReturnType" : "Parameters");
  } else if (op == TC_RETURN_TYPE) {
    toad_type_t *result = type->result;
    if (toad_is_guard(result)) result = toad_is_assertion(result) ? &void_type : &boolean;
    tc_variant(ctx, site, out, result ? result : &any);
  } else {
    tc_parameter_tuples(ctx, site, out, type->children);
  }
}

static void tc_check_name(tc_t *ctx, const toad_node_t *site, const char *name) {
  if (!primitive_name(name) && (!ctx->env || toad_env_get(ctx->env, name).type != TOAD_VAL_CLASS))
    tc_error(ctx, site, "Unknown type '%s'", name);
}

static void tc_infer_name(tc_t *ctx, const toad_node_t *site, const toad_type_t *pattern) {
  if (!ctx->infer_names || !pattern->children || !pattern->children->name) {
    tc_error(ctx, site, "infer is only valid in a conditional type's extends pattern");
    return;
  }
  const char *name = pattern->children->name;
  for (toad_type_t *p = *ctx->infer_names; p; p = p->next)
    if (named(p, name)) return;
  toad_type_t *item = tc_new(ctx, TOAD_TYPE_PARAMETER, name);
  if (!item) return;
  item->next = *ctx->infer_names;
  *ctx->infer_names = item;
}

static toad_type_t *tc_inferred_type(tc_t *ctx, const toad_node_t *site, toad_type_t *name,
                                     const toad_type_t *captures, int open) {
  if (open) return name;
  tc_variants_t choices = {0};
  int found = 0;
  for (const toad_type_t *p = captures; p && !ctx->failed; p = p->next) {
    if (!tc_expand(ctx, site, 0)) return NULL;
    if (strcmp(p->key, name->name)) continue;
    found = 1;
    tc_variant(ctx, site, &choices, p);
  }
  return found ? tc_variants(ctx, &choices) : &unknown_type;
}

static void tc_bind_inferred(tc_t *ctx, const toad_node_t *site, toad_type_t *names,
                             const toad_type_t *captures, int open) {
  for (toad_type_t *name = names; name && !ctx->failed; name = name->next)
    tc_bind(ctx, name->name, tc_inferred_type(ctx, site, name, captures, open), NULL, 1);
}

static void tc_check_condition_names(tc_t *ctx, const toad_node_t *site,
                                     const toad_type_t *test, unsigned depth);

/* An unselected branch may require a field only available on a different
 * variant. Check its free names without evaluating those projections. */
static void tc_check_names(tc_t *ctx, const toad_node_t *site, const toad_type_t *type,
                           unsigned depth) {
  if (!type || toad_type_reference(type) || !tc_expand(ctx, site, depth)) return;
  tc_operator_t op = tc_operator(type);
  if (named(type, "@infer")) {
    tc_infer_name(ctx, site, type);
    tc_check_names(ctx, site, type->result, depth + 1);
    return;
  }
  if (op == TC_CONDITIONAL) {
    tc_check_names(ctx, site, type->children, depth + 1);
    tc_check_condition_names(ctx, site, type->children->next, depth + 1);
    return;
  }
  if (op == TC_TYPEOF) {
    const char *name = type->children->name;
    tc_symbol_t *sym = tc_find(ctx, name, 1);
    if (!tc_find(ctx, name, 0) && (!sym || !sym->definition ||
        sym->definition->type != TOAD_NODE_CONSTANT_DECL))
      tc_error(ctx, site, "No known binding type for '%s'", name);
    return;
  }
  if (op == TC_MAPPED) {
    const toad_type_t *param = type->children;
    tc_check_names(ctx, site, param->children, depth + 1);
    tc_symbol_t *saved = ctx->symbols;
    tc_bind(ctx, param->name, &never_type, NULL, 1);
    tc_check_names(ctx, site, param->children->next, depth + 1);
    tc_check_names(ctx, site, param->result, depth + 1);
    ctx->symbols = saved;
    return;
  }
  tc_symbol_t *outer = ctx->symbols;
  for (toad_type_t *p = tc_signature_parameters(type); p && !ctx->failed; p = p->next) {
    tc_check_names(ctx, site, p->children, depth + 1);
    tc_check_names(ctx, site, p->result, depth + 1);
    tc_bind(ctx, p->name, p, NULL, 1);
  }
  if (op == TC_PLAIN && type->kind == TOAD_TYPE_NAME && !tc_find(ctx, type->name, 1))
    tc_check_name(ctx, site, type->name);
  for (const toad_type_t *p = type->children; p && !ctx->failed; p = p->next)
    tc_check_names(ctx, site, p, depth + 1);
  tc_check_names(ctx, site, type->result, depth + 1);
  ctx->symbols = outer;
}

/* An unselected conditional has the same lexical scopes as a selected
 * one. In particular the false branch never sees the inferred names. */
static void tc_check_condition_names(tc_t *ctx, const toad_node_t *site,
                                     const toad_type_t *test, unsigned depth) {
  if (!test || !test->next || !test->next->next) {
    tc_error(ctx, site, "Incomplete conditional type");
    return;
  }
  toad_type_t *names = NULL;
  toad_type_t **previous = ctx->infer_names;
  ctx->infer_names = &names;
  tc_check_names(ctx, site, test, depth + 1);
  ctx->infer_names = previous;
  tc_symbol_t *saved = ctx->symbols;
  tc_bind_inferred(ctx, site, names, NULL, 1);
  tc_check_names(ctx, site, test->next, depth + 1);
  ctx->symbols = saved;
  tc_check_names(ctx, site, test->next->next, depth + 1);
}

/* Inference variables belong to one call. An inner call can use the same
 * parameter names without seeing a partial binding from its caller. */
typedef struct tc_generic_s {
  const char *name;
  toad_type_t *constraint;
  const toad_type_t *actual;
  int class_parameter;
  int preserve_tuple;
  int preserve_literal;
  int empty_candidate;
  struct tc_generic_s *next;
} tc_generic_t;

static tc_generic_t *tc_generic(tc_generic_t *bindings, const toad_type_t *param) {
  for (; bindings; bindings = bindings->next)
    if (bindings->class_parameter == !!(param->qualifiers & TOAD_CLASS_PARAMETER) &&
        !strcmp(bindings->name, param->name)) return bindings;
  return NULL;
}

static toad_type_t *tc_specialize(tc_t *ctx, const toad_node_t *site, tc_generic_t *bindings,
                                  toad_type_t *pattern);

/* The name expression is evaluated before the field type. A filtered
 * key still checks free names, but need not support the skipped access. */
static toad_type_t *tc_map_value(tc_t *ctx, const toad_node_t *site, const toad_type_t *param,
                                 toad_type_t *key, const toad_type_t *copy, toad_type_t **names,
                                 tc_generic_t *bindings) {
  if (bindings) {
    tc_generic_t local = {.name = param->name, .actual = key, .next = bindings};
    *names = param->children->next
               ? tc_specialize(ctx, site, &local, param->children->next) : key;
    if (!*names) return NULL;
    if (named(*names, "never")) return tc_item(ctx, &never_type, NULL);
    return copy ? tc_item(ctx, copy, NULL) : tc_specialize(ctx, site, &local, param->result);
  }
  tc_symbol_t *saved = ctx->symbols;
  tc_bind(ctx, param->name, key, NULL, 1);
  *names = param->children->next ? tc_resolve(ctx, site, param->children->next) : key;
  toad_type_t *value = NULL;
  if (*names && named(*names, "never")) {
    tc_check_names(ctx, site, param->result, 0);
    value = tc_item(ctx, &never_type, NULL);
  } else if (*names)
    value = copy ? tc_item(ctx, copy, NULL) : tc_resolve(ctx, site, param->result);
  ctx->symbols = saved;
  return value;
}

/* Each output key occurs once. On a collision retain all possible values.
 * Any required input makes the result required. Any readonly input protects
 * the merged field, unless the mapping explicitly removed that modifier. */
static void tc_remap_field(tc_t *ctx, const toad_node_t *site, toad_type_t *record,
                           const toad_type_t *names, const toad_type_t *value, unsigned depth) {
  if (!names || !value || !tc_expand(ctx, site, depth) || named(names, "never")) return;
  if (names->kind == TOAD_TYPE_UNION) {
    for (const toad_type_t *p = names->children; p && !ctx->failed; p = p->next)
      tc_remap_field(ctx, site, record, p, value, depth + 1);
    return;
  }
  int open = names->kind == TOAD_TYPE_NAME && named(names, "string");
  if (!open && !tc_record_keys(ctx, site, names, NULL, NULL, NULL)) return;
  const char *name = open ? NULL : names->literal.text.data;
  toad_type_t *prior = open ? record->result : tc_field(record, name);
  if (prior) {
    tc_variants_t choices = {0};
    tc_variant(ctx, site, &choices, prior);
    tc_variant(ctx, site, &choices, value);
    toad_type_t *merged = tc_variants(ctx, &choices);
    if (!merged) return;
    merged->optional = prior->optional && value->optional;
    merged->qualifiers |= (prior->qualifiers | value->qualifiers) & TOAD_READONLY_FIELD;
    merged->key = name;
    merged->next = prior->next;
    *prior = *merged;
  } else {
    toad_type_t *field = tc_item(ctx, value, name);
    if (!field) return;
    if (open) record->result = field;
    else {
      field->next = record->children;
      record->children = field;
    }
  }
  if (open) {
    record->result->optional = 1;
    if (value->qualifiers & TOAD_READONLY_FIELD) record->qualifiers |= TOAD_READONLY_ITEMS;
  }
}

/* For { [K in keyof T]: T[K] }, copy the declared field itself. Reading
 * an optional property normally contributes null. Copying a declaration
 * must keep absence separate from a stored null, especially with -?. */
static int tc_copies_property(const toad_type_t *param) {
  const toad_type_t *domain = param->children, *value = param->result;
  if (tc_operator(domain) != TC_KEYOF || tc_operator(value) != TC_INDEX) return 0;
  const toad_type_t *record = domain->children, *target = value->children, *key = value->result;
  return record && record->kind == TOAD_TYPE_NAME && !record->children && target &&
         target->kind == TOAD_TYPE_NAME && !target->children && named(target, record->name) &&
         key && key->kind == TOAD_TYPE_NAME && !key->children && named(key, param->name);
}

static toad_type_t *tc_mapped(tc_t *ctx, const toad_node_t *site, const toad_type_t *param,
                              tc_generic_t *bindings) {
  if (!param || !param->children || !param->result) {
    tc_error(ctx, site, "Incomplete mapped type");
    return NULL;
  }
  int by_source = tc_operator(param->children) == TC_KEYOF;
  int copy = bindings ? !!(param->qualifiers & TOAD_MAPPED_COPY) : tc_copies_property(param);
  toad_type_t *operand = by_source ? param->children->children : param->children;
  toad_type_t *domain = bindings ? tc_specialize(ctx, site, bindings, operand)
                                 : tc_resolve(ctx, site, operand);
  if (!domain) return NULL;
  toad_type_t *source = by_source ? domain : NULL;
  toad_type_t *keys = by_source ? tc_resolve_projection(ctx, site, "@keyof", source, NULL) : domain;
  if (!keys) return NULL;
  toad_type_t *names = NULL;
  if (toad_type_needs_bindings(keys) || (ctx->checking_alias && named(keys, "any"))) {
    /* Compile the remapping expression and value with a local key. A
     * subsequent class or call binding substitutes only the outer types.
     * Re-evaluate the value separately for each selected concrete key. */
    toad_type_t *key = tc_new(ctx, TOAD_TYPE_PARAMETER, param->name);
    if (!key) return NULL;
    key->children = keys;
    toad_type_t *value = tc_map_value(ctx, site, param, key, NULL, &names, bindings);
    if (!value || !names) return NULL;
    if (!named(names, "any") && !toad_type_needs_bindings(names) &&
        !(names->kind == TOAD_TYPE_NAME && named(names, "string")))
      tc_record_keys(ctx, site, names, NULL, NULL, NULL);
    if (ctx->checking_alias) return tc_item(ctx, &any, NULL);
    toad_type_t *op = tc_new(ctx, TOAD_TYPE_NAME, "@mapped");
    toad_type_t *local = tc_item(ctx, param, NULL);
    if (!op || !local) return NULL;
    op->qualifiers = TOAD_DEFERRED_TYPE;
    op->children = local;
    local->children = tc_item(ctx, keys, NULL);
    if (!local->children) return NULL;
    if (param->children->next) local->children->next = tc_item(ctx, names, NULL);
    if (copy) local->qualifiers |= TOAD_MAPPED_COPY;
    local->result = value;
    return op;
  }
  toad_type_t *result = tc_new(ctx, TOAD_TYPE_RECORD, "object");
  if (!result) return NULL;
  int add_readonly = param->qualifiers & TOAD_READONLY_FIELD;
  int remove_readonly = param->qualifiers & TOAD_REMOVE_READONLY;
  if (source && !remove_readonly) result->qualifiers = source->qualifiers & TOAD_READONLY_ITEMS;
  if (keys->kind == TOAD_TYPE_NAME && named(keys, "string")) {
    toad_type_t *value = tc_map_value(ctx, site, param, &string_type, NULL, &names, bindings);
    if (!value) return NULL;
    value->optional = param->optional > 0;
    if (add_readonly) value->qualifiers |= TOAD_READONLY_FIELD;
    tc_remap_field(ctx, site, result, names, value, 0);
    return result;
  }
  if (!tc_record_keys(ctx, site, keys, NULL, result, &any)) return NULL;
  if (!result->children) {
    tc_map_value(ctx, site, param, &never_type, NULL, &names, bindings);
    return result;
  }
  toad_type_t *input = result->children;
  result->children = NULL;
  toad_type_t **tail = &result->children;
  for (; input && !ctx->failed; input = input->next) {
    if (!tc_expand(ctx, site, 0)) return NULL;
    const char *name = input->key;
    toad_type_t *field = source && source->kind == TOAD_TYPE_RECORD ? tc_field(source, name) : NULL;
    toad_type_t *value;
    if (field && copy && !param->children->next) value = tc_item(ctx, field, name);
    else {
      toad_type_t *key = tc_new(ctx, TOAD_TYPE_LITERAL, "string");
      if (!key) return NULL;
      key->literal.text = vstr_from_cstr(name);
      value = tc_map_value(ctx, site, param, key, copy ? field : NULL, &names, bindings);
    }
    if (!value) return NULL;
    value->optional = param->optional ? param->optional > 0 : field && field->optional;
    if (remove_readonly) value->qualifiers &= ~TOAD_READONLY_FIELD;
    else if (add_readonly || (field && (field->qualifiers & TOAD_READONLY_FIELD)))
      value->qualifiers |= TOAD_READONLY_FIELD;
    if (param->children->next) {
      tc_remap_field(ctx, site, result, names, value, 0);
    } else {
      value->key = name;
      *tail = value;
      tail = &value->next;
    }
  }
  return result;
}

static int tc_contains_infer(const toad_type_t *type) {
  if (!type) return 0;
  if (named(type, "@infer")) return 1;
  for (const toad_type_t *p = type->children; p; p = p->next)
    if (tc_contains_infer(p)) return 1;
  return !toad_type_reference(type) && tc_contains_infer(type->result);
}

/* Capture exact types rather than widening literals as call inference
 * does. Captures form an arena list. Trying another pattern alternative
 * restores its old head so a failed match cannot contribute candidates. */
static int tc_match_pattern(tc_t *ctx, const toad_node_t *site, const toad_type_t *test,
                            const toad_type_t *value, toad_type_t **captures, unsigned depth) {
  if (!test || !value || !tc_expand(ctx, site, depth)) return 0;
  if (named(test, "@infer")) {
    if (test->result && !assignable(test->result, value)) return 0;
    toad_type_t *capture = tc_item(ctx, value, test->children->name);
    if (!capture) return 0;
    capture->next = *captures;
    *captures = capture;
    return 1;
  }
  if (named(value, "any") || named(value, "never")) return 1;
  if (toad_type_reference(test)) return assignable(test, value);
  if (toad_type_reference(value)) value = value->result;
  if (!test->children && !test->result) return assignable(test, value);
  if (value->kind == TOAD_TYPE_UNION) {
    for (const toad_type_t *p = value->children; p; p = p->next)
      if (!tc_match_pattern(ctx, site, test, p, captures, depth + 1)) return 0;
    return 1;
  }
  if (test->kind == TOAD_TYPE_UNION) {
    toad_type_t *saved = *captures;
    for (const toad_type_t *p = test->children; p && !ctx->failed; p = p->next) {
      if (tc_match_pattern(ctx, site, p, value, captures, depth + 1)) return 1;
      *captures = saved;
    }
    return 0;
  }
  if (named(test, "@template") && value->kind == TOAD_TYPE_LITERAL && named(value, "string"))
    return tc_match_text(test, value->literal.text, ctx, site, captures, depth);
  if (test->kind == TOAD_TYPE_ARRAY && value->kind == TOAD_TYPE_TUPLE) {
    for (const toad_type_t *p = value->children; p; p = p->next)
      if (!tc_match_pattern(ctx, site, test->children, p, captures, depth + 1)) return 0;
    return !value->result || tc_match_pattern(ctx, site, test, value->result, captures, depth + 1);
  }
  if (test->kind == TOAD_TYPE_TUPLE && !test->children && test->result &&
      value->kind == TOAD_TYPE_ARRAY)
    return tc_match_pattern(ctx, site, test->result, value, captures, depth + 1);
  if (test->kind != value->kind) return 0;
  if (test->kind == TOAD_TYPE_RECORD) {
    if (test->result) {
      if (value->result && !tc_match_pattern(ctx, site, test->result, value->result, captures, depth + 1))
        return 0;
      for (const toad_type_t *p = value->children; p; p = p->next)
        if (!tc_match_pattern(ctx, site, test->result, p, captures, depth + 1)) return 0;
    }
    for (const toad_type_t *p = test->children; p; p = p->next) {
      const toad_type_t *field = tc_field(value, p->key);
      if (!field && p->optional) continue;
      if (!field || (!p->optional && field->optional) ||
          !tc_match_pattern(ctx, site, p, field, captures, depth + 1)) return 0;
    }
    return 1;
  }
  const toad_type_t *a = test->children, *b = value->children;
  if (test->kind == TOAD_TYPE_CALLABLE) {
    for (; a; a = a->next) {
      if (a->optional == 2) {
        /* An ordinary rest pattern supplies arguments to the candidate.
         * Inference instead needs the candidate's actual parameter tuple. */
        if (a->kind == TOAD_TYPE_ARRAY && !tc_contains_infer(a)) {
          for (; b; b = b->next) {
            const toad_type_t *arg = b->optional == 2 ? b->children : b;
            if (!assignable(arg, a->children)) return 0;
          }
          break;
        }
        tc_variants_t choices = {0};
        tc_parameter_tuples(ctx, site, &choices, b);
        if (!tc_match_pattern(ctx, site, a, tc_variants(ctx, &choices), captures, depth + 1))
          return 0;
        b = NULL;
        break;
      }
      if (!b) break; /* A callback can ignore arguments supplied by its caller. */
      const toad_type_t *arg = b->optional == 2 ? b->children : b;
      if (a->optional && !b->optional) return 0;
      if (tc_contains_infer(a)) {
        if (!tc_match_pattern(ctx, site, a, arg, captures, depth + 1)) return 0;
      } else if (!assignable(arg, a)) return 0;
      if (b->optional != 2) b = b->next;
    }
    for (; b; b = b->next)
      if (!b->optional) return 0;
    return tc_ignores_result(test->result) ||
        tc_match_pattern(ctx, site, test->result, value->result, captures, depth + 1);
  }
  if (test->kind == TOAD_TYPE_NAME && !named(value, test->name)) return 0;
  if (tc_generator_type(test)) {
    /* Missing return and input contracts are dynamic, as in next(). */
    for (; a; a = a->next) {
      if (!tc_match_pattern(ctx, site, a, b ? b : &any, captures, depth + 1)) return 0;
      if (b) b = b->next;
    }
    return 1;
  }
  for (; a && b; a = a->next, b = b->next) {
    if (test->kind == TOAD_TYPE_TUPLE && !a->optional && b->optional) return 0;
    if (!tc_match_pattern(ctx, site, a, b, captures, depth + 1)) return 0;
  }
  if (test->kind == TOAD_TYPE_TUPLE) {
    for (; a; a = a->next)
      if (!a->optional || (value->result &&
          !tc_match_pattern(ctx, site, a, toad_tuple_tail(value), captures, depth + 1))) return 0;
    if (!test->result) return !b && !value->result;
    if (!b && value->result)
      return tc_match_pattern(ctx, site, test->result, value->result, captures, depth + 1);
    toad_type_t remaining = *value;
    remaining.children = (toad_type_t *)b;
    return tc_match_pattern(ctx, site, test->result, &remaining, captures, depth + 1);
  }
  return !a && !b;
}

/* The four resolved operands stay in source order. Pattern variables
 * live only in the true arm. No symbol table or raw alias escapes. */
static toad_type_t *tc_pending_condition(tc_t *ctx, toad_type_t *value, toad_type_t *test,
                                         toad_type_t *yes, toad_type_t *no,
                                         toad_type_t *names, int distribute) {
  if (ctx->failed || !value || !test || !yes || !no) return NULL;
  toad_type_t *condition = tc_defer(ctx, "@conditional", value, NULL);
  if (!condition) return NULL;
  toad_type_t **tail = &condition->children->next;
  const toad_type_t *operands[] = {test, yes, no};
  for (size_t i = 0; i < 3; ++i) {
    *tail = tc_item(ctx, operands[i], NULL);
    if (!*tail) return NULL;
    tail = &(*tail)->next;
  }
  condition->result = names;
  if (distribute) condition->qualifiers |= TOAD_DISTRIBUTIVE_TYPE;
  return condition;
}

static int tc_either_branch(const toad_type_t *value, const toad_type_t *test) {
  return named(value, "any") && !named(test, "any") && !named(test, "unknown") &&
         !named(test, "@infer");
}

/* A bare type parameter is tested once per union member. Rebinding it
 * also gives the selected branch its narrowed type for indexed accesses.
 * A wrapped type such as [T] tests the whole union in a single step. */
static void tc_condition(tc_t *ctx, const toad_node_t *site, tc_variants_t *out,
                         const toad_type_t *expr, toad_type_t *value, int distribute,
                         unsigned depth) {
  if (!value || !tc_expand(ctx, site, depth)) return;
  if (distribute && named(value, "never")) {
    tc_check_condition_names(ctx, site, expr->next, depth + 1);
    return;
  }
  if (distribute && value->kind == TOAD_TYPE_UNION) {
    tc_symbol_t *saved = ctx->symbols;
    for (toad_type_t *p = value->children; p && !ctx->failed; p = p->next) {
      toad_type_t *part = tc_item(ctx, p, NULL);
      tc_bind(ctx, expr->name, part, NULL, 1);
      tc_condition(ctx, site, out, expr, part, 1, depth + 1);
      ctx->symbols = saved;
    }
    return;
  }
  toad_type_t *names = NULL, *captures = NULL;
  toad_type_t **previous = ctx->infer_names;
  ctx->infer_names = &names;
  toad_type_t *test = tc_resolve(ctx, site, expr->next);
  ctx->infer_names = previous;
  if (!test || ctx->failed) return;
  const toad_type_t *yes = expr->next->next, *no = yes->next;
  int open = toad_type_needs_bindings(value) || toad_type_needs_bindings(test);
  int both = tc_either_branch(value, test);
  int matches = !open && (names ? tc_match_pattern(ctx, site, test, value, &captures, depth + 1)
                               : assignable(test, value));
  tc_symbol_t *saved = ctx->symbols;
  tc_bind_inferred(ctx, site, names, captures, open);
  if (open) {
    ++ctx->conditional_arm;
    toad_type_t *positive = tc_resolve(ctx, site, yes);
    ctx->symbols = saved;
    toad_type_t *negative = tc_resolve(ctx, site, no);
    --ctx->conditional_arm;
    tc_variant(ctx, site, out, ctx->checking_alias ? &any :
               tc_pending_condition(ctx, value, test, positive, negative, names, distribute));
    return;
  }
  if (matches || both) tc_variant(ctx, site, out, tc_resolve(ctx, site, yes));
  else tc_check_names(ctx, site, yes, depth + 1);
  ctx->symbols = saved;
  if (!matches || both) tc_variant(ctx, site, out, tc_resolve(ctx, site, no));
  else tc_check_names(ctx, site, no, depth + 1);
}

static toad_type_t *tc_conditional(tc_t *ctx, const toad_node_t *site, const toad_type_t *expr) {
  if (!expr || !expr->next || !expr->next->next || !expr->next->next->next) {
    tc_error(ctx, site, "Incomplete conditional type");
    return NULL;
  }
  tc_symbol_t *parameter = expr->kind == TOAD_TYPE_NAME && !expr->children
                               ? tc_find(ctx, expr->name, 1) : NULL;
  tc_variants_t out = {0};
  tc_condition(ctx, site, &out, expr, tc_resolve(ctx, site, expr),
               parameter && !parameter->definition, 1);
  return tc_variants(ctx, &out);
}

static tc_symbol_t *tc_prepare_named(tc_t *ctx, tc_symbol_t *symbol);
static toad_type_t *tc_reflect_binding(tc_t *ctx, const toad_node_t *site, tc_symbol_t *binding);

static toad_type_t *tc_apply_resolved(tc_t *ctx, const toad_node_t *site,
                                      const toad_type_t *src, tc_operator_t op,
                                      toad_type_t *source, toad_type_t *other) {
  if (!source || ctx->failed) return NULL;
  source = tc_shape(ctx, source);
  if (!source) return NULL;
  if (op == TC_READONLY) {
    source->qualifiers |= TOAD_READONLY_ITEMS;
    return source;
  }
  /* An open alias is validated again with the concrete arguments at every
   * use. Do not put an unresolved operator into an executable annotation. */
  if (ctx->checking_alias && (source->kind == TOAD_TYPE_PARAMETER ||
      (op != TC_RECORD && other && other->kind == TOAD_TYPE_PARAMETER)))
    return tc_item(ctx, &any, NULL);
  if (op == TC_CASE || op == TC_KEYOF || op == TC_INDEX)
    return tc_resolve_projection(ctx, site, src->name, source, other);
  if (op == TC_INTERSECTION) return tc_intersect(ctx, site, source, other, 1);
  int binary = op == TC_PICK || op == TC_OMIT || op == TC_RECORD;
  int select = op == TC_NON_NULLABLE || op == TC_EXTRACT || op == TC_EXCLUDE || op == TC_AWAITED;
  /* A record with generic fields already has a known shape. Substituting
   * its field types is sufficient. Only delay an operation on an open
   * shape, key domain or union whose members may change. */
  if (source->kind == TOAD_TYPE_PARAMETER || tc_dependent(source) ||
      ((select || op == TC_RECORD || source->kind == TOAD_TYPE_UNION) &&
       toad_type_needs_bindings(source)) ||
      (other && op != TC_RECORD && toad_type_needs_bindings(other))) {
    if (ctx->checking_alias) return tc_item(ctx, &any, NULL);
    return tc_defer(ctx, src->name, source, other);
  }
  if (select) {
    tc_variants_t variants = {0};
    tc_select_types(ctx, site, &variants, op, source, other, 1);
    return tc_variants(ctx, &variants);
  }
  if (op == TC_RETURN_TYPE || op == TC_PARAMETERS) {
    tc_variants_t variants = {0};
    tc_callable_parts(ctx, site, &variants, source, op);
    return tc_variants(ctx, &variants);
  }

  toad_type_t *result = tc_new(ctx, TOAD_TYPE_RECORD, "object");
  if (!result) return NULL;
  if (op == TC_RECORD) {
    if (source->kind == TOAD_TYPE_NAME && named(source, "string")) {
      /* An index signature constrains every present key. Missing keys can
       * be inserted or removed without changing the rest of the shape. */
      result->result = other;
      other->optional = 1;
    } else if (!tc_record_keys(ctx, site, source, NULL, result, other)) return NULL;
    return result;
  }
  if (source->kind != TOAD_TYPE_RECORD) {
    tc_error(ctx, site, "%s requires a record", src->name);
    return NULL;
  }
  result->qualifiers = source->qualifiers;
  if (binary) {
    if (source->result && op == TC_PICK) {
      if (!tc_record_keys(ctx, site, other, source, result, source->result)) return NULL;
      return result;
    }
    if (!tc_record_keys(ctx, site, other, op == TC_PICK ? source : NULL, NULL, NULL)) return NULL;
  }
  result->result = source->result;
  toad_type_t **tail = &result->children;
  for (toad_type_t *p = source->children; p; p = p->next) {
    if (binary && (op == TC_PICK) != tc_key_match(other, p->key)) continue;
    *tail = tc_item(ctx, p, p->key);
    if (!*tail) return NULL;
    if (!binary) (*tail)->optional = op == TC_PARTIAL;
    tail = &(*tail)->next;
  }
  return result;
}

static toad_type_t *tc_apply_operator(tc_t *ctx, const toad_node_t *site,
                                      const toad_type_t *src, tc_operator_t op) {
  const toad_type_t *argument = src->children;
  if (op == TC_INTERSECTION) return tc_intersection(ctx, site, argument);
  if (op == TC_CONDITIONAL) return tc_conditional(ctx, site, argument);
  if (op == TC_MAPPED) return tc_mapped(ctx, site, argument, NULL);
  if (op == TC_TEMPLATE) return tc_template(ctx, site, tc_resolve_items(ctx, site, argument));
  int binary = op == TC_PICK || op == TC_OMIT || op == TC_RECORD ||
               op == TC_EXTRACT || op == TC_EXCLUDE;
  if (!argument || (binary ? !argument->next || argument->next->next : argument->next != NULL)) {
    tc_error(ctx, site, "%s requires %s", src->name, binary ? "two type arguments" : "one type argument");
    return NULL;
  }
  if (op == TC_TYPEOF) {
    const char *name = argument->name;
    tc_symbol_t *binding = tc_prepare_named(ctx, tc_find(ctx, name, 0));
    tc_symbol_t *symbol = tc_find(ctx, name, 1);
    if (symbol && symbol->definition && symbol->definition->type == TOAD_NODE_CONSTANT_DECL &&
        symbol->definition->type_args) {
      toad_type_t *result = tc_new(ctx, TOAD_TYPE_RECORD, "object");
      if (!result) return NULL;
      result->qualifiers |= TOAD_READONLY_ITEMS;
      result->children = symbol->definition->type_args->children;
      return result;
    }
    if (binding && binding->type) return tc_reflect_binding(ctx, site, binding);
    tc_error(ctx, site, "No known binding type for '%s'", name);
    return NULL;
  }
  toad_type_t *source = tc_resolve(ctx, site, argument);
  if (op == TC_RECORD) ++ctx->structural_depth;
  toad_type_t *other = tc_resolve(ctx, site, binary ? argument->next : src->result);
  if (op == TC_RECORD) --ctx->structural_depth;
  if (!source || ctx->failed) return NULL;
  if ((binary || op == TC_INDEX) && !other) {
    tc_error(ctx, site, "Missing type operand for '%s'", src->name);
    return NULL;
  }
  return tc_apply_resolved(ctx, site, src, op, source, other);
}

/* A retained class definition can supply a signature to the next script
 * compiled in the same context. Its syntax is read-only to this pass. */
static toad_node_t *tc_class(tc_t *ctx, const char *name) {
  if (!name) return NULL;
  tc_symbol_t *symbol = tc_find(ctx, name, 1);
  for (unsigned depth = 0; symbol && symbol->definition &&
       symbol->definition->type == TOAD_NODE_VARIABLE; ++depth) {
    if (depth >= TC_MAX_DEPTH) {
      tc_error(ctx, symbol->definition, "Circular or excessive class aliases");
      return NULL;
    }
    name = symbol->definition->data.variable.name;
    symbol = tc_find(ctx, name, 1);
  }
  tc_prepare_named(ctx, symbol);
  toad_node_t *def = symbol ? symbol->definition : NULL;
  if (!symbol && ctx->env)
    def = toad_class_type_definition(toad_env_lookup_class(ctx->env, name));
  return def && def->type == TOAD_NODE_CLASS_DEF && !def->data.class_def.is_interface ? def : NULL;
}

static toad_type_t *tc_class_arguments(tc_t *ctx, const toad_node_t *site,
                                        const toad_node_t *def, toad_type_t *actuals);

/* A generic argument used as an inference hole has no concrete type to
 * check yet. Keep the declaration's bound on this scratch pattern. */
static void tc_require_type_argument(tc_t *ctx, const toad_node_t *site, toad_type_t *bound,
                                     toad_type_t *actual, const char *name) {
  if (ctx->infer_names && named(actual, "@infer")) {
    if (!actual->result) actual->result = bound;
    else tc_require(ctx, site, bound, actual->result, name);
  } else tc_require(ctx, site, bound, actual, name);
}

static void tc_validate_guard(tc_t *ctx, const toad_node_t *site, const toad_type_t *result,
                                  const toad_type_t *params) {
  if (!toad_is_guard(result)) return;
  size_t index = (size_t)result->result->literal.integer;
  while (index && params) { params = params->next; --index; }
  const char *what = toad_is_assertion(result) ? "Assertion" : "Type predicate";
  if (!params || params->optional == 2)
    tc_error(ctx, site, "%s requires a named parameter", what);
  else if (result->children) tc_require(ctx, site, params, result->children, what);
}

/* A back edge must consume an object field or sequence element. Requiring
 * the same arguments makes the number of shapes finite for a validation
 * pass. The canonical shape is never linked into a list of sibling fields. */
static toad_type_t *tc_recursive_edge(tc_t *ctx, const toad_node_t *site,
                                     tc_symbol_t *symbol, const toad_type_t *src,
                                     toad_type_t *edge) {
  tc_activation_t *active = symbol->activation;
  if (!active->ready || ctx->structural_depth <= active->structural_depth) {
    tc_error(ctx, site, symbol->definition->type == TOAD_NODE_TYPE_ALIAS
                           ? "Circular type alias '%s'" : "Recursive type '%s'", symbol->name);
    return NULL;
  }
  toad_type_t *args = tc_resolve_items(ctx, site, src->children);
  if (ctx->failed) return NULL;
  const toad_type_t *a = active->arguments, *b = args;
  size_t remaining = TC_MAX_TYPES;
  while (a && b && tc_same_operand(a, b, NULL, 1, &remaining)) {
    a = a->next;
    b = b->next;
  }
  if (a || b) {
    tc_error(ctx, site, "Recursive type '%s' must preserve its type arguments", symbol->name);
    return NULL;
  }
  if (!active->shape) active->shape = tc_new(ctx, TOAD_TYPE_NAME, "@pending");
  if (!active->shape) return NULL;
  edge->qualifiers |= TOAD_RECURSIVE_REFERENCE;
  edge->children = args;
  edge->result = active->shape;
  return edge;
}

/* Indexing or another type operator can remove the container visible in
 * the source. Check that the final shape still has a data boundary. */
static int tc_guarded_shape(const toad_type_t *type) {
  if (!type || toad_type_reference(type)) return 0;
  if (type->kind == TOAD_TYPE_UNION)
    for (const toad_type_t *p = type->children; p; p = p->next)
      if (!tc_guarded_shape(p)) return 0;
  return 1;
}

static toad_type_t *tc_resolve(tc_t *ctx, const toad_node_t *site, const toad_type_t *src) {
  if (!src || ctx->failed) return NULL;
  if (toad_type_reference(src)) return tc_item(ctx, src, src->key);
  if (!tc_expand(ctx, site, ++ctx->resolving)) return NULL;
  toad_type_t *out = tc_item(ctx, src, src->key);
  if (!out) return NULL;
  tc_symbol_t *symbol = src->kind == TOAD_TYPE_NAME ? tc_find(ctx, src->name, 1) : NULL;
  tc_operator_t op = symbol ? TC_PLAIN : tc_operator(src);
  if (named(src, "@infer")) {
    tc_infer_name(ctx, site, src);
    out->result = tc_resolve(ctx, site, src->result);
  } else if (op != TC_PLAIN) {
    toad_type_t *applied = tc_apply_operator(ctx, site, src, op);
    out = applied ? tc_item(ctx, applied, src->key) : NULL;
    if (out) out->optional = src->optional;
  } else if (symbol && symbol->type && symbol->definition &&
             (symbol->definition->type == TOAD_NODE_TYPE_ALIAS ||
              symbol->definition->type == TOAD_NODE_CLASS_DEF)) {
    int alias = symbol->definition->type == TOAD_NODE_TYPE_ALIAS;
    if (symbol->activation) {
      out = tc_recursive_edge(ctx, site, symbol, src, out);
      --ctx->resolving;
      return out;
    }
    /* Arguments belong to the caller. A nested Box<Box<string>> must
     * resolve its inner instantiation before substituting the outer T. */
    tc_symbol_t *saved = ctx->symbols;
    toad_type_t *arg = tc_resolve_items(ctx, site, src->children);
    tc_prepare_named(ctx, symbol);
    if (symbol->declaration_scope) ctx->symbols = symbol->declaration_scope;
    toad_type_t *param = symbol->definition->type_args;
    tc_activation_t frame = {.arguments = arg, .structural_depth = ctx->structural_depth};
    symbol->activation = &frame;
    toad_type_t **next = &frame.arguments;
    while (param && (arg || param->result) && !ctx->failed) {
      toad_type_t *actual = arg ? arg : tc_resolve(ctx, site, param->result);
      if (param->children) {
        toad_type_t *constraint = tc_resolve(ctx, site, param->children);
        tc_require_type_argument(ctx, site, constraint, actual, param->name);
      }
      tc_bind(ctx, param->name, actual, NULL, 1);
      if (!arg && !(*next = tc_item(ctx, actual, NULL))) break;
      next = &(*next)->next;
      if (arg) arg = arg->next;
      param = param->next;
    }
    if (param || arg) tc_error(ctx, site, "Wrong number of type arguments for '%s'", symbol->name);
    frame.ready = 1;
    out = tc_resolve(ctx, site, symbol->type);
    if (out && !alias) tc_inherit(ctx, symbol->definition, out);
    if (frame.shape && out && !ctx->failed) {
      if (!tc_guarded_shape(out))
        tc_error(ctx, site, "Unguarded recursive type '%s'", symbol->name);
      else {
        *frame.shape = *out;
        frame.shape->key = NULL;
        frame.shape->optional = 0;
        frame.shape->next = NULL;
      }
    }
    symbol->activation = NULL;
    ctx->symbols = saved;
    if (out) {
      out->key = src->key;
      out->optional = src->optional;
    }
  } else if (symbol && symbol->type) {
    if (src->children) tc_error(ctx, site, "Type '%s' takes no arguments", src->name);
    out = tc_item(ctx, symbol->type, src->key);
    if (out) out->optional = src->optional;
  } else {
    if (src->kind == TOAD_TYPE_NAME) {
      if (!symbol) tc_check_name(ctx, site, src->name);
      if (named(src, "bool")) out->name = "boolean";
      if (named(src, "int") || named(src, "integer")) out->name = "int64";
      if (named(src, "undefined")) out->name = "null";
      if (tc_generator_type(src) && (!src->children ||
          (src->children->next && src->children->next->next && src->children->next->next->next)))
        tc_error(ctx, site, "%s requires one to three type arguments", src->name);
      if (!primitive_name(src->name)) {
        toad_node_t *def = tc_class(ctx, src->name);
        if (def && def->type_args) {
          out->name = def->data.class_def.name;
          out->children = tc_resolve_items(ctx, site, src->children);
          out->children = tc_class_arguments(ctx, site, def, out->children);
          --ctx->resolving;
          return out;
        }
      }
      if (src->children && !named(src, "Promise") && !tc_generator_type(src) && !toad_is_guard(src))
        tc_error(ctx, site, "Type '%s' takes no arguments", src->name);
    }
    if ((src->kind == TOAD_TYPE_ARRAY || named(src, "Promise")) &&
        (!src->children || src->children->next))
      tc_error(ctx, site, "Type '%s' requires one argument", src->name);
    tc_symbol_t *outer = ctx->symbols;
    toad_type_t *locals = NULL, **tail = &locals;
    for (const toad_type_t *p = tc_signature_parameters(src); p && !ctx->failed; p = p->next) {
      if (!tc_expand(ctx, site, 0) || !(*tail = tc_item(ctx, p, NULL))) break;
      toad_type_t *decl = *tail;
      decl->children = tc_resolve(ctx, site, p->children);
      decl->result = tc_resolve(ctx, site, p->result);
      if (decl->result) tc_require(ctx, site, decl->children, decl->result, "Generic default");
      tc_bind(ctx, p->name, decl, NULL, 1);
      tail = &decl->next;
    }
    int container = src->kind == TOAD_TYPE_ARRAY || src->kind == TOAD_TYPE_RECORD ||
                    src->kind == TOAD_TYPE_TUPLE;
    if (container) ++ctx->structural_depth;
    out->children = tc_resolve_items(ctx, site, src->children);
    if (src->kind != TOAD_TYPE_PARAMETER) out->result = tc_resolve(ctx, site, src->result);
    if (container) --ctx->structural_depth;
    if (out->result && locals) out->result->next = locals;
    ctx->symbols = outer;
    if (out->kind == TOAD_TYPE_TUPLE && out->result && out->result->kind != TOAD_TYPE_ARRAY &&
        !named(out->result, "@infer"))
      tc_error(ctx, site, "Tuple rest must be an array type");
    if (out->kind == TOAD_TYPE_CALLABLE) {
      tc_validate_guard(ctx, site, out->result, out->children);
      for (const toad_type_t *p = out->children; p; p = p->next)
        if (p->optional == 2 && p->kind != TOAD_TYPE_ARRAY && !named(p, "@infer"))
          tc_error(ctx, site, "Rest parameter requires an array type");
    }
  }
  if (out) out->qualifiers |= src->qualifiers;
  --ctx->resolving;
  return out;
}

/* Inference shares subtrees. Copying Pair<Pair<...>> into durable syntax
 * duplicates each occurrence, so the resolver's own allocation count alone
 * is not a bound. Charge the expanded tree before allocating its copy. */
static int tc_charge_path(tc_t *ctx, const toad_type_t *type, unsigned depth,
                          const toad_type_path_t *outer) {
  for (; type; type = type->next) {
    if (depth > TC_MAX_DEPTH || ++ctx->persisted > TC_MAX_TYPES) return 0;
    if (type->kind == TOAD_TYPE_LITERAL && named(type, "string")) {
      size_t units = type->literal.text.len / sizeof(toad_type_t);
      if (units > TC_MAX_TYPES - ctx->persisted) return 0;
      ctx->persisted += units;
    }
    toad_type_path_t path = {type, NULL, outer};
    if (type->children && !tc_charge_path(ctx, type->children, depth + 1, &path)) return 0;
    if (toad_type_reference(type) && toad_type_parent(&path, type->result)) continue;
    if (type->result && !tc_charge_path(ctx, type->result, depth + 1, &path)) return 0;
  }
  return 1;
}

static int tc_charge_copy(tc_t *ctx, const toad_type_t *type, unsigned depth) {
  return tc_charge_path(ctx, type, depth, NULL);
}

static toad_type_t *tc_persist(tc_t *ctx, const toad_node_t *site, const toad_type_t *type) {
  if (ctx->failed) return NULL;
  if (!tc_charge_copy(ctx, type, 1)) {
    tc_error(ctx, site, "Type expansion limit exceeded");
    return NULL;
  }
  return toad_type_copy(type, ctx->syntax);
}

static toad_type_t *tc_annotation(tc_t *ctx, toad_node_t *site) {
  if (!site || !site->annotation || ctx->failed) return NULL;
  toad_type_t *type = tc_resolve(ctx, site, site->annotation);
  if (ctx->failed) return NULL;
  toad_type_t *owned = tc_persist(ctx, site, type);
  if (!owned) {
    tc_error(ctx, site, "Out of memory resolving an annotation");
    return NULL;
  }
  site->annotation = owned;
  return owned;
}

static const char *param_name(const toad_node_t *arg) {
  if (!arg) return NULL;
  switch (arg->type) {
  case TOAD_NODE_VARIABLE:
    return arg->data.variable.name;
  case TOAD_NODE_ASSIGNMENT:
    return arg->data.assignment.name;
  case TOAD_NODE_SPREAD:
    return param_name(arg->data.spread.child);
  default:
    return NULL;
  }
}

static toad_type_t *tc_generic_signature(tc_t *ctx, toad_type_t *type, toad_type_t *parameters) {
  if (!type || !parameters) return type;
  type->result = tc_item(ctx, type->result, NULL);
  if (!type->result) return NULL;
  type->result->next = parameters;
  type->qualifiers |= TOAD_GENERIC_CALLABLE;
  return type;
}

static toad_type_t *tc_signature(tc_t *ctx, toad_node_t *const *args, size_t count,
                                 toad_type_t *returns) {
  toad_type_t *type = tc_new(ctx, TOAD_TYPE_CALLABLE, "function");
  if (!type) return NULL;
  toad_type_t **tail = &type->children;
  for (size_t i = 0; i < count; ++i) {
    toad_node_t *arg = args[i];
    if (!arg) continue;
    toad_type_t *t = arg->annotation;
    toad_type_t *item = tc_item(ctx, t, param_name(arg));
    if (!item) return NULL;
    item->optional = arg->type == TOAD_NODE_SPREAD
                         ? 2
                         : arg->optional_parameter || arg->type == TOAD_NODE_ASSIGNMENT ||
                           arg->type == TOAD_NODE_DESTRUCTURING_ASSIGNMENT;
    *tail = item;
    tail = &item->next;
  }
  type->result = returns;
  return type;
}

static toad_node_t *tc_other_accessor(const toad_node_t *owner, const toad_node_t *member) {
  const char *name = member->data.method.name + TOAD_ACCESSOR_PREFIX_SIZE;
  for (size_t i = 0; i < owner->data.class_def.method_count; ++i) {
    toad_node_t *other = owner->data.class_def.methods[i];
    if (!other || other == member || other->type != TOAD_NODE_METHOD ||
        other->data.method.is_static != member->data.method.is_static ||
        !toad_accessor_kind(other->data.method.name)) continue;
    if (!strcmp(name, other->data.method.name + TOAD_ACCESSOR_PREFIX_SIZE)) return other;
  }
  return NULL;
}

static void tc_check_properties(tc_t *ctx, toad_node_t *owner) {
  for (size_t i = 0; i < owner->data.class_def.method_count && !ctx->failed; ++i) {
    toad_node_t *getter = owner->data.class_def.methods[i];
    if (!getter || getter->type != TOAD_NODE_METHOD ||
        toad_accessor_kind(getter->data.method.name) != TOAD_GETTER) continue;
    toad_node_t *setter = tc_other_accessor(owner, getter);
    if (!setter) continue;
    toad_node_t *body = getter->data.method.body;
    toad_type_t *result = body ? body->annotation : getter->annotation;
    toad_node_t *arg = setter->data.method.arg_params[0];
    if (!arg->annotation && result) {
      /* In a pair, an omitted setter type inherits the getter result.
       * Give the parameter its own syntax as both are cloned separately. */
      arg->annotation = tc_persist(ctx, setter, result);
      if (!arg->annotation) tc_error(ctx, setter, "Cannot resolve setter parameter");
    }
    tc_require(ctx, setter, arg->annotation, result, "Setter parameter");
  }
}

static toad_type_t *tc_interface(tc_t *ctx, toad_node_t *node) {
  toad_type_t *type = tc_new(ctx, TOAD_TYPE_RECORD, node->data.class_def.name);
  if (!type) return NULL;
  toad_type_t **tail = &type->children;
  for (size_t i = 0; i < node->data.class_def.method_count; ++i) {
    toad_node_t *member = node->data.class_def.methods[i];
    if (!member) continue;
    /* Static requirements live on the class, outside its instance shape. */
    if ((member->type == TOAD_NODE_FIELD_DECL && member->data.field_decl.is_static) ||
        (member->type == TOAD_NODE_METHOD && member->data.method.is_static)) continue;
    toad_type_t *field;
    if (member->type == TOAD_NODE_FIELD_DECL) {
      field = tc_item(ctx, member->annotation, member->data.field_decl.name);
    } else if (member->type == TOAD_NODE_METHOD) {
      const char *name = member->data.method.name;
      toad_accessor_kind_t accessor = toad_accessor_kind(name);
      if (accessor) {
        toad_node_t *other = tc_other_accessor(node, member);
        if (accessor == TOAD_SETTER && other) continue;
        toad_type_t *value = accessor == TOAD_GETTER ? member->annotation
                                                    : member->data.method.arg_params[0]->annotation;
        field = tc_item(ctx, value, name + TOAD_ACCESSOR_PREFIX_SIZE);
        if (field && !other)
          field->qualifiers |= accessor == TOAD_GETTER ? TOAD_READONLY_FIELD : TOAD_WRITEONLY_FIELD;
      } else {
        field = tc_signature(ctx, member->data.method.arg_params, member->data.method.arg_count,
                             member->annotation);
        /* The method declaration is checked separately. Keep the original
         * names here so every interface instantiation resolves its own T. */
        toad_type_t *params = NULL, **end = &params;
        for (toad_type_t *p = member->type_args; p; p = p->next) {
          *end = tc_item(ctx, p, NULL);
          if (!*end) return NULL;
          (*end)->result = p->result;
          end = &(*end)->next;
        }
        field = tc_generic_signature(ctx, field, params);
        if (field) field->key = name;
      }
    } else continue;
    if (!field) return NULL;
    field->optional = member->optional_parameter;
    *tail = field;
    tail = &field->next;
  }
  return type;
}

static toad_type_t *tc_walk(tc_t *ctx, toad_node_t *node);
static toad_type_t *tc_contextual(tc_t *ctx, toad_node_t *expr, toad_type_t *expected);

static toad_type_t *tc_promise(tc_t *ctx, toad_type_t *value);

/* Distribute a projection over the source variants before joining results.
 * Each binding gets the selected field/slot rather than an entire variant. */
int toad_pattern_selects_key(const toad_node_t *pattern, const char *key) {
  if (!key) return 0;
  for (size_t i = 0; i < pattern->data.map_literal.count; ++i) {
    const char *name = pattern->data.map_literal.keys[i];
    if (name && !strcmp(name, key)) return 1;
  }
  return 0;
}

static toad_type_t *tc_project(tc_t *ctx, toad_type_t *type, toad_node_t *pattern, size_t index) {
  type = tc_shape(ctx, type);
  if (!type || named(type,"any") || named(type,"unknown")) return NULL;
  if (type->kind == TOAD_TYPE_PARAMETER) return tc_project(ctx,type->children,pattern,index);
  if (type->kind == TOAD_TYPE_UNION) {
    toad_type_t *result = NULL;
    for (toad_type_t *part = type->children; part; part = part->next) {
      toad_type_t *item = tc_project(ctx,part,pattern,index);
      if (!item) return NULL;
      result = result ? tc_union(ctx,result,item) : item;
    }
    return result;
  }
  if (pattern->type == TOAD_NODE_VECTOR) {
    toad_node_t *element = pattern->data.vector.elements[index];
    int rest = element && element->type == TOAD_NODE_SPREAD;
    if (type->kind == TOAD_TYPE_ARRAY) return rest ? type : type->children;
    if (named(type, "AsyncGenerator")) {
      tc_error(ctx, pattern, "An async generator requires for await...of");
      return NULL;
    }
    if (named(type, "Generator") || named(type, "string")) {
      toad_type_t *item = named(type, "string") ? &string_type : type->children;
      if (!item) return NULL;
      item = tc_item(ctx, item, NULL);
      if (rest) {
        toad_type_t *array = tc_new(ctx, TOAD_TYPE_ARRAY, "Array");
        if (array) array->children = item;
        return array;
      }
      if (element && element->type == TOAD_NODE_ASSIGNMENT) {
        if (item) item->optional = 1;
        return item;
      }
      return tc_union(ctx, item, &null_type);
    }
    if (type->kind != TOAD_TYPE_TUPLE) return NULL;
    toad_type_t *item = type->children;
    for (size_t i = 0; i < index && item; ++i) item = item->next;
    if (!rest) {
      if (item && item->optional && element && element->type != TOAD_NODE_ASSIGNMENT)
        return tc_union(ctx, item, &null_type);
      return item ? item : toad_tuple_tail(type);
    }
    if (!item && type->result) return type->result;
    toad_type_t *tuple = tc_new(ctx, TOAD_TYPE_TUPLE, "tuple");
    if (tuple) {
      tuple->children = item;
      tuple->result = type->result;
    }
    return tuple;
  }
  if (type->kind != TOAD_TYPE_RECORD) return NULL;
  const char *key = pattern->data.map_literal.keys[index];
  if (key) {
    toad_node_t *target = pattern->data.map_literal.values[index];
    toad_type_t *field = tc_field(type,key);
    if (field && field->optional && target && target->type != TOAD_NODE_ASSIGNMENT &&
        target->type != TOAD_NODE_DESTRUCTURING_ASSIGNMENT)
      return tc_union(ctx,field,&null_type);
    return field;
  }
  toad_type_t *rest = tc_new(ctx,TOAD_TYPE_RECORD,"object");
  if (!rest) return NULL;
  toad_type_t **tail = &rest->children;
  for (toad_type_t *p = type->children; p; p = p->next) {
    if (toad_pattern_selects_key(pattern, p->key)) continue;
    *tail = tc_item(ctx,p,p->key);
    if (!*tail) return NULL;
    tail = &(*tail)->next;
  }
  return rest;
}

static toad_type_t *tc_write_type(tc_symbol_t *sym) {
  return sym->binding ? sym->binding->type : sym->type;
}

static void tc_flow(tc_t *ctx, tc_symbol_t *sym, toad_type_t *type, int write) {
  if (!sym || !type || (sym->type == type && !write)) return;
  tc_symbol_t *visible = tc_bind(ctx, sym->name, type, sym->definition, 0);
  if (!visible) return;
  visible->binding = sym->binding ? sym->binding : sym;
  visible->written = write || sym->written;
}

static int tc_has_class_signatures(const toad_node_t *def);

/* Even an unannotated binding needs call-site substitutions for generic
 * code. Track the current receiver as a flow fact. A replacement remains
 * legal and invalidates the old signature, including after a branch. */
static int tc_call_target(tc_t *ctx, const toad_type_t *value) {
  if (!value) return 0;
  if (value->kind == TOAD_TYPE_CALLABLE)
    return tc_signature_parameters(value) || toad_is_guard(value->result);
  if (value->kind == TOAD_TYPE_RECORD) {
    for (toad_type_t *p = value->children; p; p = p->next)
      if (tc_signature_parameters(p) ||
          (p->kind == TOAD_TYPE_CALLABLE && toad_is_guard(p->result))) return 1;
  } else if (value->kind == TOAD_TYPE_NAME && !primitive_name(value->name) &&
             value->name[0] != '@') {
    toad_node_t *cls = tc_class(ctx, value->name);
    return cls && tc_has_class_signatures(cls);
  }
  return 0;
}

/* The selected value determines subsequent reads of a union. Matching a
 * single alternative preserves its optional fields and mutable leaf types. */
static void tc_written(tc_t *ctx, tc_symbol_t *sym, toad_type_t *value) {
  toad_type_t *declared = tc_write_type(sym);
  if (ctx->failed) return;
  if (!declared) {
    if (tc_call_target(ctx, value)) tc_flow(ctx, sym, value, 1);
    else if (sym->binding && sym->type) tc_flow(ctx, sym, &any, 1);
    return;
  }
  if (declared->kind != TOAD_TYPE_UNION) {
    /* A predicate can narrow even unknown or a broad record. A later
     * write must invalidate the proof for the previous value. */
    if (sym->binding && sym->type != declared) tc_flow(ctx, sym, declared, 1);
    return;
  }
  toad_type_t *selected = NULL;
  if (value && !named(value, "any") && !named(value, "unknown")) {
    for (toad_type_t *p = declared->children; p; p = p->next) {
      if (!assignable(p, value)) continue;
      if (selected) { selected = NULL; break; }
      selected = p;
    }
    if (!selected && value->kind == TOAD_TYPE_UNION) selected = value;
  }
  tc_flow(ctx, sym, selected ? selected : declared, 1);
}

static tc_symbol_t *tc_state(tc_symbol_t *symbols, const tc_symbol_t *binding) {
  for (tc_symbol_t *p = symbols; p; p = p->next)
    if (p == binding || p->binding == binding) return p;
  return NULL;
}

/* Merge only paths which reach the next statement. A block's own names
 * have no declaration in base and never affect an outer namesake. */
static void tc_merge_flow(tc_t *ctx, tc_symbol_t *base, tc_symbol_t *a, tc_symbol_t *b) {
  ctx->symbols = base;
  tc_symbol_t *paths[] = {a, b};
  for (size_t i = 0; i < (a == b ? 1u : 2u); ++i) {
    for (tc_symbol_t *p = paths[i]; p && p != base && !ctx->failed; p = p->next) {
      if (!p->binding || (a != b && !p->written)) continue;
      tc_symbol_t *outer = tc_state(base, p->binding);
      if (!outer || tc_state(ctx->symbols, p->binding) != outer) continue;
      tc_symbol_t *left = tc_state(a, p->binding);
      tc_symbol_t *right = a == b ? left : tc_state(b, p->binding);
      if (!left || !right) continue;
      toad_type_t *type = left == right ? left->type : tc_union(ctx, left->type, right->type);
      tc_flow(ctx, outer, type, left->written || right->written);
    }
  }
}

static void tc_pattern_bind(tc_t *ctx, toad_node_t *node, toad_type_t *type, int declaration,
                            int contract) {
  if (!node) return;
  if (node->type == TOAD_NODE_ASSIGNMENT || node->type == TOAD_NODE_DESTRUCTURING_ASSIGNMENT) {
    int pattern = node->type == TOAD_NODE_DESTRUCTURING_ASSIGNMENT;
    toad_type_t *fallback = tc_walk(ctx, pattern ? node->data.destructuring.value
                                                 : node->data.assignment.value);
    if (type && contract) tc_require(ctx, node, type, fallback, "Default parameter");
    if (!type && !pattern) type = fallback;
    else if (type && type->optional == 1 && !contract && fallback && !assignable(type, fallback))
      type = tc_union(ctx, type, fallback);
    if (pattern) node = node->data.destructuring.targets;
  }
  const char *name = param_name(node);
  if (name) {
    if (!declaration) {
      tc_symbol_t *sym = tc_find(ctx, name, 0);
      if (tc_erased_binding(ctx, node, sym)) return;
      if (sym) {
        tc_require(ctx, node, tc_write_type(sym), type, name);
        tc_written(ctx, sym, type);
      }
    } else {
      /* Widen the selected value only. Widening the whole input tuple
       * first would make every binding a union of unrelated positions. */
      if (!contract && declaration != toad_TOKEN_CONST && type &&
          (type->kind == TOAD_TYPE_LITERAL || named(type, "null")))
        type = named(type, "null") ? NULL : widen_scalar(type);
      tc_bind(ctx, name, type, NULL, 0);
    }
    return;
  }
  if (node->type != TOAD_NODE_MAP_LITERAL && node->type != TOAD_NODE_VECTOR) return;
  int map = node->type == TOAD_NODE_MAP_LITERAL;
  size_t count = map ? node->data.map_literal.count : node->data.vector.count;
  if (!map && !count && named(type, "AsyncGenerator"))
    tc_error(ctx, node, "An async generator requires for await...of");
  toad_node_t **items = map ? node->data.map_literal.values : node->data.vector.elements;
  for (size_t i = 0; i < count && !ctx->failed; ++i)
    tc_pattern_bind(ctx, items[i], tc_project(ctx,type,node,i), declaration, contract);
}

static void tc_pattern(tc_t *ctx, toad_node_t *node, toad_type_t *type) {
  tc_pattern_bind(ctx, node, type, toad_TOKEN_CONST, 1);
}

static int terminates(const toad_node_t *node) {
  if (!node) return 0;
  switch (node->type) {
  case TOAD_NODE_FLOW:
    return node->data.flow.type == toad_TOKEN_RETURN;
  case TOAD_NODE_THROW:
    return 1;
  case TOAD_NODE_IF:
    return terminates(node->data.if_stmt.if_branch) && terminates(node->data.if_stmt.else_branch);
  case TOAD_NODE_BLOCK:
    for (size_t i = 0; i < node->data.block.count; ++i)
      if (terminates(node->data.block.statements[i])) return 1;
    return 0;
  case TOAD_NODE_SWITCH:
    if (!terminates(node->data.switch_stmt.default_case)) return 0;
    for (size_t i = 0; i < node->data.switch_stmt.case_count; ++i)
      if (!terminates(node->data.switch_stmt.cases[i * 2 + 1])) return 0;
    return 1;
  case TOAD_NODE_TRY_CATCH:
    return terminates(node->data.try_catch.finally_body) ||
           (terminates(node->data.try_catch.try_body) &&
            (!node->data.try_catch.catch_body || terminates(node->data.try_catch.catch_body)));
  default:
    return 0;
  }
}

/* Aliases and interfaces can depend on concrete operands. Validate
 * their defaults here and expand them again in declaration order on use. */
static void tc_open_parameters(tc_t *ctx, toad_node_t *site) {
  for (toad_type_t *p = site->type_args; p && !ctx->failed; p = p->next) {
    toad_type_t *placeholder = tc_item(ctx, p, NULL);
    if (!placeholder) return;
    placeholder->children = tc_resolve(ctx, site, p->children);
    if (p->result) {
      toad_type_t *value = tc_resolve(ctx, site, p->result);
      tc_require(ctx, site, placeholder->children, value, "Generic default");
    }
    tc_bind(ctx, p->name, placeholder, NULL, 1);
  }
}

static void tc_parameters(tc_t *ctx, toad_node_t *site, toad_type_t *params, int prepare,
                          int class_parameters) {
  for (toad_type_t *t = params; t && !ctx->failed; t = t->next) {
    if (prepare) {
      if (class_parameters) t->qualifiers |= TOAD_CLASS_PARAMETER;
      if (t->children) {
        toad_type_t *constraint = tc_resolve(ctx, site, t->children);
        t->children = tc_persist(ctx, site, constraint);
        if (!t->children) tc_error(ctx, site, "Cannot retain generic constraint");
      }
      if (t->result) {
        toad_type_t *value = tc_resolve(ctx, site, t->result);
        tc_require(ctx, site, t->children, value, "Generic default");
        t->result = tc_persist(ctx, site, value);
        if (!t->result) tc_error(ctx, site, "Cannot retain generic default");
      }
    }
    tc_bind(ctx, t->name, t, NULL, 1);
  }
}

static toad_type_t *tc_function_body(tc_t *ctx, toad_node_t *fn, int body_pass,
                                      toad_type_t *const *hints, size_t hint_count) {
  int method = fn->type == TOAD_NODE_METHOD;
  toad_node_t *body = method ? fn->data.method.body : fn->data.func_def.body;
  size_t count = method ? fn->data.method.arg_count : fn->data.func_def.arg_count;
  toad_node_t **args = method ? fn->data.method.arg_params : fn->data.func_def.arg_params;
  tc_symbol_t *saved = ctx->symbols;
  toad_type_t *outer = ctx->returns;
  const toad_type_t *outer_result = ctx->constant_result;
  int outer_async = ctx->async_body;
  int outer_getter = ctx->getter_body;
  toad_type_t *outer_generator = ctx->generator;
  int generator = body && body->type == TOAD_NODE_BLOCK && body->data.block.is_generator;
  int async_body = body && body->type == TOAD_NODE_BLOCK && body->data.block.is_async_body;
  toad_type_t *parameters = body ? body->type_args : fn->type_args;
  tc_parameters(ctx, fn, parameters, !body_pass, 0);
  toad_type_t *ret = body ? body->annotation : fn->annotation;
  if (!body_pass) {
    if (ret) ret = tc_annotation(ctx, body ? body : fn);
    const char *generator_name = async_body ? "AsyncGenerator" : "Generator";
    if (generator && ret && !named(ret, generator_name))
      tc_error(ctx, fn, "Generator return annotation must be %s<Yield, Return, Next>", generator_name);
    if (async_body && !generator && ret && !named(ret, "Promise"))
      tc_error(ctx, fn, "Async return annotation must be Promise<T>");
    for (size_t i = 0; i < count; ++i) {
      toad_node_t *arg = args[i];
      if (!arg) continue;
      toad_type_t *type = tc_annotation(ctx, arg);
      if (type && arg->type == TOAD_NODE_SPREAD && type->kind != TOAD_TYPE_ARRAY)
        tc_error(ctx, arg, "Rest parameter requires an array type");
    }
  } else if (body) {
    ctx->async_body = async_body;
    ctx->getter_body = method && toad_accessor_kind(fn->data.method.name) == TOAD_GETTER;
    if (ctx->getter_body && (named(ret, "void") || !terminates(body)))
      tc_error(ctx, fn, "Getter must return a value on every path");
    ctx->generator = generator ? ret : NULL;
    ctx->returns = async_body && ret ? ret->children : ret;
    if (toad_is_guard(ret)) ctx->returns = toad_is_assertion(ret) ? &void_type : &boolean;
    if (generator) ctx->returns = ret && ret->children ? ret->children->next : NULL;
    for (size_t i = 0; i < count; ++i) {
      toad_node_t *arg = args[i];
      if (!arg) continue;
      toad_type_t *type = arg->annotation;
      if (!type && i < hint_count && arg->type != TOAD_NODE_SPREAD) type = hints[i];
      tc_pattern(ctx, arg, type);
    }
    if (ctx->returns && !named(ctx->returns, "void") && !named(ctx->returns, "any") && !terminates(body))
      tc_error(ctx, fn, "Function must return a value on every path");
    if (ctx->has_erased_bindings && body->type == TOAD_NODE_BLOCK && body->data.block.has_var)
      toad_visit_var_names(body, ctx, tc_shadow_erased);
    ctx->constant_result = NULL;
    toad_type_t *observed = tc_walk(ctx, body);
    /* If every exit returns the same literal, it must satisfy every
     * reachable concrete arm, even before the first call. A throw or
     * varying expression instead needs the specialized frame check. */
    if (named(ctx->returns, "@conditional") && ctx->constant_result &&
        ctx->constant_result->kind == TOAD_TYPE_LITERAL && !ctx->failed) {
      toad_type_t *subject = ctx->returns->children;
      toad_type_t *test = subject->next;
      int guaranteed = subject->kind == TOAD_TYPE_PARAMETER && subject->children &&
                       !ctx->returns->result && assignable(test, subject->children);
      for (toad_type_t *arm = test->next; arm && !ctx->failed; arm = arm->next) {
        toad_type_t one = *arm;
        one.next = NULL;
        if (!toad_type_needs_bindings(&one))
          tc_require(ctx, fn, &one, ctx->constant_result, "Constant return value");
        if (guaranteed) break;
      }
    }
    if (!ret && !generator && body->type == TOAD_NODE_BLOCK && body->data.block.count == 1) {
      toad_node_t *only = body->data.block.statements[0];
      if (only && only->type == TOAD_NODE_FLOW && only->data.flow.type == toad_TOKEN_RETURN)
        ret = async_body ? tc_promise(ctx, observed) : observed;
    }
  }
  ctx->returns = outer;
  ctx->constant_result = outer_result;
  ctx->async_body = outer_async;
  ctx->getter_body = outer_getter;
  ctx->generator = outer_generator;
  if (generator && !ret) ret = tc_new(ctx, TOAD_TYPE_NAME, async_body ? "AsyncGenerator" : "Generator");
  ctx->symbols = saved;
  toad_type_t *signature = tc_signature(ctx, args, count, ret);
  if (signature && !body_pass && !ctx->failed) tc_validate_guard(ctx, fn, ret, signature->children);
  return tc_generic_signature(ctx, signature, parameters);
}

static toad_type_t *tc_function(tc_t *ctx, toad_node_t *fn, int body_pass) {
  return tc_function_body(ctx, fn, body_pass, NULL, 0);
}

static toad_type_t *tc_sequence_element(tc_t *ctx, toad_type_t *sequence);

static toad_type_t *tc_mutable(tc_t *ctx, toad_type_t *value);

static toad_type_t *tc_spread_element(tc_t *ctx, toad_node_t *site, toad_type_t *sequence) {
  if (!sequence || named(sequence, "any") || named(sequence, "unknown")) return &any;
  if (sequence->kind == TOAD_TYPE_ARRAY || sequence->kind == TOAD_TYPE_TUPLE)
    return tc_sequence_element(ctx, sequence);
  if (named(sequence, "Generator")) return sequence->children;
  if (named(sequence, "string")) return &string_type;
  if (numeric(sequence) || named(sequence, "boolean") || named(sequence, "null"))
    tc_error(ctx, site, "A spread requires an iterable");
  return &any;
}

static void tc_infer(tc_t *ctx, toad_node_t *site, tc_generic_t *bindings,
                     toad_type_t *pattern, toad_type_t *actual) {
  if (!pattern || !actual || ctx->failed || named(actual, "any")) return;
  if (toad_type_reference(pattern) ||
      (toad_type_reference(actual) && pattern->kind != TOAD_TYPE_PARAMETER)) {
    if (toad_type_reference(pattern)) pattern = pattern->result;
    if (toad_type_reference(actual)) actual = actual->result;
    if (tc_revisits(ctx->inferring, pattern, actual)) return;
    tc_relation_t frame = {pattern, actual, ctx->inferring};
    ctx->inferring = &frame;
    tc_infer(ctx, site, bindings, pattern, actual);
    ctx->inferring = frame.outer;
    return;
  }
  if (pattern->qualifiers & TOAD_DEFERRED_TYPE) {
    tc_operator_t op = tc_operator(pattern);
    if (op == TC_PARTIAL || op == TC_REQUIRED || op == TC_NON_NULLABLE ||
        op == TC_PICK || op == TC_OMIT || op == TC_INTERSECTION)
      tc_infer(ctx, site, bindings, pattern->children, actual);
    return;
  }
  if (named(pattern, "@template") && actual->kind == TOAD_TYPE_LITERAL &&
      named(actual, "string") && tc_dependent(pattern)) {
    toad_type_t *captures = NULL;
    if (!tc_match_text(pattern, actual->literal.text, ctx, site, &captures, 0)) return;
    for (toad_type_t *p = captures; p && !ctx->failed; p = p->next) {
      toad_type_t param = {.kind = TOAD_TYPE_PARAMETER, .name = p->key,
                           .qualifiers = p->qualifiers & TOAD_CLASS_PARAMETER};
      toad_type_t *value = tc_item(ctx, p, NULL);
      if (!value) return;
      value->qualifiers &= ~TOAD_CLASS_PARAMETER;
      tc_infer(ctx, site, bindings, &param, value);
    }
    return;
  }
  if (pattern->kind == TOAD_TYPE_PARAMETER) {
    tc_generic_t *binding = tc_generic(bindings, pattern);
    if (binding && !binding->actual) {
      toad_type_t *constraint = tc_specialize(ctx, site, binding->next, binding->constraint);
      if (!(binding->preserve_tuple && actual->kind == TOAD_TYPE_TUPLE) &&
          !(binding->preserve_literal && actual->kind == TOAD_TYPE_LITERAL)) {
        toad_type_t *mutable = tc_mutable(ctx, actual);
        if (!constraint || assignable(constraint, mutable)) actual = mutable;
      }
      tc_require(ctx, site, constraint, actual, "Generic constraint");
      binding->actual = actual;
    }
    return;
  }
  if (pattern->kind == TOAD_TYPE_ARRAY && actual->kind == TOAD_TYPE_TUPLE) {
    tc_infer(ctx, site, bindings, pattern->children, tc_sequence_element(ctx, actual));
    return;
  }
  if (pattern->kind == TOAD_TYPE_UNION) {
    /* Match fixed alternatives first. In T | null, only the remaining
     * union contributes to T. An empty remainder must not prevent another
     * argument from inferring T or its declaration from supplying a default. */
    toad_type_t *hole = NULL;
    for (toad_type_t *p = pattern->children; p; p = p->next) {
      if (p->kind == TOAD_TYPE_PARAMETER && tc_generic(bindings, p)) {
        if (hole) { hole = NULL; break; }
        hole = p;
      }
    }
    if (hole) {
      tc_variants_t rest = {0};
      int union_input = actual->kind == TOAD_TYPE_UNION;
      for (toad_type_t *a = union_input ? actual->children : actual; a && !ctx->failed;
           a = union_input ? a->next : NULL) {
        int covered = 0;
        for (toad_type_t *p = pattern->children; p; p = p->next) {
          if (!tc_expand(ctx, site, 0)) return;
          if (p != hole && assignable(p, a)) { covered = 1; break; }
        }
        if (!covered) tc_variant(ctx, site, &rest, a);
      }
      if (rest.first) tc_infer(ctx, site, bindings, hole, tc_variants(ctx, &rest));
      else tc_generic(bindings, hole)->empty_candidate = 1;
      return;
    }
    for (toad_type_t *p = pattern->children; p; p = p->next)
      if (assignable(p, actual)) return;
    for (toad_type_t *p = pattern->children; p; p = p->next)
      if (p->kind == TOAD_TYPE_PARAMETER || p->kind == actual->kind)
        tc_infer(ctx, site, bindings, p, actual);
    return;
  }
  if (pattern->kind != actual->kind) return;
  if (pattern->kind == TOAD_TYPE_RECORD) {
    for (toad_type_t *p = pattern->children; p; p = p->next)
      tc_infer(ctx, site, bindings, p, tc_field(actual, p->key));
    return;
  }
  toad_type_t *a = actual->children;
  for (toad_type_t *p = pattern->children; p && a; p = p->next, a = a->next)
    tc_infer(ctx, site, bindings, p, a);
  if (pattern->kind == TOAD_TYPE_TUPLE && pattern->result && a) {
    toad_type_t remaining = {.kind = TOAD_TYPE_TUPLE, .name = "tuple",
                             .children = a, .result = actual->result};
    tc_infer(ctx, site, bindings, pattern->result, &remaining);
  } else tc_infer(ctx, site, bindings, pattern->result, actual->result);
}

static tc_generic_t *tc_local_parameter(tc_t *ctx, tc_generic_t *outer, const char *name,
                                         const toad_type_t *value) {
  tc_generic_t *entry = MEM_ALLOC(ctx->pool, tc_generic_t);
  if (!entry) {
    tc_error(ctx, NULL, "Cannot bind callable type parameters");
    return NULL;
  }
  *entry = (tc_generic_t){.name = name, .actual = value, .next = outer};
  return entry;
}

/* Evaluate only the selected arm. A projection such as T["value"] may
 * be valid on just that member of a distributive conditional. */
static void tc_substitute_condition(tc_t *ctx, const toad_node_t *site, tc_variants_t *out,
                                    tc_generic_t *bindings, toad_type_t *pattern,
                                    toad_type_t *value, unsigned depth) {
  if (!value || !tc_expand(ctx, site, depth)) return;
  toad_type_t *subject = pattern->children;
  int distribute = !!(pattern->qualifiers & TOAD_DISTRIBUTIVE_TYPE);
  if (distribute && named(value, "never")) return;
  if (distribute && value->kind == TOAD_TYPE_UNION) {
    for (toad_type_t *part = value->children; part && !ctx->failed; part = part->next) {
      tc_generic_t local = {.name = subject->name, .actual = part, .next = bindings,
                            .class_parameter = !!(subject->qualifiers & TOAD_CLASS_PARAMETER)};
      tc_substitute_condition(ctx, site, out,
                              subject->kind == TOAD_TYPE_PARAMETER ? &local : bindings,
                              pattern, tc_item(ctx, part, NULL), depth + 1);
    }
    return;
  }
  toad_type_t *test = tc_specialize(ctx, site, bindings, subject->next);
  if (!test || ctx->failed) return;
  toad_type_t *yes = subject->next->next, *no = yes->next;
  toad_type_t *names = pattern->result, *captures = NULL;
  int open = toad_type_needs_bindings(value) || toad_type_needs_bindings(test);
  int both = tc_either_branch(value, test);
  int matches = !open && (names ? tc_match_pattern(ctx, site, test, value, &captures, depth + 1)
                               : assignable(test, value));
  tc_generic_t *inner = bindings;
  if (open || matches || both) {
    for (toad_type_t *p = names; p && !ctx->failed; p = p->next) {
      toad_type_t *actual = tc_inferred_type(ctx, site, p, captures, open);
      inner = tc_local_parameter(ctx, inner, p->name, actual);
    }
  }
  if (open) {
    ++ctx->conditional_arm;
    toad_type_t *positive = tc_specialize(ctx, site, inner, yes);
    toad_type_t *negative = tc_specialize(ctx, site, bindings, no);
    --ctx->conditional_arm;
    tc_variant(ctx, site, out, tc_pending_condition(ctx, value, test, positive, negative,
                                                    names, distribute));
    return;
  }
  if (matches || both) tc_variant(ctx, site, out, tc_specialize(ctx, site, inner, yes));
  if (!matches || both) tc_variant(ctx, site, out, tc_specialize(ctx, site, bindings, no));
}

static toad_type_t *tc_specialize(tc_t *ctx, const toad_node_t *site, tc_generic_t *bindings,
                                  toad_type_t *pattern) {
  if (ctx->failed || !pattern) return NULL;
  if (!bindings) return pattern;
  if (!tc_expand(ctx, site, 0)) return NULL;
  if (toad_type_reference(pattern)) {
    toad_type_t *reference = tc_item(ctx, pattern, pattern->key);
    if (!reference) return NULL;
    toad_type_t **tail = &reference->children;
    for (toad_type_t *p = pattern->children; p; p = p->next) {
      *tail = tc_specialize(ctx, site, bindings, p);
      if (!*tail) return NULL;
      tail = &(*tail)->next;
    }
    *tail = NULL;
    const toad_type_path_t *ancestor = toad_type_parent(ctx->specializing, pattern->result);
    if (ancestor) reference->result = ancestor->copy;
    else {
      toad_type_t *target = tc_new(ctx, pattern->result->kind, pattern->result->name);
      if (!target) return NULL;
      toad_type_path_t frame = {pattern->result, target, ctx->specializing};
      ctx->specializing = &frame;
      toad_type_t *resolved = tc_specialize(ctx, site, bindings, pattern->result);
      ctx->specializing = frame.outer;
      if (!resolved || ctx->failed) return NULL;
      *target = *resolved;
      target->next = NULL;
      reference->result = target;
    }
    return reference;
  }
  if (pattern->kind == TOAD_TYPE_PARAMETER) {
    tc_generic_t *binding = tc_generic(bindings, pattern);
    if (!binding) return tc_item(ctx, pattern, pattern->key);
    const toad_type_t *actual = binding->actual;
    if (!actual) actual = tc_specialize(ctx, site, binding->next, binding->constraint);
    toad_type_t *type = tc_item(ctx, actual, pattern->key);
    if (type) {
      type->optional = pattern->optional;
      if (type->kind != TOAD_TYPE_PARAMETER) type->qualifiers &= ~TOAD_CLASS_PARAMETER;
      type->qualifiers |= pattern->qualifiers & ~TOAD_CLASS_PARAMETER;
    }
    return type;
  }
  if (named(pattern, "@mapped")) {
    toad_type_t *value = tc_mapped(ctx, site, pattern->children, bindings);
    if (!value) return NULL;
    value->key = pattern->key;
    value->optional = pattern->optional;
    value->qualifiers |= pattern->qualifiers & ~TOAD_DEFERRED_TYPE;
    return value;
  }
  if (named(pattern, "@conditional")) {
    tc_variants_t variants = {0};
    toad_type_t *source = tc_specialize(ctx, site, bindings, pattern->children);
    tc_substitute_condition(ctx, site, &variants, bindings, pattern, source, 1);
    toad_type_t *value = tc_variants(ctx, &variants);
    if (!value) return NULL;
    value->key = pattern->key;
    value->optional = pattern->optional;
    value->qualifiers |= pattern->qualifiers & ~(TOAD_DEFERRED_TYPE | TOAD_DISTRIBUTIVE_TYPE);
    return value;
  }
  toad_type_t *type = tc_item(ctx, pattern, pattern->key);
  if (!type) return NULL;
  /* An outer instantiation can specialize a method bound but cannot
   * replace its locally declared type variables, even on a name clash. */
  toad_type_t *locals = NULL, **last = &locals;
  for (toad_type_t *p = tc_signature_parameters(pattern); p && !ctx->failed; p = p->next) {
    if (!tc_expand(ctx, site, 0) || !(*last = tc_item(ctx, p, NULL))) return NULL;
    (*last)->children = tc_specialize(ctx, site, bindings, p->children);
    (*last)->result = tc_specialize(ctx, site, bindings, p->result);
    bindings = tc_local_parameter(ctx, bindings, p->name, *last);
    last = &(*last)->next;
  }
  toad_type_t **tail = &type->children;
  for (toad_type_t *p = pattern->children; p && !ctx->failed; p = p->next) {
    *tail = tc_specialize(ctx, site, bindings, p);
    if (!*tail) return NULL;
    tail = &(*tail)->next;
  }
  type->result = tc_specialize(ctx, site, bindings, pattern->result);
  if (locals && type->result) type->result->next = locals;
  if (tc_dependent(pattern) && !ctx->failed) {
    toad_type_t *value = named(type, "@template")
        ? tc_template(ctx, site, type->children)
        : tc_apply_resolved(ctx, site, type, tc_operator(type), type->children, type->result);
    if (!value) return NULL;
    value->key = pattern->key;
    value->optional = pattern->optional;
    value->qualifiers |= pattern->qualifiers & ~TOAD_DEFERRED_TYPE;
    return value;
  }
  return type;
}

static toad_node_t *tc_callable_body(toad_node_t *definition) {
  if (!definition) return NULL;
  switch (definition->type) {
  case TOAD_NODE_FUNCTION_DEFINITION:
  case TOAD_NODE_GENERATOR_FUNCTION:
  case TOAD_NODE_FUNCTION_EXPRESSION: return definition->data.func_def.body;
  case TOAD_NODE_METHOD: return definition->data.method.body;
  default: return NULL;
  }
}

/* Reflection has no call arguments from which to infer T. Remove the
 * declaration's own type variables using their bounds, in scope order. */
static toad_type_t *tc_reflect_binding(tc_t *ctx, const toad_node_t *site, tc_symbol_t *binding) {
  toad_node_t *body = tc_callable_body(binding->definition);
  toad_type_t *parameters = tc_signature_parameters(binding->type);
  if (!parameters && body) parameters = body->type_args;
  if (!parameters) return tc_item(ctx, binding->type, NULL);
  tc_generic_t *bindings = NULL;
  for (toad_type_t *p = parameters; p && !ctx->failed; p = p->next) {
    tc_generic_t *entry = MEM_ALLOC(ctx->pool, tc_generic_t);
    if (!entry) {
      tc_error(ctx, site, "Cannot resolve callable type parameters");
      return NULL;
    }
    toad_type_t *bound = tc_specialize(ctx, site, binding->receiver, p->children);
    bound = tc_specialize(ctx, site, bindings, bound);
    *entry = (tc_generic_t){.name = p->name, .actual = bound ? bound : &unknown_type,
                            .next = bindings};
    bindings = entry;
  }
  toad_type_t invocation = *binding->type;
  invocation.qualifiers &= ~TOAD_GENERIC_CALLABLE;
  return tc_specialize(ctx, site, bindings, &invocation);
}

static tc_generic_t *tc_class_argument(tc_t *ctx, const toad_node_t *site, tc_generic_t *bindings,
                                       const toad_type_t *formal, const toad_type_t *actual) {
  tc_generic_t *entry = MEM_ALLOC(ctx->pool, tc_generic_t);
  if (!entry) {
    tc_error(ctx, site, "Cannot bind class type arguments");
    return NULL;
  }
  *entry = (tc_generic_t){.name = formal->name, .actual = actual,
                          .class_parameter = 1, .next = bindings};
  return entry;
}

static tc_generic_t *tc_bind_class_args(tc_t *ctx, const toad_node_t *definition,
                                        const toad_type_t *actuals) {
  tc_generic_t *bindings = NULL;
  toad_type_t *formal = definition->type_args;
  for (; formal && actuals && !ctx->failed; formal = formal->next, actuals = actuals->next)
    bindings = tc_class_argument(ctx, definition, bindings, formal, actuals);
  if (formal || actuals)
    tc_error(ctx, definition, "Wrong number of type arguments for '%s'", definition->data.class_def.name);
  return bindings;
}

/* Only caller-owned scratch lists are extended. Runtime instance binding
 * requires a complete list, including defaults of inherited parameters. */
static toad_type_t *tc_class_arguments(tc_t *ctx, const toad_node_t *site,
                                        const toad_node_t *def, toad_type_t *actuals) {
  tc_generic_t *bindings = NULL;
  toad_type_t **arg = &actuals;
  const toad_type_t *p = def->type_args;
  for (; p && !ctx->failed; p = p->next, arg = &(*arg)->next) {
    if (!*arg && p->result)
      *arg = tc_item(ctx, tc_specialize(ctx, site, bindings, p->result), NULL);
    if (!*arg) break;
    if (p->children)
      tc_require_type_argument(ctx, site, tc_specialize(ctx, site, bindings, p->children),
                               *arg, "Generic constraint");
    if (p->next) bindings = tc_class_argument(ctx, site, bindings, p, *arg);
  }
  if (p || *arg)
    tc_error(ctx, site, "Wrong number of type arguments for '%s'", def->data.class_def.name);
  return actuals;
}

/* Resolve each inheritance step in the declaring class's parameter
 * scope. A derived class may rename, reorder or nest the base arguments. */
static toad_type_t *tc_base(tc_t *ctx, const toad_node_t *site, const toad_node_t *def,
                            const toad_type_t *object, unsigned depth) {
  toad_type_t *base = toad_class_base_type(def);
  if (!base || ctx->failed) return NULL;
  if (depth >= TC_MAX_DEPTH) {
    tc_error(ctx, site, "Circular or excessive class inheritance");
    return NULL;
  }
  if (!base->children || !def->type_args || !object->children)
    return tc_item(ctx, base, NULL);
  tc_generic_t *bindings = tc_bind_class_args(ctx, def, object->children);
  return tc_specialize(ctx, site, bindings, base);
}

static const toad_type_t *tc_as_base(tc_t *ctx, const toad_node_t *site,
                                    const toad_type_t *value, const char *name) {
  for (unsigned depth = 0; value && !ctx->failed; ++depth) {
    if (named(value, name)) return value;
    value = tc_base(ctx, site, tc_class(ctx, value->name), value, depth);
  }
  return NULL;
}

typedef struct tc_local_types_s {
  const toad_type_t *params;
  const struct tc_local_types_s *outer;
} tc_local_types_t;

static int tc_free_parameter(const toad_type_t *type, const tc_local_types_t *scope) {
  if (!type) return 0;
  if (type->kind == TOAD_TYPE_PARAMETER) {
    if (type->qualifiers & TOAD_CLASS_PARAMETER) return 1;
    for (const tc_local_types_t *s = scope; s; s = s->outer)
      for (const toad_type_t *p = s->params; p; p = p->next)
        if (named(p, type->name)) return 0;
    return 1;
  }
  if (named(type, "@mapped")) {
    const toad_type_t *param = type->children;
    tc_local_types_t key = {.params = param, .outer = scope};
    return tc_free_parameter(param->children, scope) ||
           tc_free_parameter(param->children->next, &key) || tc_free_parameter(param->result, &key);
  }
  if (named(type, "@conditional")) {
    const toad_type_t *value = type->children, *test = value->next, *yes = test->next;
    tc_local_types_t captures = {.params = type->result, .outer = scope};
    return tc_free_parameter(value, scope) || tc_free_parameter(test, scope) ||
           tc_free_parameter(yes, &captures) || tc_free_parameter(yes->next, scope);
  }
  tc_local_types_t inner = {.params = tc_signature_parameters(type), .outer = scope};
  if (inner.params) {
    scope = &inner;
    for (const toad_type_t *p = inner.params; p; p = p->next)
      if (tc_free_parameter(p->children, scope) || tc_free_parameter(p->result, scope)) return 1;
  }
  for (const toad_type_t *p = type->children; p; p = p->next)
    if (tc_free_parameter(p, scope)) return 1;
  return !toad_type_reference(type) && tc_free_parameter(type->result, scope);
}

int toad_type_needs_bindings(const toad_type_t *type) {
  for (; type; type = type->next)
    if (tc_free_parameter(type, NULL)) return 1;
  return 0;
}

static tc_generic_t *tc_bound_arguments(tc_t *ctx, const toad_type_t *args) {
  tc_generic_t *bindings = NULL;
  for (const toad_type_t *p = args; p; p = p->next) {
    tc_generic_t *entry = MEM_ALLOC(ctx->pool, tc_generic_t);
    if (!entry || !p->key) {
      tc_error(ctx, NULL, "Cannot bind generic arguments");
      return NULL;
    }
    *entry = (tc_generic_t){.name = p->key, .actual = p,
                            .class_parameter = !!(p->qualifiers & TOAD_CLASS_PARAMETER),
                            .next = bindings};
    bindings = entry;
  }
  return bindings;
}

/* Alpha-rename both parameter lists onto the same placeholders. The
 * implementation must admit every type allowed by the declared bound.
 * Only its caller chooses the defaults, so those may differ. */
static int tc_generic_compatible(tc_t *ctx, const toad_type_t *want, const toad_type_t *got,
                                 const toad_type_t *required, const toad_type_t *received) {
  toad_type_t *a = tc_signature_parameters(want), *b = tc_signature_parameters(got);
  tc_generic_t *left = tc_bound_arguments(ctx, required);
  tc_generic_t *right = tc_bound_arguments(ctx, received);
  for (; a && b && !ctx->failed; a = a->next, b = b->next) {
    toad_type_t *bound = tc_specialize(ctx, NULL, left, a->children);
    toad_type_t *accepted = tc_specialize(ctx, NULL, right, b->children);
    if (accepted && !assignable(accepted, bound ? bound : &unknown_type)) return 0;
    toad_type_t *param = bound;
    if (!param || param->kind != TOAD_TYPE_LITERAL) {
      param = tc_new(ctx, TOAD_TYPE_PARAMETER, a->name);
      if (!param) return 0;
      param->children = bound;
    }
    left = tc_local_parameter(ctx, left, a->name, param);
    right = tc_local_parameter(ctx, right, b->name, param);
  }
  if (a || b || ctx->failed) return 0;
  toad_type_t contract = *want, actual = *got;
  contract.qualifiers &= ~TOAD_GENERIC_CALLABLE;
  actual.qualifiers &= ~TOAD_GENERIC_CALLABLE;
  toad_type_t *lhs = tc_specialize(ctx, NULL, left, &contract);
  toad_type_t *rhs = tc_specialize(ctx, NULL, right, &actual);
  return !ctx->failed && lhs && rhs && assignable(lhs, rhs);
}

static int tc_compare_generics(const toad_type_t *want, const toad_type_t *got,
                                const toad_type_t *required, const toad_type_t *received) {
  if (!tc_signature_parameters(got)) return 0;
  mem_pool_t scratch;
  if (mem_init(&scratch, 0) != 0) return 0;
  tc_t ctx = {.pool = &scratch};
  int ok = tc_generic_compatible(&ctx, want, got, required, received);
  mem_destroy(&scratch);
  return ok;
}

/* A closure and its caller can carry distinct substitutions. Resolve each
 * side against the scope that owns it before comparing the signatures. */
static int tc_compare_projections(const toad_type_t *want, const toad_type_t *got,
                                  const toad_type_t *required, const toad_type_t *received) {
  mem_pool_t scratch;
  if (mem_init(&scratch, 0) != 0) return 0;
  tc_t ctx = {.pool = &scratch};
  if (required && tc_dependent(want)) {
    toad_type_t item = *want;
    want = tc_specialize(&ctx, NULL, tc_bound_arguments(&ctx, required), &item);
    required = NULL;
  }
  if (received && tc_dependent(got)) {
    toad_type_t item = *got;
    got = tc_specialize(&ctx, NULL, tc_bound_arguments(&ctx, received), &item);
    received = NULL;
  }
  int ok = !ctx.failed && want && got && assignable_in(want, got, required, received);
  mem_destroy(&scratch);
  return ok;
}

/* A call can forward T, T[] or another generic instance. Only the final
 * concrete tree can escape the caller. Never copy the caller's scope or
 * leave a reference to its AST inside the new object or suspended frame. */
toad_type_t *toad_copy_type_arguments(const toad_type_t *types, toad_env_t *caller,
                                      mem_pool_t *arena) {
  if (!toad_type_needs_bindings(types)) return toad_type_copy(types, arena);
  /* A single forwarded parameter already has an owned, concrete tree.
   * Copy only that argument, never its siblings in the enclosing scope. */
  if (!types->next && types->kind == TOAD_TYPE_PARAMETER) {
    const toad_type_t *source = type_argument(types, toad_env_type_arguments(caller));
    if (!source) return NULL;
    toad_type_t value = *source;
    value.next = NULL;
    value.key = types->key;
    value.optional = types->optional;
    value.qualifiers = (value.qualifiers | types->qualifiers) & ~TOAD_CLASS_PARAMETER;
    return toad_type_copy(&value, arena);
  }
  mem_pool_t scratch;
  if (mem_init(&scratch, 0) != 0) return NULL;
  tc_t ctx = {.pool = &scratch, .syntax = arena};
  tc_generic_t *bindings = tc_bound_arguments(&ctx, toad_env_type_arguments(caller));
  toad_type_t *result = NULL, **tail = &result;
  for (const toad_type_t *p = types; !ctx.failed && p; p = p->next) {
    toad_type_t item = *p;
    item.next = NULL;
    toad_type_t *resolved = tc_specialize(&ctx, NULL, bindings, &item);
    if (!resolved || toad_type_needs_bindings(resolved) ||
        !(*tail = tc_persist(&ctx, NULL, resolved))) {
      ctx.failed = 1;
      break;
    }
    (*tail)->qualifiers &= ~TOAD_CLASS_PARAMETER;
    tail = &(*tail)->next;
  }
  mem_destroy(&scratch);
  return ctx.failed ? NULL : result;
}

static int tc_requires_projection(const toad_type_t *type) {
  if (!type || type->kind == TOAD_TYPE_PARAMETER) return 0;
  if (tc_dependent(type)) return 1;
  for (const toad_type_t *p = type->children; p; p = p->next)
    if (tc_requires_projection(p)) return 1;
  return !toad_type_reference(type) && tc_requires_projection(type->result);
}

/* A single required field or a closed conditional arm already exists
 * in a retained argument or definition. Select it before allocating a
 * scratch specialization tree. A union, capture or dependent arm still
 * requires the full substitution and expansion budgets. */
static const toad_type_t *tc_selected_operand(const toad_type_t *type, toad_env_t *env) {
  if (type->kind != TOAD_TYPE_NAME || !type->children ||
      type->children->kind != TOAD_TYPE_PARAMETER) return NULL;
  const toad_type_t *arguments = toad_env_type_arguments(env);
  const toad_type_t *source = type_argument(type->children, arguments);
  if (!source || source->kind == TOAD_TYPE_UNION || named(source, "any") ||
      named(source, "never")) return NULL;
  const toad_type_t *item;
  if (named(type, "@index")) {
    const toad_type_t *key = type->result;
    if (key && key->kind == TOAD_TYPE_PARAMETER) key = type_argument(key, arguments);
    if (!key || key->kind != TOAD_TYPE_LITERAL) return NULL;
    item = tc_index_item(source, key);
  } else if (named(type, "@conditional") && !type->result) {
    const toad_type_t *test = type->children->next;
    if (tc_free_parameter(test, NULL)) return NULL;
    item = assignable(test, source) ? test->next : test->next->next;
    if (item->kind == TOAD_TYPE_PARAMETER) {
      if (item->qualifiers & TOAD_READONLY_ITEMS) return NULL;
      item = type_argument(item, arguments);
    }
  } else return NULL;
  if (!item || item->optional || item->kind == TOAD_TYPE_UNION ||
      tc_free_parameter(item, NULL)) return NULL;
  return item;
}

/* Bind once in the receiving frame. A suspended generator keeps that
 * frame alive, while an escaping local takes its own copy in store_contract.
 * Ordinary parameters keep their existing borrowed representation. */
const toad_type_t *toad_bind_contract(const toad_type_t *type, toad_env_t *env, mem_pool_t *arena,
                                       toad_type_t *view) {
  if (!tc_requires_projection(type)) return type;
  const toad_type_t *selected = tc_selected_operand(type, env);
  toad_type_t single = selected ? *selected : *type;
  single.next = NULL;
  if (!selected) return toad_copy_type_arguments(&single, env, arena);
  single.key = type->key;
  single.optional = type->optional;
  single.qualifiers &= ~(TC_FIELD_ACCESS | TOAD_CLASS_PARAMETER);
  single.qualifiers |= type->qualifiers & ~(TOAD_DEFERRED_TYPE | TOAD_DISTRIBUTIVE_TYPE);
  if (view) {
    *view = single;
    return view;
  }
  return toad_type_copy(&single, arena);
}

toad_type_t *toad_specialize_instance_types(toad_instance_t *instance, const toad_class_t *owner,
                                            toad_type_t *arguments, toad_type_t *declarations,
                                            toad_type_t **parent_arguments, toad_env_t *env) {
  toad_node_t *definition = toad_class_type_definition(owner);
  char message[256] = {0};
  tc_t ctx = {.pool = instance->arena, .env = env, .error = message, .error_size = sizeof(message)};
  tc_generic_t *bindings = tc_bind_class_args(&ctx, definition, arguments);
  if (!ctx.failed) {
    /* The argument copy has no dependency on the construction site's AST.
     * Parameter names are borrowed from the retained class definition. */
    const toad_type_t *param = definition->type_args;
    for (toad_type_t *arg = arguments; arg; arg = arg->next, param = param->next) {
      arg->key = param->name;
      arg->qualifiers |= TOAD_CLASS_PARAMETER;
    }
    toad_type_t *type = tc_specialize(&ctx, definition, bindings, declarations);
    toad_type_t *base = toad_class_base_type(definition);
    if (base && base->children && !ctx.failed) {
      toad_type_t *resolved = tc_specialize(&ctx, definition, bindings, base);
      if (resolved && tc_charge_copy(&ctx, resolved->children, 1))
        *parent_arguments = resolved->children;
      else tc_error(&ctx, definition, "Base class type expansion limit exceeded");
    }
    if (!ctx.failed && type) return type;
  }
  throw_error(env, definition, "%s", *message ? message : "Cannot specialize instance");
  return NULL;
}

static void tc_call_argument(tc_t *ctx, toad_node_t *site, tc_generic_t *bindings,
                             toad_type_t **param, toad_type_t *value) {
  toad_type_t *expected = *param;
  if (!expected) {
    tc_error(ctx, site, "Too many arguments");
    return;
  }
  toad_type_t *want = expected->optional == 2 ? expected->children : expected;
  if (bindings) {
    tc_infer(ctx, site, bindings, want, value);
    want = tc_specialize(ctx, site, bindings, want);
  }
  tc_require(ctx, site, want, value, expected->key ? expected->key : "Argument");
  if (expected->optional != 2) *param = expected->next;
}

static toad_type_t *tc_filter(tc_t *ctx, toad_type_t *type, const char *key,
                              const toad_type_t *literal, const char *kind, int selected);

/* Resolve omitted parameters after inference, in declaration order.
 * With an explicit type list, omitted trailing defaults are fixed before
 * checking the value arguments. A method can also refer to class types. */
static void tc_default_argument(tc_t *ctx, toad_node_t *node, tc_generic_t *binding,
                                tc_generic_t *receiver, toad_type_t *value) {
  if (!binding->actual) {
    value = tc_specialize(ctx, node, receiver, value);
    binding->actual = tc_specialize(ctx, node, binding->next, value);
  }
  toad_type_t *constraint = tc_specialize(ctx, node, binding->next, binding->constraint);
  tc_require(ctx, node, constraint, binding->actual, "Generic constraint");
}

/* A tuple used through T[K] must retain its positions. A literal used as
 * a template hole must survive until the complete call has been checked.
 * Other inferred mutable arguments retain their usual widening rules. */
static void tc_projection_inputs(tc_generic_t *bindings, const toad_type_t *type) {
  if (!type || type->kind == TOAD_TYPE_PARAMETER) return;
  if ((named(type, "@index") || named(type, "@keyof") || named(type, "@conditional")) &&
      type->children && type->children->kind == TOAD_TYPE_PARAMETER) {
    tc_generic_t *source = tc_generic(bindings, type->children);
    if (source) {
      source->preserve_tuple = 1;
      if (named(type, "@conditional")) source->preserve_literal = 1;
    }
  }
  for (const toad_type_t *p = type->children; p; p = p->next) {
    if (p->kind == TOAD_TYPE_PARAMETER && (named(type, "@template") || tc_case_kind(type))) {
      tc_generic_t *part = tc_generic(bindings, p);
      if (part) part->preserve_literal = 1;
    } else tc_projection_inputs(bindings, p);
  }
  if (!toad_type_reference(type)) tc_projection_inputs(bindings, type->result);
}

static void tc_narrow(tc_t *ctx, const toad_node_t *condition, int selected);
static void tc_guard_flow(tc_t *ctx, const toad_node_t *site, const toad_type_t *claim,
                          toad_node_t *const *args, size_t count, int selected);

static toad_type_t *tc_check_call(tc_t *ctx, toad_node_t *node, toad_type_t *signature,
                                 toad_node_t *definition, toad_node_t **args, size_t count,
                                 tc_generic_t *receiver, toad_type_t *const *hints) {
  int nullable = signature && signature->kind == TOAD_TYPE_UNION &&
                 assignable(signature, &null_type);
  if (nullable) {
    if (!node->optional_chain) tc_error(ctx,node,"Cannot call a possibly null value");
    signature = tc_filter(ctx,signature,NULL,&null_type,NULL,0);
  }
  if (signature && (numeric(signature) || named(signature,"boolean") ||
                    named(signature,"string") || (named(signature,"null") && !node->optional_chain) ||
                    signature->kind == TOAD_TYPE_ARRAY || signature->kind == TOAD_TYPE_TUPLE))
    tc_error(ctx,node,"Type '%s' is not callable",describe_type(signature));
  int constructor = definition && definition->type == TOAD_NODE_CLASS_DEF;
  toad_node_t *body = tc_callable_body(definition);
  toad_type_t *param = constructor ? definition->type_args : tc_signature_parameters(signature);
  if (!param && body) param = body->type_args;
  toad_type_t *given = node->type_args;
  toad_type_t *defaults = NULL;
  if (given && signature && !param) tc_error(ctx, node, "Call does not take type arguments");
  tc_generic_t *bindings = NULL;
  for (; param && !ctx->failed; param = param->next) {
    tc_generic_t *binding = MEM_ALLOC(ctx->pool, tc_generic_t);
    if (!binding) {
      tc_error(ctx, node, "Out of memory inferring type arguments");
      return NULL;
    }
    *binding = (tc_generic_t){.name = param->name, .class_parameter = constructor, .next = bindings};
    binding->constraint = tc_specialize(ctx, node, receiver, param->children);
    if (bindings && given)
      binding->constraint = tc_specialize(ctx, node, bindings, binding->constraint);
    bindings = binding;
    if (given) {
      binding->actual = tc_resolve(ctx, node, given);
      tc_require(ctx, node, binding->constraint, binding->actual, "Generic constraint");
      given = given->next;
    } else if (param->result) {
      if (node->type_args) tc_default_argument(ctx, node, binding, receiver, param->result);
      else if (!defaults) defaults = param;
    } else if (node->type_args) tc_error(ctx, node, "Incorrect number of type arguments");
  }
  if (given && bindings) tc_error(ctx, node, "Incorrect number of type arguments");
  if (bindings && !node->type_args) tc_projection_inputs(bindings, signature);
  toad_type_t *expected =
      signature && signature->kind == TOAD_TYPE_CALLABLE ? signature->children : NULL;
  int typed = signature && signature->kind == TOAD_TYPE_CALLABLE && signature->result;
  for (toad_type_t *p = expected; p; p = p->next)
    if (!named(p, "any")) typed = 1;
  int unknown_length = 0;
  for (size_t i = 0; i < count && !ctx->failed; ++i) {
    if (hints) {
      /* A sequence passes only the callback's declared prefix. Never
       * visit the callback expression again for each synthetic argument. */
      if (!expected) break;
      tc_call_argument(ctx, node, bindings, &expected, hints[i]);
      continue;
    }
    toad_type_t *value = tc_contextual(ctx, args[i], bindings || unknown_length ? NULL : expected);
    if (!typed || (unknown_length && (!expected || expected->optional != 2))) continue;
    if (args[i]->type != TOAD_NODE_SPREAD) {
      tc_call_argument(ctx, args[i], bindings, &expected, value);
    } else if (value && value->kind == TOAD_TYPE_TUPLE) {
      for (toad_type_t *p = value->children; p && !ctx->failed; p = p->next) {
        if (p->optional && expected && !expected->optional && i + 1 == count)
          tc_error(ctx, args[i], "Optional tuple element cannot supply a required argument");
        tc_call_argument(ctx, args[i], bindings, &expected, p);
      }
      if (value->result && !ctx->failed) {
        if (expected && expected->optional == 2)
          tc_call_argument(ctx, args[i], bindings, &expected, toad_tuple_tail(value));
        unknown_length = 1;
      }
    } else {
      toad_type_t *element = tc_spread_element(ctx, args[i], value);
      /* For a source of unknown length, the call frame checks actual arity.
       * A homogeneous rest parameter still constrains every subsequent item. */
      if (expected) {
        toad_type_t *candidate = expected;
        tc_call_argument(ctx, args[i], bindings, &candidate, element);
      }
      unknown_length = 1;
    }
  }
  if (typed && !unknown_length) {
    for (; expected; expected = expected->next)
      if (!expected->optional)
        tc_error(ctx, node, "Missing required argument '%s'", expected->key ? expected->key : "");
  }
  if (bindings && signature && !ctx->failed) {
    for (toad_type_t *p = defaults; p && !ctx->failed; p = p->next) {
      tc_generic_t *binding = tc_generic(bindings, p);
      if (!binding) {
        tc_error(ctx, node, "Missing generic parameter '%s'", p->name);
        return NULL;
      }
      tc_default_argument(ctx, node, binding, receiver, p->result);
    }
    for (tc_generic_t *p = bindings; p; p = p->next)
      if (p->empty_candidate && !p->actual && !p->constraint) p->actual = &never_type;
    if (constructor)
      for (tc_generic_t *p = bindings; p; p = p->next)
        if (!p->actual && !p->constraint)
          tc_error(ctx, node, "Cannot infer class type parameter '%s'", p->name);
    if (ctx->failed) return NULL;
    toad_type_t invocation = *signature;
    invocation.qualifiers &= ~TOAD_GENERIC_CALLABLE;
    signature = tc_specialize(ctx, node, bindings, &invocation);
    if (ctx->failed || !signature) return NULL;
    if (constructor || node->type_args) {
      node->annotation = tc_persist(ctx, node, signature);
      if (!node->annotation) tc_error(ctx, node, "Out of memory storing a generic call");
    }
    if (!constructor && !ctx->failed) {
      /* Keep the arguments independently of the result. A generic factory
       * may use T only inside its body or inside a returned closure. */
      toad_type_t *concrete = NULL;
      for (tc_generic_t *p = bindings; p; p = p->next) {
        const toad_type_t *actual = p->actual;
        if (!actual) actual = tc_specialize(ctx, node, p->next, p->constraint);
        toad_type_t *type = tc_item(ctx, actual, p->name);
        if (!type) return NULL;
        type->next = concrete;
        concrete = type;
      }
      node->type_args = tc_persist(ctx, node, concrete);
      if (!node->type_args) tc_error(ctx, node, "Cannot retain call type arguments");
    }
  }
  if (toad_ambient_signature(signature) && !node->annotation && !ctx->failed && !hints) {
    node->annotation = tc_persist(ctx, node, tc_item(ctx, signature, NULL));
    if (!node->annotation) tc_error(ctx, node, "Cannot retain a declared function signature");
  }
  toad_type_t *result = signature ? signature->result : NULL;
  if (toad_is_assertion(result)) {
    if (!ctx->failed && !hints && !nullable && !node->optional_chain)
      tc_guard_flow(ctx, node, result, args, count, 1);
    result = &void_type;
  } else if (!hints && toad_is_predicate(result) && !ctx->failed) {
    if (!node->annotation && !nullable)
      node->annotation = tc_persist(ctx, node, tc_item(ctx, signature, NULL));
    result = &boolean;
  }
  return nullable ? tc_union(ctx,result,&null_type) : result;
}

static toad_type_t *tc_call_bound(tc_t *ctx, toad_node_t *node, toad_type_t *signature,
                                 toad_node_t *definition, toad_node_t **args, size_t count,
                                 tc_generic_t *receiver) {
  return tc_check_call(ctx, node, signature, definition, args, count, receiver, NULL);
}

static toad_type_t *tc_call(tc_t *ctx, toad_node_t *node, toad_type_t *signature,
                            toad_node_t *definition, toad_node_t **args, size_t count) {
  return tc_call_bound(ctx, node, signature, definition, args, count, NULL);
}

static toad_type_t *tc_union(tc_t *ctx, toad_type_t *a, toad_type_t *b) {
  if (!a || !b) return NULL;
  /* any is assignable both ways. Union order must not narrow it to null
   * (or another concrete type) when it appears in the second branch. */
  if (named(b, "any")) return b;
  if (assignable(a, b)) return a;
  if (assignable(b, a)) return b;
  toad_type_t *out = tc_new(ctx, TOAD_TYPE_UNION, "union");
  if (!out) return NULL;
  out->children = tc_item(ctx, a, NULL);
  if (out->children) out->children->next = tc_item(ctx, b, NULL);
  return out;
}

/* A branch changes the visible symbol only in its own scope. An unknown
 * or non-literal tag can belong to either branch and must not be discarded. */
static toad_type_t *tc_filter(tc_t *ctx, toad_type_t *type, const char *key,
                              const toad_type_t *literal, const char *kind, int selected) {
  if (type->kind == TOAD_TYPE_UNION) {
    toad_type_t *out = NULL;
    for (toad_type_t *p = type->children; p; p = p->next) {
      toad_type_t *item = tc_filter(ctx, p, key, literal, kind, selected);
      if (item) out = out ? tc_union(ctx, out, item) : item;
    }
    return out;
  }
  toad_type_t *part = key ? tc_field(type, key) : type;
  if (!part || named(part, "any") || named(part, "unknown")) return type;
  int matches;
  if (kind) {
    matches = named(part, kind);
    if (!strcmp(kind, "bool")) matches = named(part, "boolean");
    if (!strcmp(kind, "number") && named(part, "float")) matches = 1;
    /* A declared number can hold either numeric tag. The opposite
     * branch of a floating point tag check still admits integers. */
    if (part->kind == TOAD_TYPE_NAME && named(part, "number")) {
      if (!strcmp(kind, "int64")) return selected && !key ? &integer : type;
      if (!strcmp(kind, "number")) return !selected && !key ? &integer : type;
    }
  } else if (part->kind == TOAD_TYPE_LITERAL) {
    matches = same_literal(part, literal);
  } else if (named(part, "null") || named(literal, "null")) {
    matches = named(part, "null") && named(literal, "null");
  } else {
    return !selected || assignable(part, literal) ? type : NULL;
  }
  return matches == selected || (!selected && part->optional) ? type : NULL;
}

/* Proving a member is present applies to this binding and branch only.
 * The declared record and any shared recursive target remain unchanged. */
static void tc_present_member(tc_t *ctx, tc_symbol_t *sym, toad_type_t *record, const char *key) {
  toad_type_t *field = tc_field(record, key);
  if (!field || (!field->optional && field->kind != TOAD_TYPE_UNION && !toad_type_reference(field)))
    return;
  toad_type_t *value = tc_shape(ctx, field);
  if (!value || named(value, "null")) return;
  if (value->kind == TOAD_TYPE_UNION)
    value = tc_filter(ctx, value, NULL, &null_type, NULL, 0);
  else if (!field->optional) return;
  if (!value) return;
  toad_type_t *view = tc_item(ctx, record, NULL);
  if (!view) return;
  toad_type_t **tail = &view->children;
  for (toad_type_t *p = record->children; p; p = p->next) {
    *tail = tc_item(ctx, p == field ? value : p, p->key);
    if (!*tail) return;
    if (p == field) {
      (*tail)->optional = 0;
      (*tail)->qualifiers |= p->qualifiers & TC_FIELD_ACCESS;
    }
    tail = &(*tail)->next;
  }
  tc_flow(ctx, sym, view, 0);
}

/* An assignment to a narrowed field still accepts its full declared
 * type. Discard the proof after the right-hand side has been checked. */
static toad_type_t *tc_restore_member(tc_t *ctx, const toad_node_t *receiver,
                                      toad_type_t *visible, const char *key) {
  if (!receiver || receiver->type != TOAD_NODE_VARIABLE || !visible ||
      visible->kind != TOAD_TYPE_RECORD) return visible;
  tc_symbol_t *sym = tc_find(ctx, receiver->data.variable.name, 0);
  if (!sym || !sym->binding || sym->type != visible) return visible;
  toad_type_t *original = tc_shape(ctx, tc_write_type(sym));
  if (!original || original->kind != TOAD_TYPE_RECORD) return visible;
  if (key) {
    toad_type_t *field = tc_field(original, key);
    if (!field || (!field->optional && field->kind != TOAD_TYPE_UNION &&
                   !toad_type_reference(field))) return visible;
  }
  tc_flow(ctx, sym, original, 1);
  return original;
}

static void tc_refine(tc_t *ctx, const toad_node_t *left, const toad_type_t *literal, int selected) {
  if (!left || !literal) return;
  const char *name = NULL, *key = NULL, *kind = NULL;
  if (left->type == TOAD_NODE_VARIABLE) {
    name = left->data.variable.name;
  } else if (left->type == TOAD_NODE_MEMBER_ACCESS && left->data.member_access.object &&
             left->data.member_access.object->type == TOAD_NODE_VARIABLE) {
    name = left->data.member_access.object->data.variable.name;
    key = left->data.member_access.member;
  } else if (left->type == TOAD_NODE_INDEX && left->data.index_access.array &&
             left->data.index_access.array->type == TOAD_NODE_VARIABLE &&
             left->data.index_access.index->type == TOAD_NODE_STRING) {
    name = left->data.index_access.array->data.variable.name;
    key = left->data.index_access.index->data.string.value.data;
  } else if (left->type == TOAD_NODE_FUNCTION_CALL && left->data.function.name &&
             !strcmp(left->data.function.name, "typeof") && left->data.function.arg_count == 1 &&
             left->data.function.args[0]->type == TOAD_NODE_VARIABLE && named(literal, "string")) {
    if (memchr(literal->literal.text.data, 0, literal->literal.text.len)) return;
    name = left->data.function.args[0]->data.variable.name;
    kind = literal->literal.text.data;
  }
  tc_symbol_t *sym = tc_find(ctx, name, 0);
  if (!sym || !sym->type) return;
  if (selected && kind && named(sym->type, "unknown")) {
    toad_type_t *match = NULL;
    if (!strcmp(kind, "string")) match = &string_type;
    else if (!strcmp(kind, "number")) match = &number;
    else if (!strcmp(kind, "int64")) match = &integer;
    else if (!strcmp(kind, "bool")) match = &boolean;
    else if (!strcmp(kind, "null")) match = &null_type;
    tc_flow(ctx, sym, match, 0);
    return;
  }
  toad_type_t *visible = tc_shape(ctx, sym->type);
  if (key && visible && visible->kind == TOAD_TYPE_RECORD && selected != named(literal, "null")) {
    tc_present_member(ctx, sym, visible, key);
    return;
  }
  if (!visible || visible->kind != TOAD_TYPE_UNION) return;
  toad_type_t *narrow = tc_filter(ctx, visible, key, literal, kind, selected);
  if (narrow) tc_flow(ctx, sym, narrow, 0);
}

static void tc_predicate_parts(tc_t *ctx, const toad_node_t *site, tc_variants_t *out,
                               const toad_type_t *type, const toad_type_t *claim, int selected) {
  if (type->kind == TOAD_TYPE_UNION) {
    for (const toad_type_t *p = type->children; p && !ctx->failed; p = p->next)
      tc_predicate_parts(ctx, site, out, p, claim, selected);
  } else if (named(type, "unknown") || named(type, "any")) {
    tc_variant(ctx, site, out, selected ? claim : type);
  } else if (assignable(claim, type)) {
    if (selected) tc_variant(ctx, site, out, type);
  } else if (!selected) {
    tc_variant(ctx, site, out, type);
  } else if (assignable(type, claim)) {
    tc_variant(ctx, site, out, claim);
  }
}

static void tc_guard_flow(tc_t *ctx, const toad_node_t *site, const toad_type_t *claim,
                          toad_node_t *const *args, size_t count, int selected) {
  size_t index = (size_t)claim->result->literal.integer;
  if (index >= count || !args || !args[index]) return;
  for (size_t i = 0; i <= index; ++i)
    if (!args[i] || args[i]->type == TOAD_NODE_SPREAD) return;
  /* Later arguments run after the subject was evaluated. Calls, writes
   * or property getters can already have replaced the caller's value. */
  for (size_t i = index + 1; i < count; ++i) {
    if (!args[i]) return;
    switch (args[i]->type) {
    case TOAD_NODE_VARIABLE: case TOAD_NODE_THIS: case TOAD_NODE_NULL:
    case TOAD_NODE_NUMBER: case TOAD_NODE_INTEGER: case TOAD_NODE_STRING: break;
    default: return;
    }
  }
  if (!claim->children) {
    tc_narrow(ctx, args[index], 1);
    return;
  }
  if (args[index]->type != TOAD_NODE_VARIABLE) return;
  tc_symbol_t *sym = tc_find(ctx, args[index]->data.variable.name, 0);
  if (!sym || !sym->type) return;
  tc_variants_t out = {0};
  tc_predicate_parts(ctx, site, &out, sym->type, claim->children, selected);
  tc_flow(ctx, sym, tc_variants(ctx, &out), 0);
}

static void tc_narrow(tc_t *ctx, const toad_node_t *condition, int selected) {
  if (!condition) return;
  if (condition->type == TOAD_NODE_FUNCTION_CALL || condition->type == TOAD_NODE_INVOKE ||
      condition->type == TOAD_NODE_MEMBER_CALL) {
    if (!condition->annotation || !toad_is_predicate(condition->annotation->result) ||
        condition->optional_chain) return;
    int member = condition->type == TOAD_NODE_MEMBER_CALL;
    tc_guard_flow(ctx, condition, condition->annotation->result,
                  member ? condition->data.member_call.args : condition->data.function.args,
                  member ? condition->data.member_call.arg_count : condition->data.function.arg_count,
                  selected);
    return;
  }
  if (condition->type == TOAD_NODE_VARIABLE && selected) {
    tc_refine(ctx, condition, &null_type, 0);
    return;
  }
  if (condition->type == TOAD_NODE_MEMBER_ACCESS || condition->type == TOAD_NODE_INDEX) {
    toad_type_t truth = {.kind = TOAD_TYPE_LITERAL, .name = "boolean", .literal.integer = 1};
    tc_refine(ctx, condition, &truth, selected);
    return;
  }
  if (condition->type != TOAD_NODE_BINARY_OP) return;
  int op = condition->data.binary.op;
  const toad_node_t *left = condition->data.binary.left;
  const toad_node_t *right = condition->data.binary.right;
  if (op == toad_TOKEN_NOT) {
    tc_narrow(ctx, right, !selected);
    return;
  }
  if ((op == toad_TOKEN_AND && selected) || (op == toad_TOKEN_OR && !selected)) {
    tc_narrow(ctx, left, selected);
    tc_narrow(ctx, right, selected);
    return;
  }
  if (op != toad_TOKEN_STRICT_EQ && op != toad_TOKEN_EQ && op != toad_TOKEN_STRICT_NE &&
      op != toad_TOKEN_NE) return;
  if (op == toad_TOKEN_NE || op == toad_TOKEN_STRICT_NE) selected = !selected;
  toad_type_t *literal = tc_literal(ctx, right);
  if (literal) tc_refine(ctx, left, literal, selected);
  else tc_refine(ctx, right, tc_literal(ctx, left), selected);
}

static void tc_enum_members(tc_t *ctx, toad_node_t *decl, const char *name,
                            toad_type_t *members) {
  size_t prefix = strlen(name);
  for (toad_type_t *item = members->children; item; item = item->next) {
    size_t length = strlen(item->key), bytes;
    if (!toad_size_add(prefix, length, &bytes) || !toad_size_add(bytes, 2, &bytes)) {
      tc_error(ctx, decl, "Enum member name too long");
      return;
    }
    char *key = mem_alloc(ctx->pool, bytes);
    if (!key) {
      tc_error(ctx, decl, "Out of memory resolving enum member");
      return;
    }
    memcpy(key, name, prefix);
    key[prefix] = '.';
    memcpy(key + prefix + 1, item->key, length + 1);
    tc_bind(ctx, key, item, decl, 1);
  }
}

/* Parameter-only annotations in ordinary classes are runtime overload
 * selectors (including native map/list tags). A declared result or type
 * parameter gives the call site a static contract as well. */
static int tc_method_contract(const toad_node_t *body) {
  return body && (body->type_args || body->annotation ||
                  (body->type == TOAD_NODE_BLOCK && body->data.block.is_generator));
}

static int tc_has_class_signatures(const toad_node_t *def) {
  if (def->data.class_def.is_interface) return 0;
  const toad_type_t *base = toad_class_base_type(def);
  if (def->type_args || (base && base->children)) return 1;
  for (size_t i = 0; i < def->data.class_def.method_count; ++i) {
    toad_node_t *item = def->data.class_def.methods[i];
    if (item->type == TOAD_NODE_METHOD && !toad_accessor_kind(item->data.method.name) &&
        (item->type_args || tc_method_contract(item->data.method.body))) return 1;
  }
  return 0;
}

static int tc_static_member(const toad_node_t *item) {
  return item->type == TOAD_NODE_FIELD_DECL ? item->data.field_decl.is_static
                                            : item->data.method.is_static;
}

/* Resolve the signatures before checking callers, even when a factory or
 * another method precedes the class in source order. The class parameters
 * belong to instances. Static members can only use their own parameters. */
static void tc_class_signatures(tc_t *ctx, toad_node_t *def) {
  tc_symbol_t *outer = ctx->symbols;
  tc_parameters(ctx, def, def->type_args, 1, 1);
  toad_type_t *base = toad_class_base_type(def);
  if (base) {
    toad_node_t *parent = tc_class(ctx, base->name);
    toad_type_t *args = tc_resolve_items(ctx, def, base->children);
    if (parent) args = tc_class_arguments(ctx, def, parent, args);
    else if (args) tc_error(ctx, def, "Unknown generic base class '%s'", base->name);
    if (args) {
      base->children = tc_persist(ctx, def, args);
      if (!base->children) tc_error(ctx, def, "Cannot retain base class arguments");
    }
  }
  if (!tc_has_class_signatures(def) || ctx->failed) {
    ctx->symbols = outer;
    return;
  }
  tc_symbol_t *class_scope = ctx->symbols;
  for (size_t i = 0; i < def->data.class_def.method_count && !ctx->failed; ++i) {
    toad_node_t *item = def->data.class_def.methods[i];
    ctx->symbols = tc_static_member(item) ? outer : class_scope;
    if (item->type == TOAD_NODE_METHOD) tc_function(ctx, item, 0);
    else tc_annotation(ctx, item);
  }
  tc_check_properties(ctx, def);
  ctx->symbols = outer;
}

/* Hoist names, then resolve a signature on first use or declaration.
 * Each block publishes its own current lexical scope. A forward reference
 * inside a nested function must not resolve typeof against its locals. */
static tc_symbol_t *tc_prepare_named(tc_t *ctx, tc_symbol_t *symbol) {
  if (!symbol || !symbol->pending_scope || ctx->failed) return symbol;
  symbol->declaration_scope = *symbol->pending_scope;
  symbol->pending_scope = NULL;
  /* Alias and interface bodies are instantiated anew for each set of
   * arguments. Resolve their free names in this scope on every use. */
  if (symbol->is_type && symbol->type) return symbol;
  tc_symbol_t *saved = ctx->symbols;
  unsigned checking_alias = ctx->checking_alias;
  ctx->symbols = symbol->declaration_scope;
  ctx->checking_alias = 0;
  if (tc_expand(ctx, symbol->definition, ++ctx->resolving)) {
    if (symbol->is_type) tc_class_signatures(ctx, symbol->definition);
    else if (toad_ambient_declaration(symbol->definition)) {
      int constant = toad_ambient_constant(symbol->definition);
      symbol->type = tc_annotation(ctx, symbol->definition);
      if (constant && symbol->type) {
        /* Keep the marker on this declaration and its reads only. A new
         * local initialized from this value is an ordinary binding. */
        symbol->type->qualifiers |= TOAD_AMBIENT_CONSTANT;
        symbol->type = tc_item(ctx, symbol->type, NULL);
        if (symbol->type) symbol->type->qualifiers &= ~TOAD_AMBIENT_CONSTANT;
      }
    } else symbol->type = tc_function(ctx, symbol->definition, 0);
  }
  --ctx->resolving;
  ctx->checking_alias = checking_alias;
  ctx->symbols = saved;
  return symbol;
}

static toad_type_t *tc_block(tc_t *ctx, toad_node_t *block) {
  tc_symbol_t *saved = ctx->symbols;
  tc_symbol_t **scope = NULL;
  toad_type_t *last = NULL;
  int outer_bindings = ctx->has_erased_bindings;
  if (outer_bindings && block->data.block.has_lexical_declarations &&
      !toad_visit_lexical_names(block, ctx, tc_shadow_erased)) return NULL;
  for (size_t i = 0; i < block->data.block.count && !ctx->failed; ++i) {
    toad_node_t *stmt = block->data.block.statements[i];
    if (!stmt) continue;
    const char *name = NULL;
    toad_type_t *type = NULL;
    if (toad_ambient_declaration(stmt)) continue;
    if (stmt->type == TOAD_NODE_TYPE_ALIAS) {
      name = stmt->data.variable.name;
      type = stmt->annotation;
      if (toad_is_const_enum(stmt)) {
        ctx->has_erased_bindings = 1;
        type = tc_item(ctx, type, NULL);
        toad_type_t *table = tc_new(ctx, TOAD_TYPE_RECORD, "object");
        if (!type || !table) return NULL;
        type->qualifiers &= ~TOAD_CONST_ENUM;
        table->qualifiers |= TOAD_READONLY_ITEMS;
        table->children = type->children;
        tc_bind(ctx, name, table, stmt, 0);
        tc_enum_members(ctx, stmt, name, type);
      }
    } else if (stmt->type == TOAD_NODE_CONSTANT_DECL && stmt->type_args) {
      name = stmt->data.assignment.name;
      type = stmt->type_args;
      tc_enum_members(ctx, stmt, name, type);
    } else if (stmt->type == TOAD_NODE_CLASS_DEF) {
      name = stmt->data.class_def.name;
      if (stmt->data.class_def.is_interface) type = tc_interface(ctx, stmt);
      else if (outer_bindings) tc_shadow_erased(ctx, name);
    }
    if (!name) continue;
    for (tc_symbol_t *p = ctx->symbols; p && p != saved; p = p->next)
      if (p->is_type && strcmp(name, p->name) == 0)
        tc_error(ctx, stmt, "Duplicate type '%s'", name);
    tc_bind(ctx, name, type, stmt, 1);
  }
  for (size_t i = 0; i < block->data.block.count && !ctx->failed; ++i) {
    toad_node_t *stmt = block->data.block.statements[i];
    if (!stmt) continue;
    tc_symbol_t *symbol = NULL;
    if (stmt->type == TOAD_NODE_FUNCTION_DEFINITION || stmt->type == TOAD_NODE_GENERATOR_FUNCTION)
      symbol = tc_bind(ctx, stmt->data.func_def.name, NULL, stmt, 0);
    else if (toad_ambient_declaration(stmt)) {
      ctx->has_erased_bindings = 1;
      symbol = tc_bind(ctx, stmt->data.variable.name, NULL, stmt, 0);
    } else if (stmt->type == TOAD_NODE_TYPE_ALIAS)
      symbol = tc_find(ctx, stmt->data.variable.name, 1);
    else if (stmt->type == TOAD_NODE_CLASS_DEF &&
             (stmt->data.class_def.is_interface || toad_class_base_type(stmt) || tc_has_class_signatures(stmt)))
      symbol = tc_find(ctx, stmt->data.class_def.name, 1);
    if (!symbol) continue;
    if (!scope && !(scope = MEM_ALLOC(ctx->pool, tc_symbol_t *))) {
      tc_error(ctx, stmt, "Cannot retain declaration scope");
      return NULL;
    }
    symbol->pending_scope = scope;
  }
  for (size_t i = 0; i < block->data.block.count && !ctx->failed; ++i) {
    if (scope) *scope = ctx->symbols;
    last = tc_walk(ctx, block->data.block.statements[i]);
  }
  tc_merge_flow(ctx, saved, ctx->symbols, ctx->symbols);
  ctx->has_erased_bindings = outer_bindings;
  return last;
}

static toad_type_t *tc_construct(tc_t *ctx, toad_node_t *node, const char *name,
                                  toad_node_t *def, toad_node_t **args, size_t count) {
  if (def && def->type_args) name = def->data.class_def.name;
  toad_type_t *result = tc_new(ctx, TOAD_TYPE_NAME, name);
  if (!result) return NULL;
  toad_type_t *base = toad_class_base_type(def);
  if (!def || (!def->type_args && !(base && base->children))) {
    if (node->type_args) tc_error(ctx, node, "Class '%s' takes no type arguments", name);
    for (size_t i = 0; i < count && !ctx->failed; ++i) tc_walk(ctx, args[i]);
    return result;
  }
  result->children = def->type_args;
  toad_node_t *owner = def;
  toad_type_t *target = result;
  toad_node_t *ctor = NULL;
  for (unsigned depth = 0; owner && !ctx->failed; ++depth) {
    for (size_t i = 0; i < owner->data.class_def.method_count; ++i) {
      toad_node_t *method = owner->data.class_def.methods[i];
      if (method->type != TOAD_NODE_METHOD || strcmp(method->data.method.name, "constructor")) continue;
      if (!ctor || method->data.method.arg_count == count) ctor = method;
    }
    if (ctor) break;
    target = tc_base(ctx, node, owner, target, depth);
    owner = target ? tc_class(ctx, target->name) : NULL;
  }
  toad_type_t *signature = tc_signature(ctx, ctor ? ctor->data.method.arg_params : NULL,
                                        ctor ? ctor->data.method.arg_count : 0, NULL);
  if (signature && owner && owner != def && target->children)
    signature = tc_specialize(ctx, node, tc_bind_class_args(ctx, owner, target->children), signature);
  if (signature) signature->result = result;
  return tc_call(ctx, node, signature, def, args, count);
}

static toad_type_t *tc_method_signature(tc_t *ctx, const toad_node_t *item) {
  const toad_node_t *body = item->data.method.body;
  toad_type_t *result = body ? body->annotation : item->annotation;
  if (!result && body && body->type == TOAD_NODE_BLOCK && body->data.block.is_generator)
    result = tc_new(ctx, TOAD_TYPE_NAME, body->data.block.is_async_body ? "AsyncGenerator" : "Generator");
  toad_type_t *method = tc_signature(ctx, item->data.method.arg_params, item->data.method.arg_count, result);
  return tc_generic_signature(ctx, method, body ? body->type_args : item->type_args);
}

/* Runtime overload dispatch uses parameter tags and arity. A generic
 * declaration additionally constrains how the parameter and return types
 * relate, including after a derived class substitutes the base arguments. */
static void tc_check_generic_overrides(tc_t *ctx, toad_node_t *def) {
  toad_type_t *base = toad_class_base_type(def);
  for (unsigned depth = 0; base && !ctx->failed; ++depth) {
    toad_node_t *parent = tc_class(ctx, base->name);
    if (!parent) return;
    tc_generic_t *bindings = NULL;
    for (size_t i = 0; i < parent->data.class_def.method_count && !ctx->failed; ++i) {
      toad_node_t *required = parent->data.class_def.methods[i];
      if (required->type != TOAD_NODE_METHOD || !required->data.method.is_abstract ||
          !required->type_args) continue;
      toad_type_t *contract = NULL;
      int matched = 0;
      for (size_t j = 0; j < def->data.class_def.method_count && !ctx->failed; ++j) {
        toad_node_t *impl = def->data.class_def.methods[j];
        if (impl->type != TOAD_NODE_METHOD ||
            impl->data.method.is_static != required->data.method.is_static ||
            impl->data.method.arg_count != required->data.method.arg_count ||
            strcmp(required->data.method.name, impl->data.method.name)) continue;
        if (!contract) {
          if (base->children && !bindings) bindings = tc_bind_class_args(ctx, parent, base->children);
          contract = tc_specialize(ctx, impl, bindings, tc_method_signature(ctx, required));
        }
        if (assignable(contract, tc_method_signature(ctx, impl))) {
          matched = 1;
          break;
        }
      }
      if (contract && !matched)
        tc_error(ctx, def, "Incompatible generic override of '%s.%s'", base->name, required->data.method.name);
    }
    base = tc_base(ctx, def, parent, base, depth);
  }
}

static toad_type_t *tc_class_member(tc_t *ctx, toad_node_t *site, toad_type_t *object,
                                     const char *key, int is_static, toad_node_t **matched,
                                     tc_generic_t **receiver) {
  if (!object || object->kind != TOAD_TYPE_NAME) return NULL;
  for (unsigned depth = 0; object && !ctx->failed; ++depth) {
    toad_node_t *def = tc_class(ctx, object->name);
    if (!def) return NULL;
    toad_type_t *base = toad_class_base_type(def);
    int generic = def->type_args || (base && base->children);
    toad_type_t *overloads = NULL, **tail = &overloads;
    tc_generic_t *bindings = NULL;
    for (size_t i = 0; i < def->data.class_def.method_count; ++i) {
      toad_node_t *item = def->data.class_def.methods[i];
      toad_type_t *type;
      if (item->type == TOAD_NODE_FIELD_DECL) {
        if (!generic || is_static || item->data.field_decl.is_static ||
            strcmp(item->data.field_decl.name, key)) continue;
        type = item->annotation;
      } else if (item->type == TOAD_NODE_METHOD) {
        const char *name = item->data.method.name;
        toad_node_t *body = item->data.method.body;
        if ((!body && !item->type_args) || item->data.method.is_static != is_static) continue;
        toad_accessor_kind_t accessor = toad_accessor_kind(name);
        if (!generic && (accessor || (!item->type_args && !tc_method_contract(body)))) continue;
        if (accessor) name += TOAD_ACCESSOR_PREFIX_SIZE;
        if (strcmp(name, key)) continue;
        if (accessor) {
          int write = site->type == TOAD_NODE_MEMBER_SET || site->type == TOAD_NODE_INDEX_SET;
          if (write != (accessor == TOAD_SETTER)) continue;
          type = write ? item->data.method.arg_params[0]->annotation : body->annotation;
        } else {
          type = tc_method_signature(ctx, item);
        }
      } else continue;
      if (matched) *matched = item;
      if (!is_static && object->children) {
        if (!bindings) bindings = tc_bind_class_args(ctx, def, object->children);
        if (receiver) *receiver = bindings;
        type = tc_specialize(ctx, site, bindings, type);
      }
      if (!type || site->type != TOAD_NODE_MEMBER_CALL || item->type != TOAD_NODE_METHOD ||
          toad_accessor_kind(item->data.method.name) || tc_signature_parameters(type))
        return type;
      type->key = key;
      *tail = type;
      tail = &type->next;
    }
    if (overloads) return overloads;
    object = tc_base(ctx, site, def, object, depth);
  }
  return NULL;
}

static toad_type_t *tc_member(tc_t *ctx, toad_node_t *node, toad_type_t *object, const char *key) {
  object = tc_shape(ctx, object);
  if (!object || !key || named(object, "any")) return NULL;
  if ((node->type == TOAD_NODE_MEMBER_SET || node->type == TOAD_NODE_INDEX_SET) &&
      (object->qualifiers & TOAD_READONLY_ITEMS))
    tc_error(ctx, node, "Cannot assign readonly property '%s'", key);
  if (object->kind == TOAD_TYPE_UNION) {
    toad_type_t *result = NULL;
    for (toad_type_t *part = object->children; part; part = part->next) {
      toad_type_t *t = tc_member(ctx, node, part, key);
      if (t) result = result ? tc_union(ctx, result, t) : t;
    }
    return result;
  }
  if (named(object, "null")) {
    if (!node->optional_chain) tc_error(ctx, node, "Cannot access '%s' on null", key);
    return &null_type;
  }
  if (object->kind == TOAD_TYPE_RECORD) {
    toad_type_t *field = tc_field(object, key);
    if (!field) field = object->result;
    if (field && (field->qualifiers & TOAD_WRITEONLY_FIELD) &&
        node->type != TOAD_NODE_MEMBER_SET && node->type != TOAD_NODE_INDEX_SET)
      tc_error(ctx, node, "Cannot read write-only property '%s'", key);
    if (field && (field->qualifiers & TOAD_READONLY_FIELD) &&
        (node->type == TOAD_NODE_MEMBER_SET || node->type == TOAD_NODE_INDEX_SET))
      tc_error(ctx, node, "Cannot assign readonly property '%s'", key);
    if (!field && !node->optional_chain)
      tc_error(ctx, node, "Property '%s' does not exist on '%s'", key, describe_type(object));
    if (field && field->optional && node->type != TOAD_NODE_MEMBER_SET &&
        node->type != TOAD_NODE_INDEX_SET)
      return tc_union(ctx, field, &null_type);
    return field;
  }
  if (object->kind == TOAD_TYPE_NAME && (object->children || !primitive_name(object->name))) {
    toad_type_t *member = tc_class_member(ctx, node, object, key, 0, NULL, NULL);
    if (member) return member;
  }
  if (strcmp(key, "length") == 0) {
    if (numeric(object)) tc_error(ctx, node, "Number has no length");
    return &number;
  }
  return NULL;
}

/* Keep method metadata in a binding, separate from the public callable
 * type. Reading an arbitrary receiver expression twice would also repeat
 * flow analysis of assignments and closures inside that expression. */
static toad_type_t *tc_read_member(tc_t *ctx, toad_node_t *site, toad_node_t **definition,
                                  tc_generic_t **bindings) {
  toad_node_t *receiver = site->data.member_access.object;
  const char *name = site->data.member_access.member;
  toad_type_t *object = tc_walk(ctx, receiver);
  if (!object && receiver->type == TOAD_NODE_VARIABLE &&
      tc_class(ctx, receiver->data.variable.name)) {
    toad_type_t *klass = tc_new(ctx, TOAD_TYPE_NAME, receiver->data.variable.name);
    return tc_class_member(ctx, site, klass, name, 1, definition, bindings);
  }
  if (object && object->kind == TOAD_TYPE_NAME && !primitive_name(object->name)) {
    toad_type_t *member = tc_class_member(ctx, site, object, name, 0, definition, bindings);
    if (member) return member;
  }
  return tc_member(ctx, site, object, name);
}

/* Evaluate argument types once even for an overloaded member. Match
 * positional, optional and rest parameters, preferring an exact tag just
 * like runtime dispatch. Unknown spreads defer arity to the call frame. */
static toad_type_t *tc_member_call(tc_t *ctx, toad_node_t *node, toad_type_t *obj,
                                    toad_type_t *sig) {
  toad_node_t **args = node->data.member_call.args;
  size_t count = node->data.member_call.arg_count;
  const char *key = node->data.member_call.method;
  toad_type_t *first = obj && sig && sig->kind == TOAD_TYPE_CALLABLE && !named(obj, "object")
                           ? obj->children : NULL;
  while (first && first != sig &&
         (first->kind != TOAD_TYPE_CALLABLE || !first->key || strcmp(first->key, key)))
    first = first->next;
  if (!first || first == sig) return tc_call(ctx, node, sig, NULL, args, count);
  toad_type_t *actual = NULL, **tail = &actual;
  int dynamic_spread = 0;
  for (size_t i = 0; i < count && !ctx->failed; ++i) {
    toad_type_t *value = tc_walk(ctx, args[i]);
    int spread = args[i]->type == TOAD_NODE_SPREAD;
    if (spread && (!value || value->kind != TOAD_TYPE_TUPLE || value->result)) {
      tc_spread_element(ctx, args[i], value);
      dynamic_spread = 1;
      continue;
    }
    for (toad_type_t *part = spread ? value->children : (value ? value : &any);
         part; part = spread ? part->next : NULL) {
      *tail = tc_item(ctx, part, NULL);
      if (!*tail) return NULL;
      tail = &(*tail)->next;
    }
  }
  if (dynamic_spread || ctx->failed) return NULL;
  toad_type_t *result = NULL;
  size_t best = 0;
  for (toad_type_t *p = first; p; p = p->next) {
    if (p->kind != TOAD_TYPE_CALLABLE || !p->key || strcmp(key, p->key)) continue;
    size_t score = 1;
    toad_type_t *param = p->children;
    toad_type_t *arg = actual;
    for (; arg && param; arg = arg->next) {
      int rest = param->optional == 2;
      toad_type_t *want = rest ? param->children : param;
      if (!assignable(want, arg)) break;
      if (want && named(arg, want->name)) ++score;
      if (!rest) param = param->next;
    }
    if (arg) continue;
    while (param && param->optional) param = param->next;
    if (param || score < best) continue;
    result = score > best ? p->result : tc_union(ctx, result, p->result);
    best = score;
  }
  if (!best) tc_error(ctx, node, "No overload of '%s' matches these arguments", key);
  return result;
}

static toad_type_t *tc_array(tc_t *ctx, toad_type_t *element) {
  toad_type_t *array = tc_new(ctx, TOAD_TYPE_ARRAY, "Array");
  if (array) array->children = element;
  return array;
}

static toad_type_t *tc_sequence_element(tc_t *ctx, toad_type_t *sequence) {
  if (sequence->kind == TOAD_TYPE_ARRAY) return sequence->children;
  if (sequence->kind == TOAD_TYPE_RECORD && sequence->result) return sequence->result;
  toad_type_t *element = toad_tuple_tail(sequence);
  for (toad_type_t *p = sequence->children; p; p = p->next) {
    toad_type_t *item = widen_scalar(p);
    element = element ? tc_union(ctx, element, item) : item;
  }
  return element;
}

/* Widen only inferred mutable values. Explicit literal contracts and
 * discriminants in annotated unions must survive assignment. */
static toad_type_t *tc_mutable(tc_t *ctx, toad_type_t *value) {
  if (named(value, "@template") || tc_case_kind(value)) return &string_type;
  if (value->qualifiers & TOAD_READONLY_ITEMS) return value;
  if (value->kind == TOAD_TYPE_TUPLE) {
    toad_type_t *item = toad_tuple_tail(value);
    for (toad_type_t *p = value->children; p; p = p->next) {
      toad_type_t *next = tc_mutable(ctx, p);
      item = item ? tc_union(ctx, item, next) : next;
    }
    return tc_array(ctx, item);
  }
  if (value->kind != TOAD_TYPE_RECORD) return widen_scalar(value);
  toad_type_t *out = tc_item(ctx, value, NULL);
  if (!out) return NULL;
  out->children = NULL;
  toad_type_t **tail = &out->children;
  for (toad_type_t *p = value->children; p; p = p->next) {
    *tail = tc_item(ctx, tc_mutable(ctx, p), p->key);
    if (!*tail) return NULL;
    (*tail)->optional = p->optional;
    (*tail)->qualifiers |= p->qualifiers & TC_FIELD_ACCESS;
    tail = &(*tail)->next;
  }
  return out;
}

/* done discriminates the yielded and terminal payloads. Keep them
 * separate so a guard on step.done also narrows step.value. */
static toad_type_t *tc_iteration_step(tc_t *ctx, int done, const toad_type_t *value) {
  toad_type_t *record = tc_new(ctx, TOAD_TYPE_RECORD, "IteratorResult");
  if (!record) return NULL;
  toad_type_t *tag = tc_new(ctx, TOAD_TYPE_LITERAL, "boolean");
  if (!tag) return NULL;
  tag->key = "done";
  tag->literal.integer = done;
  tag->next = tc_item(ctx, value, "value");
  record->children = tag;
  return record;
}

static toad_type_t *tc_promise(tc_t *ctx, toad_type_t *value) {
  toad_type_t *type = tc_new(ctx, TOAD_TYPE_NAME, "Promise");
  if (type) type->children = tc_item(ctx, value, NULL);
  return type;
}

static toad_type_t *tc_awaited(tc_t *ctx, toad_type_t *type) {
  if (!type) return NULL;
  if (named(type, "Promise")) return type->children;
  if (type->kind != TOAD_TYPE_UNION) return type;
  toad_type_t *out = NULL;
  for (toad_type_t *part = type->children; part; part = part->next) {
    toad_type_t *item = tc_awaited(ctx, part);
    out = out ? tc_union(ctx, out, item) : item;
  }
  return out;
}

/* The two outcomes have different required fields. Keep absent fields
 * optional and null, matching reads from the runtime's result records. */
static toad_type_t *tc_settled_branch(tc_t *ctx, toad_type_t *value, int fulfilled) {
  toad_type_t *record = tc_new(ctx, TOAD_TYPE_RECORD, "PromiseSettledResult");
  toad_type_t *status = tc_new(ctx, TOAD_TYPE_LITERAL, "string");
  toad_type_t *result = tc_item(ctx, fulfilled ? value : &null_type, "value");
  toad_type_t *reason = tc_item(ctx, fulfilled ? &null_type : &any, "reason");
  if (!record || !status || !result || !reason) return NULL;
  record->children = status;
  status->key = "status";
  status->literal.text = vstr_from_cstr(fulfilled ? "fulfilled" : "rejected");
  status->next = result;
  result->next = reason;
  result->optional = !fulfilled;
  reason->optional = fulfilled;
  return record;
}

static toad_type_t *tc_settled(tc_t *ctx, toad_type_t *value) {
  toad_type_t *ok = tc_settled_branch(ctx, value, 1);
  return tc_union(ctx, ok, tc_settled_branch(ctx, value, 0));
}

static int tc_builtin_namespace(tc_t *ctx, const char *name) {
  return !tc_find(ctx, name, 0) && !tc_class(ctx, name) &&
         !(ctx->env && (toad_env_has(ctx->env, name) || toad_env_has_func(ctx->env, name)));
}

static int tc_builtin_promise(tc_t *ctx, const char *name) {
  return name && !strcmp(name, "Promise") && tc_builtin_namespace(ctx, name);
}

static toad_type_t *tc_promise_input(tc_t *ctx, toad_type_t *type) {
  return tc_union(ctx, type, tc_promise(ctx, type));
}

/* Both the value and a handle of that value are legal inputs. A tuple
 * argument describes positions, whereas a scalar describes each element. */
static toad_type_t *tc_promise_batch(tc_t *ctx, toad_type_t *type) {
  if (type->kind != TOAD_TYPE_TUPLE)
    return tc_array(ctx, tc_item(ctx, tc_promise_input(ctx, type), NULL));
  toad_type_t *tuple = tc_new(ctx, TOAD_TYPE_TUPLE, "tuple");
  if (!tuple) return NULL;
  toad_type_t **tail = &tuple->children;
  for (toad_type_t *item = type->children; item; item = item->next) {
    *tail = tc_item(ctx, tc_promise_input(ctx, item), item->key);
    if (!*tail) return NULL;
    (*tail)->optional = item->optional;
    tail = &(*tail)->next;
  }
  toad_type_t *rest = toad_tuple_tail(type);
  if (rest) tuple->result = tc_array(ctx, tc_item(ctx, tc_promise_input(ctx, rest), NULL));
  return tuple;
}

static toad_type_t *tc_promise_static(tc_t *ctx, toad_node_t *node) {
  const char *name = node->data.member_call.method;
  size_t count = node->data.member_call.arg_count;
  toad_node_t **args = node->data.member_call.args;
  int spread = count == 1 && args[0]->type == TOAD_NODE_SPREAD;
  int resolve = !strcmp(name, "resolve"), reject = !strcmp(name, "reject");
  int all = !strcmp(name, "all"), settled = !strcmp(name, "allSettled");
  if (!resolve && !reject && !all && !settled && strcmp(name, "any") && strcmp(name, "race")) {
    tc_error(ctx, node, "Unknown Promise method '%s'", name);
    return NULL;
  }
  if (count > 1 || (!count && !resolve && !reject)) {
    tc_error(ctx, node, "Invalid argument count for Promise.%s", name);
    return NULL;
  }
  if (spread && !node->type_args) return tc_call(ctx, node, NULL, NULL, args, count);
  toad_type_t *input = count ? tc_walk(ctx, args[0]) : &null_type;
  if (node->type_args) {
    if (node->type_args->next) {
      tc_error(ctx, node, "Promise.%s accepts one type argument", name);
      return NULL;
    }
    toad_type_t *value = tc_resolve(ctx, node, node->type_args);
    if (ctx->failed || !value) return NULL;
    if (reject) return tc_promise(ctx, value);
    toad_type_t *domain = resolve ? tc_promise_input(ctx, value) : tc_promise_batch(ctx, value);
    if (!domain) return NULL;
    int batch = !resolve && (named(input, "set") || named(input, "typed_array") ||
                              named(input, "list") || named(input, "vector"));
    if (!resolve) domain->qualifiers |= (unsigned)TOAD_PROMISE_BATCH | TOAD_READONLY_ITEMS;
    if (!spread && !batch && (count || !named(value, "void")))
      tc_require(ctx, node, domain, input, "Promise input");
    toad_type_t signature = {.kind = TOAD_TYPE_CALLABLE, .name = "function",
                             .children = tc_item(ctx, domain, "Promise input")};
    node->annotation = tc_persist(ctx, node, &signature);
    if (!node->annotation) tc_error(ctx, node, "Cannot retain Promise input type");
    if (resolve) return tc_promise(ctx, tc_awaited(ctx, value));
    input = value->kind == TOAD_TYPE_TUPLE ? value : tc_array(ctx, value);
  }
  if (resolve) return tc_promise(ctx, tc_awaited(ctx, input));
  if (reject) return tc_promise(ctx, &never_type);
  if (!input || named(input, "any") || named(input, "list") || named(input, "set") ||
      named(input, "typed_array") || named(input, "vector"))
    return tc_promise(ctx, all || settled ? tc_array(ctx, &any) : &any);
  if (input->kind != TOAD_TYPE_TUPLE && input->kind != TOAD_TYPE_ARRAY) {
    tc_error(ctx, node, "Promise.%s expects an array or set", name);
    return NULL;
  }
  if (all || settled) {
    toad_type_t *out = tc_new(ctx, input->kind, input->name);
    if (!out) return NULL;
    toad_type_t **tail = &out->children;
    for (toad_type_t *p = input->children; p; p = p->next) {
      toad_type_t *item = tc_awaited(ctx, p);
      *tail = settled ? tc_settled(ctx, item) : tc_item(ctx, item, NULL);
      if (!*tail) return NULL;
      (*tail)->optional = p->optional;
      tail = &(*tail)->next;
    }
    if (toad_tuple_tail(input)) {
      toad_type_t *item = tc_awaited(ctx, toad_tuple_tail(input));
      out->result = tc_array(ctx, settled ? tc_settled(ctx, item) : item);
    }
    return tc_promise(ctx, out);
  }
  toad_type_t *result = toad_tuple_tail(input) ? tc_awaited(ctx, toad_tuple_tail(input)) : &never_type;
  for (toad_type_t *p = input->children; p; p = p->next)
    result = tc_union(ctx, result, tc_awaited(ctx, p));
  return tc_promise(ctx, result);
}

/* Each layer removes one array boundary. Static work is bounded by the
 * type tree even for a very large requested depth. */
static toad_type_t *tc_flat_item(tc_t *ctx, toad_type_t *type, uint64_t depth) {
  if (!type || !depth) return type;
  if (type->kind == TOAD_TYPE_UNION) {
    toad_type_t *result = NULL;
    for (toad_type_t *p = type->children; p; p = p->next) {
      toad_type_t *part = tc_flat_item(ctx, p, depth);
      if (!part) return NULL;
      result = result ? tc_union(ctx, result, part) : part;
    }
    return result;
  }
  if (type->kind == TOAD_TYPE_ARRAY || type->kind == TOAD_TYPE_TUPLE)
    return tc_flat_item(ctx, tc_sequence_element(ctx, type), depth - 1);
  return type;
}

static toad_type_t *tc_retained_signature(tc_t *ctx, toad_node_t *site, const char *name,
                                           toad_value_t value, const toad_type_t *declared);

static toad_type_t *tc_prior_sequence(tc_t *ctx, const toad_node_t *source) {
  if (!ctx->env || !source || source->type != TOAD_NODE_VARIABLE) return NULL;
  const char *name = source->data.variable.name;
  if (tc_find(ctx, name, 0)) return NULL;
  const toad_type_t *contract = toad_env_annotation(ctx->env, name);
  if (!contract || (contract->kind != TOAD_TYPE_ARRAY && contract->kind != TOAD_TYPE_TUPLE &&
                    !named(contract, "Generator"))) return NULL;
  return tc_item(ctx, contract, NULL);
}

static toad_type_t *tc_callback_signature(tc_t *ctx, toad_node_t *arg, toad_type_t **hints,
                                           size_t available) {
  toad_type_t *signature;
  if (arg->type == TOAD_NODE_FUNCTION_EXPRESSION) {
    tc_function(ctx, arg, 0);
    signature = tc_function_body(ctx, arg, 1, hints, available);
  } else signature = tc_walk(ctx, arg);
  if (!signature && ctx->env && arg->type == TOAD_NODE_VARIABLE) {
    const char *name = arg->data.variable.name;
    if (!tc_find(ctx, name, 0))
      signature = tc_retained_signature(ctx, arg, name, toad_env_get(ctx->env, name),
                                        toad_env_annotation(ctx->env, name));
  }
  return signature;
}

static toad_type_t *tc_callback_result(tc_t *ctx, toad_node_t *node, toad_type_t *signature,
                                       const char *method, toad_type_t **hints, size_t available) {
  toad_type_t *result = NULL;
  if (signature && !named(signature, "any")) {
    if (signature->kind != TOAD_TYPE_CALLABLE) {
      tc_error(ctx, node, "%s expects a callable argument", method);
      return NULL;
    }
    if (tc_signature_parameters(signature))
      return tc_check_call(ctx, node, signature, NULL, NULL, available, NULL, hints);
    size_t pos = 0;
    for (toad_type_t *p = signature->children; p; p = p->next, ++pos) {
      if (p->optional == 2) break;
      if (pos >= available) {
        if (!p->optional) tc_error(ctx, node, "Too many required callback parameters");
        break;
      }
      tc_require(ctx, node, p, hints[pos], "Callback parameter");
    }
    result = signature->result;
  }
  return result;
}

static toad_type_t *tc_callback(tc_t *ctx, toad_node_t *node, toad_node_t *arg,
                                const char *method, toad_type_t **hints, size_t available) {
  toad_type_t *signature = tc_callback_signature(ctx, arg, hints, available);
  return tc_callback_result(ctx, node, signature, method, hints, available);
}

/* The type arguments on then/catch describe the resolved values, not
 * the generic parameters of the callbacks. Infer each callable separately
 * and persist its bindings in the corresponding argument slot. */
static toad_type_t *tc_promise_chain(tc_t *ctx, toad_node_t *node, toad_type_t *value) {
  const char *name = node->data.member_call.method;
  size_t count = node->data.member_call.arg_count;
  toad_node_t **args = node->data.member_call.args;
  int then = !strcmp(name, "then"), cleanup = !strcmp(name, "finally");
  if ((!then && !cleanup && strcmp(name, "catch")) || count > (then ? 2u : 1u)) {
    tc_error(ctx, node, "Invalid Promise continuation '%s'", name);
    return NULL;
  }
  const toad_type_t *given = node->type_args;
  if (given && (cleanup || (given->next && (!then || given->next->next)))) {
    tc_error(ctx, node, "Invalid type argument count for Promise.%s", name);
    return NULL;
  }
  /* A spread may contribute zero, one or two callbacks. Only execution
   * knows which branch a subsequent positional argument will occupy. */
  for (size_t i = 0; i < count; ++i) {
    if (args[i]->type != TOAD_NODE_SPREAD) continue;
    if (given) {
      tc_error(ctx, node, "Typed continuations require individual callbacks");
      return NULL;
    }
    for (size_t j = 0; j < count && !ctx->failed; ++j) tc_walk(ctx, args[j]);
    return tc_promise(ctx, cleanup ? value : &any);
  }
  toad_type_t *out = value;
  toad_type_t *slots = NULL, **tail = &slots;
  int retain = 0;
  for (size_t i = 0; (i < count || given) && !ctx->failed; ++i) {
    int success = then && i == 0;
    toad_type_t *hint = success ? value : &any;
    toad_type_t *expected = given ? tc_resolve(ctx, node, given) : NULL;
    if (given) given = given->next;
    if (ctx->failed) return NULL;
    toad_type_t *signature = i < count ? tc_callback_signature(ctx, args[i], &hint, !cleanup)
                                         : &null_type;
    if (ctx->failed) return NULL;
    *tail = tc_new(ctx, TOAD_TYPE_CALLABLE, "function");
    if (!*tail) return NULL;
    toad_type_t *slot = *tail;
    tail = &slot->next;
    if (named(signature, "null")) {
      if (success && expected) {
        tc_require(ctx, node, expected, value, "Promise pass-through");
        slot->result = out = expected;
        retain = 1;
      }
      continue;
    }
    toad_node_t call = {.line = node->line, .column = node->column};
    toad_type_t *result = tc_callback_result(ctx, &call, signature, name, &hint, !cleanup);
    if (ctx->failed) return NULL;
    if (toad_is_predicate(result)) result = &boolean;
    result = result ? tc_awaited(ctx, result) : &any;
    if (expected) {
      tc_require(ctx, node, expected, result, "Promise callback result");
      result = expected;
      slot->result = expected;
    }
    slot->children = call.type_args;
    if (slot->children || slot->result) retain = 1;
    if (!cleanup) out = success ? result : tc_union(ctx, out, result);
  }
  if (ctx->failed) return NULL;
  node->type_args = retain ? tc_persist(ctx, node, slots) : NULL;
  if (retain && !node->type_args) tc_error(ctx, node, "Cannot retain Promise callback types");
  return tc_promise(ctx, out);
}

static toad_type_t *tc_promise_resolver(tc_t *ctx, toad_type_t *value, int optional) {
  toad_type_t *fn = tc_new(ctx, TOAD_TYPE_CALLABLE, "function");
  if (!fn) return NULL;
  fn->children = tc_item(ctx, value, "value");
  if (fn->children) fn->children->optional = optional;
  fn->result = &void_type;
  return fn;
}

static toad_type_t *tc_promise_constructor(tc_t *ctx, toad_node_t *node, toad_type_t *hint) {
  toad_type_t *value = &any;
  if (node->type_args || hint) {
    if (node->type_args && node->type_args->next) {
      tc_error(ctx, node, "Promise accepts one type argument");
      return NULL;
    }
    value = hint ? tc_item(ctx, hint, NULL) : tc_resolve(ctx, node, node->type_args);
    if (ctx->failed || !value) return NULL;
    node->type_args = tc_persist(ctx, node, value);
    if (!node->type_args) {
      tc_error(ctx, node, "Cannot retain Promise result type");
      return NULL;
    }
  }
  if (node->data.new_expr.arg_count != 1) {
    tc_error(ctx, node, "Promise expects one executor");
    return NULL;
  }
  toad_node_t *executor = node->data.new_expr.args[0];
  if (executor->type == TOAD_NODE_SPREAD) tc_walk(ctx, executor->data.spread.child);
  else {
    toad_type_t *result = tc_promise_input(ctx, value);
    toad_type_t *hints[] = {
        tc_promise_resolver(ctx, result, named(value, "void") || named(value, "any")),
        tc_promise_resolver(ctx, &any, 1)};
    /* The type argument belongs to the constructed Promise. */
    toad_node_t call = *node;
    call.type_args = NULL;
    call.annotation = NULL;
    if (executor->type == TOAD_NODE_FUNCTION_EXPRESSION && executor->data.func_def.body &&
        executor->data.func_def.body->type == TOAD_NODE_BLOCK &&
        executor->data.func_def.body->data.block.is_generator)
      tc_error(ctx, executor, "Promise executor cannot be a generator");
    else tc_callback(ctx, &call, executor, "Promise executor", hints, 2);
  }
  return tc_promise(ctx, value);
}

static toad_type_t *tc_contextual(tc_t *ctx, toad_node_t *expr, toad_type_t *expected) {
  if (named(expected, "Promise") && expr && expr->type == TOAD_NODE_NEW && !expr->type_args &&
      tc_builtin_promise(ctx, expr->data.new_expr.class_name))
    return tc_promise_constructor(ctx, expr, expected->children);
  return tc_walk(ctx, expr);
}

static toad_type_t *tc_enumeration(tc_t *ctx, toad_type_t *source, toad_sequence_op_t op,
                                    int numeric_keys) {
  toad_type_t *key = numeric_keys ? &integer : &string_type;
  if (op == TOAD_SEQ_KEYS) return tc_array(ctx, numeric_keys ? &number : key);
  toad_type_t *value = &any;
  if (source && (source->kind == TOAD_TYPE_ARRAY || source->kind == TOAD_TYPE_TUPLE ||
                 source->kind == TOAD_TYPE_RECORD))
    value = tc_sequence_element(ctx, source);
  if (op == TOAD_SEQ_ENTRIES) {
    toad_type_t *pair = tc_new(ctx, TOAD_TYPE_TUPLE, "tuple");
    if (!pair) return NULL;
    pair->children = tc_item(ctx, key, NULL);
    if (pair->children) pair->children->next = tc_item(ctx, value, NULL);
    return tc_array(ctx, pair);
  }
  return tc_array(ctx, value);
}

static toad_type_t *tc_from_entries(tc_t *ctx, toad_node_t *node, toad_type_t *source) {
  if (!source) return NULL;
  if (source->kind != TOAD_TYPE_TUPLE) {
    toad_type_t *item = tc_spread_element(ctx, node, source);
    if (item && (numeric(item) || named(item, "string") || named(item, "boolean") ||
                 named(item, "null")))
      tc_error(ctx, node, "Object.fromEntries expects [key, value] pairs");
    return &any;
  }
  toad_type_t *out = tc_new(ctx, TOAD_TYPE_RECORD, "object");
  if (!out) return NULL;
  toad_type_t **tail = &out->children;
  int dynamic = 0;
  for (toad_type_t *p = source->children; p; p = p->next) {
    if (p->kind != TOAD_TYPE_TUPLE) {
      if (numeric(p) || named(p, "string") || named(p, "boolean") || named(p, "null"))
        tc_error(ctx, node, "Object.fromEntries expects [key, value] pairs");
      dynamic = 1;
      continue;
    }
    toad_type_t *key = p->children;
    if (!key || !key->next || key->next->next) {
      tc_error(ctx, node, "Object.fromEntries expects [key, value] pairs");
      return NULL;
    }
    if (key->kind != TOAD_TYPE_LITERAL || !named(key, "string")) {
      dynamic = 1;
      continue;
    }
    *tail = tc_item(ctx, key->next, key->literal.text.data);
    if (!*tail) return NULL;
    tail = &(*tail)->next;
  }
  return dynamic ? &any : out;
}

/* An explicit element type can be a literal or an exact integer. Validate
 * tuple positions before the default widening used for callback inference. */
static void tc_require_elements(tc_t *ctx, toad_node_t *node, toad_type_t *expected,
                                toad_type_t *source, toad_type_t *item, const char *where) {
  if (!source || source->kind != TOAD_TYPE_TUPLE) {
    tc_require(ctx, node, expected, item, where);
    return;
  }
  for (toad_type_t *p = source->children; p && !ctx->failed; p = p->next)
    tc_require(ctx, node, expected, p, where);
  if (toad_tuple_tail(source)) tc_require(ctx, node, expected, toad_tuple_tail(source), where);
}

static void tc_sequence_contract(tc_t *ctx, toad_node_t *node, toad_type_t *input,
                                 toad_type_t *result) {
  if (ctx->failed) return;
  toad_type_t contract = {.kind = TOAD_TYPE_CALLABLE, .name = "function",
                          .qualifiers = TOAD_SEQUENCE_CONTRACT, .children = input, .result = result};
  node->annotation = tc_persist(ctx, node, &contract);
  if (!node->annotation) tc_error(ctx, node, "Cannot retain array element types");
}

static toad_type_t *tc_collection_static(tc_t *ctx, toad_node_t *node, int array) {
  const char *method = node->data.member_call.method;
  size_t count = node->data.member_call.arg_count;
  toad_node_t **args = node->data.member_call.args;
  toad_sequence_op_t op = toad_sequence_op(method);
  int from = array && !strcmp(method, "from");
  int of = array && !strcmp(method, "of");
  int predicate = !strcmp(method, array ? "isArray" : "hasOwn");
  int entries = !array && !strcmp(method, "fromEntries");
  int enumerate = !array && (op == TOAD_SEQ_KEYS || op == TOAD_SEQ_VALUES || op == TOAD_SEQ_ENTRIES);
  toad_type_t *input = NULL, *output = NULL;
  if (node->type_args) {
    const toad_type_t *given = node->type_args;
    int mapper = from && count == 2;
    if ((!of && !from) || (mapper ? !given->next || given->next->next : given->next != NULL)) {
      tc_error(ctx, node, "Invalid type argument count for %s.%s", array ? "Array" : "Object", method);
      return NULL;
    }
    input = tc_resolve(ctx, node, given);
    output = mapper ? tc_resolve(ctx, node, given->next) : input;
    if (ctx->failed || !input || !output) return NULL;
    node->type_args = NULL;
  }
  if (!(of || from || predicate || entries || enumerate))
    return tc_call(ctx, node, NULL, NULL, args, count);
  if (of) {
    toad_type_t *item = NULL;
    for (size_t i = 0; i < count; ++i) {
      toad_type_t *value = tc_walk(ctx, args[i]);
      toad_type_t *spread = args[i]->type == TOAD_NODE_SPREAD ? value : NULL;
      if (spread) value = tc_spread_element(ctx, args[i], value);
      if (input) tc_require_elements(ctx, node, input, spread, value, "Array.of item");
      else {
        value = value ? widen_scalar(value) : &any;
        item = item ? tc_union(ctx, item, value) : value;
      }
    }
    if (input) {
      toad_type_t *rest = tc_array(ctx, input);
      if (!rest) return NULL;
      rest->optional = 2;
      rest->key = "Array.of item";
      toad_type_t signature = {.kind = TOAD_TYPE_CALLABLE, .name = "function", .children = rest};
      node->annotation = tc_persist(ctx, node, &signature);
      if (!node->annotation) {
        tc_error(ctx, node, "Cannot retain Array.of input type");
        return NULL;
      }
      for (size_t i = 0; i < count; ++i)
        if (args[i]->type == TOAD_NODE_SPREAD) args[i]->annotation = node->annotation->children->children;
      return tc_array(ctx, input);
    }
    return tc_array(ctx, item);
  }
  for (size_t i = 0; i < count; ++i) {
    if (args[i]->type != TOAD_NODE_SPREAD) continue;
    if (input) {
      tc_error(ctx, node, "Typed Array.from requires an individual iterable");
      return NULL;
    }
    return tc_call(ctx, node, NULL, NULL, args, count);
  }
  size_t required = !array && predicate ? 2 : 1;
  if (count != required && !(from && count == 2)) {
    tc_error(ctx, node, "Invalid argument count for %s.%s", array ? "Array" : "Object", method);
    return NULL;
  }
  toad_type_t *source = tc_walk(ctx, args[0]);
  if (from) {
    if (!source && count == 2) source = tc_prior_sequence(ctx, args[0]);
    toad_type_t *value = source && source->kind == TOAD_TYPE_RECORD
                             ? tc_sequence_element(ctx, source) : tc_spread_element(ctx, node, source);
    if (input) tc_require_elements(ctx, node, input, source, value, "Array.from input");
    if (count == 2) {
      toad_type_t *hints[] = {input ? input : value, &integer};
      value = tc_callback(ctx, node, args[1], "Array.from", hints, 2);
      if (toad_is_predicate(value)) value = &boolean;
      if (output) tc_require(ctx, node, output, value, "Array.from result");
    }
    if (input) tc_sequence_contract(ctx, node, input, count == 2 ? output : NULL);
    return tc_array(ctx, output ? output : value);
  }
  if (entries) return tc_from_entries(ctx, node, source);
  if (!array && (numeric(source) || named(source, "string") || named(source, "boolean") ||
                 named(source, "null")))
    tc_error(ctx, node, "Object.%s expects an object or array", method);
  if (predicate) {
    if (!array) {
      toad_type_t *key = tc_walk(ctx, args[1]);
      if (!assignable(&string_type, key) && !assignable(&number, key))
        tc_error(ctx, node, "Object.hasOwn expects a string or numeric key");
    }
    return &boolean;
  }
  return tc_enumeration(ctx, source, op, 0);
}

static toad_type_t *tc_sorted(tc_t *ctx, toad_node_t *node, toad_type_t *element,
                               size_t count, toad_node_t **args) {
  if (count > 1) {
    tc_error(ctx, node, "Expected at most one comparator");
    return NULL;
  }
  if (count) {
    toad_type_t *hints[] = {element, element};
    toad_type_t *result = tc_callback(ctx, node, args[0], "sort", hints, 2);
    tc_require(ctx, node, &number, result, "Comparator result");
  }
  return tc_array(ctx, element);
}

static toad_type_t *tc_sequence(tc_t *ctx, toad_node_t *node, toad_type_t *object,
                                toad_sequence_op_t op) {
  const char *method = node->data.member_call.method;
  size_t count = node->data.member_call.arg_count;
  toad_node_t **args = node->data.member_call.args;
  toad_type_t *element = tc_sequence_element(ctx, object);
  int reduce = op == TOAD_SEQ_REDUCE || op == TOAD_SEQ_REDUCE_RIGHT;
  toad_type_t *output = NULL;
  if (node->type_args) {
    if (node->type_args->next || (!reduce && op != TOAD_SEQ_MAP && op != TOAD_SEQ_FLAT_MAP)) {
      tc_error(ctx, node, "Invalid type arguments for %s", method);
      return NULL;
    }
    if (reduce && count != 2) {
      tc_error(ctx, node, "Typed %s requires an initial value", method);
      return NULL;
    }
    output = tc_resolve(ctx, node, node->type_args);
    if (!output || ctx->failed) return NULL;
    node->type_args = NULL;
  }
  for (size_t i = 0; i < count; ++i) {
    if (args[i]->type != TOAD_NODE_SPREAD) continue;
    if (output) {
      tc_error(ctx, node, "Typed %s requires individual arguments", method);
      return NULL;
    }
    return tc_call(ctx, node, NULL, NULL, args, count);
  }
  if (op == TOAD_SEQ_ENTRIES || op == TOAD_SEQ_KEYS || op == TOAD_SEQ_VALUES ||
      op == TOAD_SEQ_TO_REVERSED) {
    if (count) tc_error(ctx, node, "%s expects no arguments", method);
    if (op != TOAD_SEQ_TO_REVERSED) return tc_enumeration(ctx, object, op, 1);
    return tc_array(ctx, element);
  }
  if (op == TOAD_SEQ_CONCAT) {
    int dynamic = !element && object->kind != TOAD_TYPE_TUPLE;
    for (size_t i = 0; i < count; ++i) {
      toad_type_t *item = tc_walk(ctx, args[i]);
      if (item && item->kind == TOAD_TYPE_TUPLE && !item->children) continue;
      item = tc_flat_item(ctx, item, 1);
      if (!item) dynamic = 1;
      else element = element ? tc_union(ctx, element, item) : item;
    }
    return tc_array(ctx, dynamic ? NULL : element);
  }
  if (op == TOAD_SEQ_FLAT) {
    if (count > 1) tc_error(ctx, node, "flat expects at most one depth");
    if (!count) return tc_array(ctx, tc_flat_item(ctx, element, 1));
    toad_type_t *depth = tc_walk(ctx, args[0]);
    tc_require(ctx, node, &number, depth, "flat depth");
    if (depth && depth->kind == TOAD_TYPE_LITERAL && named(depth, "int64") &&
        depth->literal.integer >= 0)
      return tc_array(ctx, tc_flat_item(ctx, element, (uint64_t)depth->literal.integer));
    return tc_array(ctx, NULL);
  }
  if (op == TOAD_SEQ_SORT) return tc_sorted(ctx, node, element, count, args);
  int search = op == TOAD_SEQ_INCLUDES || op == TOAD_SEQ_LAST_INDEX_OF || op == TOAD_SEQ_INDEX_OF;
  if (op == TOAD_SEQ_AT || op == TOAD_SEQ_SLICE || op == TOAD_SEQ_JOIN || search) {
    if ((op == TOAD_SEQ_AT && count != 1) || (search && !count) ||
        (op == TOAD_SEQ_JOIN && count > 1) || count > 2)
      tc_error(ctx, node, "Invalid argument count for %s", method);
    for (size_t i = 0; i < count; ++i) {
      toad_type_t *want = op == TOAD_SEQ_JOIN ? &string_type : search && !i ? element : &number;
      tc_require(ctx, args[i], want, tc_walk(ctx, args[i]), method);
    }
    if (op == TOAD_SEQ_AT) return tc_union(ctx, element, &null_type);
    if (op == TOAD_SEQ_SLICE) return tc_array(ctx, element);
    if (op == TOAD_SEQ_LAST_INDEX_OF) return &integer;
    if (op == TOAD_SEQ_INDEX_OF) return &number;
    return op == TOAD_SEQ_JOIN ? &string_type : &boolean;
  }
  if (!count || count > (reduce ? 2u : 1u)) {
    tc_error(ctx, node, "Invalid argument count for %s", method);
    return NULL;
  }
  toad_type_t *acc = count == 2 ? tc_walk(ctx, args[1]) : element;
  if (output && reduce) tc_require(ctx, node, output, acc, "Initial value");
  acc = output && reduce ? output : widen_scalar(acc);
  toad_type_t *types[] = {acc, element, &number, object};
  toad_type_t **hints = types + !reduce;
  size_t available = reduce ? 4 : 3;
  toad_type_t *result = tc_callback(ctx, node, args[0], method, hints, available);
  if (toad_is_predicate(result)) {
    if ((op == TOAD_SEQ_FILTER || op == TOAD_SEQ_FIND || op == TOAD_SEQ_FIND_LAST) &&
        result->result->literal.integer == 0 && element) {
      tc_variants_t matches = {0};
      tc_predicate_parts(ctx, node, &matches, element, result->children, 1);
      element = tc_variants(ctx, &matches);
    }
    result = &boolean;
  }
  if (op == TOAD_SEQ_FLAT_MAP) result = tc_flat_item(ctx, result, 1);
  if (output) {
    tc_require(ctx, node, output, result, reduce ? "Accumulator" : "Array callback result");
    tc_sequence_contract(ctx, node, reduce ? output : NULL, output);
    return reduce ? output : tc_array(ctx, output);
  }
  if (reduce) {
    tc_require(ctx, node, acc, result, "Accumulator");
    return acc;
  }
  if (op == TOAD_SEQ_MAP || op == TOAD_SEQ_FLAT_MAP) return tc_array(ctx, result);
  if (op == TOAD_SEQ_FILTER) return tc_array(ctx, element);
  if (op == TOAD_SEQ_FIND || op == TOAD_SEQ_FIND_LAST) return tc_union(ctx, element, &null_type);
  if (op == TOAD_SEQ_FIND_INDEX || op == TOAD_SEQ_FIND_LAST_INDEX) return &integer;
  if (op == TOAD_SEQ_FOREACH) return &void_type;
  return &boolean;
}

static toad_type_t *tc_coalesce(tc_t *ctx, toad_type_t *a, toad_type_t *b) {
  if (named(a, "null")) return b;
  if (!a || a->kind != TOAD_TYPE_UNION || !assignable(a, &null_type)) return a;
  toad_type_t *nonnull = tc_filter(ctx, a, NULL, &null_type, NULL, 0);
  return nonnull ? tc_union(ctx, nonnull, b) : b;
}

static toad_type_t *tc_assignment_result(tc_t *ctx, toad_update_t update, toad_type_t *old,
                                         toad_type_t *value) {
  if (!toad_conditional_update(update)) return value;
  if (old && old->optional) old = tc_union(ctx, old, &null_type);
  if (update == TOAD_UPDATE_NULLISH) return tc_coalesce(ctx, old, value);
  if (update == TOAD_UPDATE_OR) {
    if (old && old->kind == TOAD_TYPE_UNION)
      old = tc_filter(ctx, old, NULL, &null_type, NULL, 0);
    return named(old, "null") ? value : tc_union(ctx, old, value);
  }
  return named(old, "null") ? old : tc_union(ctx, old, value);
}

static toad_type_t *tc_rhs(tc_t *ctx, const toad_node_t *node, toad_node_t *rhs,
                            toad_type_t *expected) {
  tc_symbol_t *before = ctx->symbols;
  toad_type_t *type = tc_contextual(ctx, rhs, expected);
  if (toad_conditional_update(node->update)) tc_merge_flow(ctx, before, before, ctx->symbols);
  return type;
}

static int types_overlap(const toad_type_t *left, const toad_type_t *right) {
  if (assignable(left, right) || assignable(right, left)) return 1;
  if (left->kind == TOAD_TYPE_UNION) {
    for (const toad_type_t *p = left->children; p; p = p->next)
      if (types_overlap(p, right)) return 1;
  } else if (right->kind == TOAD_TYPE_UNION) return types_overlap(right, left);
  return 0;
}

static void tc_freeze_literal(toad_type_t *type) {
  if (type->kind == TOAD_TYPE_RECORD || type->kind == TOAD_TYPE_ARRAY ||
      type->kind == TOAD_TYPE_TUPLE || type->kind == TOAD_TYPE_UNION) {
    type->qualifiers |= TOAD_READONLY_ITEMS;
    for (toad_type_t *p = type->children; p; p = p->next) tc_freeze_literal(p);
  }
}

static toad_type_t *tc_assertion(tc_t *ctx, toad_node_t *node) {
  toad_node_t *expr = node->data.type_assertion.expression;
  toad_type_t *value = tc_walk(ctx, expr);
  if (node->data.type_assertion.kind == TOAD_ASSERT_CONST) {
    if (!expr || !value || (expr->type != TOAD_NODE_MAP_LITERAL &&
        expr->type != TOAD_NODE_VECTOR && !tc_literal(ctx, expr))) {
      tc_error(ctx, node, "as const requires a literal");
      return NULL;
    }
    toad_type_t single = *value;
    single.next = NULL;
    node->annotation = tc_persist(ctx, node, &single);
    if (!node->annotation) tc_error(ctx, node, "Out of memory storing literal type");
    else tc_freeze_literal(node->annotation);
    return node->annotation;
  }
  if (node->data.type_assertion.kind == TOAD_ASSERT_NON_NULL) {
    if (!value) return NULL;
    toad_type_t *present = tc_filter(ctx, value, NULL, &null_type, NULL, 0);
    if (!present) tc_error(ctx, node, "Non-null assertion on null");
    return present;
  }
  toad_type_t *expected = tc_annotation(ctx, node);
  if (node->data.type_assertion.kind == TOAD_ASSERT_SATISFIES) {
    tc_require(ctx, node, expected, value, "satisfies");
    return value;
  }
  if (!types_overlap(expected, value)) {
    type_preview_t from = {0}, to = {0};
    preview_type(&from, value, 0);
    preview_type(&to, expected, 0);
    tc_error(ctx, node, "Cannot assert '%s' as '%s'", from.text, to.text);
  }
  return expected;
}

/* Later programs may contain only calls, without any type syntax. Look
 * up script metadata without evaluating an expression or invoking a getter.
 * The borrowed references are valid for this validation pass only. */
typedef struct {
  toad_node_t *body;
  toad_node_t **args;
  size_t count;
  const toad_instance_t *instance;
  const toad_class_t *owner;
} tc_retained_t;

static int tc_retained_function(toad_env_t *env, const char *name, toad_value_t value,
                                tc_retained_t *out) {
  if (value.type == TOAD_VAL_FUNCTION) {
    out->body = value.data.function.body;
    out->args = value.data.function.arg_params;
    out->count = value.data.function.arg_count;
  } else {
    int bound = value.type == TOAD_VAL_BOUND_METHOD;
    toad_func_t *f = bound ? value.data.bound_method_val.method
                           : toad_registered_function(env, name, 0);
    if (!f || !f->is_script) return 0;
    out->body = f->data.script.body;
    out->args = f->data.script.arg_params;
    out->count = f->data.script.arg_count;
    if (bound) {
      out->instance = value.data.bound_method_val.instance;
      out->owner = f->owner_class;
    }
  }
  return out->body && (out->body->type_args || toad_is_guard(out->body->annotation));
}

static int tc_retained_method(toad_value_t value, const char *name) {
  if (toad_value_is_object_like(&value)) {
    const toad_value_t *slot = toad_map_get_ptr(&value, name);
    if (!slot) return 0;
    if (slot->type == TOAD_VAL_FUNCTION)
      return slot->data.function.body && (slot->data.function.body->type_args ||
                                          toad_is_guard(slot->data.function.body->annotation));
    if (slot->type == TOAD_VAL_BOUND_METHOD) {
      const toad_func_t *method = slot->data.bound_method_val.method;
      return method && method->is_script && method->data.script.body && method->data.script.body->type_args;
    }
    return 0;
  }
  int is_static = value.type == TOAD_VAL_CLASS;
  toad_class_t *klass = is_static ? value.data.class_val.klass :
      value.type == TOAD_VAL_INSTANCE ? value.data.instance_val.instance->klass : NULL;
  if (!klass) return 0;
  const toad_func_t *method = toad_class_lookup_method(klass, name, is_static);
  return method && method->is_script && tc_method_contract(method->data.script.body);
}

static int tc_retained_callback(toad_env_t *env, const toad_node_t *arg) {
  if (!arg || arg->type != TOAD_NODE_VARIABLE) return 0;
  const char *name = arg->data.variable.name;
  tc_retained_t target = {0};
  return tc_retained_function(env, name, toad_env_get(env, name), &target);
}

int toad_calls_retained_generic(toad_env_t *env, const toad_node_t *site) {
  const char *name = NULL;
  switch (site->type) {
  case TOAD_NODE_MEMBER_CALL: {
    const toad_node_t *receiver = site->data.member_call.object;
    const char *method = site->data.member_call.method;
    if (receiver && receiver->type == TOAD_NODE_VARIABLE &&
        tc_retained_method(toad_env_get(env, receiver->data.variable.name), method)) return 1;
    size_t count = site->data.member_call.arg_count;
    if (!count) return 0;
    if (count == 2 && !strcmp(method, "from"))
      return tc_retained_callback(env, site->data.member_call.args[1]);
    return site->data.member_call.args[0]->type == TOAD_NODE_VARIABLE &&
           toad_sequence_op(method) != TOAD_SEQ_NONE &&
           tc_retained_callback(env, site->data.member_call.args[0]);
  }
  case TOAD_NODE_NEW: name = site->data.new_expr.class_name; break;
  case TOAD_NODE_CLASS_DEF: name = site->data.class_def.parent_name; break;
  case TOAD_NODE_FUNCTION_CALL:
    name = site->data.function.name;
    if (name && site->data.function.arg_count == 2 && !strcmp(name, "sort") &&
        tc_retained_callback(env, site->data.function.args[1])) return 1;
    break;
  default: return 0;
  }
  if (!name) return 0;
  toad_value_t value = toad_env_get(env, name);
  if (value.type == TOAD_VAL_CLASS) {
    toad_node_t *def = toad_class_type_definition(value.data.class_val.klass);
    return def && tc_has_class_signatures(def);
  }
  tc_retained_t target = {0};
  return site->type == TOAD_NODE_FUNCTION_CALL && tc_retained_function(env, name, value, &target);
}

static toad_type_t *tc_retained_signature(tc_t *ctx, toad_node_t *site, const char *name,
                                           toad_value_t value, const toad_type_t *declared) {
  if (tc_signature_parameters(declared)) return tc_item(ctx, declared, NULL);
  tc_retained_t target = {0};
  if (!tc_retained_function(ctx->env, name, value, &target)) return NULL;
  tc_generic_t *bindings = NULL;
  if (target.instance) {
    const toad_type_t *actuals = toad_instance_arguments_for(target.instance, target.owner);
    if (actuals)
      bindings = tc_bind_class_args(ctx, toad_class_type_definition(target.owner), actuals);
  }
  toad_type_t *signature = tc_signature(ctx, target.args, target.count, target.body->annotation);
  signature = tc_generic_signature(ctx, signature, target.body->type_args);
  return tc_specialize(ctx, site, bindings, signature);
}

static int tc_retained_call(tc_t *ctx, toad_node_t *site, toad_type_t **result) {
  int member = site->type == TOAD_NODE_MEMBER_CALL;
  const char *name = member ? site->data.member_call.object->data.variable.name : site->data.function.name;
  if (!ctx->env || !name) return 0;
  toad_value_t value = toad_env_get(ctx->env, name);
  const toad_type_t *declared = toad_env_annotation(ctx->env, name);
  toad_node_t **args = member ? site->data.member_call.args : site->data.function.args;
  size_t count = member ? site->data.member_call.arg_count : site->data.function.arg_count;
  if (member) {
    const char *key = site->data.member_call.method;
    declared = declared && declared->kind == TOAD_TYPE_RECORD ? tc_field(declared, key) : NULL;
    const toad_value_t *slot = toad_value_is_object_like(&value) ? toad_map_get_ptr(&value, key) : NULL;
    if (!slot || (slot->type != TOAD_VAL_FUNCTION && slot->type != TOAD_VAL_BOUND_METHOD)) return 0;
    value = *slot;
  }
  toad_type_t *signature = tc_retained_signature(ctx, site, name, value, declared);
  if (!signature) return 0;
  *result = tc_call(ctx, site, signature, NULL, args, count);
  return 1;
}

/* The expression parser stores the raw spans and interpolation blocks.
 * Reconstruct missing empty spans without evaluating any expression twice.
 * Non-scalar values use the evaluator's dynamic string conversion. */
static toad_type_t *tc_template_expression(tc_t *ctx, toad_node_t *node) {
  if (!node->data.template_string.part_count) return &string_type;
  toad_type_t *head = tc_new(ctx, TOAD_TYPE_LITERAL, "string");
  if (!head) return NULL;
  head->literal.text = vstr_from_cstr("");
  toad_type_t *last = head;
  for (size_t i = 0; i < node->data.template_string.part_count && !ctx->failed; ++i) {
    toad_node_t *part = node->data.template_string.parts[i];
    if (part->type == TOAD_NODE_STRING) {
      if (last->literal.text.len) {
        toad_type_t *joined = tc_text(ctx, node, last->literal.text, part->data.string.value, (vstr){0});
        if (!joined) return NULL;
        last->literal.text = joined->literal.text;
      } else last->literal.text = part->data.string.value;
      continue;
    }
    toad_type_t *value = tc_walk(ctx, part);
    if (ctx->failed) return NULL;
    if (!value || !(value->kind == TOAD_TYPE_LITERAL || value->kind == TOAD_TYPE_PARAMETER ||
        named(value, "string") ||
        named(value, "null") || named(value, "@template") || tc_case_kind(value) ||
        (value->kind == TOAD_TYPE_NAME && numeric(value)))) value = &string_type;
    last->next = tc_item(ctx, value, NULL);
    if (!last->next) return NULL;
    last = last->next->next = tc_new(ctx, TOAD_TYPE_LITERAL, "string");
    if (!last) return NULL;
    last->literal.text = vstr_from_cstr("");
  }
  return tc_template(ctx, node, head);
}

/* Resolve before class member inference or ordinary index checking.
 * Text points into the same syntax arena as the original declaration.
 * The literal copier takes ownership when a closure outlives that arena. */
static void tc_inline_enum(tc_t *ctx, toad_node_t *site) {
  int dot = site->type == TOAD_NODE_MEMBER_ACCESS;
  toad_node_t *receiver = dot ? site->data.member_access.object : site->data.index_access.array;
  if (!receiver || receiver->type != TOAD_NODE_VARIABLE) return;
  tc_symbol_t *symbol = tc_find(ctx, receiver->data.variable.name, 0);
  if (!symbol || !toad_is_const_enum(symbol->definition)) return;
  toad_node_t *index = dot ? NULL : site->data.index_access.index;
  if (!dot && (!index || index->type != TOAD_NODE_STRING)) {
    tc_error(ctx, site, "Const enum '%s' requires a string literal index", symbol->name);
    return;
  }
  vstr key = dot ? vstr_from_cstr(site->data.member_access.member) : index->data.string.value;
  const toad_type_t *field = symbol->type->children;
  while (field && !vstr_eq(vstr_from_cstr(field->key), key)) field = field->next;
  if (!field) {
    tc_error(ctx, site, "Unknown member of const enum '%s'", symbol->name);
    return;
  }
  memset(&site->data, 0, sizeof(site->data));
  site->optional_chain = 0;
  if (named(field, "string")) {
    site->type = TOAD_NODE_STRING;
    site->data.string.value = field->literal.text;
  } else {
    site->type = TOAD_NODE_INTEGER;
    site->data.integer = field->literal.integer;
  }
}

static toad_type_t *tc_walk_node(tc_t *ctx, toad_node_t *node);

static toad_type_t *tc_walk(tc_t *ctx, toad_node_t *node) {
  return tc_shape(ctx, tc_walk_node(ctx, node));
}

static toad_type_t *tc_walk_node(tc_t *ctx, toad_node_t *node) {
  if (!node || ctx->failed) return NULL;
  if (ctx->has_erased_bindings && (node->type == TOAD_NODE_MEMBER_ACCESS || node->type == TOAD_NODE_INDEX)) {
    tc_inline_enum(ctx, node);
    if (ctx->failed) return NULL;
  }
  switch (node->type) {
  case TOAD_NODE_BLOCK:
    return tc_block(ctx, node);
  case TOAD_NODE_NUMBER:
    if (node->inferred_type != TOAD_VAL_BOOL) node->inferred_type = TOAD_VAL_NUMBER;
    return tc_literal(ctx, node);
  case TOAD_NODE_INTEGER:
    node->inferred_type = TOAD_VAL_INTEGER;
    return tc_literal(ctx, node);
  case TOAD_NODE_STRING:
    node->inferred_type = TOAD_VAL_STRING;
    return tc_literal(ctx, node);
  case TOAD_NODE_NULL:
    node->inferred_type = TOAD_VAL_NULL;
    return &null_type;
  case TOAD_NODE_THIS: {
    if (!ctx->owner || !tc_has_class_signatures(ctx->owner)) return NULL;
    toad_type_t *self = tc_new(ctx, TOAD_TYPE_NAME, ctx->owner->data.class_def.name);
    if (self) self->children = ctx->owner->type_args;
    return self;
  }
  case TOAD_NODE_VARIABLE: {
    const char *name = node->data.variable.name;
    if (name && (!strcmp(name, "true") || !strcmp(name, "false"))) return tc_literal(ctx, node);
    tc_symbol_t *sym = tc_prepare_named(ctx, tc_find(ctx, name, 0));
    if (sym && toad_ambient_constant(sym->definition)) {
      if (!sym->type || ctx->failed) {
        if (!ctx->failed) tc_error(ctx, node, "Unresolved declared constant '%s'", name);
        return NULL;
      }
      /* Flow facts may narrow the visible type. Validate the host value
       * against the declaration, which is stable across all branches. */
      node->annotation = tc_persist(ctx, node, sym->definition->annotation);
      if (!node->annotation) tc_error(ctx, node, "Cannot retain declared constant '%s'", name);
    } else if (tc_erased_binding(ctx, node, sym)) return NULL;
    return sym ? sym->type : NULL;
  }
  case TOAD_NODE_TYPE_ALIAS: {
    int ambient = toad_ambient_declaration(node);
    tc_symbol_t *symbol = tc_prepare_named(ctx, tc_find(ctx, node->data.variable.name, !ambient));
    if (ambient || toad_is_const_enum(node)) {
      if (!symbol || symbol->definition != node)
        tc_error(ctx, node, "%s requires a block declaration", ambient ? "Ambient declaration" : "Const enum");
      return NULL;
    }
    tc_symbol_t *saved = ctx->symbols;
    if (node->type_args) ++ctx->checking_alias;
    tc_open_parameters(ctx, node);
    tc_resolve(ctx, node, node->annotation);
    if (node->type_args) --ctx->checking_alias;
    ctx->symbols = saved;
    return NULL;
  }
  case TOAD_NODE_CONSTANT_DECL:
  case TOAD_NODE_ASSIGNMENT: {
    const char *name = node->data.assignment.name;
    int decl = node->data.assignment.declaration;
    toad_node_t *source = node->data.assignment.value;
    toad_node_t *definition = NULL;
    tc_generic_t *bindings = NULL;
    if (ctx->has_erased_bindings && decl && source && source->type == TOAD_NODE_MEMBER_ACCESS) {
      tc_inline_enum(ctx, source);
      if (ctx->failed) return NULL;
    }
    toad_type_t *type = NULL;
    toad_type_t *hint = NULL;
    if (source && source->type == TOAD_NODE_NEW && !source->type_args &&
        tc_builtin_promise(ctx, source->data.new_expr.class_name)) {
      if (decl) hint = type = tc_annotation(ctx, node);
      else {
        tc_symbol_t *target = tc_find(ctx, name, 0);
        if (target) hint = tc_write_type(target);
      }
    }
    toad_type_t *value = decl && source && source->type == TOAD_NODE_MEMBER_ACCESS
                             ? tc_read_member(ctx, source, &definition, &bindings)
                             : tc_rhs(ctx, node, source, hint);
    if (toad_type_reference(value)) value = tc_shape(ctx, value);
    if (decl && source && source->type == TOAD_NODE_VARIABLE) {
      tc_symbol_t *original = tc_find(ctx, source->data.variable.name, 0);
      if (original && value && value->kind == TOAD_TYPE_CALLABLE &&
          !toad_ambient_constant(original->definition)) {
        definition = original->definition;
        bindings = original->receiver;
      }
    }
    /* A module or function may return classes through an untyped record.
     * The capture pass binds their actual identity when the method is made. */
    if (source && name && !tc_find(ctx, name, 1) &&
        ((source->type == TOAD_NODE_MEMBER_ACCESS && (!value || named(value, "any"))) ||
         (source->type == TOAD_NODE_VARIABLE && tc_find(ctx, source->data.variable.name, 1))))
      tc_bind(ctx, name, NULL, source, 1);
    if (!type) type = tc_annotation(ctx, node);
    if (decl) {
      toad_node_t *init = node->data.assignment.value;
      if (!type && init && init->type == TOAD_NODE_TYPE_ASSERTION &&
          init->data.type_assertion.kind == TOAD_ASSERT_CONST)
        type = node->annotation = init->annotation;
      if (!node->optional_parameter) tc_require(ctx, node, type, value, name);
      if (!type && decl == toad_TOKEN_CONST && value)
        type = value->kind == TOAD_TYPE_LITERAL ? value : tc_mutable(ctx, value);
      if (!type && decl == toad_TOKEN_LET && value && !named(value, "null"))
        type = tc_mutable(ctx, value);
      if (node->data.assignment.value &&
          node->data.assignment.value->type == TOAD_NODE_FUNCTION_EXPRESSION && !type)
        type = value;
      tc_symbol_t *sym = tc_bind(ctx, name, type, definition ? definition : source, 0);
      if (sym) sym->receiver = bindings;
    } else {
      tc_symbol_t *sym = tc_find(ctx, name, 0);
      if (tc_erased_binding(ctx, node, sym)) return NULL;
      if (sym) {
        tc_require(ctx, node, tc_write_type(sym), value, name);
        value = tc_assignment_result(ctx, node->update, sym->type, value);
        tc_written(ctx, sym, value);
      } else if (toad_conditional_update(node->update)) value = NULL;
      else if (tc_call_target(ctx, value)) {
        sym = tc_bind(ctx, name, NULL, NULL, 0);
        tc_flow(ctx, sym, value, 1);
      }
    }
    return type ? type : value;
  }
  case TOAD_NODE_DESTRUCTURING_ASSIGNMENT: {
    toad_type_t *value = tc_walk(ctx, node->data.destructuring.value);
    toad_type_t *type = tc_annotation(ctx, node);
    tc_require(ctx, node, type, value, "Destructuring");
    tc_pattern_bind(ctx, node->data.destructuring.targets, type ? type : value,
                    node->data.destructuring.declaration, type != NULL ||
                    (value && (value->qualifiers & TOAD_READONLY_ITEMS)));
    return value;
  }
  case TOAD_NODE_GENERATOR_FUNCTION:
  case TOAD_NODE_FUNCTION_DEFINITION: {
    tc_symbol_t *sym = tc_prepare_named(ctx, tc_find(ctx, node->data.func_def.name, 0));
    if (!sym || sym->definition != node) tc_function(ctx, node, 0);
    toad_type_t *signature = tc_function(ctx, node, 1);
    if (sym && sym->definition == node && signature) sym->type = signature;
    return signature;
  }
  case TOAD_NODE_FUNCTION_EXPRESSION:
  case TOAD_NODE_METHOD:
    tc_function(ctx, node, 0);
    return tc_function(ctx, node, 1);
  case TOAD_NODE_YIELD: {
    toad_type_t *parts = ctx->generator ? ctx->generator->children : NULL;
    toad_type_t *value = node->data.yield_expr.value ? tc_walk(ctx, node->data.yield_expr.value)
                                                     : &null_type;
    if (node->data.yield_expr.delegate) {
      if (tc_generator_type(value)) {
        if (!ctx->async_body && named(value, "AsyncGenerator"))
          tc_error(ctx, node, "A synchronous generator cannot delegate to an async generator");
        toad_type_t *yielded = ctx->async_body ? tc_awaited(ctx, value->children) : value->children;
        tc_require(ctx, node, parts, yielded, "Delegated yield");
        toad_type_t *returned = value->children ? value->children->next : NULL;
        return ctx->async_body ? tc_awaited(ctx, returned) : returned;
      }
      if (value && (value->kind == TOAD_TYPE_ARRAY || value->kind == TOAD_TYPE_TUPLE)) {
        toad_type_t *item = tc_sequence_element(ctx, value);
        tc_require(ctx, node, parts, ctx->async_body ? tc_awaited(ctx, item) : item, "Delegated yield");
      } else if (named(value, "string")) tc_require(ctx, node, parts, &string_type, "Delegated yield");
      else if (numeric(value) || named(value, "boolean") || named(value, "null"))
        tc_error(ctx, node, "yield* expects an iterable");
      return &null_type;
    }
    tc_require(ctx, node, parts, ctx->async_body ? tc_awaited(ctx, value) : value, "Yield value");
    return parts && parts->next ? parts->next->next : NULL;
  }
  case TOAD_NODE_FUNCTION_CALL: {
    const char *name = node->data.function.name;
    if (name && !strcmp(name, "await") && node->data.function.arg_count == 1) {
      toad_type_t *input = tc_walk(ctx, node->data.function.args[0]);
      toad_type_t *output = tc_awaited(ctx, input);
      if (named(input, "Promise") && output && !named(output, "any") && !named(output, "unknown")) {
        toad_type_t signature = {.kind = TOAD_TYPE_CALLABLE, .name = "function",
                                 .result = tc_item(ctx, output, NULL)};
        node->annotation = tc_persist(ctx, node, &signature);
        if (!node->annotation) tc_error(ctx, node, "Cannot retain awaited result type");
      }
      return output;
    }
    if (name && !strcmp(name, TOAD_ASYNC_SUBMIT_NAME) && node->data.function.arg_count == 1) {
      toad_type_t *callback = tc_walk(ctx, node->data.function.args[0]);
      return tc_promise(ctx, callback ? tc_awaited(ctx, callback->result) : NULL);
    }
    tc_symbol_t *sym = tc_prepare_named(ctx, tc_find(ctx, name, 0));
    if (tc_erased_binding(ctx, node, sym)) return NULL;
    if ((!sym || (!sym->type && sym->definition && sym->definition->type == TOAD_NODE_VARIABLE)) &&
        name) {
      toad_node_t *def = tc_class(ctx, name);
      if (def && (tc_has_class_signatures(def) || node->type_args))
        return tc_construct(ctx, node, name, def, node->data.function.args,
                            node->data.function.arg_count);
    }
    if (!sym) {
      toad_type_t *retained = NULL;
      if (tc_retained_call(ctx, node, &retained)) return retained;
      if (node->type_args) {
        tc_error(ctx, node, "Function '%s' has no known generic signature", name ? name : "");
        return NULL;
      }
    }
    if (!sym && name && !strcmp(name, "sort")) {
      size_t count = node->data.function.arg_count;
      toad_node_t **args = node->data.function.args;
      if (!count) {
        tc_error(ctx, node, "sort expects an array");
        return NULL;
      }
      if (args[0]->type == TOAD_NODE_SPREAD || (count == 2 && args[1]->type == TOAD_NODE_SPREAD))
        return tc_call(ctx, node, NULL, NULL, args, count);
      toad_type_t *source = tc_walk(ctx, args[0]);
      if (!source && count == 2) source = tc_prior_sequence(ctx, args[0]);
      if (numeric(source) || named(source, "null") || named(source, "boolean") ||
          named(source, "string") || (source && source->kind == TOAD_TYPE_RECORD))
        tc_error(ctx, node, "sort expects an array");
      toad_type_t *item = source && (source->kind == TOAD_TYPE_ARRAY || source->kind == TOAD_TYPE_TUPLE)
                            ? tc_sequence_element(ctx, source) : NULL;
      return tc_sorted(ctx, node, item, count - 1, args + 1);
    }
    toad_type_t *signature = sym ? sym->type : NULL;
    if (sym && toad_ambient_constant(sym->definition)) {
      signature = tc_item(ctx, signature, NULL);
      if (!signature) return NULL;
      signature->qualifiers |= TOAD_AMBIENT_FUNCTION;
    }
    toad_type_t *result = tc_call_bound(ctx, node, signature, sym ? sym->definition : NULL,
                                        node->data.function.args, node->data.function.arg_count,
                                        sym ? sym->receiver : NULL);
    if (name && !strcmp(name, "typeof")) return &string_type;
    return result;
  }
  case TOAD_NODE_INVOKE:
    return tc_call(ctx, node, tc_walk(ctx, node->data.function.callee), NULL,
                   node->data.function.args, node->data.function.arg_count);
  case TOAD_NODE_MEMBER_ACCESS:
    return tc_member(ctx, node, tc_walk(ctx, node->data.member_access.object),
                     node->data.member_access.member);
  case TOAD_NODE_MEMBER_SET: {
    toad_type_t *obj = tc_walk(ctx, node->data.member_set.object);
    toad_type_t *value = tc_rhs(ctx, node, node->data.member_set.value, NULL);
    obj = tc_restore_member(ctx, node->data.member_set.object, obj, node->data.member_set.member);
    toad_type_t *want = tc_member(ctx, node, obj, node->data.member_set.member);
    tc_require(ctx, node, want, value, node->data.member_set.member);
    return tc_assignment_result(ctx, node->update, want, value);
  }
  case TOAD_NODE_MEMBER_CALL: {
    toad_node_t *receiver = node->data.member_call.object;
    if (receiver && receiver->type == TOAD_NODE_VARIABLE) {
      const char *name = receiver->data.variable.name;
      if (tc_builtin_promise(ctx, name)) return tc_promise_static(ctx, node);
      if ((!strcmp(name, "Object") || !strcmp(name, "Array")) && tc_builtin_namespace(ctx, name))
        return tc_collection_static(ctx, node, !strcmp(name, "Array"));
    }
    toad_type_t *obj = tc_walk(ctx, receiver);
    int is_static = !obj && receiver && receiver->type == TOAD_NODE_VARIABLE &&
                    tc_class(ctx, receiver->data.variable.name);
    toad_type_t *target = obj;
    if (is_static) target = tc_new(ctx, TOAD_TYPE_NAME, receiver->data.variable.name);
    if (!target && ctx->env && receiver && receiver->type == TOAD_NODE_VARIABLE &&
        !tc_find(ctx, receiver->data.variable.name, 0)) {
      toad_value_t value = toad_env_get(ctx->env, receiver->data.variable.name);
      if (value.type == TOAD_VAL_ENUM) {
        const toad_type_t *type = toad_env_annotation(ctx->env, receiver->data.variable.name);
        if (named(type, "Promise")) obj = target = tc_item(ctx, type, NULL);
      }
      if (node->data.member_call.arg_count && (value.type == TOAD_VAL_LIST ||
          value.type == TOAD_VAL_VECTOR || value.type == TOAD_VAL_TYPED_ARRAY))
        obj = target = tc_prior_sequence(ctx, receiver);
      if (toad_value_is_object_like(&value)) {
        toad_type_t *retained = NULL;
        if (tc_retained_call(ctx, node, &retained)) return retained;
      }
      if (value.type == TOAD_VAL_INSTANCE &&
          (node->type_args || tc_retained_method(value, node->data.member_call.method))) {
        const toad_instance_t *self = value.data.instance_val.instance;
        target = tc_new(ctx, TOAD_TYPE_NAME, self->klass->name);
        if (!target) return NULL;
        toad_type_t **tail = &target->children;
        for (const toad_type_t *p = toad_instance_type_arguments(self); p; p = p->next) {
          *tail = tc_item(ctx, p, NULL);
          if (!*tail) return NULL;
          tail = &(*tail)->next;
        }
      }
    }
    if (!target && receiver && receiver->type == TOAD_NODE_THIS && ctx->owner) {
      target = tc_new(ctx, TOAD_TYPE_NAME, ctx->owner->data.class_def.name);
      if (target) target->children = ctx->owner->type_args;
    }
    toad_node_t *method = NULL;
    tc_generic_t *bindings = NULL;
    toad_type_t *signature = tc_class_member(ctx, node, target, node->data.member_call.method,
                                            is_static, &method, &bindings);
    if (method && signature && signature->kind == TOAD_TYPE_CALLABLE && signature->next &&
        method->type == TOAD_NODE_METHOD && !toad_accessor_kind(method->data.method.name)) {
      if (node->type_args) tc_error(ctx, node, "Overloaded method takes no type arguments");
      toad_type_t group = {.kind = TOAD_TYPE_RECORD, .name = target->name, .children = signature};
      return tc_member_call(ctx, node, &group, signature->next);
    }
    if (method && signature && signature->kind == TOAD_TYPE_CALLABLE)
      return tc_call_bound(ctx, node, signature, method, node->data.member_call.args,
                           node->data.member_call.arg_count, bindings);
    toad_type_t *sig =
        obj && obj->kind == TOAD_TYPE_RECORD ? tc_field(obj, node->data.member_call.method) : NULL;
    if (tc_signature_parameters(sig))
      return tc_call(ctx, node, sig, NULL, node->data.member_call.args, node->data.member_call.arg_count);
    if (obj && (obj->kind == TOAD_TYPE_ARRAY || obj->kind == TOAD_TYPE_TUPLE)) {
      const char *member = node->data.member_call.method;
      if ((obj->qualifiers & TOAD_READONLY_ITEMS) &&
          (!strcmp(member, "push") || !strcmp(member, "pop")))
        tc_error(ctx, node, "Cannot call %s on a readonly array", member);
      toad_sequence_op_t op = toad_sequence_op(node->data.member_call.method);
      if (op != TOAD_SEQ_NONE) return tc_sequence(ctx, node, obj, op);
    }
    if (named(obj, "Promise")) return tc_promise_chain(ctx, node, obj->children);
    if (node->type_args) {
      tc_error(ctx, node, "Method '%s' has no known generic signature", node->data.member_call.method);
      return NULL;
    }
    if (tc_generator_type(obj)) {
      const char *method = node->data.member_call.method;
      size_t count = node->data.member_call.arg_count;
      toad_type_t *yielded = obj->children;
      toad_type_t *returned = yielded ? yielded->next : NULL;
      toad_type_t *sent = returned ? returned->next : NULL;
      if (count > 1 || (strcmp(method, "next") && strcmp(method, "throw") && strcmp(method, "return")))
        tc_error(ctx, node, "Invalid generator call '%s'", method);
      if (count) {
        toad_type_t *want = !strcmp(method, "next") ? sent : !strcmp(method, "return") ? returned : NULL;
        toad_type_t *input = tc_walk(ctx, node->data.member_call.args[0]);
        if (named(obj, "AsyncGenerator") && !strcmp(method, "return")) input = tc_awaited(ctx, input);
        tc_require(ctx, node, want, input, method);
      }
      toad_type_t *item = tc_iteration_step(ctx, 0, yielded);
      toad_type_t *step = tc_union(ctx, item, tc_iteration_step(ctx, 1, returned));
      return named(obj, "AsyncGenerator") ? tc_promise(ctx, step) : step;
    }
    if (obj && obj->kind == TOAD_TYPE_RECORD && !sig) {
      const char *member = node->data.member_call.method;
      toad_sequence_op_t op = toad_sequence_op(member);
      if (op == TOAD_SEQ_KEYS || op == TOAD_SEQ_VALUES || op == TOAD_SEQ_ENTRIES) {
        if (node->data.member_call.arg_count) tc_error(ctx, node, "%s expects no arguments", member);
        return tc_enumeration(ctx, obj, op, 0);
      }
      if (!strcmp(member, "delete") && node->data.member_call.arg_count == 1) {
        toad_node_t *key = node->data.member_call.args[0];
        if (key->type == TOAD_NODE_STRING) {
          toad_type_t *field = tc_field(obj, key->data.string.value.data);
          if (field && (!field->optional || (obj->qualifiers & TOAD_READONLY_ITEMS) ||
                        (field->qualifiers & TOAD_READONLY_FIELD)))
            tc_error(ctx, node, "Cannot delete required or readonly field '%s'", field->key);
        }
      }
    }
    if (obj && obj->kind == TOAD_TYPE_ARRAY && !strcmp(node->data.member_call.method, "push")) {
      for (size_t i = 0; i < node->data.member_call.arg_count; ++i) {
        toad_node_t *arg = node->data.member_call.args[i];
        toad_type_t *value = tc_walk(ctx, arg);
        if (arg->type == TOAD_NODE_SPREAD) value = tc_spread_element(ctx, arg, value);
        tc_require(ctx, arg, obj->children, value, "push");
      }
      return &number;
    }
    return tc_member_call(ctx, node, obj, sig);
  }
  case TOAD_NODE_BINARY_OP: {
    int op = node->data.binary.op;
    toad_type_t *a = tc_walk(ctx, node->data.binary.left);
    tc_symbol_t *saved = ctx->symbols;
    if (op == toad_TOKEN_AND || op == toad_TOKEN_OR)
      tc_narrow(ctx, node->data.binary.left, op == toad_TOKEN_AND);
    toad_type_t *b = tc_walk(ctx, node->data.binary.right);
    if (op == toad_TOKEN_AND || op == toad_TOKEN_OR || op == toad_TOKEN_NULLISH)
      tc_merge_flow(ctx, saved, saved, ctx->symbols);
    if (op == toad_TOKEN_NOT || op == toad_TOKEN_STRICT_EQ || op == toad_TOKEN_STRICT_NE ||
        op == toad_TOKEN_EQ || op == toad_TOKEN_NE || op == toad_TOKEN_LE || op == toad_TOKEN_LT ||
        op == toad_TOKEN_GE || op == toad_TOKEN_GT || op == toad_TOKEN_AND || op == toad_TOKEN_OR)
      return &boolean;
    if (op == toad_TOKEN_NULLISH) return tc_coalesce(ctx, a, b);
    if (op == toad_TOKEN_PLUS && (named(a, "string") || named(b, "string"))) return &string_type;
    if ((!a && node->data.binary.left) || !b) return NULL;
    if ((a && a->kind == TOAD_TYPE_UNION && !numeric(a)) ||
        (b->kind == TOAD_TYPE_UNION && !numeric(b)))
      tc_error(ctx, node, "Narrow union operands before arithmetic");
    if (numeric(b) && (!a || numeric(a)))
      return (!a || assignable(&integer,a)) && assignable(&integer,b) && op != toad_TOKEN_DIVIDE &&
                     op != toad_TOKEN_POWER
                 ? &integer
                 : &number;
    return NULL;
  }
  case TOAD_NODE_FLOW: {
    toad_type_t *value = node->data.flow.value
        ? tc_contextual(ctx, node->data.flow.value,
                        node->data.flow.type == toad_TOKEN_RETURN ? ctx->returns : NULL)
        : &void_type;
    if (node->data.flow.type == toad_TOKEN_RETURN) {
      toad_type_t *ret = ctx->returns;
      if (ctx->async_body) value = tc_awaited(ctx, value);
      if (ctx->getter_body && (!node->data.flow.value || named(value, "void")))
        tc_error(ctx, node, "Getter must return a value");
      tc_require(ctx, node, ret, value, "Return value");
      if (named(ret, "@conditional")) {
        if (!ctx->constant_result) ctx->constant_result = value ? value : &any;
        else if (!same_literal(ctx->constant_result, value)) ctx->constant_result = &any;
      }
    }
    return value;
  }
  case TOAD_NODE_IF: {
    toad_node_t *cond = node->data.if_stmt.condition;
    tc_walk(ctx, cond);
    tc_symbol_t *saved = ctx->symbols;
    tc_narrow(ctx, cond, 1);
    toad_type_t *yes = tc_walk(ctx, node->data.if_stmt.if_branch);
    tc_symbol_t *then_state = ctx->symbols;
    ctx->symbols = saved;
    tc_narrow(ctx, cond, 0);
    toad_type_t *no = tc_walk(ctx, node->data.if_stmt.else_branch);
    tc_symbol_t *else_state = ctx->symbols;
    if (terminates(node->data.if_stmt.if_branch)) then_state = else_state;
    else if (terminates(node->data.if_stmt.else_branch)) else_state = then_state;
    tc_merge_flow(ctx, saved, then_state, else_state);
    return tc_union(ctx, yes, no);
  }
  case TOAD_NODE_VECTOR:
  case TOAD_NODE_MAP_LITERAL: {
    int map = node->type == TOAD_NODE_MAP_LITERAL;
    toad_type_t *type =
        tc_new(ctx, map ? TOAD_TYPE_RECORD : TOAD_TYPE_TUPLE, map ? "object" : "tuple");
    if (!type) return NULL;
    toad_type_t **tail = &type->children;
    size_t n = map ? node->data.map_literal.count : node->data.vector.count;
    int unknown_length = 0;
    for (size_t i = 0; i < n && !ctx->failed; ++i) {
      toad_node_t *item = map ? node->data.map_literal.values[i] : node->data.vector.elements[i];
      const char *key = map ? node->data.map_literal.keys[i] : NULL;
      toad_type_t *value = tc_walk(ctx, item);
      int spread = map ? !key : item->type == TOAD_NODE_SPREAD;
      if (map && spread && (!value || named(value, "any") || named(value, "unknown") ||
                            named(value, "map") || named(value, "object"))) {
        /* Unknown keys may replace earlier fields. Keep subsequent
         * explicit field declarations precise and the remaining keys open. */
        if (!value || value->kind != TOAD_TYPE_RECORD || value->result) {
          toad_type_t *open = value && value->kind == TOAD_TYPE_RECORD ? value->result : &any;
          type->result = tc_item(ctx, open, NULL);
          if (!type->result) return NULL;
          type->result->optional = !named(open, "any");
          for (toad_type_t *p = type->children; p && !ctx->failed; p = p->next) {
            toad_type_t *next = p->next;
            const char *name = p->key;
            toad_type_t *joined = named(open, "any") ? &any : tc_union(ctx, p, open);
            if (!joined) return NULL;
            *p = *joined;
            p->key = name;
            p->next = next;
          }
          if (!value || value->kind != TOAD_TYPE_RECORD) continue;
        }
      }
      if (spread && value && value->kind == type->kind && (map || !value->result || i + 1 == n)) {
        if (!map) type->result = value->result;
        for (toad_type_t *p = value->children; p; p = p->next) {
          *tail = tc_item(ctx, p, map ? p->key : NULL);
          if (!*tail) return NULL;
          tail = &(*tail)->next;
        }
        continue;
      }
      if (spread && !map) {
        unknown_length = 1;
        value = tc_spread_element(ctx, item, value);
      }
      toad_type_t *t = tc_item(ctx, value, key);
      if (!t) return NULL;
      t->optional = 0;
      *tail = t;
      tail = &t->next;
    }
    return unknown_length ? tc_array(ctx, tc_sequence_element(ctx, type)) : type;
  }
  case TOAD_NODE_SLICE: {
    toad_type_t *source = tc_walk(ctx, node->data.slice.array);
    tc_require(ctx, node, &number, tc_walk(ctx, node->data.slice.start), "Slice start");
    tc_require(ctx, node, &number, tc_walk(ctx, node->data.slice.end), "Slice end");
    if (source && source->kind == TOAD_TYPE_TUPLE)
      return tc_array(ctx, tc_sequence_element(ctx, source));
    if (numeric(source) || named(source, "boolean")) tc_error(ctx, node, "Expected a sequence");
    return source;
  }
  case TOAD_NODE_INDEX:
  case TOAD_NODE_INDEX_SET: {
    toad_type_t *obj = tc_walk(ctx, node->data.index_access.array);
    toad_node_t *index = node->data.index_access.index;
    toad_type_t *key = tc_walk(ctx, index);
    toad_type_t *value = tc_rhs(ctx, node, node->data.index_access.value, NULL);
    toad_type_t *item = NULL;
    int write = node->type == TOAD_NODE_INDEX_SET;
    if (write) obj = tc_restore_member(ctx, node->data.index_access.array, obj,
                                      index->type == TOAD_NODE_STRING ? index->data.string.value.data : NULL);
    if (obj && write && (obj->qualifiers & TOAD_READONLY_ITEMS))
      tc_error(ctx, node, "Cannot write to a readonly collection");
    /* A plain subscript on an unconstrained container is a dynamic access.
     * For writes through a fixed key, the bound supplies the writable type.
     * The instantiated contract still guards the actual slot at runtime. */
    if (obj && obj->kind == TOAD_TYPE_PARAMETER && key &&
        key->kind != TOAD_TYPE_PARAMETER && !tc_dependent(key) && (write || !obj->children)) {
      obj = obj->children;
      if (obj && write && (obj->qualifiers & TOAD_READONLY_ITEMS))
        tc_error(ctx, node, "Cannot write to a readonly collection");
    }
    if (obj && key && (obj->kind == TOAD_TYPE_PARAMETER || tc_dependent(obj) ||
                       (obj->kind == TOAD_TYPE_RECORD && key->kind == TOAD_TYPE_PARAMETER))) {
      item = tc_resolve_projection(ctx, node, "@index", obj, key);
    } else if (obj && obj->kind == TOAD_TYPE_ARRAY) {
      tc_require(ctx, node, &number, key, "Array index");
      item = obj->children;
    } else if (obj && obj->kind == TOAD_TYPE_RECORD && index->type == TOAD_NODE_STRING) {
      item = tc_member(ctx, node, obj, index->data.string.value.data);
    } else if (obj && obj->kind == TOAD_TYPE_RECORD && obj->result) {
      tc_require(ctx, node, &string_type, key, "Record key");
      item = node->type == TOAD_NODE_INDEX_SET ? obj->result : tc_union(ctx, obj->result, &null_type);
    } else if (obj && obj->kind == TOAD_TYPE_TUPLE) {
      tc_require(ctx, node, &number, key, "Tuple index");
      if (index->type == TOAD_NODE_INTEGER) {
        item = obj->children;
        for (int64_t i = 0; item && i < index->data.integer; ++i)
          item = item->next;
        if (!item) item = toad_tuple_tail(obj);
        if (!item) tc_error(ctx, node, "Tuple index out of range");
      }
      if (node->type == TOAD_NODE_INDEX) {
        toad_type_t *slot = index->type == TOAD_NODE_INTEGER ? item : obj->children;
        while (slot && !slot->optional && index->type != TOAD_NODE_INTEGER) slot = slot->next;
        if (slot && slot->optional) {
          /* A temporary result has no binding from which to recover its shape. */
          node->annotation = tc_persist(ctx, node, tc_item(ctx, obj, NULL));
          if (item) item = tc_union(ctx, item, &null_type);
        }
      }
    }
    if (node->type == TOAD_NODE_INDEX_SET) {
      tc_require(ctx, node, item, value, "Indexed assignment");
      return tc_assignment_result(ctx, node->update, item, value);
    }
    return item;
  }
  case TOAD_NODE_FOR: {
    tc_symbol_t *saved = ctx->symbols;
    toad_node_t *init = node->data.for_loop.init;
    if (ctx->has_erased_bindings && !toad_visit_lexical_names(init, ctx, tc_shadow_erased))
      return NULL;
    if (init && init->type == TOAD_NODE_BLOCK) {
      /* All declarations remain visible to the test, body and update. */
      for (size_t i = 0; i < init->data.block.count && !ctx->failed; ++i)
        tc_walk(ctx, init->data.block.statements[i]);
    } else tc_walk(ctx, init);
    tc_walk(ctx, node->data.for_loop.condition);
    tc_symbol_t *before = ctx->symbols;
    tc_narrow(ctx, node->data.for_loop.condition, 1);
    tc_walk(ctx, node->data.for_loop.body);
    tc_walk(ctx, node->data.for_loop.post);
    tc_merge_flow(ctx, saved, before, ctx->symbols);
    break;
  }
  case TOAD_NODE_FOR_IN: {
    toad_type_t *collection = tc_walk(ctx, node->data.for_in.collection);
    tc_symbol_t *saved = ctx->symbols;
    toad_type_t *item = NULL;
    int awaiting = node->data.for_in.of_values == TOAD_FOR_AWAIT;
    if (tc_generator_type(collection)) {
      if (!awaiting && named(collection, "AsyncGenerator"))
        tc_error(ctx, node, "An async generator requires for await...of");
      if (!node->data.for_in.of_values) tc_error(ctx, node, "A generator requires for...of");
      item = collection->children;
    } else if (named(collection, "string")) item = &string_type;
    else if (collection && (collection->kind == TOAD_TYPE_ARRAY ||
                             collection->kind == TOAD_TYPE_TUPLE))
      item = tc_sequence_element(ctx, collection);
    else if (collection && collection->kind == TOAD_TYPE_RECORD)
      item = node->data.for_in.of_values ? tc_sequence_element(ctx, collection) : &string_type;
    if (ctx->has_erased_bindings && !node->data.for_in.declaration &&
        tc_erased_binding(ctx, node, tc_find(ctx, node->data.for_in.var_name, 0))) return NULL;
    tc_bind(ctx, node->data.for_in.var_name, awaiting ? tc_awaited(ctx, item) : item, NULL, 0);
    tc_walk(ctx, node->data.for_in.body);
    tc_merge_flow(ctx, saved, saved, ctx->symbols);
    break;
  }
  case TOAD_NODE_WHILE: {
    tc_walk(ctx, node->data.while_loop.condition);
    tc_symbol_t *before = ctx->symbols;
    tc_narrow(ctx, node->data.while_loop.condition, 1);
    tc_walk(ctx, node->data.while_loop.body);
    tc_merge_flow(ctx, before, before, ctx->symbols);
    break;
  }
  case TOAD_NODE_DO_WHILE:
    tc_walk(ctx, node->data.do_while.body);
    tc_walk(ctx, node->data.do_while.condition);
    break;
  case TOAD_NODE_TRY_CATCH: {
    tc_symbol_t *before = ctx->symbols;
    tc_walk(ctx, node->data.try_catch.try_body);
    if (node->data.try_catch.catch_body) {
      tc_symbol_t *normal = ctx->symbols;
      /* The try body can fail before an assignment takes place. */
      tc_merge_flow(ctx, before, before, normal);
      tc_bind(ctx, node->data.try_catch.catch_var, NULL, NULL, 0);
      tc_walk(ctx, node->data.try_catch.catch_body);
      tc_symbol_t *caught = ctx->symbols;
      if (terminates(node->data.try_catch.try_body)) normal = caught;
      else if (terminates(node->data.try_catch.catch_body)) caught = normal;
      tc_merge_flow(ctx, before, normal, caught);
    }
    tc_walk(ctx, node->data.try_catch.finally_body);
    break;
  }
  case TOAD_NODE_THROW:
    if (named(ctx->returns, "@conditional")) ctx->constant_result = &any;
    tc_walk(ctx, node->data.throw_stmt.value);
    break;
  case TOAD_NODE_TYPE_ASSERTION:
    return tc_assertion(ctx, node);
  case TOAD_NODE_SPREAD:
    return tc_walk(ctx, node->data.spread.child);
  case TOAD_NODE_SWITCH: {
    toad_node_t *subject = node->data.switch_stmt.value;
    tc_walk(ctx, subject);
    tc_symbol_t *saved = ctx->symbols;
    tc_symbol_t *exits = NULL;
    int reachable = 0;
    for (size_t i = 0; i < node->data.switch_stmt.case_count; ++i) {
      toad_node_t *label = node->data.switch_stmt.cases[i * 2];
      toad_node_t *body = node->data.switch_stmt.cases[i * 2 + 1];
      tc_walk(ctx, label);
      tc_symbol_t *before = ctx->symbols;
      toad_type_t *literal = tc_literal(ctx, label);
      tc_refine(ctx, subject, literal, 1);
      tc_walk(ctx, body);
      if (!terminates(body)) {
        if (reachable) tc_merge_flow(ctx, saved, exits, ctx->symbols);
        exits = ctx->symbols;
        reachable = 1;
      }
      ctx->symbols = before;
      tc_refine(ctx, subject, literal, 0);
    }
    tc_walk(ctx, node->data.switch_stmt.default_case);
    if (!terminates(node->data.switch_stmt.default_case)) {
      if (reachable) tc_merge_flow(ctx, saved, exits, ctx->symbols);
      exits = ctx->symbols;
      reachable = 1;
    }
    if (reachable) tc_merge_flow(ctx, saved, exits, exits);
    else ctx->symbols = saved;
    break;
  }
  case TOAD_NODE_FIELD_DECL: {
    toad_type_t *type = ctx->owner && tc_has_class_signatures(ctx->owner) ? node->annotation
                                                                  : tc_annotation(ctx, node);
    if (type) {
      node->data.field_decl.declared_type = type->kind == TOAD_TYPE_NAME && !type->children
                                             ? (char *)type->name : NULL;
    }
    if (node->data.field_decl.initializer)
      tc_require(ctx, node, type, tc_walk(ctx, node->data.field_decl.initializer),
                 node->data.field_decl.name);
    return type;
  }
  case TOAD_NODE_CLASS_DEF: {
    tc_symbol_t *saved = ctx->symbols;
    toad_node_t *outer = ctx->owner;
    ctx->owner = node;
    tc_symbol_t *symbol = tc_find(ctx, node->data.class_def.name, 1);
    if (symbol && symbol->definition == node) tc_prepare_named(ctx, symbol);
    else if (tc_has_class_signatures(node) || toad_class_base_type(node)) tc_class_signatures(ctx, node);
    int prepared = tc_has_class_signatures(node);
    if (prepared) tc_parameters(ctx, node, node->type_args, 0, 1);
    if (node->data.class_def.is_interface) {
      if (node->type_args) ++ctx->checking_alias;
      tc_open_parameters(ctx, node);
      if (node->type_args) --ctx->checking_alias;
    }
    toad_type_t *base = toad_class_base_type(node);
    toad_type_t **interfaces = base ? &base->next : &node->annotation;
    if (node->data.class_def.is_interface && node->annotation) {
      toad_type_t ref = {.kind = TOAD_TYPE_NAME, .name = node->data.class_def.name,
                         .children = node->type_args};
      tc_resolve(ctx, node, &ref);
    } else if (!node->data.class_def.is_interface && *interfaces &&
               (*interfaces)->kind == TOAD_TYPE_NAME) {
      toad_type_t shape = {.kind = TOAD_TYPE_RECORD, .name = node->data.class_def.name};
      tc_inherit(ctx, node, &shape);
      if (shape.children && !ctx->failed) {
        *interfaces = tc_persist(ctx, node, &shape);
        if (!*interfaces) tc_error(ctx, node, "Out of memory resolving class interfaces");
      } else *interfaces = NULL;
    }
    tc_symbol_t *class_scope = ctx->symbols;
    for (size_t i = 0; i < node->data.class_def.method_count && !ctx->failed; ++i) {
      toad_node_t *member = node->data.class_def.methods[i];
      ctx->symbols = prepared && tc_static_member(member) ? saved : class_scope;
      if (prepared && member->type == TOAD_NODE_METHOD) tc_function(ctx, member, 1);
      else tc_walk(ctx, member);
    }
    if (!prepared) tc_check_properties(ctx, node);
    if (base && !ctx->failed) tc_check_generic_overrides(ctx, node);
    ctx->owner = outer;
    ctx->symbols = saved;
    break;
  }
  case TOAD_NODE_INSTANCEOF:
    tc_walk(ctx, node->data.instanceof_expr.object);
    tc_walk(ctx, node->data.instanceof_expr.class_expr);
    return &boolean;
  case TOAD_NODE_NEW:
    if (ctx->has_erased_bindings &&
        tc_erased_binding(ctx, node, tc_find(ctx, node->data.new_expr.class_name, 0))) return NULL;
    if (tc_builtin_promise(ctx, node->data.new_expr.class_name))
      return tc_promise_constructor(ctx, node, NULL);
    return tc_construct(ctx, node, node->data.new_expr.class_name,
                        tc_class(ctx, node->data.new_expr.class_name),
                        node->data.new_expr.args, node->data.new_expr.arg_count);
  case TOAD_NODE_TEMPLATE_STRING:
    return tc_template_expression(ctx, node);
  default:
    break;
  }
  return NULL;
}

int toad_check_types(toad_node_t *root, toad_env_t *env, mem_pool_t *scratch, char *error,
                     size_t size) {
  tc_t ctx = {
      .pool = scratch, .syntax = root->arena, .env = env, .error = error, .error_size = size};
  tc_walk(&ctx, root);
  return ctx.failed ? -1 : 0;
}

/* Packed vectors lose the integer tag. Restore it only for contracts that
 * reject the double and accept the exact integer. Keep number[] packed. */
toad_value_t toad_restore_packed_integer(const toad_type_t *type, toad_value_t value,
                                         toad_env_t *env) {
  if (value.type == TOAD_VAL_NUMBER && type && !toad_type_accepts(type, value, env) &&
      value.data.number >= -9007199254740991.0 && value.data.number <= 9007199254740991.0 &&
      trunc(value.data.number) == value.data.number) {
    toad_value_t exact = toad_val_int((int64_t)value.data.number);
    if (toad_type_accepts(type, exact, env)) return exact;
  }
  return value;
}

/* A finite contract may describe an arbitrarily deep object graph.
 * Count following a back edge against one shared admission budget. */
typedef struct {
  size_t references;
  int exceeded;
} tc_value_budget_t;

static int tc_value_matches(const toad_type_t *type, toad_value_t value, toad_env_t *env,
                            unsigned depth, tc_value_budget_t *budget);

/* A Promise batch snapshots a finite sequence. This admission does not
 * give a set or typed array the mutable methods of an ordinary array. */
static int tc_sequence_value(const toad_type_t *type, toad_value_t value) {
  return value.type == TOAD_VAL_VECTOR || value.type == TOAD_VAL_LIST ||
         ((type->qualifiers & TOAD_PROMISE_BATCH) &&
          (value.type == TOAD_VAL_SET || value.type == TOAD_VAL_TYPED_ARRAY));
}

static int element_matches(const toad_type_t *type, toad_value_t value, toad_env_t *env,
                           unsigned depth, tc_value_budget_t *budget) {
  return type && (tc_value_matches(type, value, env, depth, budget) ||
                  (value.type == TOAD_VAL_NUMBER &&
                   toad_restore_packed_integer(type, value, env).type == TOAD_VAL_INTEGER));
}

/* A missing optional field and a method implemented on the prototype
 * satisfy the field without a stored value. */
static int field_matches(const toad_type_t *field, toad_value_t object, toad_env_t *env,
                         toad_value_t *child, int *present, unsigned depth,
                         tc_value_budget_t *budget) {
  if (object.type == TOAD_VAL_INSTANCE) {
    toad_instance_t *instance = object.data.instance_val.instance;
    const toad_property_t *property = toad_class_property(instance->klass, field->key, 0);
    if (property) {
      /* Structural validation must not invoke user accessors. Only compare
       * the public signatures. A later read/write executes the call frame. */
      *present = 0;
      const toad_func_t *reader = property->getter, *writer = property->setter;
      const toad_type_t *required = toad_env_type_arguments(env);
      if (!(field->qualifiers & TOAD_WRITEONLY_FIELD) &&
          (!reader || reader->access_level != TOAD_ACCESS_PUBLIC ||
           !assignable_in(field, reader->data.script.body->annotation, required,
                          toad_instance_arguments_for(instance, reader->owner_class)))) return 0;
      if (!(field->qualifiers & TOAD_READONLY_FIELD) &&
          (!writer || writer->access_level != TOAD_ACCESS_PUBLIC ||
           !assignable_in(writer->data.script.arg_params[0]->annotation, field,
                          toad_instance_arguments_for(instance, writer->owner_class), required))) return 0;
      return 1;
    }
    *present = toad_instance_get_field(instance, field->key, child);
    if (*present && toad_class_get_instance_field_access(instance->klass, field->key, NULL)
                        != TOAD_ACCESS_PUBLIC) {
      *present = 0;
      return 0;
    }
    if (*present && !(field->qualifiers & TOAD_READONLY_FIELD)) {
      toad_class_t *owner = NULL;
      toad_class_get_instance_field_access(instance->klass, field->key, &owner);
      const toad_type_t *declared = toad_member_type(owner, instance, field->key);
      if (declared && (declared->qualifiers & TOAD_READONLY_FIELD)) return 0;
    }
    if (!*present && field->kind == TOAD_TYPE_CALLABLE)
      return toad_instance_matches_method(instance, field, env);
  } else {
    const toad_value_t *slot = toad_map_get_ptr(&object, field->key);
    *present = slot != NULL;
    if (slot) *child = *slot;
  }
  return *present ? tc_value_matches(field, *child, env, depth, budget) : field->optional;
}

/* No script is invoked during admission. Compare the signatures we know,
 * including contravariant parameters, optional arguments and the result.
 * A native callback and unannotated values remain dynamically checked. */
static int accepts_signature(const toad_type_t *type, toad_node_t *const *params, size_t count,
                             const toad_node_t *body, const toad_type_t *required,
                             const toad_type_t *received) {
  if (tc_signature_parameters(type)) {
    if (!body || !body->type_args) return 0;
    mem_pool_t scratch;
    if (mem_init(&scratch, 0) != 0) return 0;
    tc_t ctx = {.pool = &scratch};
    toad_type_t *actual = tc_signature(&ctx, params, count, body->annotation);
    actual = tc_generic_signature(&ctx, actual, body->type_args);
    int ok = actual && tc_generic_compatible(&ctx, type, actual, required, received);
    mem_destroy(&scratch);
    return ok;
  }
  const toad_type_t *argument = type->children;
  int typed = body && body->annotation;
  for (size_t i = 0; i < count; ++i) {
    const toad_node_t *param = params[i];
    if (!param) return 0;
    if (param->annotation) typed = 1;
    int rest = param->type == TOAD_NODE_SPREAD;
    int optional = rest || param->optional_parameter || param->type == TOAD_NODE_ASSIGNMENT ||
                   param->type == TOAD_NODE_DESTRUCTURING_ASSIGNMENT;
    if ((!argument || argument->optional) && !optional) return 0;
    if (rest) {
      const toad_type_t *elem = param->annotation ? param->annotation->children : NULL;
      for (; argument; argument = argument->next) {
        const toad_type_t *actual = argument->optional == 2 ? argument->children : argument;
        if (!assignable_in(elem, actual, received, required)) return 0;
      }
      break;
    }
    if (!argument) continue;
    if (argument->optional == 2 || !assignable_in(param->annotation, argument, received, required)) return 0;
    argument = argument->next;
  }
  if (argument && typed) return 0;
  if (toad_is_guard(type->result) && (!body || !toad_is_guard(body->annotation))) return 0;
  return !body || tc_ignores_result(type->result) ||
         assignable_in(type->result, body->annotation, required, received);
}

static const toad_type_t *parameter_type(const toad_type_t *param, toad_env_t *env) {
  const toad_type_t *arg = type_argument(param, toad_env_type_arguments(env));
  return arg ? arg : param->children;
}

int toad_type_accepts(const toad_type_t *type, toad_value_t value, toad_env_t *env) {
  tc_value_budget_t budget = {0};
  return tc_value_matches(type, value, env, 1, &budget);
}

static int tc_value_matches(const toad_type_t *type, toad_value_t value, toad_env_t *env,
                            unsigned depth, tc_value_budget_t *budget) {
  if (!type || named(type, "any") || named(type, "unknown")) return 1;
  if (depth > TC_MAX_DEPTH ||
      (toad_type_reference(type) && ++budget->references > TC_MAX_TYPES)) {
    budget->exceeded = 1;
    return 0;
  }
  type = toad_type_shape(type);
  if (!type) return 0;
  switch (type->kind) {
  case TOAD_TYPE_LITERAL:
    if (named(type, "string"))
      return value.type == TOAD_VAL_STRING && vstr_eq(type->literal.text, value.data.string);
    if (named(type, "boolean"))
      return value.type == TOAD_VAL_BOOL && type->literal.integer == value.data.boolean;
    if (named(type, "number"))
      return value.type == TOAD_VAL_NUMBER && type->literal.number == value.data.number;
    return value.type == TOAD_VAL_INTEGER && type->literal.integer == value.data.integer;
  case TOAD_TYPE_UNION:
    for (const toad_type_t *t = type->children; t; t = t->next)
      if (tc_value_matches(t, value, env, depth + 1, budget)) return 1;
    return 0;
  case TOAD_TYPE_TUPLE:
  case TOAD_TYPE_ARRAY: {
    int vector = value.type == TOAD_VAL_VECTOR;
    if (!tc_sequence_value(type, value)) return 0;
    if (vector && type->kind == TOAD_TYPE_ARRAY && named(type->children, "number") &&
        type->children->kind == TOAD_TYPE_NAME) return 1;
    size_t n = toad_sequence_length(value);
    const toad_type_t *item = type->children;
    for (size_t i = 0; i < n; ++i) {
      toad_value_t v = toad_sequence_get(value, i);
      if (!element_matches(item ? item : toad_tuple_tail(type), v, env, depth + 1, budget)) return 0;
      if (type->kind == TOAD_TYPE_TUPLE && item) item = item->next;
    }
    return type->kind == TOAD_TYPE_ARRAY || !item || item->optional;
  }
  case TOAD_TYPE_RECORD:
    if (!toad_value_is_object_like(&value) && value.type != TOAD_VAL_INSTANCE) return 0;
    if (type->result) {
      if (!toad_value_is_object_like(&value)) return 0;
      toad_map_iter_t it = toad_map_iter_begin(&value);
      toad_value_t item;
      while (toad_map_iter_next(&it, NULL, &item))
        if (!tc_value_matches(type->result, item, env, depth + 1, budget)) return 0;
    }
    for (const toad_type_t *field = type->children; field; field = field->next) {
      toad_value_t child;
      int present;
      if (!field_matches(field, value, env, &child, &present, depth + 1, budget)) return 0;
    }
    return 1;
  case TOAD_TYPE_CALLABLE:
    if (value.type == TOAD_VAL_FUNCTION)
      return accepts_signature(type, value.data.function.arg_params, value.data.function.arg_count,
                               value.data.function.body, toad_env_type_arguments(env),
                               toad_env_type_arguments(value.data.function.closure_env));
    if (value.type == TOAD_VAL_BOUND_METHOD) {
      toad_func_t *method = value.data.bound_method_val.method;
      if (!method || !method->is_script) return method && !toad_is_guard(type->result);
      return accepts_signature(type, method->data.script.arg_params,
                               method->data.script.arg_count, method->data.script.body,
                               toad_env_type_arguments(env),
                               toad_instance_arguments_for(value.data.bound_method_val.instance,
                                                           method->owner_class));
    }
    return 0;
  case TOAD_TYPE_PARAMETER:
    return tc_value_matches(parameter_type(type, env), value, env, depth + 1, budget);
  case TOAD_TYPE_NAME:
    break;
  }
  if (tc_dependent(type)) {
    /* Local assertions can be evaluated in a loop. Never cache transient
     * annotations in a long-lived environment or mutate the shared AST. */
    mem_pool_t arena;
    if (mem_init(&arena, 0) != 0) return 0;
    toad_type_t view;
    const toad_type_t *resolved = toad_bind_contract(type, env, &arena, &view);
    int valid = resolved && !tc_dependent(resolved) &&
                tc_value_matches(resolved, value, env, depth + 1, budget);
    mem_destroy(&arena);
    return valid;
  }
  if (named(type, "@template"))
    return value.type == TOAD_VAL_STRING && tc_match_text(type, value.data.string, NULL, NULL, NULL, 0);
  if (value.type == TOAD_VAL_STRING && tc_case_kind(type))
    return tc_matches_case(tc_case_kind(type), value.data.string);
  if (named(type, "number")) return value.type == TOAD_VAL_INTEGER || value.type == TOAD_VAL_NUMBER;
  if (named(type, "float")) return value.type == TOAD_VAL_NUMBER;
  if (named(type, "int64") || named(type, "int") || named(type, "integer"))
    return value.type == TOAD_VAL_INTEGER;
  if (named(type, "boolean") || named(type, "bool")) return value.type == TOAD_VAL_BOOL;
  if (named(type, "null") || named(type, "undefined") || named(type, "void"))
    return value.type == TOAD_VAL_NULL;
  if (named(type, "object") || named(type, "map")) return toad_value_is_object_like(&value);
  if (named(type, "array")) return value.type == TOAD_VAL_LIST || value.type == TOAD_VAL_VECTOR;
  if (named(type, "function"))
    return value.type == TOAD_VAL_FUNCTION || value.type == TOAD_VAL_BOUND_METHOD;
  if (tc_generator_type(type))
    return value.type == TOAD_VAL_COROUTINE && value.data.coroutine.coro &&
           eval_generator_is_async(value.data.coroutine.coro) == named(type, "AsyncGenerator");
  if (named(type, "Promise"))
    return value.type == TOAD_VAL_ENUM &&
           vstr_eq(value.data.enum_val.type_name, vstr_from_cstr(TOAD_ASYNC_HANDLE_TYPE));
  if (named(type, type_name(value.type))) return 1;
  if (value.type == TOAD_VAL_INSTANCE && type->name) {
    toad_value_t klass = toad_env_get(env, type->name);
    toad_instance_t *instance = value.data.instance_val.instance;
    return klass.type == TOAD_VAL_CLASS && toad_instance_of(instance, klass.data.class_val.klass) &&
           (!type->children || matching_arguments(NULL, type->children,
                                                  toad_instance_arguments_for(instance, klass.data.class_val.klass),
                                                  toad_env_type_arguments(env), NULL));
  }
  return 0;
}

/* Only diagnose a rejected value. Follow the first failing child through
 * the same predicates used by admission, without serializing its contents. */
static void report_mismatch(const toad_type_t *type, toad_value_t value, toad_env_t *env,
                            const toad_node_t *site, const char *where) {
  type_preview_t path = {0}, expected = {0};
  preview_add(&path, where ? where : "value");
  int present = 1;
  tc_value_budget_t budget = {0};
  while (type && present && path.size < sizeof(path.text) - 1) {
    type = toad_type_shape(type);
    if (type->kind == TOAD_TYPE_PARAMETER) {
      type = parameter_type(type, env);
      continue;
    }
    if (type->kind == TOAD_TYPE_RECORD &&
        (toad_value_is_object_like(&value) || value.type == TOAD_VAL_INSTANCE)) {
      const toad_type_t *field = type->children;
      toad_value_t child = {.type = TOAD_VAL_NULL};
      if (type->result) {
        toad_map_iter_t it = toad_map_iter_begin(&value);
        const char *key = NULL;
        while (toad_map_iter_next(&it, &key, &child)) {
          if (toad_type_accepts(type->result, child, env)) continue;
          preview_add(&path, ".");
          preview_add(&path, key);
          break;
        }
        type = type->result;
        value = child;
        continue;
      }
      while (field && field_matches(field, value, env, &child, &present, 1, &budget)) field = field->next;
      if (!field) break;
      preview_add(&path, ".");
      preview_add(&path, field->key);
      type = field;
      value = child;
    } else if ((type->kind == TOAD_TYPE_TUPLE || type->kind == TOAD_TYPE_ARRAY) &&
               tc_sequence_value(type, value)) {
      size_t n = toad_sequence_length(value);
      const toad_type_t *item = type->children;
      size_t i = 0;
      for (; i < n; ++i) {
        if (!item && !(item = toad_tuple_tail(type))) break;
        toad_value_t v = toad_sequence_get(value, i);
        if (!element_matches(item, v, env, 1, &budget)) { value = v; break; }
        if (type->kind == TOAD_TYPE_TUPLE) item = item->next;
      }
      if (!item) break;
      char suffix[32];
      snprintf(suffix, sizeof(suffix), "[%zu]", i);
      preview_add(&path, suffix);
      type = item;
      present = i < n;
    } else break;
  }
  preview_type(&expected, type, 0);
  throw_error(env, site, "Type error: %s expects '%s' but received '%s'", path.text, expected.text,
              present ? type_name(value.type) : "missing");
}

int toad_check_value(const toad_type_t *type, toad_value_t value, toad_env_t *env,
                     const toad_node_t *site, const char *where) {
  tc_value_budget_t budget = {0};
  if (tc_value_matches(type, value, env, 1, &budget)) return 1;
  if (budget.exceeded)
    throw_error(env, site, "Type check limit exceeded for %s", where ? where : "value");
  else report_mismatch(type, value, env, site, where);
  return 0;
}

/* A partial mutation may only modify the selected variant. Switching a
 * discriminant requires a whole new value checked against the union. */
const toad_type_t *toad_active_type(const toad_type_t *contract, toad_value_t value,
                                   toad_env_t *env) {
  contract = toad_type_shape(contract);
  if (!contract) return NULL;
  if (contract->kind == TOAD_TYPE_PARAMETER) {
    const toad_type_t *actual = parameter_type(contract, env);
    return actual ? toad_active_type(actual, value, env) : contract;
  }
  if (contract->kind != TOAD_TYPE_UNION) return contract;
  for (const toad_type_t *part = contract->children; part; part = part->next)
    if (toad_type_accepts(part, value, env)) return toad_active_type(part, value, env);
  return NULL;
}

/* An empty array matches more than one variant. All old and new items
 * must fit a single branch. Never choose a different branch for each item. */
static int accepts_resize(const toad_type_t *type, toad_value_t current,
                          const toad_value_t *items, size_t count, int push, toad_env_t *env) {
  if (!type) return 1;
  if (type->qualifiers & TOAD_READONLY_ITEMS) return 0;
  if (toad_type_reference(type))
    return accepts_resize(type->result, current, items, count, push, env);
  if (type->kind == TOAD_TYPE_PARAMETER)
    return accepts_resize(parameter_type(type, env), current, items, count, push, env);
  if (type->kind == TOAD_TYPE_UNION) {
    for (const toad_type_t *p=type->children;p;p=p->next)
      if (toad_type_accepts(p,current,env) && accepts_resize(p,current,items,count,push,env)) return 1;
    return 0;
  }
  if (type->kind == TOAD_TYPE_TUPLE) {
    size_t size = current.type == TOAD_VAL_VECTOR ? current.data.vector.size : current.data.list.count;
    if (type->result && (type->result->qualifiers & TOAD_READONLY_ITEMS)) return 0;
    const toad_type_t *slot = type->children;
    if (!push) {
      for (; slot && !slot->optional; slot = slot->next) {
        if (!size) return 0;
        --size;
      }
      return size != 0;
    }
    /* Validate the whole batch before extending the array. Optional
     * positions are filled in order, followed by the homogeneous rest. */
    while (size && slot) {
      slot = slot->next;
      --size;
    }
    if (!slot && !type->result) return 0;
    for (size_t i = 0; i < count; ++i) {
      const toad_type_t *item = slot ? slot : toad_tuple_tail(type);
      if (!item || !toad_type_accepts(item, items[i], env)) return 0;
      if (slot) slot = slot->next;
    }
    return 1;
  }
  if (type->kind == TOAD_TYPE_ARRAY)
    for (size_t i=0;i<count;++i)
      if (!toad_type_accepts(type->children,items[i],env)) return 0;
  return 1;
}

int toad_check_resize(toad_env_t *env, const toad_node_t *site, const char *name,
                      const toad_type_t *type, toad_value_t current, const toad_value_t *items,
                      size_t count, int push) {
  if (accepts_resize(type,current,items,count,push,env)) return 1;
  if (type && (type->qualifiers & TOAD_READONLY_ITEMS))
    throw_error(env, site, "Type error: cannot resize readonly array '%s'", name);
  else if (type && type->kind == TOAD_TYPE_TUPLE && (!type->result || !push))
    throw_error(env,site,"Type error: cannot resize a tuple");
  else
    throw_error(env,site,"Type error: incompatible array elements for '%s'",name);
  return 0;
}

int toad_type_wants_integer(const toad_type_t *type) {
  if (!type) return 0;
  if (type->kind == TOAD_TYPE_PARAMETER) return toad_type_wants_integer(type->children);
  if (type->kind == TOAD_TYPE_UNION) {
    for (const toad_type_t *p = type->children; p; p = p->next)
      if (toad_type_wants_integer(p)) return 1;
  }
  return named(type,"int64") || named(type,"int") || named(type,"integer");
}

/* Numeric literals are packed into doubles. An explicit integer element
 * contract needs an integer on every read, including from an empty array
 * after push. Only convert exactly representable elements and only in an
 * independently owned binding or result. Ordinary number[] stays packed. */
int toad_materialize_elements(const toad_type_t *type, toad_value_t *owned, toad_env_t *env) {
  if (!type || !owned || (owned->type != TOAD_VAL_VECTOR && owned->type != TOAD_VAL_LIST &&
                          !toad_value_is_object_like(owned))) return 1;
  type = toad_active_type(type,*owned,env);
  if (!type) return 1;
  if (type->kind == TOAD_TYPE_RECORD && toad_value_is_object_like(owned)) {
    if (type->result) {
      toad_map_iter_t it = toad_map_iter_begin(owned);
      const char *key;
      while (toad_map_iter_next(&it, &key, NULL)) {
        toad_value_t *item = toad_map_get_ptr(owned, key);
        if (!toad_materialize_elements(type->result, item, env)) return 0;
      }
    }
    for (const toad_type_t *p=type->children;p;p=p->next) {
      toad_value_t *item = toad_map_get_ptr(owned,p->key);
      if (item && !toad_materialize_elements(p,item,env)) return 0;
    }
    return 1;
  }
  if (type->kind != TOAD_TYPE_ARRAY && type->kind != TOAD_TYPE_TUPLE) return 1;
  int tuple = type->kind == TOAD_TYPE_TUPLE;
  const toad_type_t *element = type->children;
  const toad_type_t *rest = toad_tuple_tail(type);
  if (owned->type == TOAD_VAL_VECTOR) {
    const toad_type_t *p = element;
    while (p && !toad_type_wants_integer(p->kind == TOAD_TYPE_PARAMETER ? parameter_type(p, env) : p))
      p = tuple ? p->next : NULL;
    if (!p && !toad_type_wants_integer(rest && rest->kind == TOAD_TYPE_PARAMETER
                                           ? parameter_type(rest, env) : rest)) return 1;
    toad_value_t list = toad_val_list_empty();
    for (size_t i=0;i<owned->data.vector.size;++i) {
      toad_value_t value = toad_val_num(owned->data.vector.data[i]);
      value = toad_restore_packed_integer(element ? element : rest, value, env);
      if (toad_list_push(&list,value) != 0) {
        toad_value_destroy(&list);
        env->aborted=1;
        snprintf(env->error_msg,sizeof(env->error_msg),"Cannot store integer array");
        return 0;
      }
      if (tuple && element) element=element->next;
    }
    toad_value_destroy(owned);
    *owned=list;
  } else if (owned->type == TOAD_VAL_LIST) {
    for (size_t i=0; (element || rest) && i<owned->data.list.count; ++i) {
      toad_value_t *item=&owned->data.list.items[i];
      const toad_type_t *contract = element ? element : rest;
      if (item->type == TOAD_VAL_NUMBER)
        *item = toad_restore_packed_integer(contract, *item, env);
      else if (!toad_materialize_elements(contract,item,env)) return 0;
      if (tuple && element) element=element->next;
    }
  }
  return 1;
}

/* The constructor of the declaring class may initialize its own readonly
 * fields via this. Writing through a shallow readonly field is distinct
 * from replacing the field itself. */
int toad_check_class_write(toad_class_t *owner, const char *name, toad_instance_t *instance, int direct,
                           const toad_node_t *receiver, toad_env_t *env, toad_value_t *owned) {
  const toad_type_t *type = toad_member_type(owner, instance, name);
  if (!type) return 1;
  if (direct && (type->qualifiers & TOAD_READONLY_FIELD) &&
      (!instance || !receiver || receiver->type != TOAD_NODE_THIS ||
       !env->current_method_is_constructor || eval_current_class(env) != owner)) {
    throw_error(env, receiver, "Cannot assign readonly field '%s'", name);
    return 0;
  }
  if (type->optional && owned->type == TOAD_VAL_NULL) return 1;
  return toad_check_value(type, *owned, env, receiver, name) &&
         toad_materialize_elements(type, owned, env);
}

/* Descend through value containers without retaining a pointer across
 * another evaluation. A readonly field protects its own slot, while a
 * readonly array protects element stores through any access path. */
int toad_project_element(toad_env_t *env, const toad_node_t *site, const char *name,
                         const toad_type_t **projection, toad_value_t current, const char *key,
                         size_t index, int writing) {
  const toad_type_t *declared = *projection;
  if (!declared) return 1;
  const toad_type_t *contract = toad_active_type(declared, current, env);
  if (!contract) {
    throw_error(env, site, "Type error: no matching variant for '%s'", name);
    return 0;
  }
  const toad_type_t *type = NULL;
  if (contract->kind == TOAD_TYPE_RECORD && key) {
    type = tc_field(contract, key);
    if (!type) type = contract->result;
  } else if (contract->kind == TOAD_TYPE_ARRAY) type = contract->children;
  else if (contract->kind == TOAD_TYPE_TUPLE) {
    type = contract->children;
    while (type && index) {
      type = type->next;
      --index;
    }
    if (!type) type = toad_tuple_tail(contract);
    if (!type) {
      throw_error(env, site, "Type error: tuple index out of range");
      return 0;
    }
  }
  if (writing && (((declared->qualifiers | contract->qualifiers) & TOAD_READONLY_ITEMS) ||
                  (key && type && (type->qualifiers & TOAD_READONLY_FIELD)))) {
    throw_error(env, site, "Type error: cannot write readonly entry '%s'", key ? key : name);
    return 0;
  }
  *projection = type;
  return 1;
}

int toad_check_element(toad_env_t *env, const toad_node_t *site, const char *name, const char *key,
                       size_t index, toad_value_t value) {
  const toad_type_t *type = toad_env_annotation(env, name);
  if (!type) return 1;
  toad_value_t current = {.type = TOAD_VAL_NULL};
  if (type->kind == TOAD_TYPE_UNION || type->kind == TOAD_TYPE_PARAMETER)
    current = toad_env_get(env, name);
  return toad_project_element(env, site, name, &type, current, key, index, 1) &&
         toad_check_value(type, value, env, site, key ? key : name);
}
