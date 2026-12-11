#include "sched.h"
#include "console.h" /* kprintf */
#include "csr.h"
#include "heap.h" /* kmalloc, kfree */
#include "kernel_layout.h"
#include "mmu.h"
#include "pmp.h"
#include "string.h"  /* memset */
#include "syscall.h" /* SYS_PRINT, SYS_GET_TICKS, SYS_EXIT */
#include "timer.h"   /* см. пункт 3 */
#include "trap.h"
#include "types.h"
#include "uart.h" /* print */

// Состояния потока и дескриптор задачи (Task Control Block)
#define MAX_TASKS 4

/* Образ U-программы: PA начала/конца секции .user_prog (identity-компиляция) */
extern const uint8_t user_prog_start[];
extern const uint8_t user_prog_end[];

/* ULL -- суффик unsigned long long -- гарантированное 64 битное число */

// Константы битов прерываний и привилегий RISC-V
#define MSTATUS_MIE (1ULL << 3)       // Глобальное разрешение прерываний в Machine-mode
#define MSTATUS_MPIE (1ULL << 7)      // Предыдущее состояние MIE до входа в ловушку
#define MSTATUS_MPP_MASK (3ULL << 11) // Маска режима привилегий (00=U, 01=S, 11=M)
#define MIE_MTIE (1ULL << 7) // Разрешение прерываний от машинного таймера

// Код прерывания машинного таймера (старший бит 63 = 1, код = 7)
#define MCAUSE_TIMER_INTERRUPT ((1ULL << 63) | 7ULL)

// Коды исключений (mcause при старшем бите = 0)
#define CAUSE_INSTRUCTION_ACCESS_FAULT 1ULL
#define CAUSE_ILLEGAL_INSTRUCTION 2ULL
#define CAUSE_LOAD_ACCESS_FAULT 5ULL
#define CAUSE_STORE_ACCESS_FAULT 7ULL
#define CAUSE_ECALL_FROM_UMODE 8ULL
#define CAUSE_ECALL_FROM_MMODE 11ULL

#define CAUSE_INSTRUCTION_PAGE_FAULT 12ULL /* Fetch: VA нет в таблицах */
#define CAUSE_LOAD_PAGE_FAULT 13ULL        /* Load: VA нет в таблицах */
#define CAUSE_STORE_PAGE_FAULT 15ULL       /* Store/AMO: VA нет в таблицах */

/* Регион этапа 2: L1[256], каноническая (знакорасширенная) форма VA */
#define USTACK_VA 0xFFFFFFC000000000ULL

typedef enum {
    TASK_UNUSED = 0,
    TASK_READY = 1,
    TASK_RUNNING = 2,
    TASK_EXITED = 3, // Штатно завершилась своими силами
    TASK_DEAD = 4    // Убита принудительно (помогли)
} task_state_t;

// Структура сохранённого контекста (должна строго соответствовать смещениям в trap_vector)
typedef struct {
    uint64_t ra;
    uint64_t gp;
    uint64_t tp;
    uint64_t t0;
    uint64_t t1;
    uint64_t t2;
    uint64_t s0;
    uint64_t s1;
    uint64_t a0;
    uint64_t a1;
    uint64_t a2;
    uint64_t a3;
    uint64_t a4;
    uint64_t a5;
    uint64_t a6;
    uint64_t a7;
    uint64_t s2;
    uint64_t s3;
    uint64_t s4;
    uint64_t s5;
    uint64_t s6;
    uint64_t s7;
    uint64_t s8;
    uint64_t s9;
    uint64_t s10;
    uint64_t s11;
    uint64_t t3;
    uint64_t t4;
    uint64_t t5;
    uint64_t t6;
    uint64_t sp;
    uint64_t mepc; /* было: padding */
} trap_frame_t;

typedef struct {
    int id;
    task_state_t state;
    uint64_t* root; /* PA корневой таблицы — владелец освобождения пула */
    uint64_t satp; // Контекст памяти задачи (Sv39), подменяется при переключении
    uint64_t mepc;   // Сохранённый счётчик команд потока
    uint8_t* kstack; // Выделенный в куче стек ядра (на вершине лежит trap_frame_t)
    uint8_t* ustack; // Выделенный в куче стек пользователя
    trap_frame_t* frame; // Указатель на контекст 32 регистров в kstack
    uint8_t* ustack_raw; // не выровненный указатель kmalloc (для kfree)
    uint8_t* ucode_raw;  // сырой блок копии кода (для kfree)
} task_t;

