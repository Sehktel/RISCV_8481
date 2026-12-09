#ifndef PMP_H
#define PMP_H
#include "kernel_layout.h"
#include "types.h"

/* ── Биты поля pmpcfg ────────────────────────────────────────────────── */
#define PMP_CFG_R     (1u << 0)
#define PMP_CFG_W     (1u << 1)
#define PMP_CFG_X     (1u << 2)
#define PMP_CFG_A_TOR (1u << 3)  /* A[4:3] = 01 — граница TOP (адрес-вершина диапазона) */
#define PMP_CFG_L     (1u << 7)  /* НЕ ставим: ограничиваем только U-mode */

void pmp_configure_user(uintptr_t ustack_base, uintptr_t ustack_top);

/* Дефолтный профиль U-задач: один TOR-регион на всё пространство с R+W+X.
 * M-mode не ограничен (нет бита L). Строгие профили (pmptest, per-task в
 * schedule_next) переопределяют его на время своего входа в U-mode. */
void pmp_set_default_user_profile(void);

void pmp_configure_user_strict(void);

#endif