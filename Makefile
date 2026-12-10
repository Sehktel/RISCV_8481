# ==============================================================================
# Makefile — RISC-V OS (DevSecOps)
#
# Архитектура сборки:
#   Весь тулчейн (CMake, clang-format, cppcheck, Doxygen) живёт в контейнере
#   riscv_os_devsecops. На хосте атомарные цели исполняются через контейнер,
#   внутри CI-контейнера (act/Gitea Actions) — нативно, потому что docker
#   внутри контейнера недоступен.
# ==============================================================================

# ---------------------------------------------------------------
# Режим исполнения атомарных целей.
# Переменная CI выставляется act/Gitea Actions автоматически;
# внутри job-контейнера DOCKER_RUN пуст и команды идут напрямую.
# ---------------------------------------------------------------
ifneq ($(CI),)
DOCKER_RUN =
else
DOCKER_BIN := $(shell command -v docker 2>/dev/null)
ifeq ($(strip $(DOCKER_BIN)),)
DOCKER_BIN := /usr/bin/docker
endif

DOCKER_RUN = $(DOCKER_BIN) run --rm \
	--user $$(id -u):$$(id -g) \
	-v $$(pwd):/workspace \
	-w /workspace \
	riscv_os_devsecops:latest
endif

SOURCES := $(shell find src -name '*.c' -not -path '*/.*')
HEADERS := $(shell find src -name '*.h' -not -path '*/.*')

GITLEAKS_CONFIG = --source . --config .gitleaks.toml
GITLEAKS_ARGS = --source . --config .gitleaks.toml --platform gitea --verbose --redact

.PHONY: all \
		clean clear docker-clear\
		build       docker-build  \
		format      docker-format \
		style       docker-style \
		tidy        docker-tidy \
		sast        docker-sast \
		secrets-staged \
		secrets     docker-secrets \
		docs        docker-docs \
		test-mmu    test-smoke \
		debug       docker-debug \
		ci-verify \
		run gdb \
		check-size  size\
		sign

# Базовый конвейер: чистая сборка в контейнере и запуск в QEMU
all: docker-clear build run

# ==============================================================================
# 1. АТОМАРНЫЕ ЦЕЛИ
# ==============================================================================

## Сборка ядра (CMake + кросс-тулчейн RISC-V)
build:
	$(DOCKER_RUN) sh -c "cmake -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE=cmake/riscv64-toolchain.cmake . && cmake --build build"

## Проверка стиля кода (clang-format, только проверка)
style:
	$(DOCKER_RUN) sh -c "clang-format --dry-run --Werror $(SOURCES) $(HEADERS)"

## Автоматическое форматирование кода (clang-format)
format:
	$(DOCKER_RUN) sh -c "clang-format -i $(SOURCES) $(HEADERS)"

## Статический анализ кода (cppcheck)
sast:
	$(DOCKER_RUN) cppcheck --enable=warning,style,performance,portability \
	         --platform=unix64 \
	         --library=.infrastructure/cppcheck/kernel.cfg \
	         --error-exitcode=1 \
	         --suppress=missingIncludeSystem \
	         --suppress=unusedFunction \
	         --inline-suppr \
	         src/

## Глубокий статический анализ кода (clang-tidy: bugprone-*, cert-*)
tidy:
	$(DOCKER_RUN) sh -c "clang-tidy $(SOURCES) \
	         --warnings-as-errors='*' \
	         -header-filter='^/workspace/src/' \
	         -- \
	         --target=riscv64-unknown-elf \
	         -march=rv64gc \
	         -mabi=lp64d \
	         -ffreestanding \
	         -nostdlib \
	         -Isrc \
	         -Isrc/include"

## Headless-тест ядра в QEMU: валидация старта Sv39 MMU (для CI)
test-mmu:
	$(DOCKER_RUN) sh -c "timeout -k 2 15 \
		qemu-system-riscv64 -M virt -bios none -kernel bin/kernel.bin -nographic \
		> build/qemu-boot.log 2>&1 < /dev/null || true; \
	if grep -q 'Sv39 инициализирован' build/qemu-boot.log \
	   && grep -q 'Трансляция включена' build/qemu-boot.log \
	   && ! grep -q 'PANIC' build/qemu-boot.log; then \
		echo '[CI] PASS: Sv39 стартовал, трансляция включена, паник нет'; \
	else \
		echo '[CI] FAIL: эталонные строки MMU не найдены или ядро запаниковало'; \
		cat build/qemu-boot.log; \
		exit 1; \
	fi"