static task_t tasks[MAX_TASKS];

static int current_task_idx = -1;
static int scheduler_active = 0;
static int timer_ticks_count = 0;
static uintptr_t shell_return_sp = 0;

static void tasks_cleanup(void);
static trap_frame_t* sched_return_to_shell(trap_frame_t* frame);

static void user_task(void);

static void rogue_uart_task(void);

static uint8_t* kmalloc_page(size_t size, uint8_t** raw_out);

trap_frame_t* schedule_next(trap_frame_t* current_frame);

/**
 * @brief Задаёт указатель стека ядра, на который вернётся управление в Shell.
 * @param sp Адрес вершины фрейма @c enter_user_mode.
 */
void sched_set_shell_return_sp(uint64_t sp) {
    shell_return_sp = sp;
}

/**
 * @brief Помечает текущую задачу мёртвой и передаёт управление следующей.
 * @param frame Фрейм прерванной задачи.
 * @return Фрейм следующего исполнителя (или возврат в Shell, если задач нет).
 * @note Если READY-задач больше нет, schedule_next сам сворачивает демо
 *       через sched_return_to_shell.
 */
trap_frame_t* kill_current_task(trap_frame_t* frame) {
    if (current_task_idx >= 0) {
        tasks[current_task_idx].state = TASK_DEAD; /* до возврата! */
    }
    /* Не «в shell», а «к следующему исполнителю»: если есть другие
     * READY-задачи — они получат квант; если нет — schedule_next сам
     * сворачивает демо через sched_return_to_shell. */
    return schedule_next(frame);
}

/**
 * @brief Выбирает следующую готовую задачу по кругу (Round-Robin).
 */
trap_frame_t* schedule_next(trap_frame_t* current_frame) {
    /* Сохраняем контекст прерванной задачи (если она ещё жива) */
    if (current_task_idx >= 0 && tasks[current_task_idx].state == TASK_RUNNING) {
        // tasks[current_task_idx].mepc = read_csr(mepc);
        tasks[current_task_idx].frame = current_frame;
        tasks[current_task_idx].state = TASK_READY;
    }

    for (int offset = 1; offset <= MAX_TASKS; offset++) {
        int next_idx = (current_task_idx + offset) % MAX_TASKS;
        if (tasks[next_idx].state != TASK_READY) continue; /* мёртвых и свободных не трогаем — ни PMP, ни mepc */

        current_task_idx = next_idx;
        tasks[next_idx].state = TASK_RUNNING;

        // write_csr(mepc, tasks[next_idx].mepc);
        csr_set_return_mode(0);           /* mret ведёт в U-задачу — назначено явно */
        mmu_switch(tasks[next_idx].satp); /* satp + sfence.vma: контекст памяти
                                             новой задачи активен до mret */
        return tasks[next_idx].frame;
    }

    /* Готовых задач нет — корректно сворачиваем демонстрацию */
    return sched_return_to_shell(current_frame);
}

/**
 * @brief Единый обработчик машинных ловушек (прерываний и исключений).
 * @param frame Фрейм сохранённых регистров прерванной задачи.
 * @return Фрейм контекста, в который следует вернуться через @c mret.
 *
 * Разбирает @c mcause и обслуживает: таймерное прерывание (вытесняющий
 * Round-Robin), системные вызовы из U-mode (ecall), нарушения PMP и
 * page fault-ы Sv39. Необработанное исключение приводит к остановке ядра.
 */
