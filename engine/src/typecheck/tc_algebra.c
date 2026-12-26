#include "tc_internal.h"

toad_type_t tc_prim_number = {.name = "number"};
toad_type_t tc_prim_integer = {.name = "int64"};
toad_type_t tc_prim_boolean = {.name = "boolean"};
toad_type_t tc_prim_string = {.name = "string"};
toad_type_t tc_prim_null = {.name = "null"};
toad_type_t tc_prim_any = {.name = "any"};
toad_type_t tc_prim_void = {.name = "void"};
toad_type_t tc_prim_never = {.name = "never"};
toad_type_t tc_prim_unknown = {.name = "unknown"};

/* Diagnostic text has a fixed budget. Never format runtime values or walk
 * an arbitrarily large type just to print a truncated message. */
void tc_preview_add(type_preview_t *out, const char *text) {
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
    tc_preview_add(out, type->literal.integer ? "true" : "false");
  } else if (named(type, "string")) {
    vstr value = type->literal.text;
    tc_preview_add(out, "\"");
    for (size_t i = 0; i < value.len && out->size < sizeof(out->text) - 1; ++i) {
      unsigned char ch = (unsigned char)value.data[i];
      if (ch == '"' || ch == '\\') tc_preview_add(out, "\\");
      if (ch < 32 || ch == 127) {
        char escaped[5];
        snprintf(escaped, sizeof(escaped), "\\x%02x", (unsigned)ch);
        tc_preview_add(out, escaped);
      } else {
        char one[] = {(char)ch, 0};
        tc_preview_add(out, one);
      }
    }
    tc_preview_add(out, "\"");
  } else {
    char text[32];
    if (named(type, "number")) snprintf(text, sizeof(text), "%.17g", type->literal.number);
    else snprintf(text, sizeof(text), "%lld", (long long)type->literal.integer);
    tc_preview_add(out, text);
  }
}

