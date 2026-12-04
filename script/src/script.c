#include <toad/script.h>
#include <toad/engine.h>
#include <toad/plugin.h>
#include <toad/plugin_loader.h>
#include "memory/buffer.h"
#include "file/fs.h"
#include "threads/threads.h"
#include "internal.h"
#include "timer.h"
#include "task.h"
#include "worker_mod.h"
#include "host/internal.h"
#include <mir-gen.h>
#include <mir.h>

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void ts_print_value(const toad_value_t *val, int repl_mode);
static void set_error_msg(toad_script_ctx_t *ctx, const char *msg);
static void set_error(toad_script_ctx_t *ctx, toad_script_error_code_t code, const char *msg);
static void clear_error(toad_script_ctx_t *ctx);
toad_env_t *toad_env_snapshot(toad_env_t *env);
static void ts_context_destroy_final(toad_script_ctx_t *ctx);
static SALTS_THREAD_LOCAL unsigned char ts_context_thread_owner_token;

static const void *ts_context_current_thread_token(void) {
  return &ts_context_thread_owner_token;
}

int ts_context_is_owner_thread(const toad_script_ctx_t *ctx) {
  return ctx && ctx->owner_thread_token == ts_context_current_thread_token();
}

void ts_env_lock(toad_script_ctx_t *ctx) {
  const void *self;
  if (!ctx || !ctx->env_mutex_initialized) return;
  self = ts_context_current_thread_token();
  if (atomic_load_explicit(&ctx->env_lock_owner, memory_order_relaxed) == self &&
      ctx->env_lock_depth > 0) {
    ctx->env_lock_depth++;
    return;
  }
  sync_mutex_lock(&ctx->env_mutex);
  atomic_store_explicit(&ctx->env_lock_owner, self, memory_order_relaxed);
  ctx->env_lock_depth = 1;
}

void ts_env_unlock(toad_script_ctx_t *ctx) {
  const void *self;
  if (!ctx || !ctx->env_mutex_initialized) return;
  self = ts_context_current_thread_token();
  if (atomic_load_explicit(&ctx->env_lock_owner, memory_order_relaxed) != self ||
      ctx->env_lock_depth == 0)
    return;
  if (--ctx->env_lock_depth == 0) {
    atomic_store_explicit(&ctx->env_lock_owner, NULL, memory_order_relaxed);
    sync_mutex_unlock(&ctx->env_mutex);
  }
}

size_t ts_env_suspend_unlock(toad_script_ctx_t *ctx) {
  const void *self;
  size_t depth;
  if (!ctx || !ctx->env_mutex_initialized) return 0;
  self = ts_context_current_thread_token();
  if (atomic_load_explicit(&ctx->env_lock_owner, memory_order_relaxed) != self) return 0;
  depth = ctx->env_lock_depth;
  if (depth == 0) return 0;
  ctx->env_lock_depth = 0;
  atomic_store_explicit(&ctx->env_lock_owner, NULL, memory_order_relaxed);
  sync_mutex_unlock(&ctx->env_mutex);
  return depth;
}

void ts_env_resume_lock(toad_script_ctx_t *ctx, size_t saved_depth) {
  if (!ctx || !ctx->env_mutex_initialized || saved_depth == 0) return;
  sync_mutex_lock(&ctx->env_mutex);
  atomic_store_explicit(&ctx->env_lock_owner, ts_context_current_thread_token(),
                        memory_order_relaxed);
  ctx->env_lock_depth = saved_depth;
}

int ts_executor_ensure_capacity(toad_script_ctx_t *ctx, size_t required_capacity) {
  size_t queue_cap = 256u;
  coro_executor_config_t executor_config = CORO_EXECUTOR_CONFIG_DEFAULT;
  coro_executor_t *replacement;
  coro_executor_t *previous;

  if (!ctx || !ctx->executor) return -1;
  if (required_capacity <= ctx->executor_queue_capacity) return 0;
  if (atomic_load_explicit(&ctx->closing, memory_order_acquire) ||
      coro_executor_current() == ctx->executor ||
      toad_script_task_active_count(ctx) != 0 ||
      toad_script_timer_active_count(ctx) != 0)
    return -1;

  while (queue_cap < required_capacity) {
    if (queue_cap > SIZE_MAX / 2u) return -1;
    queue_cap *= 2u;
  }

  executor_config.worker_count = 1;
  executor_config.queue_capacity_per_worker = queue_cap;
  executor_config.coroutine_pool.max_capacity = queue_cap > 1024u ? 1024u : queue_cap;
  replacement = coro_executor_create(&executor_config);
  if (!replacement) return -1;

  previous = ctx->executor;
  ctx->executor = replacement;
  ctx->executor_queue_capacity = queue_cap;
  (void)coro_executor_shutdown(previous);
  (void)coro_executor_wait(previous);
  (void)coro_executor_destroy(previous);
  return 0;
}

const char *toad_script_version(void) { return TOAD_SCRIPT_VERSION_STRING; }

static int ts_copy_path(char *dst, size_t dst_size, const char *src) {
  if (!dst || dst_size == 0 || !src) return -1;

  size_t len = strlen(src);
  if (len >= dst_size) return -1;

  memcpy(dst, src, len + 1);
  return 0;
}

static int ts_push_script_dir(toad_script_ctx_t *ctx, const char *path, char **prev_dir) {
  char dirname[SALTS_FS_MAX_PATH];
  char *new_dir = NULL;

  if (!ctx || !path || !prev_dir) return -1;
  if (fs_path_dirname(path, dirname, sizeof(dirname)) != 0) return -1;

  new_dir = strdup(dirname);
  if (!new_dir) return -1;

  *prev_dir = ctx->current_script_dir;
  ctx->current_script_dir = new_dir;
  return 0;
}

static void ts_pop_script_dir(toad_script_ctx_t *ctx, char *prev_dir) {
  if (!ctx) return;

  free(ctx->current_script_dir);
  ctx->current_script_dir = prev_dir;
}

int ts_resolve_script_path(toad_script_ctx_t *ctx, const char *name, char *resolved,
                                  size_t resolved_size) {
  if (!ctx || !name || !resolved || resolved_size == 0) return -1;

  while (name[0] == '.' && (name[1] == '/' || name[1] == '\\')) {
    name += 2;
  }

  if (fs_path_is_absolute(name) || !ctx->current_script_dir || !ctx->current_script_dir[0]) {
    return ts_copy_path(resolved, resolved_size, name);
  }

  return fs_path_join(resolved, resolved_size, ctx->current_script_dir, name);
}

static int ts_prepare_expr(toad_script_ctx_t *ctx, const char *script) {
  if (!ctx || !script) return -1;

  if (ctx->expr && ctx->expr_source && strcmp(ctx->expr_source, script) == 0) {
    clear_error(ctx);
    return 0;
  }

  if (ctx->expr) {
    if (!ctx->expr_in_compiled_asts) {
      toad_free(ctx->expr);
    }
    ctx->expr = NULL;
    ctx->expr_in_compiled_asts = 0;
  }
  free(ctx->expr_source);
  ctx->expr_source = NULL;

  ctx->expr = toad_script_parse_with_error(ctx, script);
  if (!ctx->expr) return -1;

  ctx->expr_source = strdup(script);
  if (!ctx->expr_source) {
    toad_free(ctx->expr);
    ctx->expr = NULL;
    ctx->expr_in_compiled_asts = 0;
    set_error(ctx, TOAD_SCRIPT_ERROR_OOM, "Out of memory");
    return -1;
  }

  return 0;
}