trap_frame_t* trap_handler(trap_frame_t* frame) {
    uint64_t mcause = read_csr(mcause);
    uint64_t mepc = read_csr(mepc);
    uint64_t mtval = read_csr(mtval);

    // 1. Обработка прерывания машинного таймера CLINT (Вытесняющий Round-Robin)
    if (mcause == MCAUSE_TIMER_INTERRUPT) {
        timer_set_next(SCHED_QUANTUM_TICKS);

        if (!scheduler_active) return frame;

        /* Железо сохраняет в MPP режим, из которого пришло прерывание:
         * MPP=0 — тик застал U-задачу, её контекст можно переключать.
         * MPP=M — тик застал M-mode код (enter_user_mode, обработчик).
         * Сохранять такой контекст в таблицу задач нельзя: он не принадлежит
         * ни одной задаче. Перевооружились — и вернулись куда пришли. */
        uint64_t mpp = (read_csr(mstatus) >> 11) & 3;
        if (mpp != 0) {
            return frame;
        }

        timer_ticks_count++;
        kprintf("[TIMER IRQ #%d] Переключение контекста (Round-Robin)...\n", timer_ticks_count);

        // После 6 квантов (600 мс) завершаем демонстрацию и возвращаемся в Shell
        if (timer_ticks_count >= 6) {
            return sched_return_to_shell(frame);
        }

        trap_frame_t* next = schedule_next(frame);

        /* Планировщик назначает режим возврата явно: тик мог прийти,
         * пока CPU был в M-mode (в трапе или в kprintf) — тогда без
         * этого mret продолжит задачу в M-режиме, и её первый ecall
         * даст mcause=11 вместо 8. */
        csr_set_return_mode(0); /* MPP=U: mret ведёт в U-задачу */

        return next;
    }

    if ((mcause >> 63) != 0) {
        kprintf("[TRAP] Аппаратное прерывание: mcause=0x%lx, mepc=0x%lx\n", mcause, mepc);
        return frame;
    }

    if (mcause == CAUSE_ECALL_FROM_UMODE) {
        uint64_t sys_num = frame->a7;

        switch (sys_num) {
        case SYS_PRINT: {
            const char* str = (const char*)frame->a0;
            if (str != NULL) {
                print(str);
            }
            frame->a0 = 0;
            break;
        }
        case SYS_GET_TICKS: {
            frame->a0 = get_ticks();
            break;
        }

        case SYS_PRINT_NUM: {
            kprintf("[U-MODE] task=%lu итерация %lu\n", (unsigned long)frame->a0, (unsigned long)frame->a1);
            // kprintf("[PROC %lu] итерация %lu\n", (unsigned long)frame->a0, (unsigned long)frame->a1);
            frame->a0 = 0;
            break;
        }

        case SYS_EXIT: {
            uint64_t exit_code = frame->a0;
            kprintf("[KERNEL] Процесс U-mode завершился через SYS_EXIT (код: %lu)\n", exit_code);
            return kill_current_task(frame);
        }

        default:
            kprintf("[SECURITY] Неизвестный syscall %lu из U-mode (mepc=0x%lx)\n", sys_num, mepc);
            frame->a0 = (uint64_t)-1;
            break;
        }

        /* было: write_csr(mepc, mepc + 4); */
        frame->mepc += 4;

        return frame;
    }

    // 2. Физический барьер: PMP Access Faults
    if (mcause == CAUSE_INSTRUCTION_ACCESS_FAULT || mcause == CAUSE_LOAD_ACCESS_FAULT ||
        mcause == CAUSE_STORE_ACCESS_FAULT) {
        const char* fault_type = "Instruction Access Fault (NX / Exec запрещён)";
        if (mcause == CAUSE_LOAD_ACCESS_FAULT) {
            fault_type = "Load Access Fault (Чтение запрещённой области)";
        } else if (mcause == CAUSE_STORE_ACCESS_FAULT) {
            fault_type = "Store/AMO Access Fault (Запись в защищённую область / MMIO)";
        }

        kprintf("\n[SECURITY] PMP Violation! %s\n", fault_type);
        kprintf("[SECURITY] mcause=%lu | mepc=0x%lx | mtval=0x%lx — процесс принудительно завершён!\n", mcause, mepc,
                mtval);

        uint64_t mstatus = read_csr(mstatus);
        kprintf("[SECURITY] mstatus=%lx (MPRV=%lu, MPP=%lu) satp=%lx mscratch=%lx\n", mstatus,
                (mstatus >> 17) & 1, /* MPRV */
                (mstatus >> 11) & 3, /* MPP: 00=U, 01=S, 11=M */
                read_csr(satp), read_csr(mscratch));

        kill_current_task(frame);
        return frame;
    }

    // 3. Первый рубеж: Sv39 Page Faults (VA не отображён или прав не хватает).
    //    В Sv39 проверка трансляции стоит ПЕРЕД PMP: если VA нет в таблицах,
    //    нарушителя ловит MMU, и до физического барьера дело не доходит.
    if (mcause == CAUSE_INSTRUCTION_PAGE_FAULT || mcause == CAUSE_LOAD_PAGE_FAULT || mcause == CAUSE_STORE_PAGE_FAULT) {
        const char* fault_type = "Instruction Page Fault";
        if (mcause == CAUSE_LOAD_PAGE_FAULT) {
            fault_type = "Load Page Fault";
        } else if (mcause == CAUSE_STORE_PAGE_FAULT) {
            fault_type = "Store/AMO Page Fault";
        }

        kprintf("\n[SECURITY] MMU Violation! %s (VA не отображён в Sv39 или прав не хватает)\n", fault_type);
        kprintf("[SECURITY] mcause=%lu | mepc=0x%lx | mtval=0x%lx — процесс принудительно завершён!\n", mcause, mepc,
                mtval);

        /* Тот же путь завершения, что у PMP-нарушения: U-процесс убит,
         * управление возвращено в M-mode Shell */
        kill_current_task(frame);
        return frame;
    }

    kprintf("\n[PANIC] Необработанное исключение: mcause=%lu, mepc=0x%lx, mtval=0x%lx\n", mcause, mepc, mtval);
    for (;;) {
        asm volatile("wfi");
    }
}

