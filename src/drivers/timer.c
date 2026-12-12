#include "timer.h"
#include "csr.h"
#include "sched.h"

/**
 * @brief Перевооружает машинный таймер на @p ticks вперёд от текущего времени.
 * @param ticks Число тиков (частоты @c mtime) до следующего прерывания.
 */
void timer_set_next(uint64_t ticks) {
    uint64_t next = read_csr(time) + ticks;
    CLINT_MTIMECMP = next;
}

/**
 * @brief Включает или выключает прерывание машинного таймера (бит MTIE).
 * @param enable true — разрешить прерывания и вооружить первый тик,
 *               false — запретить.
 * @note При включении сразу программируется @c mtimecmp: после сброса он
 *       равен нулю, и отложенный MTIP сработал бы мгновенно, не дав
 *       enter_user_mode дойти до @c mret.
 */
void timer_enable(bool enable) {
    if (enable) {
        /* Вооружаем ПЕРВЫЙ тик: после сброса mtimecmp = 0, и MTIP
         * уже pending — без этого прерывание сработает мгновенно,
         * не дав enter_user_mode дойти до mret (и CPU окажется
         * в U-mode на M-mode инструкции enter_user_mode). */
        timer_set_next(SCHED_QUANTUM_TICKS);
        __asm__ volatile("fence iorw, iorw" ::: "memory");
        set_csr(mie, (1ULL << 7)); /* MTIE — machine timer interrupt enable */
    } else {
        clear_csr(mie, (1ULL << 7));
    }
}

/**
 * @brief Возвращает текущее значение счётчика времени @c time.
 * @return Число тиков @c mtime с момента запуска платформы.
 */
uint64_t get_ticks(void) {
    return read_csr(time);
}