static void ts_context_destroy_final(toad_script_ctx_t *ctx) {
  if (!ctx) return;

  ts_task_scheduler_destroy(ctx);
  ts_timer_scheduler_destroy(ctx);
  ts_worker_pool_destroy(ctx->worker_pool);
  if (ctx->executor) {
    (void)coro_executor_destroy(ctx->executor);
    ctx->executor = NULL;
  }

  // Free JIT cache copied script strings
  for (int i = 0; i < TS_JIT_CACHE_SIZE; ++i) {
    free(ctx->jit_cache[i].script);
  }

  /* MIR code stores pointers into compiled AST nodes. Finish MIR contexts before
   * tearing down AST arenas that those contexts may reference. */
  if (ctx->mir_ctx) {
    if (ctx->mir_gen_initialized) MIR_gen_finish(ctx->mir_ctx);
    MIR_finish(ctx->mir_ctx);
  }
  if (ctx->mir_interp_ctx) {
    MIR_finish(ctx->mir_interp_ctx);
  }
  if (ctx->script_mir_ctx) {
    MIR_finish(ctx->script_mir_ctx);
  }
  ts_mir_owned_string_blocks_destroy(ctx->mir_owned_string_blocks);
  ctx->mir_owned_string_blocks = NULL;

  /* expr is freed by compiled_asts[] loop below if expr_in_compiled_asts == 1;
   * otherwise free it directly here. */
  if (ctx->expr && !ctx->expr_in_compiled_asts) toad_free(ctx->expr);
  free(ctx->expr_source);

  // Free compiled ASTs
  if (ctx->compiled_asts) {
    for (size_t i = 0; i < ctx->compiled_ast_count; ++i) {
      if (ctx->compiled_asts[i]) {
        toad_free(ctx->compiled_asts[i]);
      }
    }
    free(ctx->compiled_asts);
  }

  // Free imported modules
  imported_module_t *mod = ctx->imports;
  while (mod) {
    imported_module_t *next = mod->next;
    free(mod->name);
    if (mod->expr) toad_free(mod->expr);
    if (mod->has_exports && toad_value_is_object_like(&mod->exports)) toad_map_free(&mod->exports);
    free(mod);
    mod = next;
  }

  toad_env_free(&ctx->env);

  /* End all callback borrows before releasing provider code/metadata leases. */
  ts_host_registry_destroy(ctx);
  ts_host_plugins_destroy(ctx);

  // Unload plugins after env teardown, so module/function pointers are no longer referenced.
  for (size_t i = 0; i < ctx->plugin_count; ++i) {
    toad_plugin_unload(ctx->plugins[i]);
    free(ctx->loaded_names[i]);
  }

  free(ctx->current_script_dir);
  mem_destroy(&ctx->scratch_arena);
  if (ctx->env_mutex_initialized) {
    sync_mutex_destroy(&ctx->env_mutex);
    ctx->env_mutex_initialized = 0;
  }
  free(ctx);
}

void ts_context_retain(toad_script_ctx_t *ctx) {
  if (!ctx) return;
  (void)atomic_fetch_add_explicit(&ctx->ref_count, 1U, memory_order_relaxed);
}

void ts_context_release(toad_script_ctx_t *ctx) {
  if (!ctx) return;
  if (atomic_fetch_sub_explicit(&ctx->ref_count, 1U, memory_order_acq_rel) == 1U)
    ts_context_destroy_final(ctx);
}

void toad_script_free(toad_script_ctx_t *ctx) {
  if (!ctx) return;
  /* Guard against self-deadlock if called from an executor callback on the
   * context's own shard. */
  if (ctx->executor && coro_executor_current() == ctx->executor) {
    set_error(ctx, TOAD_SCRIPT_ERROR_STATE,
              "toad_script_free cannot be called from an executor callback");
    return;
  }
  if (atomic_exchange_explicit(&ctx->closing, 1, memory_order_acq_rel)) return;
  ts_timer_scheduler_shutdown(ctx);
  ts_task_scheduler_shutdown(ctx);
  if (ctx->executor) {
    ts_env_lock(ctx);
    ts_worker_pool_shutdown(ctx->worker_pool);
    ts_env_unlock(ctx);
  }
  if (ctx->executor) {
    (void)coro_executor_shutdown(ctx->executor);
    (void)coro_executor_wait(ctx->executor);
  }
  /* Task waiters have detached. Join Worker threads before releasing the
   * context, even when a Host module or result still retains it. */
  ts_worker_pool_destroy(ctx->worker_pool);
  ctx->worker_pool = NULL;
  ts_context_release(ctx);
}

static void set_error_msg(toad_script_ctx_t *ctx, const char *msg) {
  if (!ctx) return;
  if (msg) {
    strncpy(ctx->error_msg, msg, sizeof(ctx->error_msg) - 1);
    ctx->error_msg[sizeof(ctx->error_msg) - 1] = '\0';
    return;
  }
  ctx->error_msg[0] = '\0';
}

static void set_error(toad_script_ctx_t *ctx, toad_script_error_code_t code, const char *msg) {
  if (!ctx) return;
  ctx->error_code = code;
  set_error_msg(ctx, msg);
}

static void clear_error(toad_script_ctx_t *ctx) {
  if (!ctx) return;
  ctx->error_code = TOAD_SCRIPT_ERROR_NONE;
  set_error_msg(ctx, NULL);
}

static int ts_context_interrupt_safe_point(void *user_data,
                                           toad_safe_point_kind_t kind,
                                           size_t cost) {
  toad_script_ctx_t *ctx = (toad_script_ctx_t *)user_data;
  (void)kind;
  (void)cost;
  if (!ctx || !ctx->interrupt || !ctx->interrupt(ctx->interrupt_user_data)) return 0;

  set_error(ctx, TOAD_SCRIPT_ERROR_CANCELLED, "script execution interrupted");
  ctx->env.aborted = 1;
  snprintf(ctx->env.error_msg, sizeof(ctx->env.error_msg), "%s",
           "script execution interrupted");
  return 1;
}

int toad_script_set_interrupt(toad_script_ctx_t *ctx,
                               toad_script_interrupt_fn interrupt,
                               void *user_data) {
  if (!ctx || atomic_load_explicit(&ctx->closing, memory_order_acquire)) return -1;

  ctx->interrupt = interrupt;
  ctx->interrupt_user_data = interrupt ? user_data : NULL;
  if (interrupt) {
    ctx->env.safe_point = ts_context_interrupt_safe_point;
    ctx->env.safe_point_user_data = ctx;
  } else if (ctx->env.safe_point == ts_context_interrupt_safe_point &&
             ctx->env.safe_point_user_data == ctx) {
    ctx->env.safe_point = NULL;
    ctx->env.safe_point_user_data = NULL;
  }
  return 0;
}

static int ts_memory_policy_valid(const toad_script_memory_policy_t *policy) {
  return policy && policy->profile >= TOAD_SCRIPT_MEMORY_BATCH &&
         policy->profile <= TOAD_SCRIPT_MEMORY_SANDBOX &&
         policy->max_context_bytes > 0 && policy->max_task_bytes > 0 &&
         policy->max_external_value_bytes > 0 &&
         policy->scratch_trim_threshold_bytes > 0 &&
         policy->max_external_value_bytes <= policy->max_task_bytes &&
         policy->max_task_bytes <= policy->max_context_bytes;
}

int toad_script_memory_policy_init(toad_script_memory_profile_t profile,
                                    toad_script_memory_policy_t *policy) {
  static const toad_script_memory_policy_t policies[] = {
      {TOAD_SCRIPT_MEMORY_BATCH, 512U * 1024U * 1024U, 64U * 1024U * 1024U,
       16U * 1024U * 1024U, 4U * 1024U * 1024U},
      {TOAD_SCRIPT_MEMORY_INTERACTIVE, 128U * 1024U * 1024U, 16U * 1024U * 1024U,
       4U * 1024U * 1024U, 512U * 1024U},
      {TOAD_SCRIPT_MEMORY_SERVICE, 256U * 1024U * 1024U, 16U * 1024U * 1024U,
       4U * 1024U * 1024U, 512U * 1024U},
      {TOAD_SCRIPT_MEMORY_STREAMING, 128U * 1024U * 1024U, 8U * 1024U * 1024U,
       1U * 1024U * 1024U, 256U * 1024U},
      {TOAD_SCRIPT_MEMORY_SANDBOX, 32U * 1024U * 1024U, 4U * 1024U * 1024U,
       256U * 1024U, 64U * 1024U},
  };
  if (!policy || profile < TOAD_SCRIPT_MEMORY_BATCH ||
      profile > TOAD_SCRIPT_MEMORY_SANDBOX)
    return -1;
  *policy = policies[(size_t)profile];
  return 0;
}

int toad_script_get_memory_stats(toad_script_ctx_t *ctx,
                                  toad_script_memory_stats_t *stats) {
  size_t root_bytes;
  size_t closure_bytes;
  size_t task_bytes;
  size_t scratch_bytes;
  size_t total;
  if (!ctx || !stats) return -1;
  ts_env_lock(ctx);
  /* Count root env arena + live map/list containers, plus captured closure
   * snapshots under the closure-chain lock. */
  root_bytes = toad_env_retained_bytes(&ctx->env);
  closure_bytes = toad_env_closure_chain_bytes(&ctx->env);
  if (root_bytes == SIZE_MAX || closure_bytes == SIZE_MAX ||
      closure_bytes > SIZE_MAX - root_bytes) {
    ts_env_unlock(ctx);
    return -1;
  }
  root_bytes += closure_bytes;
  task_bytes = ts_task_memory_used(ctx);
  scratch_bytes = mem_pool_total_used(&ctx->scratch_arena);
  if (task_bytes == SIZE_MAX || root_bytes > SIZE_MAX - task_bytes ||
      root_bytes + task_bytes > SIZE_MAX - scratch_bytes) {
    ts_env_unlock(ctx);
    return -1;
  }
  total = root_bytes + task_bytes + scratch_bytes;
  if (total > ctx->peak_context_bytes) ctx->peak_context_bytes = total;
  stats->context_bytes = root_bytes;
  stats->task_bytes = task_bytes;
  stats->scratch_bytes = scratch_bytes;
  stats->peak_context_bytes = ctx->peak_context_bytes;
  ts_env_unlock(ctx);
  return 0;
}