/**
 * @brief Обёртка пользовательского пространства над инструкцией ecall.
 * Выполняется в U-mode: прямая запись в UART0 здесь вызвала бы Load/Store Fault
 * при включённом PMP, поэтому обращение к ядру идёт строго через ABI ecall.
 */
uint64_t sys_call(uint64_t sys_num, uint64_t arg0, uint64_t arg1) {
    register uint64_t a0 asm("a0") = arg0;
    register uint64_t a1 asm("a1") = arg1;
    register uint64_t a7 asm("a7") = sys_num;

    asm volatile("ecall" : "+r"(a0) : "r"(a1), "r"(a7) : "memory");
    return a0;
}

/**
 * @brief Освобождает ресурсы всех занятых задач (таблицы, стеки, код).
 * @note Порядок важен: сначала адресное пространство из пула таблиц,
 *       затем блоки из кучи — каждый ровно один раз.
 */
static void tasks_cleanup(void) {
    for (int i = 0; i < MAX_TASKS; i++) {
        if (tasks[i].state == TASK_UNUSED) continue;

        /* Порядок важен: сначала адресное пространство (пул таблиц),
         * потом страницы из heap — и каждое освобождение ровно один раз. */
        if (tasks[i].root) mmu_destroy_aspace(tasks[i].root);

        kfree(tasks[i].kstack);
        kfree(tasks[i].ucode_raw);
        kfree(tasks[i].ustack_raw);

        tasks[i].root = NULL;
        tasks[i].kstack = NULL;
        tasks[i].ustack = NULL;
        tasks[i].ucode_raw = NULL;
        tasks[i].ustack_raw = NULL;
        tasks[i].frame = NULL;
        tasks[i].mepc = 0;
        tasks[i].state = TASK_UNUSED;
    }
}

/**
 * @brief Запускает демонстрацию вытесняющего планировщика Round-Robin.
 *
 * Сбрасывает таблицу задач, создаёт две U-задачи, включает таймер и
 * опускает CPU в U-mode. По завершении демонстрации освобождает память задач.
 */
void run_scheduler_demo(void) {
    for (int i = 0; i < MAX_TASKS; i++) {
        tasks[i].state = TASK_UNUSED;
        tasks[i].kstack = NULL;
        tasks[i].ustack = NULL;
        tasks[i].frame = NULL;
    }
    current_task_idx = -1;
    timer_ticks_count = 0;
    pmp_set_default_user_profile();

    if (!task_create(0) || !task_create(1)) {
        kprintf("[ERROR] Не удалось выделить память под задачи планировщика\n");
        tasks_cleanup();
        return;
    }

    current_task_idx = 0;
    tasks[0].state = TASK_RUNNING;
    scheduler_active = 1;

    /* Запоминаем вершину стека ядра для возврата в Shell после завершения демо */
    uint64_t cur_sp;
    asm volatile("mv %0, sp" : "=r"(cur_sp));
    shell_return_sp = cur_sp - 112; /* фрейм enter_user_mode */

    kprintf("[SCHED] Запуск вытесняющего планировщика Round-Robin (2 потока U-mode, квант %u мс)...\n",
            SCHED_QUANTUM_MS);
    timer_enable(true);

    enter_user_mode(tasks[0].mepc, tasks[0].frame->sp, tasks[0].satp);

    kprintf("[SCHED] Демонстрация планировщика завершена. Освобождаем память задач...\n");
    tasks_cleanup();
}

