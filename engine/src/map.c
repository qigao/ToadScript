/**
 * @file map.c
 * @brief Salts hash map backed map for engine values.
 */

#include "internal.h"
#include <toad/module.h>
#include <cstl.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static atomic_int toad_any_stream_map = 0;

int toad_has_any_stream_map(void) {
  return atomic_load_explicit(&toad_any_stream_map, memory_order_relaxed) != 0;
}

#define TOAD_MAP_SMALL_CAP 4
#define TOAD_MAP_INLINE_KEY_MAX 24

typedef struct {
  mem_pool_t *pool;
  hash_map_t *entries;
  uint8_t small_count;
  uint8_t use_hash;
  uint8_t enum_members;
  uint8_t inline_key_mask;
  toad_map_entry_t small_entries[TOAD_MAP_SMALL_CAP];
  char small_keys[TOAD_MAP_SMALL_CAP][TOAD_MAP_INLINE_KEY_MAX];
} toad_map_storage_t;

#define TOAD_MAP_ENTRY_LIMIT (SIZE_MAX / sizeof(toad_map_entry_t))

static inline int toad_map_is_inline_scalar(toad_value_type_t type) {
  return type == TOAD_VAL_NUMBER || type == TOAD_VAL_INTEGER ||
         type == TOAD_VAL_BOOL || type == TOAD_VAL_NULL;
}

static size_t toad_map_key_hash(const void *key, size_t key_size, void *ctx) {
  const char *text;
  size_t hash = 1469598103934665603ull;

  (void)key_size;
  (void)ctx;
  if (!key) return 0;
  text = *(char * const *)key;
  if (!text) return 0;
  while (*text) {
    hash ^= (unsigned char)*text++;
    hash *= 1099511628211ull;
  }
  return hash;
}

static bool toad_map_key_equal(const void *left, const void *right, size_t key_size,
                                 void *ctx) {
  const char *lhs;
  const char *rhs;

  (void)key_size;
  (void)ctx;
  if (!left || !right) return false;
  lhs = *(char * const *)left;
  rhs = *(char * const *)right;
  if (!lhs || !rhs) return lhs == rhs;
  return strcmp(lhs, rhs) == 0;
}

static mem_pool_t *toad_map_ensure_pool(toad_map_storage_t *storage) {
  if (storage->pool) return storage->pool;
  mem_pool_t *pool = (mem_pool_t *)malloc(sizeof(*pool));
  if (!pool) return NULL;
  if (mem_init(pool, 0) != 0) {
    free(pool);
    return NULL;
  }
  storage->pool = pool;
  return pool;
}

static int toad_map_copy_value(toad_map_storage_t *storage, toad_value_t value,
                               toad_value_t *out) {
  if (toad_map_is_inline_scalar(value.type)) {
    *out = value;
    out->storage = NULL;
    out->ownership = TOAD_VALUE_OWNED;
    return 0;
  }
  mem_pool_t *pool = toad_map_ensure_pool(storage);
  if (!pool) return -1;
  return toad_value_copy_to_pool(value, pool, out);
}

static toad_map_entry_t *toad_map_find_small(toad_map_storage_t *storage, const char *key) {
  char c0 = key[0];
  uint8_t n = storage->small_count;
  for (uint8_t i = 0; i < n; ++i) {
    const char *k = storage->small_entries[i].key;
    if (k[0] == c0 && strcmp(k, key) == 0)
      return &storage->small_entries[i];
  }
  return NULL;
}

