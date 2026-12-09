cmake_minimum_required(VERSION 3.16)

# Кросс-компиляция: не пытаемся линковать ABI-тест хостовым компилятором
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

project(riscv_kernel
    VERSION 0.11.0
    DESCRIPTION "RISC-V educational microkernel"
    LANGUAGES C ASM)

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)  # gnu17: нужны GNU statement expressions в csr.h
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)


set(ARCH_FLAGS
    -march=rv64gc
    -mabi=lp64d
    -mcmodel=medany
    -ffreestanding
    -nostdlib)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

set(CMAKE_C_FLAGS_DEBUG   "-Og -g")
set(CMAKE_C_FLAGS_RELEASE "-O2 -g")

add_compile_options(${ARCH_FLAGS} -Wall -Wextra -Werror)   # без -O здесь

add_link_options(${ARCH_FLAGS}
    -T ${CMAKE_SOURCE_DIR}/src/linker.ld
    -Wl,-Map=${CMAKE_BINARY_DIR}/kernel.map)

# Общие заголовки — всем модулям
include_directories(${CMAKE_SOURCE_DIR}/src/include)

add_subdirectory(src/arch)
add_subdirectory(src/drivers)
add_subdirectory(src/lib)
add_subdirectory(src/mm)
add_subdirectory(src/sched)
add_subdirectory(src/shell)

add_executable(kernel.elf src/main.c)

# Порядок важен: зависимые раньше зависимостей (классическое правило ld)
target_link_libraries(kernel.elf PRIVATE
    shell
    sched
    drivers
    klib
    mm
    arch)

# Сырой бинарник для QEMU (-bios none -kernel) и ELF для GDB — оба в bin/
find_program(OBJCOPY riscv64-unknown-elf-objcopy REQUIRED)
add_custom_command(TARGET kernel.elf POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_SOURCE_DIR}/bin
    COMMAND ${OBJCOPY} -O binary $<TARGET_FILE:kernel.elf> ${CMAKE_SOURCE_DIR}/bin/kernel.bin
    COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:kernel.elf> ${CMAKE_SOURCE_DIR}/bin/kernel.elf
    COMMENT "Генерация артефактов: bin/kernel.bin и bin/kernel.elf"
    VERBATIM)