/**
 * @brief Создаёт U-задачу в указанном слоте таблицы задач.
 * @param slot Индекс слота (0..MAX_TASKS-1).
 * @return true при успехе; false при нехватке памяти или таблиц.
 *
 * Выделяет стек ядра и приватные страницы кода/стека пользователя, создаёт
 * адресное пространство, копирует образ программы и готовит начальный
 * @c trap_frame_t на вершине стека ядра.
 */
bool task_create(int slot) {
    const size_t STACK_SIZE = 4096;
    // const uintptr_t USTACK_VA = 0x4000000000UL; /* регион этапа 2: L1[256] */

    uint8_t* kstack = kmalloc(STACK_SIZE); /* стек ядра: PA, M-mode — мапа не нужна */
    if (kstack == NULL) return false;

    /* Копия программы и ustack: выровненные страницы из кучи (PA) */
    uint8_t* code_raw = NULL;
    uint8_t* ustack_raw = NULL;
    size_t prog_len = (size_t)((uintptr_t)user_prog_end - (uintptr_t)user_prog_start);
    uint8_t* code = kmalloc_page(prog_len, &code_raw);
    if (prog_len > STACK_SIZE) {
        kfree(kstack);
        kfree(code_raw);
        kfree(ustack_raw);
        return false;
    }
    uint8_t* ustack = kmalloc_page(STACK_SIZE, &ustack_raw);
    if (code == NULL || ustack == NULL) {

        kmemset(code, 0, STACK_SIZE);
        kmemset(ustack, 0, STACK_SIZE);

        const uint8_t* src = user_prog_start;
        for (size_t i = 0; i < prog_len; i++)
            code[i] = src[i];

        /* Копирование шло через D-side; исполнение пойдёт через I-side */
        __asm__ volatile("fence.i" ::: "memory");

        kfree(kstack);
        kfree(code_raw);
        kfree(ustack_raw);
        return false;
    }

    /* Адресное пространство процесса из пула таблиц */
    uint64_t* root = mmu_create_aspace();
    if (root == NULL) {
        kfree(kstack);
        kfree(code_raw);
        kfree(ustack_raw);
        return false;
    }

    /* Копируем программу в приватную страницу: каждый процесс получит
     * свою физику — это и есть демонстрация «общий VA, разные PA». */
    const uint8_t* src = user_prog_start;
    for (size_t i = 0; i < prog_len; i++)
        code[i] = src[i];

    bool ok = mmu_map_page(root, 0x1000UL, (uintptr_t)code, PTE_R | PTE_X | PTE_U | PTE_D);
    ok = ok && mmu_map_page(root, USTACK_VA, (uintptr_t)ustack, PTE_R | PTE_W | PTE_U | PTE_D);
    if (!ok) {
        kfree(kstack);
        kfree(code_raw);
        kfree(ustack_raw);
        mmu_destroy_aspace(root); /* откатываем и пул таблиц */
        return false;
    }

    /* Начальный trap_frame_t на вершине kstack */
    trap_frame_t* frame = (trap_frame_t*)(kstack + STACK_SIZE - sizeof(trap_frame_t));
    kmemset(frame, 0, sizeof(trap_frame_t));
    frame->mepc = 0x1000UL; /* VA точки входа в АДРЕСНОМ ПРОСТРАНСТВЕ процесса */
    frame->sp = (uint64_t)(USTACK_VA + STACK_SIZE - 8);

    tasks[slot].id = slot + 1;
    tasks[slot].state = TASK_READY;
    tasks[slot].mepc = 0x1000UL; /* общий VA — все процессы стартуют здесь */
    tasks[slot].satp = mmu_satp_of(root);
    tasks[slot].root = root;
    tasks[slot].kstack = kstack;
    tasks[slot].ustack = ustack; /* VA-публикация больше не нужна, но поле живёт */
    tasks[slot].ustack_raw = ustack_raw;
    tasks[slot].ucode_raw = code_raw;
    tasks[slot].frame = frame;

    /* id процесса — на вершину ustack: единственный способ передать данные
     * процессу, ведь память у процессов раздельная (a0 затирается ABI ecall) */
    *(uint64_t*)(ustack + STACK_SIZE - 8) = (uint64_t)tasks[slot].id;
    // frame->sp = USTACK_VA + STACK_SIZE - 8;

    kprintf("[TASK] code PA = 0x%lx\n", (uintptr_t)code);
    kprintf("[TASK] ustack PA = 0x%lx\n", (uintptr_t)ustack);
    kprintf("[TASK] task %lu root PA = 0x%lx, satp = 0x%lx\n", (unsigned long)tasks[slot].id, (uintptr_t)root,
            tasks[slot].satp);
    return true;
}

