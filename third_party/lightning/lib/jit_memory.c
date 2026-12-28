/*
 * Copyright (C) 2013-2023  Free Software Foundation, Inc.
 *
 * This file is part of GNU lightning.
 *
 * GNU lightning is free software; you can redistribute it and/or modify it
 * under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation; either version 3, or (at your option)
 * any later version.
 *
 * GNU lightning is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY
 * or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU Lesser General Public
 * License for more details.
 *
 * Authors:
 *	Paulo Cesar Pereira de Andrade
 */

#include <lightning.h>
#include <lightning/jit_private.h>

/*
 * Prototypes
 */
static void *jit_default_alloc_func(size_t);
static void *jit_default_realloc_func(void*, size_t);
static void jit_default_free_func(void *);

/*
 * Initialization
 */
static jit_alloc_func_ptr jit_alloc_ptr = jit_default_alloc_func;
static jit_realloc_func_ptr jit_realloc_ptr = jit_default_realloc_func;
static jit_free_func_ptr jit_free_ptr = jit_default_free_func;

/*
 * Implementation
 */
jit_pointer_t
jit_memcpy(jit_pointer_t dst, const void * src, jit_word_t size)
{
    if (size)
	return (memcpy(dst, src, size));
    return (dst);
}

jit_pointer_t
jit_memmove(jit_pointer_t dst, const void *src , jit_word_t size)
{
    if (size)
	return (memmove(dst, src, size));
    return (dst);
}

void
jit_set_memory_functions(jit_alloc_func_ptr alloc_ptr,
			 jit_realloc_func_ptr realloc_ptr,
			 jit_free_func_ptr free_ptr)
{
    if (alloc_ptr == NULL)
	alloc_ptr = jit_default_alloc_func;
    if (realloc_ptr == NULL)
	realloc_ptr = jit_default_realloc_func;
    if (free_ptr == NULL)
	free_ptr = jit_default_free_func;
    jit_alloc_ptr = alloc_ptr;
    jit_realloc_ptr = realloc_ptr;
    jit_free_ptr = free_ptr;
}

void
jit_get_memory_functions(jit_alloc_func_ptr *alloc_ptr,
			 jit_realloc_func_ptr *realloc_ptr,
			 jit_free_func_ptr *free_ptr)
{
    *alloc_ptr = jit_alloc_ptr;
    *realloc_ptr = jit_realloc_ptr;
    *free_ptr = jit_free_ptr;
}

void
jit_alloc(jit_pointer_t *ptr, jit_word_t size)
{
    *ptr = (*jit_alloc_ptr)(size);
    memset(*ptr, 0, size);
}

#ifdef JIT_LIGHTREC_WORKSPACE
/* Only objects released by jit_clear_state belong here. Keep the ordinary
 * allocator for large blocks, nested states and arrays that must grow.
 * No temporary survives the owner's clear. No per-block heap reservation. */
static __declspec(align(16)) unsigned char jit_work[32 * 1024];
static jit_state_t *work_owner;
static size_t work_used;

void jit_work_begin(jit_state_t *state)
{
    if (!work_owner) {
        work_owner = state;
        work_used = 0;
    }
}

void jit_work_end(jit_state_t *state)
{
    if (work_owner == state)
        work_owner = NULL;
}

static int in_work(const void *p)
{
    return (size_t)p - (size_t)jit_work < sizeof(jit_work);
}

void jit_work_alloc(jit_state_t *state, jit_pointer_t *ptr, jit_word_t size)
{
    size_t offset = (work_used + 15) & ~(size_t)15;
    if (state != work_owner || size <= 0 || (size_t)size > sizeof(jit_work) - offset) {
        jit_alloc(ptr, size);
        return;
    }
    *ptr = jit_work + offset;
    work_used = offset + size;
    memset(*ptr, 0, size);
}
#endif

void
jit_realloc(jit_pointer_t *ptr, jit_word_t old_size, jit_word_t new_size)
{
#ifdef JIT_LIGHTREC_WORKSPACE
    if (in_work(*ptr)) {
        void *old = *ptr;
        if (new_size > old_size) {
            *ptr = (*jit_alloc_ptr)(new_size);
            memcpy(*ptr, old, old_size);
            memset((jit_int8_t*)*ptr + old_size, 0, new_size - old_size);
        }
        return;
    }
#endif
    *ptr = (*jit_realloc_ptr)(*ptr, new_size);
    if (old_size < new_size)
	memset((jit_int8_t*)*ptr + old_size, 0, new_size - old_size);
}

void
jit_free(jit_pointer_t *ptr)
{
    if (*ptr) {
#ifdef JIT_LIGHTREC_WORKSPACE
        if (!in_work(*ptr))
#endif
            (*jit_free_ptr)(*ptr);
	*ptr = NULL;
    }
}

static void *
jit_default_alloc_func(size_t size)
{
    return (malloc(size));
}

static void *
jit_default_realloc_func(void *ptr, size_t size)
{
    return (realloc(ptr, size));
}

static void
jit_default_free_func(void *ptr)
{
    free(ptr);
}