int toad_script_set_memory_policy(toad_script_ctx_t *ctx,
                                   const toad_script_memory_policy_t *policy) {
  toad_script_memory_stats_t stats;
  if (!ctx || !ts_memory_policy_valid(policy)) return -1;
  if (ctx->memory_exhausted || toad_script_task_active_count(ctx) != 0 ||
      toad_script_timer_active_count(ctx) != 0)
    return -1;
  if (toad_script_get_memory_stats(ctx, &stats) != 0 ||
      stats.context_bytes > policy->max_context_bytes ||
      stats.task_bytes > policy->max_context_bytes - stats.context_bytes ||
      stats.scratch_bytes > policy->max_context_bytes - stats.context_bytes - stats.task_bytes ||
      ts_task_memory_max_used(ctx) > policy->max_task_bytes)
    return -1;
  ts_env_lock(ctx);
  ctx->memory_policy = *policy;
  ctx->env.max_external_value_bytes = policy->max_external_value_bytes;
  ts_env_unlock(ctx);
  return 0;
}

int ts_memory_finish_run(toad_script_ctx_t *ctx, int result) {
  toad_script_memory_stats_t stats;
  if (!ctx) return -1;
  /* Reclaim captured closure scopes created by this thread that no live
   * function value references. Short-lived closures created during this run
   * are freed here instead of accumulating on the root closure chain until
   * the context is destroyed. The sweep only touches snapshots owned by the
   * calling thread, so concurrent timer/task callbacks on the event-loop
   * thread are never disturbed. */
  toad_env_sweep_closures(&ctx->env);
  if (mem_pool_total_used(&ctx->scratch_arena) >=
      ctx->memory_policy.scratch_trim_threshold_bytes) {
    mem_reset(&ctx->scratch_arena);
    mem_trim(&ctx->scratch_arena);
  }
  if (toad_script_get_memory_stats(ctx, &stats) != 0 ||
      stats.context_bytes > ctx->memory_policy.max_context_bytes ||
      stats.task_bytes > ctx->memory_policy.max_context_bytes - stats.context_bytes ||
      stats.scratch_bytes >
          ctx->memory_policy.max_context_bytes - stats.context_bytes - stats.task_bytes) {
    ctx->memory_exhausted = 1;
    set_error(ctx, TOAD_SCRIPT_ERROR_OOM, "memory policy: context quota exceeded");
    ctx->env.aborted = 1;
    return -1;
  }
  return result;
}

/* Zero-value shorthand */
#define TS_ZERO ((toad_value_t){TOAD_VAL_NUMBER, .data.number = 0.0})
#define TS_ERROR(ctx, code, msg)                                                                   \
  do {                                                                                             \
    set_error(ctx, code, msg);                                                                     \
    (ctx)->env.aborted = 1;                                                                        \
  } while (0)

static toad_node_t *ts_parse_with_error_impl(toad_script_ctx_t *ctx,
                                               const char *script,
                                               int fail_arena_allocation) {
  mem_pool_t *arena = NULL;
  toad_node_t *root = NULL;
  int err = 0;

  if (!ctx || !script) return NULL;

  clear_error(ctx);

  arena = fail_arena_allocation ? NULL : (mem_pool_t *)malloc(sizeof(*arena));
  if (!arena) {
    set_error(ctx, TOAD_SCRIPT_ERROR_OOM, "Out of memory");
    return NULL;
  }
  if (mem_init(arena, 4096) != 0) {
    free(arena);
    set_error(ctx, TOAD_SCRIPT_ERROR_OOM, "Out of memory");
    return NULL;
  }

  root = toad_parse_ext(script, 0, arena, &err, ctx->error_msg, sizeof(ctx->error_msg));
  if (!err && root) return root;

  if (ctx->error_msg[0] == '\0') set_error(ctx, TOAD_SCRIPT_ERROR_PARSE, "Parse error");
  else ctx->error_code = TOAD_SCRIPT_ERROR_PARSE;
  mem_destroy(arena);
  free(arena);
  return NULL;
}

toad_node_t *toad_script_parse_with_error(toad_script_ctx_t *ctx,
                                             const char *script) {
  return ts_parse_with_error_impl(ctx, script, 0);
}

toad_node_t *toad_script_parse_with_error_test_oom(toad_script_ctx_t *ctx,
                                                      const char *script) {
  return ts_parse_with_error_impl(ctx, script, 1);
}

/* ── Plugin helpers ───────────────────────────────────────────────── */

typedef enum {
  TOAD_PLUGIN_LOAD_OK = 0,
  TOAD_PLUGIN_LOAD_FAILED = -1,
  TOAD_PLUGIN_LOAD_DENIED = -2,
} toad_plugin_load_result_t;

enum { TS_MAX_PLUGIN_NAME_LENGTH = 128 };

static int ts_is_valid_plugin_name(const char *name) {
  size_t length = 0u;
  int segment_start = 1;

  if (!name || !*name) return 0;

  while (name[length]) {
    const unsigned char ch = (unsigned char)name[length];

    if (ch == '.') {
      if (segment_start) return 0;
      segment_start = 1;
    } else if (segment_start) {
      if (!((ch >= 'A' && ch <= 'Z') ||
            (ch >= 'a' && ch <= 'z') ||
            ch == '_'))
        return 0;
      segment_start = 0;
    } else if (!((ch >= 'A' && ch <= 'Z') ||
                 (ch >= 'a' && ch <= 'z') ||
                 (ch >= '0' && ch <= '9') ||
                 ch == '_' || ch == '-')) {
      return 0;
    }

    if (++length > TS_MAX_PLUGIN_NAME_LENGTH) return 0;
  }

  return !segment_start;
}

static int ts_is_builtin_module(const char *name) {
  if (!name) return 0;
  return strcmp(name, "math") == 0 || strcmp(name, "string") == 0 ||
         strcmp(name, "stats") == 0 || strcmp(name, "io") == 0 ||
         strcmp(name, "core") == 0 || strcmp(name, "regex") == 0 ||
         strcmp(name, "timer") == 0;
}

/* Check if a plugin with the given import name is already loaded */
static int toad_plugin_already_loaded(toad_script_ctx_t *ctx, const char *name) {
  for (size_t i = 0; i < ctx->plugin_count; ++i) {
    if (ctx->loaded_names[i] && strcmp(ctx->loaded_names[i], name) == 0) return 1;
  }
  return 0;
}

/* Build plugin filename from logical name and platform suffix. */
static const char *toad_plugin_file_name(mem_pool_t *a, const char *name, const char *suffix,
                                       int use_tbs_prefix) {
  size_t name_len, suffix_len, prefix_len;
  char *buf;
  /* Preserve the existing optional plugin filename convention. */
  const char legacy_prefix[] = "tbs_";

  if (!a || !name || !suffix) return NULL;

  name_len = strlen(name);
  suffix_len = strlen(suffix);
  prefix_len = use_tbs_prefix ? strlen(legacy_prefix) : 0;
  buf = mem_alloc(a, prefix_len + name_len + suffix_len + 1);
  if (buf) sprintf(buf, "%s%s%s", use_tbs_prefix ? legacy_prefix : "", name, suffix);
  return buf;
}

static const char *toad_plugin_file_stem(const char *name) {
  /* Keep dependency DLL names distinct from plugin DLL names while preserving
   * the public logical names used by import() and descriptor validation. */
  if (name && strcmp(name, "crypto") == 0) return "crypto_plugin";
  if (name && strcmp(name, "rules_forge") == 0) return "rules_forge_plugin";
  return name;
}

