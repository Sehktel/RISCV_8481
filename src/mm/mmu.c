#include "mmu.h"
#include "console.h"
#include "csr.h"

/* ── Таблицы: статические в BSS, выравнивание — страница ──────────────────
 * Не из кучи: таблицы живут вечно, а куча отравлена (инвариант 0xA5) и
 * на этапе 2 ещё и станет видимым пользователю PMP-регионом — копаться в
 * метаданных трансляции в ней недопустимо. */
__attribute__((section(".pgtables"), aligned(4096))) static uint64_t l1_root[512];
__attribute__((section(".pgtables"), aligned(4096))) static uint64_t l2_user[512];

static void pt_free_tree(uint64_t* table, int level);

static uint64_t* pt_free_head = NULL; /* голова списка свободных таблиц */

/**
 * @brief Формирует PTE мегапейджа уровня L1 (окно 1 ГиБ).
 * @param pa Физический базовый адрес (биты [37:30] кладутся в PPN2).
 * @param flags Флаги/права PTE (@c PTE_V, @c PTE_R, ...).
 * @return Готовое значение записи таблицы страниц.
 * @note У нас identity-отображение, поэтому адрес линкер-символа == физический.
 */
static uint64_t pte_megapage(uintptr_t pa, uint64_t flags) {
    /* Мегапейдж L1: PPN2 = PA[37:30], размещается в битах 28..53 PTE */
    return (((uint64_t)pa >> 30) << 28) | flags;
}

/**
 * @brief Инициализирует таблицы Sv39: identity-мегапейдж ядра и пустой
 *        каталог L2 под пользовательский регион.
 *
 * Обнуляет корневую таблицу @c l1_root и @c l2_user, устанавливает
 * L1[2] = identity на 1 ГиБ от 0x80000000 и L1[256] -> каталог @c l2_user.
 */
void mmu_init(void) {
    for (int i = 0; i < 512; i++) {
        l1_root[i] = 0;
        l2_user[i] = 0;
    }

    /* L1[2]: identity-мегапейдж на весь гигабайт 0x80000000.
     * U|R|W|X — временный компромисс этапа 1: пользователь пока видит ядро
     * по identity. Реальную границу держит PMP (он от MMU не зависит).
     * На этапе 2 бит U снимается — пользователь получит только свои VA. */
    l1_root[2] = pte_megapage(0x80000000UL, PTE_V | PTE_R | PTE_W | PTE_X | PTE_U | PTE_A | PTE_D);

    /* L1[256]: VA 0x4000000000 — каталог L2 под пользовательский регион этапа 2.
     * Пока каталог пуст: вся пользовательская память создаётся постранично. */
    // l1_root[256] = ((((uint64_t)(uintptr_t)l2_user) >> 12) << PTE_PPN_SHIFT) | PTE_V;
    l1_root[256] = MAKE_PTE((uintptr_t)l2_user, PTE_V);

    kprintf("[MMU] Sv39 инициализирован: L1@0x%x, L2@0x%x, identity 1GiB @0x80000000\n", (uintptr_t)l1_root,
            (uintptr_t)l2_user);
}

/**
 * @brief Включает трансляцию Sv39, записывая @c satp с корнем @c l1_root.
 * @note До и после записи @c satp выполняется @c sfence.vma — без этого MMU
 *       продолжит использовать устаревшие записи TLB. Действует только в
 *       S/U-mode (M-mode при MPRV=0 транслируется мимо MMU).
 */
void mmu_enable(void) {
    uint64_t satp = SATP_MODE_SV39 | ((((uint64_t)(uintptr_t)l1_root) >> SATP_PPN_SHIFT));

    /* Flush TLB обязателен: без sfence.vma MMU не увидит свежие PTE */
    __asm__ volatile("sfence.vma zero, zero\n"
                     "csrw satp, %0\n"
                     "sfence.vma zero, zero\n" ::"r"(satp)
                     : "memory");

    kprintf("[MMU] Трансляция включена (satp=0x%x) — действует в S/U-mode\n", (uintptr_t)satp);
}

/* ── Пул таблиц страниц: статический, секция .pgtables ────────────────────
 * Куча отравлена (0xA5) и на этапе 2 станет видима пользователю —
 * метаданным трансляции в ней не место (решение из mmu_init).
 * 17 страниц: 1 корень + до 8 процессов по 2 каталога (L2+L3),
 * лимит процессов честный и явный. */