static int toad_map_upgrade_to_hash(toad_map_storage_t *storage) {
  mem_pool_t *pool = toad_map_ensure_pool(storage);
  if (!pool) return -1;
  hash_map_t *entries = (hash_map_t *)calloc(1, sizeof(*entries));
  if (!entries) return -1;
  if (hash_map_init_bytes(entries,
                          sizeof(char *), _Alignof(char *),
                          sizeof(toad_map_entry_t), _Alignof(toad_map_entry_t),
                          TOAD_MAP_ENTRY_LIMIT,
                          toad_map_key_hash, toad_map_key_equal, NULL) != STL_OK) {
    free(entries);
    return -1;
  }
  if (hash_map_reserve(entries, 8) != STL_OK) {
    hash_map_destroy(entries);
    free(entries);
    return -1;
  }

  char *dup_keys[TOAD_MAP_SMALL_CAP] = {0};
  uint8_t n = storage->small_count;
  for (uint8_t i = 0; i < n; ++i) {
    char *k = storage->small_entries[i].key;
    if (storage->inline_key_mask & (uint8_t)(1u << i)) {
      k = mem_strdup(pool, k);
      if (!k) goto fail;
      dup_keys[i] = k;
    }
    toad_map_entry_t entry = { .key = k, .value = storage->small_entries[i].value };
    if (hash_map_put(entries, &k, &entry) != STL_OK) goto fail;
  }

  storage->entries = entries;
  storage->use_hash = 1;
  storage->small_count = 0;
  storage->inline_key_mask = 0;
  return 0;

fail:
  for (uint8_t i = 0; i < n; ++i) {
    if (dup_keys[i]) mem_free(pool, dup_keys[i]);
  }
  hash_map_destroy(entries);
  free(entries);
  return -1;
}

static toad_map_storage_t *toad_map_storage_create(void) {
  toad_map_storage_t *storage = (toad_map_storage_t *)malloc(sizeof(*storage));
  if (!storage) return NULL;
  storage->pool = NULL;
  storage->entries = NULL;
  storage->small_count = 0;
  storage->use_hash = 0;
  storage->enum_members = 0;
  storage->inline_key_mask = 0;
  return storage;
}

toad_value_t toad_val_map(void) {
  toad_value_t val;
  memset(&val, 0, sizeof(val));
  val.type = TOAD_VAL_MAP;
  val.ownership = TOAD_VALUE_OWNED;
  val.data.map.htab = toad_map_storage_create();
  return val;
}

toad_value_t toad_val_object(void) {
  toad_value_t val = toad_val_map();
  val.type = TOAD_VAL_OBJECT;
  return val;
}

toad_value_t toad_val_iter_result(toad_value_t value, int done) {
  toad_map_storage_t *storage = toad_map_storage_create();
  if (!storage) return (toad_value_t){.type = TOAD_VAL_NULL};
  toad_value_t value_copy;
  if (toad_map_copy_value(storage, value, &value_copy) != 0) {
    if (storage->pool) {
      mem_destroy(storage->pool);
      free(storage->pool);
    }
    free(storage);
    return (toad_value_t){.type = TOAD_VAL_NULL};
  }
  memcpy(storage->small_keys[0], "value", 6);
  storage->small_entries[0].key = storage->small_keys[0];
  storage->small_entries[0].value = value_copy;
  memcpy(storage->small_keys[1], "done", 5);
  storage->small_entries[1].key = storage->small_keys[1];
  storage->small_entries[1].value = toad_val_bool(done != 0);
  storage->small_count = 2;
  storage->inline_key_mask = 0x3u;

  toad_value_t val;
  memset(&val, 0, sizeof(val));
  val.type = TOAD_VAL_OBJECT;
  val.ownership = TOAD_VALUE_OWNED;
  val.data.map.htab = storage;
  return val;
}

char *toad_copy_map_key(const toad_node_t *node, toad_env_t *env, vstr text) {
    if (text.len == SIZE_MAX || (text.len && (!text.data || memchr(text.data, 0, text.len)))) {
        throw_error(env, node, "Invalid map key");
        return NULL;
    }
    char *key = malloc(text.len + 1);
    if (!key) {
        throw_error(env, node, "Cannot allocate map key");
        return NULL;
    }
    if (text.len) memcpy(key, text.data, text.len);
    key[text.len] = '\0';
    return key;
}

int toad_value_is_object_like(const toad_value_t *value) {
  return value && (value->type == TOAD_VAL_MAP || value->type == TOAD_VAL_OBJECT);
}

