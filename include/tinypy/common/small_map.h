#ifndef SMALL_MAP_H
#define SMALL_MAP_H

/*
 * Small, typed, value-semantic maps for C11.
 *
 * SMALL_MAP_DEFINE(Name, KeyType, ValueType, InlineCapacity)
 * SMALL_MAP_DEFINE_EX(Name, KeyType, ValueType, InlineCapacity,
 *                     LinearThreshold, HashCallback, EqualCallback)
 *
 * Key/value types must be complete, assignable object types with alignment
 * no greater than max_align_t. Use typedefs for complex declarators.
 * Default keys use bytewise equality and hashing: all key bytes must have a
 * stable representation (in particular, avoid indeterminate struct padding).
 * For semantic equality, supply BOTH callbacks; equal keys must hash equally
 * for every seed. Callbacks must not mutate/reenter the map or escape via
 * longjmp. Keys must remain immutable while stored.
 *
 * The map shallow-copies keys/values; pointees are not owned. No destructor
 * callbacks are invoked. Maps are not thread-safe for concurrent mutation.
 * Do not copy a live map by assignment/memcpy unless transferring ownership
 * and abandoning/resetting the source. Zero initialization is a valid init.
 *
 * Any structural modification may invalidate pointers and iteration cursors.
 * Output pointers passed to insert/remove must not alias map storage.
 * Allocation failure leaves all existing entries intact.
 *
 * Compile small_map.c once, preferably with -O3 and optionally LTO.
 * CLANK_ARCHITECTURE accepts quoted strings ("x86_64", "arm64", ...) or
 * bare tokens (x86_64, arm64, ...).
 * Feature macros are compile-target promises, not runtime CPU detection.
 * Enable the corresponding compiler ISA flags when required.
 * Unspecified macros default to the scalar implementation.
 * See small_map.c for optional allocator hooks.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifndef SMALL_MAP_LINEAR_THRESHOLD
#define SMALL_MAP_LINEAR_THRESHOLD 16
#endif

#if defined(__GNUC__) || defined(__clang__)
#define SMALL_MAP_INLINE static inline __attribute__((unused))
#else
#define SMALL_MAP_INLINE static inline
#endif

typedef uint64_t (*small_map_hash_fn)(const void *key, uint64_t seed);
typedef bool (*small_map_equal_fn)(const void *a, const void *b);

typedef enum small_map_result {
    SMALL_MAP_OOM = -1,      /* Allocation failed or capacity overflowed. */
    SMALL_MAP_UPDATED = 0,   /* Existing value replaced; stored key retained. */
    SMALL_MAP_INSERTED = 1   /* New entry inserted. */
} small_map_result;

/* Public non-cryptographic, seeded byte hash for custom key callbacks.
 * data may be NULL only if size == 0. Hashes are not stable identifiers.
 */
uint64_t small_map_hash_bytes(const void *data, size_t size, uint64_t seed);

/* Implementation ABI; use the typed API generated below. */
struct small_map_heap;
typedef struct small_map_core {
    size_t len;
    struct small_map_heap *heap;
    uint64_t seed;
} small_map_core;

typedef struct small_map_layout {
    size_t key_size, value_size, value_offset, stride;
    size_t inline_capacity, linear_threshold;
    small_map_hash_fn hash;
    small_map_equal_fn equal;
} small_map_layout;

const void *small_map__find(const small_map_core *, const small_map_layout *,
                            const void *entries, const uint8_t *ctrl,
                            const void *key);
small_map_result small_map__insert(small_map_core *, const small_map_layout *,
                                  void *entries, uint8_t *ctrl,
                                  const void *entry, void *old_value);
bool small_map__remove(small_map_core *, const small_map_layout *,
                       void *entries, uint8_t *ctrl, const void *key,
                       void *old_key, void *old_value);
void small_map__init_tags(small_map_core *, const small_map_layout *,
                          const void *entries, uint8_t *ctrl);
bool small_map__reserve(small_map_core *, const small_map_layout *,
                        const void *entries, size_t total);
bool small_map__shrink_inline(small_map_core *, const small_map_layout *,
                              void *entries, uint8_t *ctrl);
size_t small_map__capacity(const small_map_core *, const small_map_layout *);
void small_map__clear(small_map_core *);
void small_map__destroy(small_map_core *);
const void *small_map__next(const small_map_core *, const small_map_layout *,
                            const void *entries, size_t *cursor);

SMALL_MAP_INLINE bool small_map__equal(const small_map_layout *layout,
                                      const void *a, const void *b)
{
    return layout->equal ? layout->equal(a, b)
                         : memcmp(a, b, layout->key_size) == 0;
}

