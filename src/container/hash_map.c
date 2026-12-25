#include "container/hash_map.h"

#include <glib.h>
#include <stdlib.h>

struct HashMap {
    GHashTable *items;
};

HashMap *hash_map_create(HashMapHashFunction hash,
                         HashMapEqualFunction equal,
                         HashMapDestroyFunction destroy_key,
                         HashMapDestroyFunction destroy_value)
{
    HashMap *map = malloc(sizeof(*map));
    if (!map)
        return NULL;

    map->items = g_hash_table_new_full(hash, equal, destroy_key, destroy_value);
    if (!map->items) {
        free(map);
        return NULL;
    }
    return map;
}

void *hash_map_lookup(HashMap *map, const void *key)
{
    return g_hash_table_lookup(map->items, key);
}

void hash_map_insert(HashMap *map, void *key, void *value)
{
    g_hash_table_insert(map->items, key, value);
}

bool hash_map_remove(HashMap *map, const void *key)
{
    return g_hash_table_remove(map->items, key);
}

size_t hash_map_remove_if(HashMap *map, HashMapRemovePredicate predicate,
                          void *context)
{
    return g_hash_table_foreach_remove(map->items, predicate, context);
}

void hash_map_destroy(HashMap *map)
{
    if (!map)
        return;
    g_hash_table_destroy(map->items);
    free(map);
}
