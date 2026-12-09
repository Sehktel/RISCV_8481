#ifndef STRING_H
#define STRING_H
#include "types.h"

int kstrcmp(const char* s1, const char* s2);
size_t kstrlen(const char* s);
void* kmemset(void* dst, int c, size_t n);

#endif /* STRING_H */