/* Load a plugin by logical name ("io", "fin", ...) */
static int ts_load_plugin(toad_script_ctx_t *ctx, const char *name,
                          toad_plugin_error_t *plugin_error) {
  char *loaded_name = NULL;
  static const char *const suffixes[] = {
#ifdef _WIN32
      ".dll",
#elif defined(__APPLE__)
      ".dylib",
#else
      ".so",
#endif
      NULL};
  int load_error;
  toad_plugin_handle_t *h = NULL;

  if (plugin_error) memset(plugin_error, 0, sizeof(*plugin_error));
  if (!ctx || !name || !*name) return TOAD_PLUGIN_LOAD_FAILED;
  if (!ts_is_valid_plugin_name(name)) {
    if (plugin_error) {
      plugin_error->code = TOAD_PLUGIN_ERROR_INVALID_ARGUMENT;
      plugin_error->stage = TOAD_PLUGIN_STAGE_ARGUMENT;
      snprintf(plugin_error->message, sizeof(plugin_error->message),
               "invalid plugin name");
    }
    return TOAD_PLUGIN_LOAD_FAILED;
  }
  if (ts_is_builtin_module(name)) return TOAD_PLUGIN_LOAD_OK;

  if (toad_plugin_already_loaded(ctx, name)) return TOAD_PLUGIN_LOAD_OK;
  if (ctx->plugin_count >= TS_MAX_PLUGINS) return TOAD_PLUGIN_LOAD_FAILED;
  if (ctx->plugin_authorizer &&
      !ctx->plugin_authorizer(name, ctx->plugin_authorizer_data))
    return TOAD_PLUGIN_LOAD_DENIED;

  for (size_t i = 0; suffixes[i] != NULL; ++i) {
    const char *dll = toad_plugin_file_name(&ctx->scratch_arena,
                                          toad_plugin_file_stem(name), suffixes[i], 0);
    if (!dll) continue;
    load_error = toad_plugin_load_ex(dll, name, &h, plugin_error);
    if (load_error == TOAD_PLUGIN_ERROR_NONE) break;
    if (load_error != TOAD_PLUGIN_ERROR_OPEN) return TOAD_PLUGIN_LOAD_FAILED;

    dll = toad_plugin_file_name(&ctx->scratch_arena, name, suffixes[i], 1);
    if (!dll) continue;
    if (toad_plugin_load_ex(dll, name, &h, plugin_error) == TOAD_PLUGIN_ERROR_NONE) break;
  }
  if (!h) return TOAD_PLUGIN_LOAD_FAILED;

  loaded_name = strdup(name);
  if (!loaded_name) {
    toad_plugin_unload(h);
    return TOAD_PLUGIN_LOAD_FAILED;
  }

  if (toad_plugin_init_ex(h, &ctx->env, &ctx->scratch_arena, plugin_error) !=
      TOAD_PLUGIN_ERROR_NONE) {
    free(loaded_name);
    toad_plugin_unload(h);
    return TOAD_PLUGIN_LOAD_FAILED;
  }

  size_t idx = ctx->plugin_count;
  ctx->plugins[idx] = h;
  ctx->loaded_names[idx] = loaded_name;
  ctx->plugin_count++;
  return TOAD_PLUGIN_LOAD_OK;
}

static const char *toad_plugin_stage_name(toad_plugin_error_stage_t stage) {
  switch (stage) {
    case TOAD_PLUGIN_STAGE_ARGUMENT: return "argument";
    case TOAD_PLUGIN_STAGE_OPEN: return "open";
    case TOAD_PLUGIN_STAGE_SYMBOL: return "symbol";
    case TOAD_PLUGIN_STAGE_ABI: return "ABI";
    case TOAD_PLUGIN_STAGE_INITIALIZE: return "initialize";
    case TOAD_PLUGIN_STAGE_NONE: return "unknown";
  }
  return "unknown";
}

static void ts_set_plugin_load_error(toad_script_ctx_t *ctx, const char *operation,
                                     const char *name, int load_result,
                                     const toad_plugin_error_t *plugin_error) {
  const char *reason = load_result == TOAD_PLUGIN_LOAD_DENIED
                           ? "denied by host policy"
                           : "failed to load native plugin";
  if (!ctx) return;
  ctx->error_code = TOAD_SCRIPT_ERROR_PLUGIN;
  if (load_result != TOAD_PLUGIN_LOAD_DENIED && plugin_error &&
      plugin_error->code != TOAD_PLUGIN_ERROR_NONE) {
    snprintf(ctx->error_msg, sizeof(ctx->error_msg), "%s '%s': %s stage failed: %s",
             operation, name ? name : "", toad_plugin_stage_name(plugin_error->stage),
             plugin_error->message[0] ? plugin_error->message : reason);
  } else {
    snprintf(ctx->error_msg, sizeof(ctx->error_msg), "%s '%s': %s", operation,
             name ? name : "", reason);
  }
}

static int ts_is_script_import(const char *name) {
  size_t len;
  if (!name || !*name) return 0;
  len = strlen(name);
  static const char suffix[] = ".toad";
  const size_t suffix_len = sizeof(suffix) - 1;
  return len >= suffix_len && strcmp(name + len - suffix_len, suffix) == 0;
}

static int ts_script_already_imported(const toad_script_ctx_t *ctx, const char *name) {
  const imported_module_t *mod = ctx ? ctx->imports : NULL;
  while (mod) {
    if (mod->name && strcmp(mod->name, name) == 0) return 1;
    mod = mod->next;
  }
  return 0;
}

static const imported_module_t *ts_find_imported_script(const toad_script_ctx_t *ctx, const char *name,
                                                        int isolated) {
  const imported_module_t *mod = ctx ? ctx->imports : NULL;
  while (mod) {
    if (mod->isolated == isolated && mod->name && strcmp(mod->name, name) == 0) return mod;
    mod = mod->next;
  }
  return NULL;
}

static int ts_mark_script_imported(toad_script_ctx_t *ctx, const char *name, toad_value_t exports,
                                   int has_exports, int isolated) {
  imported_module_t *mod = (imported_module_t *)calloc(1, sizeof(*mod));
  if (!mod) return -1;
  mod->name = strdup(name);
  if (!mod->name) {
    free(mod);
    return -1;
  }
  mod->exports = has_exports ? toad_value_clone_to_env(exports, &ctx->env) : exports;
  mod->has_exports = has_exports;
  mod->isolated = isolated;
  mod->next = ctx->imports;
  ctx->imports = mod;
  return 0;
}

static int ts_lookup_named_script_function(toad_env_t *env, const char *name, toad_value_t *value_out) {
  if (!env || !name || !value_out) return -1;

  while (env) {
    toad_func_t *fn = env->funcs;
    while (fn) {
      if (fn->is_script && fn->name && strcmp(fn->name, name) == 0) {
        toad_value_t val = {0};
        val.type = TOAD_VAL_FUNCTION;
        val.data.function.arg_params = fn->data.script.arg_params;
        val.data.function.arg_count = fn->data.script.arg_count;
        val.data.function.body = fn->data.script.body;
        val.data.function.closure_env = env;
        *value_out = val;
        return 0;
      }
      fn = fn->next;
    }
    env = env->parent;
  }

  return -1;
}

static toad_value_t ts_rebind_function_closures(toad_value_t value, toad_env_t *from,
                                                  toad_env_t *to) {
  if (!from || !to) return value;

  switch (value.type) {
  case TOAD_VAL_FUNCTION:
    if (value.data.function.closure_env == from) value.data.function.closure_env = to;
    break;
  case TOAD_VAL_LIST:
    for (size_t i = 0; i < value.data.list.count; ++i) {
      value.data.list.items[i] = ts_rebind_function_closures(value.data.list.items[i], from, to);
    }
    break;
  case TOAD_VAL_MAP:
  case TOAD_VAL_OBJECT: {
    toad_map_iter_t it = toad_map_iter_begin(&value);
    const char *key = NULL;
    toad_value_t child;
    while (toad_map_iter_next(&it, &key, &child)) {
      toad_map_set(&value, key, ts_rebind_function_closures(child, from, to));
    }
    break;
  }
  default:
    break;
  }

  return value;
}

static toad_value_t ts_export(size_t argc, toad_value_t *args, toad_env_t *env, void *user_data) {
  toad_script_ctx_t *ctx = (toad_script_ctx_t *)user_data;
  toad_value_t value;
  toad_env_t *import_env = ctx ? ctx->current_import_env : NULL;

  if (!ctx || !ctx->current_import_name) {
    TS_ERROR(ctx, TOAD_SCRIPT_ERROR_RUNTIME, "export: only valid while importing a script module");
    return TS_ZERO;
  }

  if (argc != 1 && argc != 2) {
    TS_ERROR(ctx, TOAD_SCRIPT_ERROR_ARGUMENT, "export: expected export(name) or export(name, value)");
    return TS_ZERO;
  }
  if (args[0].type != TOAD_VAL_STRING) {
    TS_ERROR(ctx, TOAD_SCRIPT_ERROR_ARGUMENT, "export: name must be a string");
    return TS_ZERO;
  }

  if (argc == 2) {
    value = toad_value_clone_to_env(args[1], import_env ? import_env : &ctx->env);
  } else if (import_env && toad_env_has(import_env, args[0].data.string.data)) {
    value = toad_value_clone_to_env(toad_env_get(import_env, args[0].data.string.data),
                                      import_env ? import_env : &ctx->env);
  } else if (ts_lookup_named_script_function(import_env ? import_env : &ctx->env, args[0].data.string.data,
                                             &value) != 0) {
    TS_ERROR(ctx, TOAD_SCRIPT_ERROR_ARGUMENT, "export: unknown symbol");
    return TS_ZERO;
  }

  if (ctx->current_import_exports.type != TOAD_VAL_MAP)
    ctx->current_import_exports = toad_val_map();

  toad_map_set(&ctx->current_import_exports, args[0].data.string.data, value);
  ctx->current_import_has_exports = 1;
  return value;
}

