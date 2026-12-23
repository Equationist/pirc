/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef PIR_COMMON_ARENA_H
#define PIR_COMMON_ARENA_H

#include <stddef.h>
#include <stdint.h>

typedef struct PirArenaBlock PirArenaBlock;

typedef struct {
    PirArenaBlock *head;
    size_t         default_block_size;
} PirArena;

void   pir_arena_init(PirArena *arena, size_t block_size);
void   pir_arena_destroy(PirArena *arena);
void  *pir_arena_alloc_uninit(PirArena *arena, size_t size, size_t align);
void  *pir_arena_alloc_aligned(PirArena *arena, size_t size, size_t align);
void  *pir_arena_alloc_array(PirArena *arena, size_t count, size_t elem_size, size_t align);
void  *pir_arena_alloc_array_uninit(PirArena *arena, size_t count, size_t elem_size, size_t align);
void  *pir_arena_alloc(PirArena *arena, size_t size);
char  *pir_arena_strdup(PirArena *arena, const char *s);
char  *pir_arena_strndup(PirArena *arena, const char *s, size_t len);

#define PIR_ALIGNOF(T) offsetof(struct { char pir_a_c; T pir_a_t; }, pir_a_t)

#define PIR_ARENA_NEW_ARRAY(arena, T, count) \
    ((T *)pir_arena_alloc_array((arena), (size_t)(count), sizeof(T), PIR_ALIGNOF(T)))

#define PIR_ARENA_NEW_ARRAY_UNINIT(arena, T, count) \
    ((T *)pir_arena_alloc_array_uninit((arena), (size_t)(count), sizeof(T), PIR_ALIGNOF(T)))

#endif /* PIR_COMMON_ARENA_H */