int toad_map_is_enum(const toad_value_t *map) {
  if (!toad_value_is_object_like(map) || !map->data.map.htab) return 0;
  return ((const toad_map_storage_t *)map->data.map.htab)->enum_members;
}

void toad_map_freeze_enum(toad_value_t *map) {
  if (toad_value_is_object_like(map) && map->data.map.htab)
    ((toad_map_storage_t *)map->data.map.htab)->enum_members = 1;
}

toad_value_t toad_map_get(const toad_value_t *map, const char *key) {
  toad_map_storage_t *storage;
  toad_map_entry_t *entry;

  if (!toad_value_is_object_like(map) || !map->data.map.htab || !key)
    return toad_val_num(0);
  storage = (toad_map_storage_t *)map->data.map.htab;
  if (!storage->use_hash) {
    entry = toad_map_find_small(storage, key);
  } else {
    char *lookup = (char *)key;
    entry = (toad_map_entry_t *)hash_map_get(storage->entries, &lookup);
  }
  return entry ? toad_value_borrow(entry->value) : toad_val_num(0);
}

int toad_map_set(toad_value_t *map, const char *key, toad_value_t value) {
  toad_map_storage_t *storage;
  toad_value_t value_copy;

  if (!toad_value_is_object_like(map) || !key)
    return -1;
  if (toad_value_is_object_like(&value) &&
      value.data.map.htab == map->data.map.htab)
    return -1;
  if (!map->data.map.htab) {
    map->data.map.htab = toad_map_storage_create();
    if (!map->data.map.htab) return -1;
  }

  storage = (toad_map_storage_t *)map->data.map.htab;
  if (storage->enum_members) return -1;
  if (key[0] == '_' && key[1] == '_' && strcmp(key, "__ts_stream_kind") == 0)
    atomic_store_explicit(&toad_any_stream_map, 1, memory_order_relaxed);
  if (toad_map_copy_value(storage, value, &value_copy) != 0) return -1;

  if (!storage->use_hash) {
    toad_map_entry_t *slot = toad_map_find_small(storage, key);
    if (slot) {
      toad_value_destroy(&slot->value);
      slot->value = value_copy;
      return 0;
    }
    if (storage->small_count < TOAD_MAP_SMALL_CAP) {
      uint8_t idx = storage->small_count;
      size_t klen = strlen(key);
      if (klen < TOAD_MAP_INLINE_KEY_MAX) {
        memcpy(storage->small_keys[idx], key, klen + 1);
        storage->small_entries[idx].key = storage->small_keys[idx];
        storage->inline_key_mask |= (uint8_t)(1u << idx);
      } else {
        mem_pool_t *pool = toad_map_ensure_pool(storage);
        char *owned_key = pool ? mem_strdup(pool, key) : NULL;
        if (!owned_key) {
          toad_value_destroy(&value_copy);
          return -1;
        }
        storage->small_entries[idx].key = owned_key;
        storage->inline_key_mask &= (uint8_t)~(1u << idx);
      }
      storage->small_entries[idx].value = value_copy;
      storage->small_count = (uint8_t)(idx + 1);
      return 0;
    }
    if (toad_map_upgrade_to_hash(storage) != 0) {
      toad_value_destroy(&value_copy);
      return -1;
    }
  }

  char *lookup = (char *)key;
  toad_map_entry_t *slot = (toad_map_entry_t *)hash_map_get(storage->entries, &lookup);
  if (slot) {
    toad_value_destroy(&slot->value);
    slot->value = value_copy;
    return 0;
  }

  char *owned_key = mem_strdup(storage->pool, key);
  if (!owned_key) {
    toad_value_destroy(&value_copy);
    return -1;
  }
  toad_map_entry_t entry = { .key = owned_key, .value = value_copy };
  if (hash_map_put(storage->entries, &owned_key, &entry) != STL_OK) {
    mem_free(storage->pool, owned_key);
    toad_value_destroy(&value_copy);
    return -1;
  }
  return 0;
}

