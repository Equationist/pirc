/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * Shared PAL allocator, flush, and process helpers included by
 * pir_os_posix.c, pir_os_win32.c, and pir_os_bare.c.
 */

void *__pir_os_alloc(int64_t size) {
    if (size < 0 || (uint64_t)size > (uint64_t)SIZE_MAX) return NULL;
    return malloc((size > 0) ? (size_t)size : 1u);
}

void *__pir_os_calloc(int64_t count, int64_t size) {
    if (count < 0 || size < 0) return NULL;
    uint64_t uc = (uint64_t)count;
    uint64_t us = (uint64_t)size;
    if (uc > (uint64_t)SIZE_MAX || us > (uint64_t)SIZE_MAX) return NULL;
    if (uc == 0u || us == 0u) return calloc(1u, 1u);
    if (uc > (uint64_t)SIZE_MAX / us) return NULL;
    return calloc((size_t)uc, (size_t)us);
}

void *__pir_os_realloc(void *ptr, int64_t new_size) {
    if (new_size < 0 || (uint64_t)new_size > (uint64_t)SIZE_MAX) return NULL;
    return realloc(ptr, (new_size > 0) ? (size_t)new_size : 1u);
}

void __pir_os_free(void *ptr) {
    free(ptr);
}

int32_t __pir_os_fd_flush(int32_t fd) {
    if (fd < 0) return PIR_ERR_INVAL;
    return PIR_OK;
}

void __pir_os_exit(int32_t code) {
    exit((int)code);
}

void __pir_os_abort(void) {
    abort();
}