/**
 * @brief Сбрасывает понятие «текущей задачи» у планировщика.
 *
 * Нужно демонстрациям, которые входят в U-mode вне задач планировщика:
 * тогда следующий @c kill_current_task не пометит как завершённый ни один слот.
 */
void sched_clear_current_task(void) {
    current_task_idx = -1;
}

/**
 * @brief Корректно сворачивает демонстрацию и готовит возврат в Shell.
 * @param frame Фрейм, который будет перезаписан контекстом возврата.
 * @return Фрейм с @c mepc/@c sp, ведущими в @c exit_user_mode_return.
 */
static trap_frame_t* sched_return_to_shell(trap_frame_t* frame) {
    timer_enable(false);
    scheduler_active = 0;
    current_task_idx = -1;

    /* Контекст возврата собираем во ФРЕЙМЕ, а не в CSR:
     * trap_vector после обработчика перезапишет mepc слотом 248.
     * Печатаем до kmemset — иначе затрём фрейм вместе с логом. */
    kmemset(frame, 0, sizeof(trap_frame_t));
    frame->mepc = (uint64_t)(uintptr_t)exit_user_mode_return;
    frame->sp = shell_return_sp; /* вершина 112-байтового фрейма enter_user_mode */

    mmu_switch(mmu_kernel_satp());
    csr_set_return_mode(1); /* у вас так MPP=M — см. примечание ниже */
    return frame;
}

/**
 * @brief Тестовая задача, исполняемая процессором строго в User Mode (U-mode).
 */
static void user_task(void) {
    const char* msg = "[U-MODE] Привет из непривилегированного пространства! Запрашиваю тики...\n";
    sys_call(SYS_PRINT, (uint64_t)msg, 0);

    uint64_t ticks = sys_call(SYS_GET_TICKS, 0, 0);
    if (ticks > 0) {
        sys_call(SYS_PRINT, (uint64_t) "[U-MODE] Системный вызов SYS_GET_TICKS вернул ненулевое время!\n", 0);
    }

    sys_call(SYS_PRINT, (uint64_t) "[U-MODE] Вызываю SYS_EXIT(0) для возврата в ядро...\n", 0);
    sys_call(SYS_EXIT, 0, 0);

    for (;;) {
    }
}

/**
 * @brief Запускает одиночную U-задачу (@c user_task) с выводом через ecall.
 *
 * Выделяет пользовательский стек, настраивает PMP, опускает CPU в U-mode
 * и после возврата восстанавливает дефолтный профиль защиты.
 */
void run_user_mode_demo(void) {
    const size_t user_stack_size = 4096;
    uint8_t* user_stack = (uint8_t*)kmalloc(user_stack_size);
    if (user_stack == NULL) {
        kprintf("[ERROR] Не удалось выделить память под стек U-mode\n");
        return;
    }

    /* Куда вернуться при любой ловушке из U-mode — как в pmptest. */
    uint64_t cur_sp;
    asm volatile("mv %0, sp" : "=r"(cur_sp));
    sched_set_shell_return_sp(cur_sp - 112);
    sched_clear_current_task();

    uintptr_t user_sp = (uintptr_t)(user_stack + user_stack_size);
    kprintf(
        "[KERNEL] Опускаем процессор в U-mode (identity l1_root, без изоляции задач; entry=0x%lx, user_sp=0x%lx)...\n",
        (unsigned long)(uintptr_t)user_task, (unsigned long)user_sp);
    pmp_configure_user((uintptr_t)user_stack, user_sp);

    enter_user_mode((uintptr_t)user_task, user_sp, mmu_kernel_satp());

    pmp_set_default_user_profile(); /* демо оставляет систему как нашла */
    kprintf("[KERNEL] Управление успешно возвращено в M-mode Shell!\n");
    kfree(user_stack);
}