int toad_map_has(const toad_value_t *map, const char *key) {
  toad_map_storage_t *storage;

  if (!toad_value_is_object_like(map) || !map->data.map.htab || !key)
    return 0;
  storage = (toad_map_storage_t *)map->data.map.htab;
  if (!storage->use_hash)
    return toad_map_find_small(storage, key) != NULL;
  char *lookup = (char *)key;
  return hash_map_contains(storage->entries, &lookup) ? 1 : 0;
}

int toad_map_delete(toad_value_t *map, const char *key) {
  toad_map_storage_t *storage;
  toad_map_entry_t removed;

  if (!toad_value_is_object_like(map) || !map->data.map.htab || !key)
    return 0;

  storage = (toad_map_storage_t *)map->data.map.htab;
  if (storage->enum_members) return 0;

  if (!storage->use_hash) {
    char c0 = key[0];
    uint8_t n = storage->small_count;
    for (uint8_t i = 0; i < n; ++i) {
      const char *k = storage->small_entries[i].key;
      if (k[0] == c0 && strcmp(k, key) == 0) {
        if (!(storage->inline_key_mask & (uint8_t)(1u << i)) && storage->pool)
          mem_free(storage->pool, storage->small_entries[i].key);
        toad_value_destroy(&storage->small_entries[i].value);
        for (uint8_t j = i; j + 1 < n; ++j) {
          if (storage->inline_key_mask & (uint8_t)(1u << (j + 1))) {
            memcpy(storage->small_keys[j], storage->small_keys[j + 1],
                   TOAD_MAP_INLINE_KEY_MAX);
            storage->small_entries[j].key = storage->small_keys[j];
            storage->inline_key_mask |= (uint8_t)(1u << j);
          } else {
            storage->small_entries[j].key = storage->small_entries[j + 1].key;
            storage->inline_key_mask &= (uint8_t)~(1u << j);
          }
          storage->small_entries[j].value = storage->small_entries[j + 1].value;
        }
        storage->small_count = (uint8_t)(n - 1);
        storage->inline_key_mask &= (uint8_t)~(1u << storage->small_count);
        return 1;
      }
    }
    return 0;
  }

  char *lookup = (char *)key;
  if (hash_map_remove(storage->entries, &lookup, &removed) != STL_OK)
    return 0;

  mem_free(storage->pool, removed.key);
  toad_value_destroy(&removed.value);
  return 1;
}

size_t toad_map_count(const toad_value_t *map) {
  toad_map_storage_t *storage;

  if (!toad_value_is_object_like(map) || !map->data.map.htab)
    return 0;
  storage = (toad_map_storage_t *)map->data.map.htab;
  if (!storage->use_hash) return storage->small_count;
  return hash_map_size(storage->entries);
}

/* CSTL owns four parallel slot arrays. Count the actual strides,
 * including alignment padding and the state/hash metadata. */
size_t toad_table_storage_bytes(const hash_map_t *map) {
  size_t stride = sizeof(*map->states) + sizeof(*map->hashes);
  if (map->key_stride > SIZE_MAX - stride) return SIZE_MAX;
  stride += map->key_stride;
  if (map->value_stride > SIZE_MAX - stride) return SIZE_MAX;
  stride += map->value_stride;
  size_t capacity = hash_map_capacity(map);
  if (capacity > SIZE_MAX / stride) return SIZE_MAX;
  return capacity * stride;
}

size_t toad_map_storage_bytes(const toad_value_t *map) {
  if (!toad_value_is_object_like(map) || !map->data.map.htab) return 0;
  toad_map_storage_t *storage = map->data.map.htab;
  size_t total = sizeof(*storage);
  if (storage->pool) {
    size_t pool = mem_pool_total_used(storage->pool);
    if (pool > SIZE_MAX - sizeof(*storage->pool) ||
        sizeof(*storage->pool) + pool > SIZE_MAX - total)
      return SIZE_MAX;
    total += sizeof(*storage->pool) + pool;
  }
  if (storage->use_hash && storage->entries) {
    size_t slots = toad_table_storage_bytes(storage->entries);
    if (slots > SIZE_MAX - sizeof(*storage->entries) ||
        sizeof(*storage->entries) + slots > SIZE_MAX - total)
      return SIZE_MAX;
    total += sizeof(*storage->entries) + slots;
  }
  return total;
}

toad_value_t *toad_map_storage_get_ptr(const void *htab, const char *key) {
  toad_map_storage_t *storage = (toad_map_storage_t *)htab;
  toad_map_entry_t *entry;

  if (!storage || !key) return NULL;
  if (!storage->use_hash) {
    entry = toad_map_find_small(storage, key);
  } else {
    char *lookup = (char *)key;
    entry = (toad_map_entry_t *)hash_map_get(storage->entries, &lookup);
  }
  return entry ? &entry->value : NULL;
}

size_t toad_map_storage_count(const void *htab) {
  const toad_map_storage_t *storage = (const toad_map_storage_t *)htab;
  if (!storage) return 0;
  if (!storage->use_hash) return storage->small_count;
  return storage->entries ? hash_map_size(storage->entries) : 0;
}

toad_value_t *toad_map_get_ptr(const toad_value_t *map, const char *key) {
  if (!toad_value_is_object_like(map) || !map->data.map.htab || !key)
    return NULL;
  return toad_map_storage_get_ptr(map->data.map.htab, key);
}

void toad_map_free(toad_value_t *map) {
  toad_map_storage_t *storage;

  if (!toad_value_is_object_like(map) || !map->data.map.htab)
    return;

  storage = (toad_map_storage_t *)map->data.map.htab;
  if (!storage->use_hash) {
    uint8_t n = storage->small_count;
    for (uint8_t i = 0; i < n; ++i) {
      if (!(storage->inline_key_mask & (uint8_t)(1u << i)) && storage->pool)
        mem_free(storage->pool, storage->small_entries[i].key);
      toad_value_destroy(&storage->small_entries[i].value);
    }
  } else if (storage->entries) {
    size_t capacity = hash_map_capacity(storage->entries);
    for (size_t i = 0; i < capacity; ++i) {
      toad_map_entry_t *entry = (toad_map_entry_t *)hash_map_value_at(storage->entries, i);
      if (!entry) continue;
      if (storage->pool) mem_free(storage->pool, entry->key);
      toad_value_destroy(&entry->value);
    }
    hash_map_destroy(storage->entries);
    free(storage->entries);
  }

  if (storage->pool) {
    mem_destroy(storage->pool);
    free(storage->pool);
  }
  free(storage);
  map->data.map.htab = NULL;
}

toad_map_iter_t toad_map_iter_begin(const toad_value_t *map) {
  toad_map_iter_t it = {NULL, 0, 0};
  toad_map_storage_t *storage;

  if (!toad_value_is_object_like(map) || !map->data.map.htab)
    return it;
  storage = (toad_map_storage_t *)map->data.map.htab;
  it.htab = storage;
  it.pos = 0;
  it.bound = storage->use_hash ? hash_map_capacity(storage->entries) : storage->small_count;
  return it;
}

int toad_map_iter_next(toad_map_iter_t *it, const char **key, toad_value_t *value) {
  toad_map_storage_t *storage;

  if (!it || !it->htab)
    return 0;

  storage = (toad_map_storage_t *)it->htab;
  if (!storage->use_hash) {
    while (it->pos < it->bound && it->pos < storage->small_count) {
      const toad_map_entry_t *entry = &storage->small_entries[it->pos++];
      if (key) *key = entry->key;
      if (value) *value = toad_value_borrow(entry->value);
      return 1;
    }
    return 0;
  }

  while (it->pos < it->bound) {
    size_t slot = it->pos++;
    const toad_map_entry_t *entry =
        (const toad_map_entry_t *)hash_map_value_at_const(storage->entries, slot);
    if (!entry) continue;
    if (key) *key = entry->key;
    if (value) *value = toad_value_borrow(entry->value);
    return 1;
  }
  return 0;
}