static int ts_run_script_file_in_env(toad_script_ctx_t *ctx, const char *filename,
                                     toad_env_t *exec_env, toad_value_t *exports_out,
                                     int *has_exports_out) {
  fs_buf_t buf;
  toad_node_t *ast = NULL;
  char *prev_dir = NULL;
  const char *prev_import_name = NULL;
  toad_value_t prev_import_exports = toad_val_num(0);
  int prev_import_has_exports = 0;
  toad_env_t *prev_import_env = NULL;
  int import_state_pushed = 0;
  int rc = -1;

  if (fs_read_file(filename, &buf) != 0) {
    set_error(ctx, TOAD_SCRIPT_ERROR_IO, "import: failed to read script");
    return -1;
  }

  char *script = (char *)malloc(buf.len + 1);
  if (!script) {
    fs_buf_free(&buf);
    set_error(ctx, TOAD_SCRIPT_ERROR_OOM, "import: out of memory");
    return -1;
  }

  memcpy(script, buf.base, buf.len);
  script[buf.len] = '\0';
  fs_buf_free(&buf);

  prev_import_name = ctx->current_import_name;
  prev_import_exports = ctx->current_import_exports;
  prev_import_has_exports = ctx->current_import_has_exports;
  prev_import_env = ctx->current_import_env;

  if (ts_push_script_dir(ctx, filename, &prev_dir) != 0) {
    set_error(ctx, TOAD_SCRIPT_ERROR_IO, "import: path too long");
    goto done;
  }

  ctx->current_import_name = filename;
  ctx->current_import_exports = toad_val_map();
  ctx->current_import_has_exports = 0;
  ctx->current_import_env = exec_env;
  import_state_pushed = 1;

  ast = toad_script_parse_with_error(ctx, script);
  if (!ast) {
    char parse_error[sizeof(ctx->error_msg)];
    strncpy(parse_error, ctx->error_msg, sizeof(parse_error) - 1);
    parse_error[sizeof(parse_error) - 1] = '\0';
    snprintf(ctx->error_msg, sizeof(ctx->error_msg), "import '%s': %s", filename, parse_error);
    goto done;
  }

  if (toad_validate(ast, exec_env, ctx->error_msg, sizeof(ctx->error_msg)) != 0) {
    ctx->error_code = TOAD_SCRIPT_ERROR_VALIDATE;
    goto done;
  }

  toad_free(ast);
  ast = NULL;

  if (exec_env == &ctx->env) {
    rc = toad_script_run_mir_interp(ctx, script);
  } else {
    toad_env_t *saved_import_env = ctx->current_import_env;
    toad_env_t *saved_parent = exec_env->parent;

    // Swap exec_env and ctx->env to transfer ownership of internal tables
    toad_env_t tmp = ctx->env;
    ctx->env = *exec_env;
    *exec_env = tmp;

    // Set parent of current env to the one now stored in exec_env (the original ctx->env)
    ctx->env.parent = exec_env;
    ctx->current_import_env = &ctx->env;

    rc = toad_script_run_mir_interp(ctx, script);

    // Rebind internal functions in the module environment (currently in ctx->env)
    // so their closure scopes point to the stable exec_env instead of the temporary &ctx->env.
    toad_func_t *f = ctx->env.funcs;
    while (f) {
      if (f->is_script && f->closure_env == &ctx->env) {
        f->closure_env = exec_env;
      }
      f = f->next;
    }

    // Rebind exported function closures first while ctx->env holds the module env
    ctx->current_import_exports =
        ts_rebind_function_closures(ctx->current_import_exports, &ctx->env, exec_env);

    // Restore parent pointer of module env
    ctx->env.parent = saved_parent;

    // Swap back to restore original ctx->env (parent env) and update exec_env with the new module env
    tmp = ctx->env;
    ctx->env = *exec_env;
    *exec_env = tmp;

    ctx->current_import_env = saved_import_env;
  }

done:
  if (import_state_pushed) {
    if (exports_out) *exports_out = ctx->current_import_exports;
    else if (toad_value_is_object_like(&ctx->current_import_exports)) toad_map_free(&ctx->current_import_exports);
    if (has_exports_out) *has_exports_out = ctx->current_import_has_exports;
    ctx->current_import_name = prev_import_name;
    ctx->current_import_exports = prev_import_exports;
    ctx->current_import_has_exports = prev_import_has_exports;
    ctx->current_import_env = prev_import_env;
  }
  if (ctx->current_script_dir != prev_dir) ts_pop_script_dir(ctx, prev_dir);
  if (ast) toad_free(ast);
  free(script);
  return rc;
}

static toad_value_t ts_import_script_common(toad_script_ctx_t *ctx, const char *name, int isolated) {
  toad_value_t exports = toad_val_num(0);
  int has_exports = 0;
  char resolved[SALTS_FS_MAX_PATH];
  const imported_module_t *mod = NULL;

  if (ts_resolve_script_path(ctx, name, resolved, sizeof(resolved)) != 0) {
    TS_ERROR(ctx, TOAD_SCRIPT_ERROR_IO, "import: path too long");
    return TS_ZERO;
  }

  mod = ts_find_imported_script(ctx, resolved, isolated);
  if (!mod) {
    toad_env_t *exec_env = &ctx->env;
    toad_env_t *isolated_env = NULL;

    if (isolated) {
      isolated_env = toad_env_snapshot(&ctx->env);
      if (!isolated_env) {
        TS_ERROR(ctx, TOAD_SCRIPT_ERROR_OOM, "import_module: out of memory");
        return TS_ZERO;
      }
      isolated_env->parent = &ctx->env;
      isolated_env->funcs = NULL;
      exec_env = isolated_env;
    }

    if (ts_run_script_file_in_env(ctx, resolved, exec_env, &exports, &has_exports) != 0) {
      ctx->env.aborted = 1;
      return TS_ZERO;
    }
    if (ts_mark_script_imported(ctx, resolved, exports, has_exports, isolated) != 0) {
      if (toad_value_is_object_like(&exports)) toad_map_free(&exports);
      TS_ERROR(ctx, TOAD_SCRIPT_ERROR_OOM, "import: out of memory");
      return TS_ZERO;
    }
    if (toad_value_is_object_like(&exports)) toad_map_free(&exports);
    mod = ts_find_imported_script(ctx, resolved, isolated);
  }

  if (mod && mod->has_exports)
    return toad_value_clone_to_env(mod->exports, &ctx->env);
  return (toad_value_t){TOAD_VAL_NUMBER, .data.number = 1.0};
}

static toad_value_t ts_import(size_t argc, toad_value_t *args, toad_env_t *env, void *user_data) {
  toad_script_ctx_t *ctx = (toad_script_ctx_t *)user_data;
  int load_result;
  if (argc != 1 || args[0].type != TOAD_VAL_STRING) {
    TS_ERROR(ctx, TOAD_SCRIPT_ERROR_ARGUMENT, "import: expected 1 string arg");
    return TS_ZERO;
  }

  char *name = vstr_to_arena(args[0].data.string, &ctx->scratch_arena);
  if (!name) {
    TS_ERROR(ctx, TOAD_SCRIPT_ERROR_OOM, "import: out of memory");
    return TS_ZERO;
  }

  if (ts_is_script_import(name)) {
    return ts_import_script_common(ctx, name, 0);
  }

  if (ts_is_builtin_module(name)) {
    return (toad_value_t){TOAD_VAL_NUMBER, .data.number = 1.0};
  }

  toad_plugin_error_t plugin_error = {0};
  load_result = ts_load_plugin(ctx, name, &plugin_error);
  if (load_result == TOAD_PLUGIN_LOAD_OK) {
    return (toad_value_t){TOAD_VAL_NUMBER, .data.number = 1.0};
  }

  ts_set_plugin_load_error(ctx, "import", name, load_result, &plugin_error);
  ctx->env.aborted = 1;
  return TS_ZERO;
}

static toad_value_t ts_import_module(size_t argc, toad_value_t *args, toad_env_t *env, void *user_data) {
  toad_script_ctx_t *ctx = (toad_script_ctx_t *)user_data;
  char *name = NULL;

  if (argc != 1 || args[0].type != TOAD_VAL_STRING) {
    TS_ERROR(ctx, TOAD_SCRIPT_ERROR_ARGUMENT, "import_module: expected 1 string arg");
    return TS_ZERO;
  }

  name = vstr_to_arena(args[0].data.string, &ctx->scratch_arena);
  if (!name) {
    TS_ERROR(ctx, TOAD_SCRIPT_ERROR_OOM, "import_module: out of memory");
    return TS_ZERO;
  }
  if (!ts_is_script_import(name)) {
    TS_ERROR(ctx, TOAD_SCRIPT_ERROR_ARGUMENT, "import_module: script path required");
    return TS_ZERO;
  }

  return ts_import_script_common(ctx, name, 1);
}

static toad_value_t ts_print(size_t argc, toad_value_t *args, toad_env_t *env, void *user_data) {
  (void)user_data;
  for (size_t i = 0; i < argc; ++i) {
    if (i > 0) printf(" ");
    ts_print_value(&args[i], 0);
  }
  printf("\n");
  fflush(stdout);
  return TS_ZERO;
}

static void ts_print_vector(const toad_value_t *val) {
  size_t n = val->data.vector.size;
  printf("[");
  for (size_t j = 0; j < n; ++j) {
    if (j > 0) printf(", ");
    printf("%g", val->data.vector.data[j]);
  }
  printf("]");
}

static void ts_print_value(const toad_value_t *val, int repl_mode) {
  switch (val->type) {
  case TOAD_VAL_NUMBER:
    printf("%g", val->data.number);
    break;
  case TOAD_VAL_INTEGER:
    printf("%lld", (long long)val->data.integer);
    break;
  case TOAD_VAL_BOOL:
    printf("%s", val->data.boolean ? "true" : "false");
    break;
  case TOAD_VAL_STRING:
    printf("%.*s", (int)val->data.string.len, val->data.string.data);
    break;
  case TOAD_VAL_BYTES:
    printf("bytes(%zu)", val->data.bytes.len);
    break;
  case TOAD_VAL_UUID: {
    char text[SALTS_UUID_STRING_SIZE];
    if (uuid_format(val->data.uuid, text, sizeof(text)) == SALTS_OK) printf("%s", text);
    else printf("[uuid]");
    break;
  }
  case TOAD_VAL_DATETIME: {
    char text[64];
    time_t ts = datetime_to_time(&val->data.datetime);
    if (ts != (time_t)-1 && datetime_format_rfc822(ts, text, sizeof(text)) >= 0)
      printf("%s", text);
    else
      printf("[datetime]");
    break;
  }
  case TOAD_VAL_DATE:
    printf("%04d-%02d-%02d", val->data.date.year, val->data.date.month, val->data.date.day);
    break;
  case TOAD_VAL_TIME:
    if (val->data.time.millisecond > 0)
      printf("%02d:%02d:%02d.%03d", val->data.time.hour, val->data.time.minute,
             val->data.time.second, val->data.time.millisecond);
    else
      printf("%02d:%02d:%02d", val->data.time.hour, val->data.time.minute,
             val->data.time.second);
    break;
  case TOAD_VAL_DURATION: {
    int64_t rem = val->data.duration_ms < 0 ? -val->data.duration_ms : val->data.duration_ms;
    int64_t h = rem / 3600000;
    int64_t m;
    int64_t s;
    rem %= 3600000;
    m = rem / 60000;
    rem %= 60000;
    s = rem / 1000;
    rem %= 1000;
    printf("%s%lld:%02lld:%02lld.%03lld", val->data.duration_ms < 0 ? "-" : "",
           (long long)h, (long long)m, (long long)s, (long long)rem);
    break;
  }
  case TOAD_VAL_DECIMAL: {
    toad_decimal_t dec = val->data.decimal;
    char digits[32];
    char *p = digits + sizeof(digits);
    uint64_t mag;
    size_t digit_count;
    int negative;
    while (dec.scale > 0 && dec.mantissa % 10 == 0) {
      dec.mantissa /= 10;
      dec.scale--;
    }
    if (dec.mantissa == 0) dec.scale = 0;
    negative = dec.mantissa < 0;
    mag = negative ? (uint64_t)(-(dec.mantissa + 1)) + 1ULL : (uint64_t)dec.mantissa;
    *--p = '\0';
    do {
      *--p = (char)('0' + (mag % 10ULL));
      mag /= 10ULL;
    } while (mag != 0);
    digit_count = strlen(p);
    if (negative) printf("-");
    if (dec.scale == 0) {
      printf("%s", p);
    } else if ((size_t)dec.scale >= digit_count) {
      size_t zeros = (size_t)dec.scale - digit_count;
      printf("0.");
      while (zeros-- > 0) printf("0");
      printf("%s", p);
    } else {
      size_t whole = digit_count - (size_t)dec.scale;
      printf("%.*s.%s", (int)whole, p, p + whole);
    }
    break;
  }
  case TOAD_VAL_VECTOR:
    ts_print_vector(val);
    break;
  case TOAD_VAL_MAP:
    if (repl_mode) printf("{map}");
    else printf("{map:%zu}", toad_map_count(val));
    break;
  case TOAD_VAL_OBJECT:
    if (repl_mode) printf("{object}");
    else printf("{object:%zu}", toad_map_count(val));
    break;
  case TOAD_VAL_LIST:
    if (repl_mode) printf("[list]");
    else printf("[list:%zu]", val->data.list.count);
    break;
  case TOAD_VAL_NULL:
    printf("null");
    break;
  case TOAD_VAL_FUNCTION:
    printf("[function]");
    break;
  default:
    if (repl_mode) printf("[unknown]");
    else printf("[unknown type %d]", val->type);
    break;
  }
}

static toad_script_ctx_t *ts_script_init_context(
    toad_script_init_flags_t flags, toad_script_plugin_authorizer_fn authorizer,
    void *user_data, int enable_scheduler) {
  toad_script_ctx_t *ctx = (toad_script_ctx_t *)calloc(1, sizeof(toad_script_ctx_t));
  if (!ctx) return NULL;

  atomic_init(&ctx->ref_count, 1U);
  atomic_init(&ctx->closing, 0);
  sync_mutex_init(&ctx->env_mutex);
  ctx->env_mutex_initialized = 1;
  atomic_init(&ctx->env_lock_owner, NULL);
  ctx->env_lock_depth = 0;
  ctx->owner_thread_token = ts_context_current_thread_token();
  ctx->plugin_authorizer = authorizer;
  ctx->plugin_authorizer_data = user_data;
  if (toad_script_memory_policy_init(TOAD_SCRIPT_MEMORY_SERVICE,
                                      &ctx->memory_policy) != 0) {
    sync_mutex_destroy(&ctx->env_mutex);
    free(ctx);
    return NULL;
  }
  if (ts_host_registry_init(ctx) != TOAD_SCRIPT_STATUS_OK) {
    sync_mutex_destroy(&ctx->env_mutex);
    free(ctx);
    return NULL;
  }
  toad_env_init(&ctx->env);
  ctx->env.max_external_value_bytes = ctx->memory_policy.max_external_value_bytes;
  mem_init(&ctx->scratch_arena, 4096);

  if (enable_scheduler) {
    coro_executor_config_t executor_config = CORO_EXECUTOR_CONFIG_DEFAULT;
    executor_config.worker_count = 1;
    executor_config.queue_capacity_per_worker = 256;
    executor_config.coroutine_pool.max_capacity = 128;
    ctx->executor = coro_executor_create(&executor_config);
    ctx->executor_queue_capacity = executor_config.queue_capacity_per_worker;
    if (!ctx->executor ||
        ts_timer_scheduler_init(ctx, TS_TIMER_DEFAULT_CAPACITY) != 0 ||
        ts_task_scheduler_init(ctx, TS_TASK_DEFAULT_CAPACITY) != 0) {
      toad_script_free(ctx);
      return NULL;
    }
  }

  toad_env_register_func(&ctx->env, "import", ts_import, ctx);
  toad_env_register_func(&ctx->env, "import_module", ts_import_module, ctx);
  toad_env_register_func(&ctx->env, "export", ts_export, ctx);
  if (enable_scheduler) {
    ts_timer_register_functions(ctx);
    ts_task_register_functions(ctx);
    ts_worker_register_functions(ctx);
  }

  if (flags == TOAD_SCRIPT_INIT_DEFAULT) {
    toad_env_register_func(&ctx->env, "print", ts_print, ctx);
    (void)ts_load_plugin(ctx, "parser", NULL);
  }

  toad_script_register_modules();
  toad_script_register_mir(ctx);

  // 检查环境变量启用 JIT 统计
  const char *stats_env = getenv("TS_JIT_STATS");
  if (stats_env && (strcmp(stats_env, "1") == 0 || strcmp(stats_env, "true") == 0)) {
    toad_script_enable_jit_stats(ctx, 1);
  }

  return ctx;
}