## Контрактный smoke-тест: полный прогон ядра с подачей команд в stdin
test-smoke:
	$(DOCKER_RUN) sh -c "grep -q 'ЭТОЙ СТРОКИ В ЛОГЕ НЕТ' build/qemu-smoke.log \
		&& echo 'BAD: валидатор пропускает что угодно' \
		|| echo 'OK: отрицательный кейс ловится'"

	$(DOCKER_RUN) sh -c "printf 'info\nmemtest\nusermode\npmptest\nexit\n' \
		| timeout -k 2 30 \
		  qemu-system-riscv64 -M virt -bios none -kernel bin/kernel.bin -nographic \
		  > build/qemu-smoke.log 2>&1; \
	check() { grep -q \"$$1\" build/qemu-smoke.log || { \
		echo \"[CI] FAIL: не найдено: $$1\"; cat build/qemu-smoke.log; exit 1; }; }; \
	check 'Sv39 инициализирован'; \
	check 'Трансляция включена'; \
	check 'Всего блоков: 1 | Занято: 0 B'; \
	check 'Попытка Double-Free на p3'; \
	check 'kfree: Invalid/corrupted header'; \
	check 'SYS_GET_TICKS вернул ненулевое время'; \
	check 'Процесс U-mode завершился через SYS_EXIT (код: 0)'; \
	check 'SECURITY] MMU Violation! Store/AMO Page Fault'; \
	check 'mtval=0x10000000'; \
	check 'Ядро устояло, управление возвращено в M-mode Shell'; \
	check 'Завершение работы системы'; \
	if grep -q 'PANIC' build/qemu-smoke.log; then \
		echo '[CI] FAIL: ядро запаниковало'; cat build/qemu-smoke.log; exit 1; \
	fi; \
	echo '[CI] PASS: полный контракт отработал (MMU, heap, usermode, pmptest, exit)'"

# VERBOSE=1           — печатать лог QEMU после прогона
# VERBOSE=interactive — ручной режим: QEMU с живым stdin, без валидации
VERBOSE ?= 0

## Контрактный smoke-тест: интерактивный прогон ядра + валидация (для CI)
ci-verify: build
	$(DOCKER_RUN) python3 .infrastructure/scripts/smoke_test.py $(VERBOSE)

## Очистка артефактов сборки
clean:
	$(DOCKER_RUN) sh -c "rm -rf build bin/*"

clear: clean

# ==============================================================================
# 2. ПСЕВДОНИМЫ ДЛЯ СОВМЕСТИМОСТИ (docker-*)
# ==============================================================================

docker-build: build
docker-style: style
docker-sast: sast
docker-format: format
docker-clear: clean
docker-tidy: tidy
docker-secrets: secrets
docker-docs: docs
docker-debug: debug

# ==============================================================================
# 3. ГЕНЕРАЦИЯ ДОКУМЕНТАЦИИ
# ==============================================================================

## HTML-документация и графы вызовов (Doxygen)
docs:
	@mkdir -p docs/generated
	$(DOCKER_RUN) doxygen docs/Doxyfile
	@echo "Документация и Call-графы сгенерированы в папке: docs/generated/html/index.html"

## Аудит всей истории Git на наличие секретов (для CI)
secrets:
	$(DOCKER_RUN) sh -c "HOME=/tmp git config --global --add safe.directory '*' && HOME=/tmp gitleaks detect $(GITLEAKS_CONFIG) --platform gitea --verbose --redact"

## Аудит только подготовленных к коммиту изменений (для pre-commit хука)
secrets-staged:
	$(DOCKER_RUN) sh -c "HOME=/tmp git config --global --add safe.directory '*' && HOME=/tmp gitleaks protect --staged $(GITLEAKS_CONFIG) --verbose --redact"

# ==============================================================================
# 4. ЭМУЛЯЦИЯ И ОТЛАДКА НА ХОСТЕ (QEMU / GDB)
# ==============================================================================

## Запуск ядра в QEMU
run:
	qemu-system-riscv64 -M virt -bios none -kernel bin/kernel.bin -nographic

## Запуск QEMU в режиме ожидания GDB (порт 1234)
debug:
	$(DOCKER_RUN) sh -c "cmake -B build -DCMAKE_BUILD_TYPE=Debug -DCMAKE_TOOLCHAIN_FILE=cmake/riscv64-toolchain.cmake . && cmake --build build"

	@echo "========================================================="
	@echo "QEMU ожидает GDB на порту 1234. Откройте новый терминал и выполните: make gdb"
	@echo "========================================================="
	qemu-system-riscv64 -M virt -bios none -kernel bin/kernel.bin -nographic -s -S

## Подключение gdb-multiarch к запущенному QEMU
gdb:
	gdb-multiarch -ex "target remote localhost:1234" bin/kernel.elf

check-size: size

size:
	@echo "Размеры секций ELF:"
	@size bin/kernel.elf
	sh -c "python3 .infrastructure/scripts/size_gate.py build/kernel.elf"

sign:
	@echo "$$SIGN_KEY" > /tmp/sign.key && chmod 600 /tmp/sign.key
	@openssl pkeyutl -sign -rawin -in bin/kernel.bin -inkey /tmp/sign.key -out bin/kernel.bin.sig
	@rm /tmp/sign.key
	@openssl pkeyutl -verify -rawin -in bin/kernel.bin -sigfile bin/kernel.bin.sig -pubin -inkey pub/kernel_sign.pub
	@openssl dgst -sha256 bin/kernel.bin | awk '{print $$2}' > bin/kernel.bin.sha256
	@echo "[SIGN] Подпись валидна"
		&& echo "[SIGN] Подпись валидна"