#define PT_POOL_PAGES 17

__attribute__((section(".pgtables"), aligned(4096))) static uint64_t pt_pool[PT_POOL_PAGES][512];
static int pt_pool_used = 0;

/**
 * @brief Выделяет страницу-таблицу из статического пула @c pt_pool.
 * @return Указатель на обнулённую таблицу (512 записей) либо NULL, если
 *         пул исчерпан.
 * @note Сначала переиспользуются таблицы из списка свободных @c pt_free_head.
 */
static uint64_t* pt_alloc(void) {
    uint64_t* t;

    if (pt_free_head != NULL) {
        /* сначала возвращённые — иначе пул «кончится», имея свободные */
        t = pt_free_head;
        pt_free_head = (uint64_t*)t[0];
    } else {
        if (pt_pool_used >= PT_POOL_PAGES) return NULL;
        t = pt_pool[pt_pool_used++];
    }

    for (int i = 0; i < 512; i++) {
        t[i] = 0; /* заодно стирает служебный t[0] от free-list */
    }

    kprintf("[PT] alloc -> 0x%lx (used=%lu, head=0x%lx)\n", (unsigned long)t, (unsigned long)pt_pool_used,
            (unsigned long)pt_free_head);
    return t;
}

/**
 * @brief Возвращает страницу-таблицу в пул (в список свободных).
 * @param t Указатель на таблицу из пула @c pt_pool (NULL игнорируется).
 * @warning Посторонний указатель трактуется как ошибка вызывающего кода —
 *          выполняется остановка до порчи памяти.
 */
static void pt_free(uint64_t* t) {
    if (t == NULL) return;

    /* Guard: посторонний указатель = ошибка вызывающего кода,
     * а не безобидный отказ. Останавливаемся до порчи памяти. */
    if ((uintptr_t)t < (uintptr_t)pt_pool[0] || (uintptr_t)t >= (uintptr_t)pt_pool[0] + PT_POOL_PAGES * 0x1000UL) {
        kprintf("[MMU][BUG] pt_free: посторонний указатель 0x%lx\n", (unsigned long)t);
        while (1)
            ; /* точка останова для GDB; в финале — kpanic */
    }

    t[0] = (uint64_t)pt_free_head; /* свободная таблица помнит следующую */
    pt_free_head = t;

    kprintf("[PT] free <- 0x%lx (head=0x%lx)\n", (unsigned long)t, (unsigned long)pt_free_head);
}

/**
 * @brief Создаёт новое адресное пространство процесса.
 * @return Корневая таблица (L1) с identity-мегапейджем ядра без бита U,
 *         либо NULL при исчерпании пула таблиц.
 */
uint64_t* mmu_create_aspace(void) {
    uint64_t* root = pt_alloc();
    if (root == NULL) return NULL;

    /* Identity ядра без U: M-mode исполняется мимо MMU (MPRV=0),
     * но транляция готова к будущему S-mode, а пользователь ядро не видит —
     * MMU-барьер поверх PMP, defense in depth. */
    root[2] = pte_megapage(0x80000000UL, PTE_V | PTE_R | PTE_W | PTE_X | PTE_A | PTE_D);
    return root;
}

/**
 * @brief Отображает одну страницу 4 КиБ @p va -> @p pa с правами @p flags.
 * @param root Корневая таблица адресного пространства.
 * @param va Виртуальный адрес (выравнивание обеспечивает вызывающий).
 * @param pa Физический адрес страницы.
 * @param flags Права/флаги PTE (@c PTE_R, @c PTE_W, @c PTE_X, @c PTE_U, ...);
 *              @c PTE_V и @c PTE_A добавляются автоматически.
 * @return true при успехе; false при конфликтующем листе или нехватке таблиц.
 */
uint64_t* mmu_create_pmp_demo_aspace(void) {
    uint64_t* root = mmu_create_aspace();
    if (root == NULL) return NULL;

    root[2] = pte_megapage(0x80000000UL, PTE_V | PTE_R | PTE_W | PTE_X | PTE_U | PTE_A | PTE_D);
    if (!mmu_map_page(root, 0x10000000UL, 0x10000000UL, PTE_R | PTE_W | PTE_U | PTE_D)) {
        mmu_destroy_aspace(root);
        return NULL;
    }
    return root;
}