/*
 * Generate a concrete map and its API. The inline entry array is real typed
 * storage, not a byte buffer; no allocations or per-instance callback pointers
 * are needed before spilling. A threshold of 0 or 1 retains the one-entry
 * linear fast path.
 *
 * API: init, init_seeded, len, is_empty, is_inline, capacity, get, get_mut,
 * contains, insert, remove, remove_entry, reserve, shrink_to_inline, clear,
 * destroy, next, next_mut. reserve takes a TOTAL element count. capacity is
 * the guaranteed capacity before another allocation (tombstones can reduce
 * it). For a heap map, clear may increase capacity by purging tombstones.
 * Iterate with
 * size_t cursor = 0; next/next_mut advance it and return false at the end.
 * The key pointer is always const; only next_mut exposes a mutable value.
 *
 * init/init_seeded require fresh or destroyed storage. Seed 0 requests lazy
 * per-map seeding on first use of hashing. clear retains heap allocation;
 * shrink_to_inline explicitly releases it if the entries fit. destroy releases
 * storage and leaves a valid empty map. Iteration order is unspecified.
 */
#define SMALL_MAP_DEFINE_EX(NAME, KEY, VALUE, N, THRESHOLD, HASH, EQUAL)      \
    typedef KEY NAME##_key;                                                 \
    typedef VALUE NAME##_value;                                             \
    typedef struct NAME##_entry {                                           \
        NAME##_key key;                                                     \
        NAME##_value value;                                                 \
    } NAME##_entry;                                                         \
    enum { NAME##_inline_capacity = (N),                                   \
           NAME##_linear_threshold = (THRESHOLD) < 2 ? 2 : (THRESHOLD) };   \
    _Static_assert((N) > 0, "SmallMap needs positive inline capacity");     \
    _Static_assert((THRESHOLD) >= 0, "Invalid SmallMap threshold");           \
    _Static_assert(_Alignof(NAME##_entry) <= _Alignof(max_align_t),           \
                   "Over-aligned SmallMap entries are not supported");      \
    typedef struct NAME {                                                   \
        small_map_core core;                                                \
        NAME##_entry entries[(N)];                                          \
        uint8_t ctrl[(N) >= NAME##_linear_threshold ? (N) : 1];             \
    } NAME;                                                                 \
    static const small_map_layout NAME##_layout = {                         \
        sizeof(NAME##_key), sizeof(NAME##_value),                            \
        offsetof(NAME##_entry, value), sizeof(NAME##_entry),                 \
        (N), NAME##_linear_threshold, (HASH), (EQUAL)                        \
    };                                                                      \
    SMALL_MAP_INLINE void NAME##_init_seeded(NAME *map, uint64_t seed)       \
    { map->core.len = 0; map->core.heap = NULL; map->core.seed = seed; }      \
    SMALL_MAP_INLINE void NAME##_init(NAME *map)                            \
    { NAME##_init_seeded(map, 0); }                                          \
    SMALL_MAP_INLINE size_t NAME##_len(const NAME *map)                      \
    { return map->core.len; }                                                \
    SMALL_MAP_INLINE bool NAME##_is_empty(const NAME *map)                   \
    { return map->core.len == 0; }                                           \
    SMALL_MAP_INLINE bool NAME##_is_inline(const NAME *map)                  \
    { return map->core.heap == NULL; }                                       \
    SMALL_MAP_INLINE size_t NAME##_capacity(const NAME *map)                 \
    { return map->core.heap ? small_map__capacity(&map->core,                \
             &NAME##_layout) : (size_t)(N); }                                 \
    SMALL_MAP_INLINE bool NAME##_linear(const NAME *map)                     \
    { return !map->core.heap && (                                            \
          (N) < NAME##_linear_threshold ||                                  \
          map->core.len < NAME##_linear_threshold); }                       \
    SMALL_MAP_INLINE size_t NAME##_linear_index(const NAME *map,            \
                                                 const NAME##_key *key)     \
    {                                                                       \
        for (size_t i = 0; i < map->core.len; ++i)                            \
            if (small_map__equal(&NAME##_layout, &map->entries[i].key, key))\
                return i;                                                   \
        return map->core.len;                                               \
    }                                                                       \
    SMALL_MAP_INLINE const NAME##_value *NAME##_get(const NAME *map,        \
                                                      NAME##_key key)       \
    {                                                                       \
        if (NAME##_linear(map)) {                                           \
            size_t i = NAME##_linear_index(map, &key);                      \
            return i == map->core.len ? NULL : &map->entries[i].value;       \
        }                                                                   \
        const NAME##_entry *e = small_map__find(&map->core, &NAME##_layout,   \
                                                &map->entries, map->ctrl,   \
                                                &key);                      \
        return e ? &e->value : NULL;                                         \
    }                                                                       \
    SMALL_MAP_INLINE NAME##_value *NAME##_get_mut(NAME *map, NAME##_key key)\
    { return (NAME##_value *)NAME##_get(map, key); }                          \
    SMALL_MAP_INLINE bool NAME##_contains(const NAME *map, NAME##_key key)  \
    { return NAME##_get(map, key) != NULL; }                                 \
    SMALL_MAP_INLINE small_map_result NAME##_insert(                         \
        NAME *map, NAME##_key key, NAME##_value value, NAME##_value *old)     \
    {                                                                       \
        if (NAME##_linear(map)) {                                           \
            size_t i = NAME##_linear_index(map, &key);                      \
            if (i != map->core.len) {                                       \
                if (old) *old = map->entries[i].value;                       \
                map->entries[i].value = value;                              \
                return SMALL_MAP_UPDATED;                                   \
            }                                                               \
            if (i < (size_t)(N)) {                                          \
                map->entries[i].key = key;                                  \
                map->entries[i].value = value;                              \
                ++map->core.len;                                            \
                if ((N) >= NAME##_linear_threshold &&                       \
                    map->core.len == NAME##_linear_threshold)               \
                    small_map__init_tags(&map->core, &NAME##_layout,         \
                                         &map->entries, map->ctrl);         \
                return SMALL_MAP_INSERTED;                                  \
            }                                                               \
        }                                                                   \
        const NAME##_entry entry = { key, value };                           \
        return small_map__insert(&map->core, &NAME##_layout, &map->entries,  \
                                 map->ctrl, &entry, old);                    \
    }                                                                       \
    SMALL_MAP_INLINE bool NAME##_remove_entry(                              \
        NAME *map, NAME##_key key, NAME##_key *old_key, NAME##_value *old)   \
    {                                                                       \
        if (NAME##_linear(map)) {                                           \
            size_t i = NAME##_linear_index(map, &key);                      \
            if (i == map->core.len) return false;                           \
            if (old_key) *old_key = map->entries[i].key;                     \
            if (old) *old = map->entries[i].value;                           \
            size_t last = --map->core.len;                                  \
            if (i != last) map->entries[i] = map->entries[last];             \
            return true;                                                    \
        }                                                                   \
        return small_map__remove(&map->core, &NAME##_layout, &map->entries,  \
                                 map->ctrl, &key, old_key, old);            \
    }                                                                       \
    SMALL_MAP_INLINE bool NAME##_remove(NAME *map, NAME##_key key,          \
                                         NAME##_value *old)                 \
    { return NAME##_remove_entry(map, key, NULL, old); }                     \
    SMALL_MAP_INLINE bool NAME##_reserve(NAME *map, size_t total)            \
    { return small_map__reserve(&map->core, &NAME##_layout,                  \
                                 &map->entries, total); }                   \
    SMALL_MAP_INLINE bool NAME##_shrink_to_inline(NAME *map)                 \
    { return small_map__shrink_inline(&map->core, &NAME##_layout,            \
                                       &map->entries, map->ctrl); }         \
    SMALL_MAP_INLINE void NAME##_clear(NAME *map)                            \
    { small_map__clear(&map->core); }                                        \
    SMALL_MAP_INLINE void NAME##_destroy(NAME *map)                         \
    { small_map__destroy(&map->core); }                                      \
    SMALL_MAP_INLINE bool NAME##_next(const NAME *map, size_t *cursor,      \
                      const NAME##_key **key, const NAME##_value **value)   \
    {                                                                       \
        const NAME##_entry *e = small_map__next(&map->core, &NAME##_layout,   \
                                                &map->entries, cursor);    \
        if (!e) return false;                                               \
        if (key) *key = &e->key;                                             \
        if (value) *value = &e->value;                                       \
        return true;                                                        \
    }                                                                       \
    SMALL_MAP_INLINE bool NAME##_next_mut(NAME *map, size_t *cursor,         \
                       const NAME##_key **key, NAME##_value **value)         \
    {                                                                       \
        NAME##_entry *e = (NAME##_entry *)small_map__next(                   \
            &map->core, &NAME##_layout, &map->entries, cursor);              \
        if (!e) return false;                                               \
        if (key) *key = &e->key;                                             \
        if (value) *value = &e->value;                                       \
        return true;                                                        \
    }                                                                       \
    typedef NAME NAME##_small_map_definition

#define SMALL_MAP_DEFINE(NAME, KEY, VALUE, N)                               \
    SMALL_MAP_DEFINE_EX(NAME, KEY, VALUE, N, SMALL_MAP_LINEAR_THRESHOLD,     \
                        NULL, NULL)

#endif /* SMALL_MAP_H */
