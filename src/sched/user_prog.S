# Программа U-процесса: исполняется по VA 0x1000 (identity-линковка).
# Правила, без которых она сломается в чужом адресном пространстве:
#  - никаких la/auipc (адресные константы от VA не совпадут с PA);
#  - переходы только короткие jal/jalr (смещения до ±1 МиБ — наш цикл влезает);
#  - ecall не зависит от PC — адресное барьера не боятся.
# id процесса кладёт ядро на вершину ustack перед первым mret.

    .section .user_prog, "ax"
    .global user_prog_start
    .global user_prog_end

user_prog_start:
    ld   a1, 0(sp)          # a1 = id (положен ядром по VA вершины стека)
    li   t2, 0              # счётчик паузы
    li   t3, 2000000        # период между печатями (как у старых worker-задач)

loop:
    addi t2, t2, 1
    blt  t2, t3, loop
    li   t2, 0
    mv   a0, a1             # SYS_PRINT_NUM(id)
    li   a7, 3
    ecall
    j    loop

    .align 4
user_prog_end:
