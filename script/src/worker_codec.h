#ifndef TOAD_SCRIPT_WORKER_CODEC_H
#define TOAD_SCRIPT_WORKER_CODEC_H

#include "host/internal.h"
#include "worker_pool.h"

struct ts_worker_payload_s {
  mem_pool_t arena;
  toad_script_value_view_t value;
  mem_buffer_t *numbers;
  ts_worker_payload_t **children;
  size_t child_count;
};

typedef struct {
  ts_worker_request_t request;
  ts_worker_payload_t *payload;
  toad_node_t *ast;
  vstr code_key;
} ts_worker_input_t;

toad_script_status_t ts_worker_encode_input(const ts_worker_request_t *source,
                                             const ts_worker_map_options_t *map,
                                             const ts_host_value_limits_t *limits,
                                             ts_worker_input_t *out);
toad_script_status_t ts_worker_encode_output(const toad_script_value_view_t *value,
                                              const ts_host_value_limits_t *limits,
                                              ts_worker_payload_t **out);
void ts_worker_payload_destroy(ts_worker_payload_t *payload);
void ts_worker_input_dispose(ts_worker_input_t *input);
int ts_worker_ast_fits(const toad_node_t *node, const ts_host_value_limits_t *limits);
toad_script_status_t ts_worker_clone_ast(const toad_node_t *node,
                                        const ts_host_value_limits_t *limits,
                                        toad_node_t **out);
toad_script_status_t ts_worker_output_array(size_t count, ts_host_value_limits_t *remaining,
                                           ts_worker_payload_t **out,
                                           toad_script_value_view_t **items);
toad_script_status_t ts_worker_merge_arrays(ts_worker_result_t *parts, size_t count,
                                          const ts_host_value_limits_t *limits,
                                          ts_worker_payload_t **out);

#endif
