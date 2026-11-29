// SPDX-License-Identifier: GPL-2.0-or-later
//
// <string.h> for ported sources: the functions rt.cpp provides.
#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif
void* memcpy(void* d, const void* s, size_t n);
void* memset(void* d, int c, size_t n);
void* memmove(void* d, const void* s, size_t n);
int memcmp(const void* a, const void* b, size_t n);
size_t strlen(const char* s);
char* strncpy(char* d, const char* s, size_t n);
int strncmp(const char* a, const char* b, size_t n);
int strcmp(const char* a, const char* b);
#ifdef __cplusplus
}
#endif
