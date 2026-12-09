#ifndef HEAP_H
#define HEAP_H

#include "types.h"

// Магические константы для контроля целостности заголовка (64-бит)
#define HEAP_MAGIC_ALLOC 0xDEADC0DE12345678ULL
#define HEAP_MAGIC_FREE 0xFEE1DEAD87654321ULL

// Яд для детекции use-after-free: свободная память обязана содержать этот байт
#define HEAP_POISON_BYTE 0xA5
// Сколько байтов payload проверяем на яд при каждом выделении
#define HEAP_UAF_CHECK_BYTES 16

void kfree(void* ptr);
void heap_init(void);
void heap_dump(void);
void heap_test(void);
void* kmalloc(size_t size);

#endif /* HEAP_H */