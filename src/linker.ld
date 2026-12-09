OUTPUT_ARCH( "riscv" )
ENTRY( _start )

MEMORY
{
  ram (rwx) : ORIGIN = 0x80000000, LENGTH = 128M
}

/* Явные программные заголовки: линкер больше не склеивает всё в один RWX-сегмент */
PHDRS
{
  text PT_LOAD FLAGS(5);  /* R-X: код и константы */
  data PT_LOAD FLAGS(6);  /* RW-: данные, bss, куча */
}

SECTIONS
{
  . = ORIGIN(ram);
  kernel_text_start = .;

  .text : {
    *(.text.init)
    *(.text .text.*)
  } > ram :text

  .user_prog : { KEEP(*(.user_prog)) }

  /* .rodata тоже можно держать в text-сегменте: он R-X, а константам
     исполнение не мешает. Хотите строже — вынесите в отдельный PT_LOAD FLAGS(4) (только R). */
  .rodata : {
    *(.rodata .rodata.*)
    . = ALIGN(4);
    kernel_text_end = .;
  } > ram :text

  .data : {
    *(.data .data.*)
  } > ram :data

  .bss (NOLOAD) : {
    . = ALIGN(8);
    kernel_bss_start = .;
    *(.bss .bss.*)
    *(COMMON)
    . = ALIGN(8);
    kernel_bss_end = .;
  } > ram :data

  /* Таблицы страниц Sv39: отдельная секция, чтобы выдавать пользователю
   ровно её и ничего больше (PMP R — чтение при обходе MMU) */
  .pgtables (NOLOAD) : ALIGN(4096) {
      kernel_pgtables_start = .;
      KEEP(*(.pgtables))
      . = ALIGN(4096);
      kernel_pgtables_end = .;
  } > ram :data

  /* Стек — отдельная NOLOAD-секция, а не зазор в счётчике адресов */
  .stack (NOLOAD) : ALIGN(16) {
    kernel_stack_bottom = .;
    . += 0x1000;          /* 4 КБ под стек */
    kernel_stack_top = .;
  } > ram :data

  /* Куча: от вершины стека до конца RAM */
  .heap (NOLOAD) : ALIGN(16) {
    kernel_heap_start = .;
    kernel_heap_end = ORIGIN(ram) + LENGTH(ram) - 0x200000; /* оставляем 2 МБ запаса */
    kernel_ram_end = ORIGIN(ram) + LENGTH(ram);
  } > ram :data
}