/**
 * @brief Злонамеренная задача U-mode: пытается напрямую писать в UART0 в обход syscall.
 */
static void rogue_uart_task(void) {
    sys_call(SYS_PRINT, (uint64_t) "[U-MODE | ROGUE] Пытаюсь напрямую записать символ в UART0 (0x10000000)...\n", 0);
    *(volatile uint8_t*)UART0_BASE = 'X'; /* осознанный обход API: должен дать Store Access Fault, mcause=7 */
    sys_call(SYS_PRINT, (uint64_t) "[U-MODE | ROGUE] ОШИБКА: запись в UART0 прошла без блокировки!\n", 0);
    sys_call(SYS_EXIT, 0, 0);
}
/**
 * @brief Демонстрирует аппаратную защиту PMP.
 *
 * Злонамеренная U-задача пытается писать в UART0 напрямую в обход syscall
 * и должна получить Store Access Fault (mcause=7), после чего ядро
 * принудительно завершает её и возвращает управление в Shell.
 */
void run_pmp_violation_demo(void) {
    const size_t user_stack_size = 4096;
    uint8_t* user_stack = (uint8_t*)kmalloc(user_stack_size);
    if (user_stack == NULL) {
        kprintf("[ERROR] Не удалось выделить память под стек U-mode\n");
        return;
    }
    kprintf("[PMP] text: 0x%x..0x%x | heap: 0x%x..0x%x | ustack: 0x%x\n", (uintptr_t)kernel_text_start,
            (uintptr_t)kernel_text_end, (uintptr_t)kernel_heap_start, (uintptr_t)kernel_heap_end,
            (uintptr_t)user_stack);

    /* Запоминаем, куда вернуться при любой ловушке из U-mode (SYS_EXIT,
     * PMP-фолт и т.д.): kill_current_task и exit_user_mode_return обе
     * используют shell_return_sp. Фрейм enter_user_mode — 112 байт. */
    uint64_t cur_sp;
    asm volatile("mv %0, sp" : "=r"(cur_sp));
    sched_set_shell_return_sp(cur_sp - 112);
    // shell_return_sp = cur_sp - 112;

    /* Планировщик тут не при делах: демо вне задач, поэтому снимаем
     * контекст "текущей задачи", чтобы kill_current_task ничего не убил. */
    sched_clear_current_task(); // current_task_idx = -1;

    // uintptr_t user_sp = (uintptr_t)(user_stack + user_stack_size);
    uint64_t* pmp_root = mmu_create_pmp_demo_aspace();
    if (pmp_root == NULL) {
        kfree(user_stack);
        return;
    }

    uintptr_t user_sp = (uintptr_t)(user_stack + user_stack_size);
    pmp_configure_user((uintptr_t)user_stack, user_sp); /* строгий профиль */

    kprintf("[KERNEL] Запускаем задачу-нарушитель U-mode со строгим PMP...\n");
    enter_user_mode((uintptr_t)rogue_uart_task, user_sp, mmu_satp_of(pmp_root));

    /* Сюда попадаем двумя путями: rogue штатно вернулся через SYS_EXIT
     * либо был убит по PMP-фолту — оба идут через shell_return_sp. */
    kprintf("[KERNEL] Ядро устояло, управление возвращено в M-mode Shell!\n");

    /* Восстанавливаем дефолтный профиль защиты: строгий PMP этого демо
     * не должен влиять на последующие запуски (например, sched). */
    pmp_set_default_user_profile();
    mmu_destroy_aspace(pmp_root);
    kfree(user_stack);
}

/**
 * @brief Выделяет @p size байт и возвращает указатель, выровненный на 4 КиБ.
 * @param size Требуемый размер полезной нагрузки.
 * @param raw_out Сюда сохраняется исходный указатель kmalloc (для kfree).
 * @return Выровненный на страницу указатель либо NULL при нехватке памяти.
 */
uint8_t* kmalloc_page(size_t size, uint8_t** raw_out) {
    uint8_t* raw = kmalloc(size + 4096);
    if (raw == NULL) return NULL;
    *raw_out = raw;
    return (uint8_t*)(((uintptr_t)raw + 4095) & ~4095UL);
}