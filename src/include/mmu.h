#ifndef MMU_H
#define MMU_H

#include "types.h"

/* Флаги PTE для mmu_map_page (значения — спецификация Sv39). */
/* ── Биты PTE (Sv39) ─────────────────────────────────────────────────────── */
#define PTE_V (1ULL << 0) /* Валидная запись */
#define PTE_R (1ULL << 1) /* Чтение */
#define PTE_W (1ULL << 2) /* Запись */
#define PTE_X (1ULL << 3) /* Исполнение */
#define PTE_U (1ULL << 4) /* Доступно в U-mode */
#define PTE_G (1ULL << 5) /* Глобальная */
#define PTE_A (1ULL << 6) /* Accessed  — обязателен: без SADT железо не ставит само */
#define PTE_D (1ULL << 7) /* Dirty     — обязателен для записи, иначе Store Fault */


/**
 * @brief Инициализирует таблицы страниц Sv39 (этап 1: identity-мегапейдж).
 * Создаёт L1[2] = 0x80000000..0xBFFFFFFF (1 ГиБ, R|W|X|U|A|D).
 * Не включает MMU — включение отдельно в mmu_enable().
 */
void mmu_init(void);

/**
 * @brief Включает трансляцию: satp = MODE_Sv39 | корень таблиц.
 * Действует только в S/U-mode: M-mode при MPRV=0 транслируется мимо MMU.
 * Вызывать один раз из kmain до запуска U-mode задач.
 */
void mmu_enable(void);

/**
 * @brief Создаёт новое адресное пространство: корневая таблица из пула
 * + identity-мегапейдж ядра БЕЗ бита U (пользователь ядро не видит).
 * Возвращает указатель на корень или NULL, если пул исчерпан.
 */
uint64_t* mmu_create_aspace(void);

/**
 * @brief Маппит одну страницу 4 КиБ: va -> pa с флагами R|W|X|U|...
 * Каталоги L2/L3 выделяются из пула по требованию.
 * Возвращает true при успехе, false при нехватке таблиц или конфликте маппинга.
 */
bool mmu_map_page(uint64_t* root, uintptr_t va, uintptr_t pa, uint64_t flags);

/** @brief Собирает значение satp для корневой таблицы (MODE_Sv39 | PPN). */
uint64_t mmu_satp_of(uint64_t* root);

/** @brief Переключает контекст памяти: запись satp + полный сброс TLB. */
void mmu_switch(uint64_t satp);

/** @brief satp глобального ядра (identity-корень l1_root): куда возвращаться
 *  после завершения процессов и что использовать демо без своих таблиц. */
uint64_t mmu_kernel_satp(void);

#endif /* MMU_H */