void tc_preview_type(type_preview_t *out, const toad_type_t *type, unsigned depth) {
  if (!type || depth >= TYPE_PREVIEW_DEPTH) {
    tc_preview_add(out, type ? "..." : "dynamic");
    return;
  }
  if (type->qualifiers & TOAD_READONLY_ITEMS) tc_preview_add(out, "readonly ");
  if (toad_is_guard(type)) {
    if (toad_is_assertion(type)) tc_preview_add(out, "asserts ");
    tc_preview_add(out, type->result->key);
    if (!type->children) return;
    tc_preview_add(out, " is ");
    tc_preview_type(out, type->children, depth + 1);
    return;
  }
  if (tc_signature_parameters(type)) {
    tc_preview_add(out, "<");
    for (const toad_type_t *p = tc_signature_parameters(type); p && out->size < sizeof(out->text)-1; p = p->next) {
      tc_preview_add(out, p->name);
      if (p->children) {
        tc_preview_add(out, " extends ");
        tc_preview_type(out, p->children, depth + 1);
      }
      if (p->next) tc_preview_add(out, ", ");
    }
    tc_preview_add(out, ">");
  }
  if (named(type, "@conditional")) {
    const char *joins[] = {"", " extends ", " ? ", " : "};
    const toad_type_t *part = type->children;
    for (size_t i = 0; i < 4 && part; ++i, part = part->next) {
      tc_preview_add(out, joins[i]);
      tc_preview_type(out, part, depth + 1);
    }
    return;
  }
  if (named(type, "@mapped") && type->children && type->children->children) {
    const toad_type_t *param = type->children;
    tc_preview_add(out, "{[");
    tc_preview_add(out, param->name);
    tc_preview_add(out, " in ");
    tc_preview_type(out, param->children, depth + 1);
    if (param->children->next) {
      tc_preview_add(out, " as ");
      tc_preview_type(out, param->children->next, depth + 1);
    }
    tc_preview_add(out, "]: ");
    tc_preview_type(out, param->result, depth + 1);
    tc_preview_add(out, "}");
    return;
  }
  if (named(type, "@infer") && type->children) {
    tc_preview_add(out, "infer ");
    tc_preview_add(out, type->children->name);
    if (type->result) {
      tc_preview_add(out, " extends ");
      tc_preview_type(out, type->result, depth + 1);
    }
    return;
  }
  if (named(type, "@intersection") && type->result) {
    tc_preview_type(out, type->children, depth + 1);
    tc_preview_add(out, " & ");
    tc_preview_type(out, type->result, depth + 1);
    return;
  }
  if (named(type, "@index") || named(type, "@keyof")) {
    if (named(type, "@keyof")) tc_preview_add(out, "keyof ");
    tc_preview_type(out, type->children, depth + 1);
    if (type->result) {
      tc_preview_add(out, "[");
      tc_preview_type(out, type->result, depth + 1);
      tc_preview_add(out, "]");
    }
    return;
  }
  if (named(type, "@template")) {
    tc_preview_add(out, "`");
    int hole = 0;
    for (const toad_type_t *p = type->children; p && out->size < sizeof(out->text) - 1; p = p->next) {
      if (hole) {
        tc_preview_add(out, "${");
        tc_preview_type(out, p, depth + 1);
        tc_preview_add(out, "}");
      } else {
        for (size_t i = 0; i < p->literal.text.len && out->size < sizeof(out->text) - 1; ++i) {
          unsigned char c = (unsigned char)p->literal.text.data[i];
          char one[] = {(char)(c < 32 ? '?' : c), 0};
          tc_preview_add(out, one);
        }
      }
      hole = !hole;
    }
    tc_preview_add(out, "`");
    return;
  }
  if (type->kind == TOAD_TYPE_ARRAY) {
    int group = type->children && (type->children->kind == TOAD_TYPE_UNION ||
                                   type->children->kind == TOAD_TYPE_CALLABLE);
    if (group) tc_preview_add(out, "(");
    tc_preview_type(out, type->children, depth + 1);
    tc_preview_add(out, group ? ")[]" : "[]");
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
      tc_preview_add(out, "class ");
    tc_preview_add(out, describe_type(type));
    if (!type->children || type->kind == TOAD_TYPE_PARAMETER) return;
    open = "<"; close = ">";
    break;
  }
  if (type->kind == TOAD_TYPE_RECORD && type->result) {
    tc_preview_add(out, "Record<string, ");
    tc_preview_type(out, type->result, depth + 1);
    tc_preview_add(out, ">");
    return;
  }
  tc_preview_add(out, open);
  for (const toad_type_t *p = type->children; p && out->size < sizeof(out->text) - 1; p = p->next) {
    if (p != type->children) tc_preview_add(out, separator);
    if ((type->kind == TOAD_TYPE_RECORD || type->kind == TOAD_TYPE_CALLABLE) && p->key) {
      if (p->qualifiers & TOAD_READONLY_FIELD) tc_preview_add(out, "readonly ");
      if (p->optional == 2) tc_preview_add(out, "...");
      tc_preview_add(out, p->key);
      tc_preview_add(out, p->optional == 1 ? "?: " : ": ");
    }
    tc_preview_type(out, p, depth + 1);
    if (type->kind == TOAD_TYPE_TUPLE && p->optional) tc_preview_add(out, "?");
  }
  if (type->kind == TOAD_TYPE_TUPLE && type->result) {
    tc_preview_add(out, type->children ? ", ..." : "...");
    tc_preview_type(out, type->result, depth + 1);
  }
  if ((type->qualifiers & TOAD_DEFERRED_TYPE) && type->result) {
    tc_preview_add(out, ", ");
    tc_preview_type(out, type->result, depth + 1);
  }
  tc_preview_add(out, close);
  if (type->kind == TOAD_TYPE_CALLABLE) tc_preview_type(out, type->result, depth + 1);
}

