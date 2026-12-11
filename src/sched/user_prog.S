#include "syscall.h"

# Программа U-процесса: исполняется по VA 0x1000 (identity-линковка).
# Правила, без которых она сломается в чужом адресном пространстве:
#  - никаких la/auipc (адресные константы от VA не совпадут с PA);
#  - переходы только короткие jal/jalr (смещения до ±1 МиБ — наш цикл влезает);
#  - ecall не зависит от PC — адресное барьера не боятся.
# id процесса кладёт ядро на вершину ustack перед первым mret.

    .section .user_prog, "ax"
    .global user_prog_start
    .global user_prog_end
/**
 * @brief Тело U-процесса: читает свой id с вершины стека, крутит счётчик
 *        и периодически печатает его через ecall SYS_PRINT_NUM.
 */
user_prog_start:
    ld   a1, 0(sp)          # a1 = id с вершины стека
    mv   s1, a1             # id живёт в s1 — a1 переиспользуется
    mv   s0, zero
    li   t3, 2000000

loop:
    addi t2, t2, 1
    blt  t2, t3, loop
    li   t2, 0
    addi s0, s0, 1
    mv   a0, s1             # a0 = id — всегда из s1
    mv   a1, s0
    li   a7, SYS_PRINT_NUM
    ecall
    j    loop

    .align 4
user_prog_end:
