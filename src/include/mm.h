#ifndef MM_H
#define MM_H

#include "types.h"
#include "kernel_layout.h"

typedef struct block_header {
    uint64_t magic;            // 8 байт: страж целостности и статуса
    size_t size;               // 8 байт: размер полезной нагрузки
    struct block_header* next; // 8 байт: следующий блок
    uint8_t is_free;           // 1 байт (+ 7 байт паддинга)
} __attribute__((aligned(16))) block_header_t;


/* Заголовок кратен 16: payload после него выровнен и double-free
 * детектор не ловит «фальшивые» заголовки внутри выравнивания. */
_Static_assert(sizeof(block_header_t) % 16 == 0,
               "block_header_t must be a multiple of 16");

#endif /* MM_H */
