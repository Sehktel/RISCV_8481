set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR riscv64)

set(TOOLCHAIN_PREFIX riscv64-unknown-elf-)

set(CMAKE_C_COMPILER   ${TOOLCHAIN_PREFIX}gcc)
set(CMAKE_ASM_COMPILER ${TOOLCHAIN_PREFIX}gcc)
set(CMAKE_OBJCOPY      ${TOOLCHAIN_PREFIX}objcopy)
set(CMAKE_OBJDUMP      ${TOOLCHAIN_PREFIX}objdump)

# bare-metal: проверочные бинарники CMake падают без линкера
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

set(ARCH_FLAGS "-march=rv64imac_zicsr_zifencei -mabi=lp64")

set(CMAKE_C_FLAGS_INIT "${ARCH_FLAGS} -ffreestanding -fno-builtin -mcmodel=medany -ffunction-sections -fdata-sections")
set(CMAKE_ASM_FLAGS_INIT "${ARCH_FLAGS} -mcmodel=medany -x assembler-with-cpp")