bool mmu_map_page(uint64_t* root, uintptr_t va, uintptr_t pa, uint64_t flags) {
    /* Уровень 1: каталог L2. */
    uint64_t e = root[(va >> 30) & 0x1FF];
    uint64_t* l2;

    if (e & PTE_V) {
        if (e & (PTE_R | PTE_W | PTE_X)) return false; /* leaf в каталоге — конфликт */
        l2 = (uint64_t*)PTE2PA(e);
    } else {
        l2 = pt_alloc();
        if (l2 == NULL) return false;
        root[(va >> 30) & 0x1FF] = PA2PTE(l2) | PTE_V;
    }

    /* Уровень 2: каталог L3. */
    e = l2[(va >> 21) & 0x1FF];
    uint64_t* l3;

    if (e & PTE_V) {
        if (e & (PTE_R | PTE_W | PTE_X)) return false;
        l3 = (uint64_t*)PTE2PA(e);
    } else {
        l3 = pt_alloc();
        if (l3 == NULL) return false;
        l2[(va >> 21) & 0x1FF] = PA2PTE(l3) | PTE_V;
    }

    /* Уровень 3: лист 4 КиБ. A ставим сразу — SADT железо не выставит. */
    uint64_t pte = MAKE_PTE(pa, flags | PTE_V | PTE_A);
    l3[(va >> 12) & 0x1FF] = pte;

    kprintf("[MMU] map VA 0x%lx -> PA 0x%lx, PTE 0x%lx\n", (unsigned long)va, (unsigned long)pa, (unsigned long)pte);

    return true;
}

/**
 * @brief Строит значение @c satp (Sv39) для заданной корневой таблицы.
 * @param root Корневая таблица адресного пространства.
 * @return Значение satp: режим Sv39 | PPN корня.
 */
uint64_t mmu_satp_of(uint64_t* root) {
    /* SATP_PPN_SHIFT обязан быть 12 (сдвиг PA->PPN для satp),
     * не путать с << 10 внутри PTE. Защита от повторения бага pt_free. */
    _Static_assert(SATP_PPN_SHIFT == 12, "Sv39: PPN в satp начинается с бита 0, сдвиг PA = 12");
    return SATP_MODE_SV39 | (((uint64_t)(uintptr_t)root) >> SATP_PPN_SHIFT);
}

/**
 * @brief Переключает текущее адресное пространство (@c satp) с отладочным логом.
 * @param new_satp Новое значение @c satp.
 * @param caller Имя вызывающей подсистемы (для лога).
 */
void mmu_switch_dbg(uint64_t new_satp, const char* caller) {
    uint64_t prev = read_csr(satp);
    write_csr(satp, new_satp);
    sfence_vma_all();
    kprintf("[SCHED] mmu_switch (%s): satp 0x%lx -> 0x%lx\n", caller, (unsigned long)prev, (unsigned long)new_satp);
}

/**
 * @brief Возвращает @c satp глобального адресного пространства ядра.
 * @return Значение satp для корня @c l1_root (identity с битом U).
 */
uint64_t mmu_kernel_satp(void) {
    /* Глобальный корень: identity с битом U — им пользуются демо
     * usermode/pmptest (их код и стек живут по PA), им же возвращаемся в Shell. */
    return mmu_satp_of(l1_root);
}

/**
 * @brief Рекурсивно возвращает таблицу и всех её потомков в пул.
 * @param table Таблица для освобождения.
 * @param level 0 — корень (L2-каталог), 1 — промежуточный, 2 — лист с PTE.
 */
static void pt_free_tree(uint64_t* table, int level) {
    if (level < 2) { /* каталоги могут иметь детей; листовая таблица — нет */
        for (int i = 0; i < 512; i++) {
            uint64_t pte = table[i];
            if ((pte & PTE_V) && (pte & (PTE_R | PTE_W | PTE_X)) == 0) {
                pt_free_tree((uint64_t*)PTE2PA(pte), level + 1);
            }
        }
    }
    pt_free(table);
}

/**
 * @brief Уничтожает адресное пространство, возвращая все его таблицы в пул.
 * @param root Корневая таблица (NULL игнорируется).
 */
void mmu_destroy_aspace(uint64_t* root) {
    if (root == NULL) return;
    pt_free_tree(root, 0);
}