toad_script_ctx_t *ts_script_init_worker(void) {
  return ts_script_init_context(TOAD_SCRIPT_INIT_BARE, NULL, NULL, 0);
}

toad_script_ctx_t *toad_script_init_with_plugin_authorizer(
    toad_script_init_flags_t flags, toad_script_plugin_authorizer_fn authorizer,
    void *user_data) {
  return ts_script_init_context(flags, authorizer, user_data, 1);
}

toad_script_ctx_t *toad_script_init(toad_script_init_flags_t flags) {
  return toad_script_init_with_plugin_authorizer(flags, NULL, NULL);
}

int toad_script_load_plugin(toad_script_ctx_t *ctx, const char *name) {
  int load_result;
  toad_plugin_error_t plugin_error = {0};
  if (!ctx) return -1;
  if (atomic_load_explicit(&ctx->closing, memory_order_acquire)) return -1;
  if (!name || !*name) {
    set_error(ctx, TOAD_SCRIPT_ERROR_ARGUMENT, "plugin name is empty");
    return -1;
  }
  if (!ts_is_valid_plugin_name(name)) {
    set_error(ctx, TOAD_SCRIPT_ERROR_ARGUMENT, "invalid plugin name");
    return -1;
  }
  ts_env_lock(ctx);
  clear_error(ctx);
  load_result = ts_load_plugin(ctx, name, &plugin_error);
  if (load_result != TOAD_PLUGIN_LOAD_OK) {
    ts_set_plugin_load_error(ctx, "load plugin", name, load_result, &plugin_error);
    ts_env_unlock(ctx);
    return -1;
  }
  ts_env_unlock(ctx);
  return 0;
}

int toad_script_run(toad_script_ctx_t *ctx, const char *script) {
  int result;
  if (!ctx) return -1;
  if (atomic_load_explicit(&ctx->closing, memory_order_acquire)) return -1;
  ts_env_lock(ctx);
  if (ctx->waiting_for_async) {
    ts_env_unlock(ctx);
    return -1;
  }
  if (ctx->memory_exhausted) {
    set_error(ctx, TOAD_SCRIPT_ERROR_STATE,
              "memory policy: context is exhausted and must be recreated");
    ts_env_unlock(ctx);
    return -1;
  }
  if (!script) {
    set_error(ctx, TOAD_SCRIPT_ERROR_ARGUMENT, "script is NULL");
    ts_env_unlock(ctx);
    return -1;
  }
  clear_error(ctx);

  if (ts_prepare_expr(ctx, script) != 0) {
    ts_env_unlock(ctx);
    return -1;
  }
  result = ts_memory_finish_run(ctx, toad_script_run_mir_interp(ctx, script));
  ts_env_unlock(ctx);
  return result;
}

int toad_run(toad_script_ctx_t *ctx, const char *script) {
  double mir_result = 0.0;
  int ret;
  if (!ctx) return -1;
  if (atomic_load_explicit(&ctx->closing, memory_order_acquire)) return -1;
  ts_env_lock(ctx);
  if (ctx->waiting_for_async) {
    ts_env_unlock(ctx);
    return -1;
  }
  if (ctx->memory_exhausted) {
    set_error(ctx, TOAD_SCRIPT_ERROR_STATE,
              "memory policy: context is exhausted and must be recreated");
    ts_env_unlock(ctx);
    return -1;
  }
  if (!script) {
    set_error(ctx, TOAD_SCRIPT_ERROR_ARGUMENT, "script is NULL");
    ts_env_unlock(ctx);
    return -1;
  }

  /* Reset scratch arena from previous run */
  mem_reset(&ctx->scratch_arena);
  clear_error(ctx);
  ctx->env.aborted = 0;
  ctx->env.curr_nodes = 0;
  ctx->env.curr_loop_iterations = 0;
  ctx->env.curr_recursion = 0;

  if (ts_prepare_expr(ctx, script) != 0) {
    ts_env_unlock(ctx);
    return -1;
  }

  ret = toad_script_compile_mir_interp_ast(ctx, ctx->expr, script);
  if (ret == 0) ret = toad_script_exec_mir_interp_result(ctx, &mir_result);
  if (!ctx->env.aborted && ctx->expr) {
    int is_block = ctx->expr->type == TOAD_NODE_BLOCK;
    int empty_block = is_block && ctx->expr->data.block.count == 0;
    if (!empty_block) {
      toad_value_t res = toad_val_num(mir_result);
      ts_print_value(&res, 1);
      printf("\n");
    }
  }

  ret = ts_memory_finish_run(ctx, ret);
  ts_env_unlock(ctx);
  return ret;
}

int toad_script_run_and_print(toad_script_ctx_t *ctx, const char *script) {
  return toad_run(ctx, script);
}

toad_script_compiled_t *toad_script_compile(toad_script_ctx_t *ctx, const char *script) {
  if (!ctx) return NULL;
  if (!script) {
    set_error(ctx, TOAD_SCRIPT_ERROR_ARGUMENT, "script is NULL");
    return NULL;
  }

  clear_error(ctx);

  toad_node_t *ast = toad_script_parse_with_error(ctx, script);
  if (!ast) {
    return NULL;
  }

  if (toad_validate(ast, &ctx->env, ctx->error_msg, sizeof(ctx->error_msg)) != 0) {
    ctx->error_code = TOAD_SCRIPT_ERROR_VALIDATE;
    toad_free(ast);
    return NULL;
  }

  toad_script_compiled_t *compiled =
      (toad_script_compiled_t *)malloc(sizeof(toad_script_compiled_t));
  if (!compiled) {
    set_error(ctx, TOAD_SCRIPT_ERROR_OOM, "Out of memory");
    toad_free(ast);
    return NULL;
  }
  compiled->source = strdup(script);
  if (!compiled->source) {
    set_error(ctx, TOAD_SCRIPT_ERROR_OOM, "Out of memory");
    toad_free(ast);
    free(compiled);
    return NULL;
  }
  toad_free(ast);
  return compiled;
}

int toad_script_exec(toad_script_ctx_t *ctx, toad_script_compiled_t *compiled) {
  int result;
  if (!ctx) return -1;
  if (atomic_load_explicit(&ctx->closing, memory_order_acquire)) return -1;
  if (!compiled || !compiled->source) {
    set_error(ctx, TOAD_SCRIPT_ERROR_ARGUMENT, "compiled script is NULL");
    return -1;
  }

  ts_env_lock(ctx);
  if (ctx->memory_exhausted) {
    set_error(ctx, TOAD_SCRIPT_ERROR_STATE,
              "memory policy: context is exhausted and must be recreated");
    ts_env_unlock(ctx);
    return -1;
  }
  result = ts_memory_finish_run(ctx, toad_script_run_mir_interp(ctx, compiled->source));
  ts_env_unlock(ctx);
  return result;
}

bool toad_script_value_as_bool(toad_value_t val) {
  switch (val.type) {
  case TOAD_VAL_BOOL:
    return val.data.boolean != 0;
  case TOAD_VAL_INTEGER:
    return val.data.integer != 0;
  case TOAD_VAL_NUMBER:
    return fabs(val.data.number) > 1e-9;
  case TOAD_VAL_STRING:
    return val.data.string.len > 0;
  case TOAD_VAL_BYTES:
    return val.data.bytes.len > 0;
  case TOAD_VAL_UUID:
  case TOAD_VAL_DATETIME:
  case TOAD_VAL_DATE:
  case TOAD_VAL_TIME:
  case TOAD_VAL_DURATION:
  case TOAD_VAL_DECIMAL:
    return true;
  case TOAD_VAL_VECTOR:
    return val.data.vector.size > 0;
  case TOAD_VAL_MAP:
  case TOAD_VAL_OBJECT:
    return toad_map_count(&val) > 0;
  case TOAD_VAL_LIST:
    return val.data.list.count > 0;
  case TOAD_VAL_NULL:
    return false;
  case TOAD_VAL_FUNCTION:
    return true;
  default:
    return false;
  }
}

void toad_script_compiled_free(toad_script_compiled_t *compiled) {
  if (!compiled) return;
  free(compiled->source);
  free(compiled);
}