void tc_error(tc_t *ctx, const toad_node_t *node, const char *fmt, ...) {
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

toad_type_t *tc_new(tc_t *ctx, toad_type_kind_t kind, const char *name) {
  toad_type_t *out = MEM_ALLOC(ctx->pool, toad_type_t);
  if (!out) {
    tc_error(ctx, NULL, "Out of memory");
    return NULL;
  }
  *out = (toad_type_t){.kind = kind, .name = name};
  return out;
}

toad_type_t *tc_item(tc_t *ctx, const toad_type_t *src, const char *key) {
  if (!src) src = &tc_prim_any;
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
toad_type_t *tc_shape(tc_t *ctx, toad_type_t *type) {
  if (!toad_type_reference(type)) return type;
  toad_type_t *shape = tc_item(ctx, type->result, type->key);
  if (shape) {
    shape->optional = type->optional;
    shape->qualifiers |= type->qualifiers & ~TOAD_RECURSIVE_REFERENCE;
  }
  return shape;
}

tc_symbol_t *tc_find(tc_t *ctx, const char *name, int is_type) {
  if (!name) return NULL;
  for (tc_symbol_t *sym = ctx->symbols; sym; sym = sym->next)
    if (sym->is_type == is_type && strcmp(sym->name, name) == 0) return sym;
  return NULL;
}

tc_symbol_t *tc_bind(tc_t *ctx, const char *name, toad_type_t *type, toad_node_t *definition,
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

int tc_erased_binding(tc_t *ctx, const toad_node_t *site, const tc_symbol_t *symbol) {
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
int tc_shadow_erased(void *context, const char *name) {
  tc_t *ctx = context;
  tc_symbol_t *outer = tc_find(ctx, name, 0);
  if (outer && toad_erased_binding(outer->definition)) tc_bind(ctx, name, NULL, NULL, 0);
  return !ctx->failed;
}

int tc_same_literal(const toad_type_t *a, const toad_type_t *b) {
  if (!a || !b || a->kind != TOAD_TYPE_LITERAL || b->kind != TOAD_TYPE_LITERAL) return 0;
  if (!named(a, b->name)) return 0;
  if (named(a, "string")) return vstr_eq(a->literal.text, b->literal.text);
  if (named(a, "number")) return a->literal.number == b->literal.number;
  return a->literal.integer == b->literal.integer;
}


toad_type_t *tc_literal(tc_t *ctx, const toad_node_t *node) {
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
    return &tc_prim_null;
  default:
    return NULL;
  }
}

toad_type_t *tc_widen_scalar(toad_type_t *type) {
  if (numeric(type)) return &tc_prim_number;
  if (!type || type->kind != TOAD_TYPE_LITERAL) return type;
  return named(type, "string") ? &tc_prim_string : &tc_prim_boolean;
}

toad_type_t *tc_field(const toad_type_t *type, const char *name) {
  type = toad_type_shape(type);
  if (!type || !name) return NULL;
  toad_type_t *field = NULL;
  for (toad_type_t *p = type->children; p; p = p->next)
    if (p->key && strcmp(p->key, name) == 0) field = p;
  return field;
}

const toad_type_t *tc_type_argument(const toad_type_t *param, const toad_type_t *args) {
  if (param && param->kind == TOAD_TYPE_PARAMETER) {
    for (; args; args = args->next)
      if (args->key && !((args->qualifiers ^ param->qualifiers) & TOAD_CLASS_PARAMETER) &&
          !strcmp(args->key, param->name)) return args;
  }
  return NULL;
}

int tc_generator_type(const toad_type_t *type) {
  return named(type, "Generator") || named(type, "AsyncGenerator");
}

/* Case conversion follows the same one-code-point mapping as the string
 * module. Intrinsics on an open string are predicates, so a retained
 * annotation can still validate a dynamic result without allocating. */
tc_case_t tc_case_kind(const toad_type_t *type) {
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

int tc_matches_case(tc_case_t op, vstr text) {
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
int tc_match_text(const toad_type_t *type, vstr text, tc_t *ctx,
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


static int assignable_visit(const tc_relation_t *path, const toad_type_t *want,
                            const toad_type_t *got, const toad_type_t *required,
                            const toad_type_t *received);

int tc_assignable_in(const toad_type_t *want, const toad_type_t *got,
                         const toad_type_t *required, const toad_type_t *received) {
  return assignable_visit(NULL, want, got, required, received);
}

int tc_assignable(const toad_type_t *want, const toad_type_t *got) {
  return tc_assignable_in(want, got, NULL, NULL);
}

/* Mutable class instances are invariant in their type parameters. */
int tc_matching_arguments(const tc_relation_t *path,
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
  if (a->kind == TOAD_TYPE_LITERAL) return tc_same_literal(a, b);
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
  if (required && (bound = tc_type_argument(want, required))) {
    want = bound;
    required = NULL;
  }
  if (received && (bound = tc_type_argument(got, received))) {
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
  if (want->kind == TOAD_TYPE_LITERAL) return tc_same_literal(want, got);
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
    return tc_matching_arguments(path, want->children, got->children, required, received) &&
           tc_matching_arguments(path, want->result, got->result, required, received);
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
         (!want->children || tc_matching_arguments(path, want->children, got->children, required, received));
}


static int tc_possible_contract(const toad_type_t *want, const toad_type_t *got);

void tc_require(tc_t *ctx, const toad_node_t *node, const toad_type_t *want,
                       const toad_type_t *got, const char *where) {
  if (want && want->kind == TOAD_TYPE_RECORD && got && got->kind == TOAD_TYPE_NAME) {
    /* An instance may acquire fields inside its constructor. Check the
     * realized shape at the binding/call boundary, after construction. */
    tc_symbol_t *cls = tc_find(ctx, got->name, 1);
    if (cls && cls->definition && cls->definition->type == TOAD_NODE_CLASS_DEF &&
        !cls->definition->data.class_def.is_interface) return;
    if (!cls && ctx->env && toad_env_lookup_class(ctx->env, got->name)) return;
  }
  if (!tc_assignable(want, got)) {
    if (want && (want->qualifiers & TOAD_DEFERRED_TYPE) && tc_possible_contract(want, got)) return;
    if (want && got && want->kind == TOAD_TYPE_NAME && got->kind == TOAD_TYPE_NAME &&
        !named(want, got->name)) {
      const toad_type_t *base = tc_as_base(ctx, node, got, want->name);
      if (base && tc_assignable(want, base)) return;
    }
    type_preview_t expected = {0}, actual = {0};
    tc_preview_type(&expected, want, 0);
    tc_preview_type(&actual, got, 0);
    tc_error(ctx, node, "%s expects '%s' but received '%s'", where, expected.text, actual.text);
  }
}

int tc_primitive_name(const char *name) {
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


toad_type_t *tc_resolve_items(tc_t *ctx, const toad_node_t *site, const toad_type_t *src) {
  toad_type_t *list = NULL, **tail = &list;
  for (; src && !ctx->failed; src = src->next) {
    toad_type_t *p = tc_resolve(ctx, site, src);
    if (!p) return NULL;
    *tail = p;
    tail = &p->next;
  }
  return list;
}

void tc_inherit(tc_t *ctx, const toad_node_t *definition, toad_type_t *derived) {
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
          (!tc_assignable(p, existing) || !tc_assignable(existing, p))) {
        /* Distinct signatures of one public method are overloads. */
        existing = NULL;
      }
      if (existing) {
        if ((!p->optional && existing->optional) || !tc_assignable(p, existing)) {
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
tc_operator_t tc_operator(const toad_type_t *type) {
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
int tc_expand(tc_t *ctx, const toad_node_t *site, unsigned depth) {
  if (ctx->failed) return 0;
  if (depth > TC_MAX_DEPTH || ++ctx->expanded > TC_MAX_TYPES) {
    tc_error(ctx, site, "Type expansion limit exceeded");
    return 0;
  }
  return 1;
}

void tc_variant(tc_t *ctx, const toad_node_t *site, tc_variants_t *out,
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

toad_type_t *tc_variants(tc_t *ctx, tc_variants_t *out) {
  if (ctx->failed) return NULL;
  if (!out->first) return tc_item(ctx, &tc_prim_never, NULL);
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

toad_type_t *tc_text(tc_t *ctx, const toad_node_t *site, vstr a, vstr b, vstr c) {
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
    tc_variant(ctx, site, out, &tc_prim_any);
    return;
  }
  if (!named(source, "string") && !tc_case_kind(source)) {
    tc_error(ctx, site, "%s requires a string type", op->name);
    return;
  }
  if (source->kind != TOAD_TYPE_LITERAL) {
    toad_type_t contract = {.kind = TOAD_TYPE_NAME, .name = op->name, .children = &tc_prim_string};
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
    tc_variant(ctx, site, out, &tc_prim_string);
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

toad_type_t *tc_template(tc_t *ctx, const toad_node_t *site, toad_type_t *parts) {
  if (!parts || ctx->failed) return NULL;
  if (toad_type_needs_bindings(parts)) {
    if (ctx->checking_alias) return tc_item(ctx, &tc_prim_any, NULL);
    toad_type_t *pattern = tc_new(ctx, TOAD_TYPE_NAME, "@template");
    if (pattern) pattern->children = parts;
    return pattern;
  }
  tc_variants_t prefixes = {0};
  tc_variant(ctx, site, &prefixes, parts);
  for (const toad_type_t *p = parts->next; p && !ctx->failed; p = p->next->next) {
    if (ctx->checking_alias && named(p, "any")) return tc_item(ctx, &tc_prim_any, NULL);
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
      return tc_item(ctx, &tc_prim_string, NULL);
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
  if (named(source, "any")) return tc_item(ctx, &tc_prim_any, NULL);
  if (named(source, "unknown")) return tc_item(ctx, &tc_prim_never, NULL);
  if (source->kind == TOAD_TYPE_ARRAY || source->kind == TOAD_TYPE_TUPLE) {
    if (source->kind == TOAD_TYPE_ARRAY || source->result) return tc_item(ctx, &tc_prim_integer, NULL);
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
  if (!keys) return tc_item(ctx, &tc_prim_string, NULL);
  if (!keys->children) return tc_item(ctx, &tc_prim_never, NULL);
  return keys->children->next ? keys : keys->children;
}

/* Resolve a single key without constructing a union. A numeric type on
 * a tuple selects multiple positions and is handled by tc_index_parts. */
const toad_type_t *tc_index_item(const toad_type_t *source, const toad_type_t *key) {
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
    if (optional) tc_variant(ctx, site, out, &tc_prim_null);
    tc_variant(ctx, site, out, toad_tuple_tail(source));
    return;
  }
  const toad_type_t *item = tc_index_item(source, key);
  if (!item) {
    tc_error(ctx, site, "Invalid index type for '%s'", describe_type(source));
    return;
  }
  tc_variant(ctx, site, out, item);
  if (item->optional && item != source->result) tc_variant(ctx, site, out, &tc_prim_null);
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
int tc_dependent(const toad_type_t *type) {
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
      return (toad_type_needs_bindings(want->children) || tc_assignable(want->children, got)) &&
             (toad_type_needs_bindings(want->result) || tc_assignable(want->result, got));
    case TC_CONDITIONAL: {
      const toad_type_t *yes = want->children->next->next;
      const toad_type_t *no = yes->next;
      return yes->kind == TOAD_TYPE_PARAMETER || no->kind == TOAD_TYPE_PARAMETER ||
             tc_dependent(yes) || tc_dependent(no) || tc_assignable(yes, got) || tc_assignable(no, got);
    }
    case TC_NON_NULLABLE: return !named(got, "null") && !named(got, "void");
    case TC_EXTRACT: return toad_type_needs_bindings(want->result) || tc_assignable(want->result, got);
    case TC_EXCLUDE: return toad_type_needs_bindings(want->result) || !tc_assignable(want->result, got);
    case TC_PARAMETERS: return got->kind == TOAD_TYPE_TUPLE || got->kind == TOAD_TYPE_ARRAY;
    case TC_RETURN_TYPE: case TC_AWAITED: return 1;
    default: return 0;
  }
}

toad_type_t *tc_resolve_projection(tc_t *ctx, const toad_node_t *site, const char *name,
                               toad_type_t *source, toad_type_t *key) {
  if (!source || ctx->failed) return NULL;
  if (!ctx->conditional_arm && key && source->kind == TOAD_TYPE_PARAMETER && !source->children) {
    const toad_type_t *bound = key;
    while (bound && bound->kind == TOAD_TYPE_PARAMETER) bound = bound->children;
    if (!named(bound, "@keyof") || !bound->children ||
        !tc_assignable(source, bound->children) || !tc_assignable(bound->children, source)) {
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
    if (named(source, "any") || named(key, "any")) return tc_item(ctx, &tc_prim_any, NULL);
    if (named(source, "unknown")) return tc_item(ctx, &tc_prim_unknown, NULL);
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
  if (named(left, "never") || named(right, "never")) return tc_item(ctx, &tc_prim_never, NULL);
  if (named(left, "any") || named(left, "unknown")) return tc_item(ctx, right, NULL);
  if (named(right, "any") || named(right, "unknown")) return tc_item(ctx, left, NULL);
  if (left->kind == TOAD_TYPE_PARAMETER || right->kind == TOAD_TYPE_PARAMETER ||
      tc_dependent(left) || tc_dependent(right)) {
    if (ctx->checking_alias) return tc_item(ctx, &tc_prim_any, NULL);
    return tc_defer(ctx, "@intersection", left, right);
  }
  if (left->kind != TOAD_TYPE_RECORD || right->kind != TOAD_TYPE_RECORD) {
    const toad_type_t *part = tc_assignable(left, right) ? right :
                              tc_assignable(right, left) ? left : &tc_prim_never;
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
      if (named(field, "never") && !field->optional) return tc_item(ctx, &tc_prim_never, NULL);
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
                                 : (op == TC_EXTRACT) == tc_assignable(test, type))) {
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
      if (!array->children) array->children = &tc_prim_any;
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
    if (toad_is_guard(result)) result = toad_is_assertion(result) ? &tc_prim_void : &tc_prim_boolean;
    tc_variant(ctx, site, out, result ? result : &tc_prim_any);
  } else {
    tc_parameter_tuples(ctx, site, out, type->children);
  }
}

static void tc_check_name(tc_t *ctx, const toad_node_t *site, const char *name) {
  if (!tc_primitive_name(name) && (!ctx->env || toad_env_get(ctx->env, name).type != TOAD_VAL_CLASS))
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

toad_type_t *tc_inferred_type(tc_t *ctx, const toad_node_t *site, toad_type_t *name,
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
  return found ? tc_variants(ctx, &choices) : &tc_prim_unknown;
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
    tc_bind(ctx, param->name, &tc_prim_never, NULL, 1);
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
tc_generic_t *tc_generic(tc_generic_t *bindings, const toad_type_t *param) {
  for (; bindings; bindings = bindings->next)
    if (bindings->class_parameter == !!(param->qualifiers & TOAD_CLASS_PARAMETER) &&
        !strcmp(bindings->name, param->name)) return bindings;
  return NULL;
}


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
    if (named(*names, "never")) return tc_item(ctx, &tc_prim_never, NULL);
    return copy ? tc_item(ctx, copy, NULL) : tc_specialize(ctx, site, &local, param->result);
  }
  tc_symbol_t *saved = ctx->symbols;
  tc_bind(ctx, param->name, key, NULL, 1);
  *names = param->children->next ? tc_resolve(ctx, site, param->children->next) : key;
  toad_type_t *value = NULL;
  if (*names && named(*names, "never")) {
    tc_check_names(ctx, site, param->result, 0);
    value = tc_item(ctx, &tc_prim_never, NULL);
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

toad_type_t *tc_mapped(tc_t *ctx, const toad_node_t *site, const toad_type_t *param,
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
    if (ctx->checking_alias) return tc_item(ctx, &tc_prim_any, NULL);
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
    toad_type_t *value = tc_map_value(ctx, site, param, &tc_prim_string, NULL, &names, bindings);
    if (!value) return NULL;
    value->optional = param->optional > 0;
    if (add_readonly) value->qualifiers |= TOAD_READONLY_FIELD;
    tc_remap_field(ctx, site, result, names, value, 0);
    return result;
  }
  if (!tc_record_keys(ctx, site, keys, NULL, result, &tc_prim_any)) return NULL;
  if (!result->children) {
    tc_map_value(ctx, site, param, &tc_prim_never, NULL, &names, bindings);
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
int tc_match_pattern(tc_t *ctx, const toad_node_t *site, const toad_type_t *test,
                            const toad_type_t *value, toad_type_t **captures, unsigned depth) {
  if (!test || !value || !tc_expand(ctx, site, depth)) return 0;
  if (named(test, "@infer")) {
    if (test->result && !tc_assignable(test->result, value)) return 0;
    toad_type_t *capture = tc_item(ctx, value, test->children->name);
    if (!capture) return 0;
    capture->next = *captures;
    *captures = capture;
    return 1;
  }
  if (named(value, "any") || named(value, "never")) return 1;
  if (toad_type_reference(test)) return tc_assignable(test, value);
  if (toad_type_reference(value)) value = value->result;
  if (!test->children && !test->result) return tc_assignable(test, value);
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
            if (!tc_assignable(arg, a->children)) return 0;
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
      } else if (!tc_assignable(arg, a)) return 0;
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
      if (!tc_match_pattern(ctx, site, a, b ? b : &tc_prim_any, captures, depth + 1)) return 0;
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
toad_type_t *tc_pending_condition(tc_t *ctx, toad_type_t *value, toad_type_t *test,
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

int tc_either_branch(const toad_type_t *value, const toad_type_t *test) {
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
                               : tc_assignable(test, value));
  tc_symbol_t *saved = ctx->symbols;
  tc_bind_inferred(ctx, site, names, captures, open);
  if (open) {
    ++ctx->conditional_arm;
    toad_type_t *positive = tc_resolve(ctx, site, yes);
    ctx->symbols = saved;
    toad_type_t *negative = tc_resolve(ctx, site, no);
    --ctx->conditional_arm;
    tc_variant(ctx, site, out, ctx->checking_alias ? &tc_prim_any :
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


toad_type_t *tc_apply_resolved(tc_t *ctx, const toad_node_t *site,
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
    return tc_item(ctx, &tc_prim_any, NULL);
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
    if (ctx->checking_alias) return tc_item(ctx, &tc_prim_any, NULL);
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
toad_node_t *tc_class(tc_t *ctx, const char *name) {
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


/* A generic argument used as an inference hole has no concrete type to
 * check yet. Keep the declaration's bound on this scratch pattern. */
void tc_require_type_argument(tc_t *ctx, const toad_node_t *site, toad_type_t *bound,
                                     toad_type_t *actual, const char *name) {
  if (ctx->infer_names && named(actual, "@infer")) {
    if (!actual->result) actual->result = bound;
    else tc_require(ctx, site, bound, actual->result, name);
  } else tc_require(ctx, site, bound, actual, name);
}

void tc_validate_guard(tc_t *ctx, const toad_node_t *site, const toad_type_t *result,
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

toad_type_t *tc_resolve(tc_t *ctx, const toad_node_t *site, const toad_type_t *src) {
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
      if (!tc_primitive_name(src->name)) {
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
