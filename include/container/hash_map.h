#ifndef HASH_MAP_H
#define HASH_MAP_H

#include <stdbool.h>
#include <stddef.h>

typedef struct HashMap HashMap;

typedef unsigned int (*HashMapHashFunction)(const void *key);
typedef int (*HashMapEqualFunction)(const void *first, const void *second);
typedef int (*HashMapRemovePredicate)(void *key, void *value, void *context);
typedef void (*HashMapDestroyFunction)(void *value);

/* Контейнер не синхронизируется сам: общий доступ защищает вызывающий код. */
HashMap *hash_map_create(HashMapHashFunction hash,
                         HashMapEqualFunction equal,
                         HashMapDestroyFunction destroy_key,
                         HashMapDestroyFunction destroy_value);
/* Указатель из lookup остаётся собственностью контейнера. */
void *hash_map_lookup(HashMap *map, const void *key);
/* После insert контейнер отвечает за освобождение ключа и значения. */
void hash_map_insert(HashMap *map, void *key, void *value);
bool hash_map_remove(HashMap *map, const void *key);
size_t hash_map_remove_if(HashMap *map, HashMapRemovePredicate predicate,
                          void *context);
void hash_map_destroy(HashMap *map);

#endif