int toad_script_run_file(toad_script_ctx_t *ctx, const char *filename) {
  char *prev_dir = NULL;
  if (!ctx) return -1;
  if (!filename) {
    set_error(ctx, TOAD_SCRIPT_ERROR_ARGUMENT, "filename is NULL");
    return -1;
  }

  clear_error(ctx);
  fs_buf_t buf;
  if (fs_read_file(filename, &buf) != 0) {
    set_error(ctx, TOAD_SCRIPT_ERROR_IO, "run_file: failed to read file");
    return -1;
  }

  /* Ensure null-termination */
  char *script = (char *)malloc(buf.len + 1);
  if (!script) {
    fs_buf_free(&buf);
    set_error(ctx, TOAD_SCRIPT_ERROR_OOM, "run_file: out of memory");
    return -1;
  }

  memcpy(script, buf.base, buf.len);
  script[buf.len] = '\0';
  fs_buf_free(&buf);

  if (ts_push_script_dir(ctx, filename, &prev_dir) != 0) {
    free(script);
    set_error(ctx, TOAD_SCRIPT_ERROR_IO, "run_file: path too long");
    return -1;
  }

  int ret = toad_script_run(ctx, script);
  ts_pop_script_dir(ctx, prev_dir);
  free(script);
  return ret;
}

void toad_script_bind_num(toad_script_ctx_t *ctx, const char *name, double value) {
  if (!ctx) return;
  ts_env_lock(ctx);
  toad_value_t v = {TOAD_VAL_NUMBER, .data.number = value};
  toad_env_set(&ctx->env, name, v);
  ts_env_unlock(ctx);
}

void toad_script_bind_str(toad_script_ctx_t *ctx, const char *name, const char *value) {
  if (!ctx || !name || !value) return;
  ts_env_lock(ctx);
  toad_value_t owned;
  if (toad_value_copy_to_env(toad_val_str(vstr_from_cstr(value)), &ctx->env,
                               &owned) != 0) {
    ts_env_unlock(ctx);
    return;
  }
  toad_env_set(&ctx->env, name, owned);
  ts_env_unlock(ctx);
}

double toad_script_get_num(toad_script_ctx_t *ctx, const char *name) {
  double out = 0.0;
  if (!ctx) return 0.0;
  ts_env_lock(ctx);
  toad_value_t v = toad_env_get(&ctx->env, name);
  if (v.type == TOAD_VAL_NUMBER) out = v.data.number;
  else if (v.type == TOAD_VAL_INTEGER) out = (double)v.data.integer;
  else if (v.type == TOAD_VAL_BOOL) out = v.data.boolean ? 1.0 : 0.0;
  ts_env_unlock(ctx);
  return out;
}

const char *toad_script_get_error(toad_script_ctx_t *ctx) { return ctx ? ctx->error_msg : ""; }

toad_script_error_code_t toad_script_get_error_code(toad_script_ctx_t *ctx) {
  return ctx ? ctx->error_code : TOAD_SCRIPT_ERROR_ARGUMENT;
}

int toad_script_bind_vec(toad_script_ctx_t *ctx, const char *name, const double *data, size_t len) {
  if (!ctx || !name || !data || len == 0) return -1;
  ts_env_lock(ctx);
  toad_value_t owned;
  if (toad_value_copy_to_env(toad_val_vec((double *)data, len), &ctx->env, &owned) != 0) {
    ts_env_unlock(ctx);
    return -1;
  }
  toad_env_set(&ctx->env, name, owned);
  ts_env_unlock(ctx);
  return 0;
}

int toad_script_get_vec(toad_script_ctx_t *ctx, const char *name, const double **data, size_t *len) {
  if (!ctx || !name || !data || !len) return -1;
  ts_env_lock(ctx);
  toad_value_t v = toad_env_get(&ctx->env, name);
  if (v.type != TOAD_VAL_VECTOR) {
    ts_env_unlock(ctx);
    return -1;
  }
  *data = v.data.vector.data;
  *len = v.data.vector.size;
  ts_env_unlock(ctx);
  return 0;
}

const char *toad_script_get_str(toad_script_ctx_t *ctx, const char *name) {
  const char *out = NULL;
  if (!ctx || !name) return NULL;
  ts_env_lock(ctx);
  toad_value_t v = toad_env_get(&ctx->env, name);
  if (v.type == TOAD_VAL_STRING) out = v.data.string.data;
  ts_env_unlock(ctx);
  return out;
}

void toad_script_bind_func(toad_script_ctx_t *ctx, const char *name, toad_script_func_t fn,
                  void *user_data) {
  if (!ctx || !name || !fn) return;
  ts_env_lock(ctx);
  toad_env_register_func(&ctx->env, name, fn, user_data);
  ts_env_unlock(ctx);
}

toad_value_t toad_script_value_map(void) { return toad_val_map(); }

void toad_script_value_map_set(toad_value_t *map, const char *key, toad_value_t value) {
  if (!map || !key) return;
  toad_map_set(map, key, value);
}

toad_script_value_map_iterator_t
toad_script_value_map_iter_begin(const toad_value_t *map) {
  const toad_map_iter_t iterator = toad_map_iter_begin(map);
  toad_script_value_map_iterator_t result;
  result.storage = iterator.htab;
  result.position = iterator.pos;
  result.bound = iterator.bound;
  return result;
}

int toad_script_value_map_iter_next(toad_script_value_map_iterator_t *iterator,
                                     const char **key, toad_value_t *value) {
  toad_map_iter_t internal;
  int has_entry;

  if (!iterator || !key || !value) return 0;

  internal.htab = iterator->storage;
  internal.pos = iterator->position;
  internal.bound = iterator->bound;
  has_entry = toad_map_iter_next(&internal, key, value);
  iterator->storage = internal.htab;
  iterator->position = internal.pos;
  iterator->bound = internal.bound;
  return has_entry;
}

toad_value_t toad_script_value_list_borrowed(toad_value_t *items, size_t count) {
  return toad_val_list_ex(items, count, 0);
}

/* ========================================================================
 * JIT Statistics Implementation
 * ======================================================================== */

void toad_script_enable_jit_stats(toad_script_ctx_t *ctx, int enable) {
  if (!ctx) return;

  ctx->jit_stats_enabled = enable ? 1 : 0;

  // 如果启用，清零统计数据
  if (enable) {
    memset(&ctx->jit_stats, 0, sizeof(ctx->jit_stats));
  }
}

const toad_script_jit_stats_t *toad_script_get_jit_stats(toad_script_ctx_t *ctx) {
  if (!ctx || !ctx->jit_stats_enabled) return NULL;

  // 返回内部统计结构（类型兼容）
  return (const toad_script_jit_stats_t *)&ctx->jit_stats;
}

void toad_script_reset_jit_stats(toad_script_ctx_t *ctx) {
  if (!ctx) return;

  memset(&ctx->jit_stats, 0, sizeof(ctx->jit_stats));
}

void toad_script_print_jit_stats(toad_script_ctx_t *ctx, FILE *fp) {
  if (!ctx || !fp) return;

  if (!ctx->jit_stats_enabled) {
    fprintf(fp, "\n=== JIT Statistics (Disabled) ===\n");
    fprintf(fp, "Enable with toad_script_enable_jit_stats() or TS_JIT_STATS=1\n\n");
    return;
  }

  const ts_jit_stats_t *stats = &ctx->jit_stats;
  uint64_t total_cache_ops = stats->cache_hit_count + stats->cache_miss_count;

  fprintf(fp, "\n=== Toad JIT Statistics ===\n");
  fprintf(fp, "Compile count:       %llu\n", (unsigned long long)stats->compile_count);
  fprintf(fp, "Exec count:          %llu\n", (unsigned long long)stats->exec_count);

  if (total_cache_ops > 0) {
    double hit_rate = 100.0 * stats->cache_hit_count / total_cache_ops;
    fprintf(fp, "Cache hits:          %llu (%.1f%%)\n",
            (unsigned long long)stats->cache_hit_count, hit_rate);
    fprintf(fp, "Cache misses:        %llu (%.1f%%)\n",
            (unsigned long long)stats->cache_miss_count, 100.0 - hit_rate);
  } else {
    fprintf(fp, "Cache hits:          0\n");
    fprintf(fp, "Cache misses:        0\n");
  }

  if (stats->compile_count > 0) {
    double avg_compile = (double)stats->total_compile_time_us / stats->compile_count;
    fprintf(fp, "Avg compile time:    %.0f μs\n", avg_compile);
  }

  if (stats->exec_count > 0) {
    double avg_exec = (double)stats->total_exec_time_us / stats->exec_count;
    fprintf(fp, "Avg exec time:       %.3f μs\n", avg_exec);
  }

  fprintf(fp, "Var sync count:      %llu\n", (unsigned long long)stats->var_sync_count);
  fprintf(fp, "==================================\n\n");
}
