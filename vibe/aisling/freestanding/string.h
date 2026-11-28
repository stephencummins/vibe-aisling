/* SPDX-License-Identifier: GPL-3.0-only */
/* The engine's one libc header, for the freestanding WebAssembly build: the SDK (vibe_sdk.c) has memset, memcpy and
 * memcmp (the last for pack.h). */
#pragma once
#include <stddef.h>
void *memset(void *d, int c, size_t n);
void *memcpy(void *d, const void *s, size_t n);
int memcmp(const void *a, const void *b, size_t n);
