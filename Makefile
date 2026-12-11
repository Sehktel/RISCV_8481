# ==============================================================================
# Makefile — RISC-V OS (DevSecOps)
#
# Архитектура сборки:
#   Весь тулчейн живёт в контейнере riscv_os_devsecops.
#   На хосте цели запускаются через DOCKER_RUN; внутри CI (act/Forgejo)
#   DOCKER_RUN пуст и команды выполняются напрямую.
# ==============================================================================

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
VERBOSE         ?= 0
KEEP_PACKAGES   ?= 10
FORGEJO_URL     ?= http://forgejo:3000
FORGEJO_PUBLIC  ?= http://localhost:3000
MANTIS_URL      ?= http://localhost:8989

.PHONY: all \
        clean          clear          docker-clear   \
        build          run            docker-build   \
        debug          gdb            docker-debug   \
        format                        docker-format  \
        style                         docker-style   \
        tidy           ci-verify      docker-tidy    \
        sast           sast-report    docker-sast    \
        docs           sign           verify-tamper  \
        docker-docs    secrets        docker-secrets \
        secrets-staged test-mmu       test-smoke     \
        size           check-size     publish        \
        pkg-cleanup    chatops-ok     chatops-fail

all: clear build run

# ==============================================================================
# 1. СБОРКА И ОЧИСТКА
# ==============================================================================

build:
	$(DOCKER_RUN) sh -c "cmake -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE=cmake/riscv64-toolchain.cmake . && cmake --build build"
	@ls -lh bin/kernel.elf bin/kernel.bin

clean:
	$(DOCKER_RUN) sh -c "rm -rf build bin/*"

clear: clean

# ==============================================================================
# 2. КАЧЕСТВО КОДА И БЕЗОПАСНОСТЬ (SAST / SECRETS)
# ==============================================================================

secrets:
	$(DOCKER_RUN) sh -c "HOME=/tmp git config --global --add safe.directory '*' && HOME=/tmp gitleaks detect $(GITLEAKS_CONFIG) --platform gitea --verbose --redact"

secrets-staged:
	$(DOCKER_RUN) sh -c "HOME=/tmp git config --global --add safe.directory '*' && HOME=/tmp gitleaks protect --staged $(GITLEAKS_CONFIG) --verbose --redact"

style:
	$(DOCKER_RUN) sh -c "clang-format --dry-run --Werror $(SOURCES) $(HEADERS)"

format:
	$(DOCKER_RUN) sh -c "clang-format -i $(SOURCES) $(HEADERS)"

sast:
	$(DOCKER_RUN) sh -c 'mkdir -p build; \
		rm -f build/sast.txt; \
		cppcheck --enable=warning,style,performance,portability \
			--platform=unix64 \
			--library=.infrastructure/cppcheck/kernel.cfg \
			--error-exitcode=1 \
			--suppress=missingIncludeSystem \
			--suppress=unusedFunction \
			--inline-suppr \
			src/ > build/sast.txt 2>&1; \
		rc=$$?; cat build/sast.txt; exit $$rc'

tidy:
	$(DOCKER_RUN) sh -c 'mkdir -p build; \
		rm -f build/tidy.txt; \
		clang-tidy $(SOURCES) \
			--warnings-as-errors="*" \
			-header-filter="^/workspace/src/" \
			-- \
			--target=riscv64-unknown-elf \
			-march=rv64gc \
			-mabi=lp64d \
			-ffreestanding \
			-nostdlib \
			-Isrc \
			-Isrc/include > build/tidy.txt 2>&1; \
		rc=$$?; cat build/tidy.txt; exit $$rc'

# ==============================================================================
# 3. БИНАРНЫЕ ПРОВЕРКИ И ТЕСТЫ В QEMU
# ==============================================================================

check-size: size

size:
	@echo "Размеры секций ELF:"
	$(DOCKER_RUN) riscv64-unknown-elf-size bin/kernel.elf
	$(DOCKER_RUN) python3 .infrastructure/scripts/size_gate.py bin/kernel.elf

ci-verify:
	$(DOCKER_RUN) python3 .infrastructure/scripts/smoke_test.py $(VERBOSE)

test-mmu:
	$(DOCKER_RUN) sh -c "mkdir -p build && timeout -k 2 15 \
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

test-smoke:
	$(DOCKER_RUN) sh -c "mkdir -p build && printf 'info\nmemtest\nusermode\npmptest\nexit\n' \
		| timeout -k 2 30 \
		  qemu-system-riscv64 -M virt -bios none -kernel bin/kernel.bin -nographic \
		  > build/qemu-smoke.log 2>&1; \
	if grep -q 'ЭТОЙ СТРОКИ В ЛОГЕ НЕТ' build/qemu-smoke.log; then \
		echo 'BAD: валидатор пропускает что угодно'; exit 1; \
	else \
		echo 'OK: отрицательный кейс ловится'; \
	fi; \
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

# ==============================================================================
# 4. ПОДПИСЬ, РЕЛИЗ, ОТЧЁТЫ И CHATOPS
# ==============================================================================

sign:
	@test -n "$$SIGN_KEY" || { echo "[SIGN] SIGN_KEY не задан"; exit 1; }
	@printf '%s\n' "$$SIGN_KEY" > /tmp/sign.key && chmod 600 /tmp/sign.key
	@trap 'rm -f /tmp/sign.key' EXIT; \
	openssl pkeyutl -sign -rawin -in bin/kernel.bin -inkey /tmp/sign.key -out bin/kernel.bin.sig && \
	openssl pkeyutl -verify -rawin -in bin/kernel.bin -sigfile bin/kernel.bin.sig -pubin -inkey pub/kernel_sign.pub && \
	echo "[SIGN] Подпись валидна"

verify-tamper:
	@cp bin/kernel.bin bin/kernel.bin.orig
	@trap 'mv -f bin/kernel.bin.orig bin/kernel.bin' EXIT; \
	echo X >> bin/kernel.bin; \
	if openssl pkeyutl -verify -rawin -in bin/kernel.bin -sigfile bin/kernel.bin.sig -pubin -inkey pub/kernel_sign.pub 2>/dev/null; then \
		echo "[SIGN] Подпись прошла на испорченном бинарнике — комплаенс провален"; exit 1; \
	fi; \
	echo "[SIGN] Tamper test passed"

# sast-report:
# 	@ISSUE_ID=$$(echo "$${GITHUB_REF_NAME}" | sed -n 's|^issue/\([0-9][0-9]*\).*|\1|p'); \
# 	if [ -z "$$ISSUE_ID" ]; then \
# 		echo "Ветка без привязки к issue ($${GITHUB_REF_NAME}) — отчёт не отправляю."; \
# 		exit 0; \
# 	fi; \
# 	mkdir -p build; \
# 	{ \
# 		echo "=== прогон $${GITHUB_RUN_NUMBER:-?}, commit $${GITHUB_SHA:-?} ==="; \
# 		echo "=== cppcheck ==="; cat build/sast.txt 2>/dev/null || true; \
# 		echo "=== clang-tidy ==="; cat build/tidy.txt 2>/dev/null || true; \
# 	} > build/sast_report.txt; \
# 	jq -n --rawfile body build/sast_report.txt '{body: $$body}' | \
# 	curl -sS --fail -X POST \
# 		-H "Authorization: $${MANTIS_TOKEN}" \
# 		-H 'Content-Type: application/json' \
# 		-d @- "$(MANTIS_URL)/api/rest/issues/$${ISSUE_ID}/notes"

sast-report:
	@REF="$${GITHUB_REF_NAME:-$$(git branch --show-current 2>/dev/null)}"; \
	ISSUE_ID=$$(printf '%s\n' "$$REF" | sed -n 's|^issue/\([0-9][0-9]*\).*|\1|p'); \
	if [ -z "$$ISSUE_ID" ]; then \
		echo "Ветка без привязки к issue ($$REF) — отчёт не отправляю."; \
		exit 0; \
	fi; \
<<<<<<< HEAD
	ISSUE_ID=$$((10#$$ISSUE_ID)); \
	mkdir -p build; \
	{ \
		echo "=== прогон $${GITHUB_RUN_NUMBER:-?}, commit $${GITHUB_SHA:-?} ==="; \
=======
	ISSUE_ID=$$(printf '%s\n' "$$ISSUE_ID" | sed 's/^0*//'); \
	ISSUE_ID=$${ISSUE_ID:-0}; \
	RUN_ID="$${GITHUB_RUN_NUMBER:-local}"; \
	COMMIT_ID="$${GITHUB_SHA:-$$(git rev-parse --short HEAD 2>/dev/null || echo unknown)}"; \
	if [ -z "$${GITHUB_SHA:-}" ] && [ -n "$$(git status --porcelain 2>/dev/null)" ]; then \
		COMMIT_ID="$${COMMIT_ID}-dirty"; \
	fi; \
	mkdir -p build; \
	{ \
		echo "=== прогон $${RUN_ID}, commit $${COMMIT_ID} ==="; \
>>>>>>> issue/0000005
		echo "=== cppcheck ==="; head -n 120 build/sast.txt 2>/dev/null || true; \
		echo "=== clang-tidy ==="; head -n 120 build/tidy.txt 2>/dev/null || true; \
	} > build/sast_report.txt; \
	python3 -c 'import json, pathlib; print(json.dumps({"text": pathlib.Path("build/sast_report.txt").read_text()}))' | \
	curl -sS --fail -X POST \
		-H "Authorization: $${MANTIS_TOKEN}" \
		-H 'Content-Type: application/json' \
		-d @- "$(MANTIS_URL)/api/rest/issues/$${ISSUE_ID}/notes"

publish:
	@OWNER="$${GITHUB_REPOSITORY_OWNER:-$${GITHUB_REPOSITORY%%/*}}"; \
	PKG_API="$(FORGEJO_URL)/api/packages/$${OWNER}/generic/kernel"; \
	curl -sS -o /dev/null -H "Authorization: token $${PACKAGE_TOKEN}" \
		-X DELETE "$${PKG_API}/$${GITHUB_SHA}" || true; \
	curl -sS --fail \
		-H "Authorization: token $${PACKAGE_TOKEN}" \
		--upload-file bin/kernel.bin \
		"$${PKG_API}/$${GITHUB_SHA}/kernel.bin"; \
	echo "Артефакт: Packages -> kernel -> version $${GITHUB_SHA}"

pkg-cleanup:
	@OWNER="$${GITHUB_REPOSITORY_OWNER:-$${GITHUB_REPOSITORY%%/*}}"; \
	HTTP_CODE=$$(curl -sS -w "%{http_code}" -o /tmp/versions.json \
		-H "Authorization: token $${PACKAGE_TOKEN}" \
		"$(FORGEJO_URL)/api/v1/packages/$${OWNER}?type=generic&q=kernel&limit=50"); \
	echo "HTTP status: $${HTTP_CODE}"; \
	test "$${HTTP_CODE}" = "200" || { echo "API вернул не 200 — прерываем очистку"; exit 1; }; \
	VERSIONS=$$(grep -oE '"version" *: *"[^"]*"' /tmp/versions.json | cut -d'"' -f4); \
	echo "Найдено версий: $$(echo "$$VERSIONS" | wc -w)"; \
	i=0; \
	for v in $$VERSIONS; do \
		i=$$((i + 1)); \
		if [ "$$i" -le "$(KEEP_PACKAGES)" ]; then \
			echo "Оставляем ($${i}/$(KEEP_PACKAGES)): $$v"; \
			continue; \
		fi; \
		echo "Удаляю старую версию ($${i}): $$v"; \
		curl -sS -o /dev/null -w "  DELETE $${v}: %{http_code}\n" \
			-H "Authorization: token $${PACKAGE_TOKEN}" \
			-X DELETE \
			"$(FORGEJO_URL)/api/packages/$${OWNER}/generic/kernel/$${v}"; \
	done

chatops-ok:
	@CLEAN_URL=$$(printf '%s' "$${MATTERMOST_WEBHOOK_URL}" | tr -d '\r\n '); \
	if [ -z "$${CLEAN_URL}" ]; then \
		echo "MATTERMOST_WEBHOOK_URL не задан, пропускаем уведомление."; \
		exit 0; \
	fi; \
	FORGEJO_PUBLIC="$(FORGEJO_PUBLIC)" python3 -c 'import json, os; e = os.environ; repo = e.get("GITHUB_REPOSITORY", ""); run = e.get("GITHUB_RUN_NUMBER", ""); ref = e.get("GITHUB_REF_NAME", ""); sha = e.get("GITHUB_SHA", ""); actor = e.get("GITHUB_ACTOR", ""); pub = e["FORGEJO_PUBLIC"]; lines = ["#### :white_check_mark: Сборка и все гейты безопасности пройдены!", "| Параметр | Значение |", "| :--- | :--- |", f"| **Репозиторий** | `{repo}` |", f"| **Ветка / Коммит** | `{ref}` (`{sha}`) |", f"| **Инициатор** | @{actor} |", f"| **Пайплайн** | [Открыть в Forgejo]({pub}/{repo}/actions/runs/{run}) |"]; print(json.dumps({"username": "RISC-V DevSecOps Bot", "text": "\n".join(lines)}))' | \
	curl -f -s -S -X POST -H 'Content-Type: application/json' -d @- "$${CLEAN_URL}"

chatops-fail:
	@CLEAN_URL=$$(printf '%s' "$${MATTERMOST_WEBHOOK_URL}" | tr -d '\r\n '); \
	if [ -z "$${CLEAN_URL}" ]; then \
		echo "MATTERMOST_WEBHOOK_URL не задан, пропускаем уведомление."; \
		exit 0; \
	fi; \
	FORGEJO_PUBLIC="$(FORGEJO_PUBLIC)" python3 -c 'import json, os; e = os.environ; repo = e.get("GITHUB_REPOSITORY", ""); run = e.get("GITHUB_RUN_NUMBER", ""); ref = e.get("GITHUB_REF_NAME", ""); sha = e.get("GITHUB_SHA", ""); actor = e.get("GITHUB_ACTOR", ""); pub = e["FORGEJO_PUBLIC"]; lines = ["#### :rotating_light: Провал CI/CD гейта безопасности!", "| Параметр | Значение |", "| :--- | :--- |", f"| **Репозиторий** | `{repo}` |", f"| **Ветка / Коммит** | `{ref}` (`{sha}`) |", f"| **Инициатор** | @{actor} |", f"| **Лог ошибки** | [Открыть в Forgejo]({pub}/{repo}/actions/runs/{run}) |"]; print(json.dumps({"username": "RISC-V DevSecOps Bot", "text": "\n".join(lines)}))' | \
	curl -f -s -S -X POST -H 'Content-Type: application/json' -d @- "$${CLEAN_URL}"

# chatops-ok:
# 	@CLEAN_URL=$$(printf '%s' "$${MATTERMOST_WEBHOOK_URL}" | tr -d '\r\n '); \
# 	if [ -z "$${CLEAN_URL}" ]; then \
# 		echo "MATTERMOST_WEBHOOK_URL не задан, пропускаем уведомление."; \
# 		exit 0; \
# 	fi; \
# 	TEXT=$$(printf '%s\n' \
# 		"#### :white_check_mark: Сборка и все гейты безопасности пройдены!" \
# 		"| Параметр | Значение |" \
# 		"| :--- | :--- |" \
# 		"| **Репозиторий** | \`$${GITHUB_REPOSITORY}\` |" \
# 		"| **Ветка / Коммит** | \`$${GITHUB_REF_NAME}\` (\`$${GITHUB_SHA}\`) |" \
# 		"| **Инициатор** | @$${GITHUB_ACTOR} |" \
# 		"| **Пайплайн** | [Открыть в Forgejo]($(FORGEJO_PUBLIC)/$${GITHUB_REPOSITORY}/actions/runs/$${GITHUB_RUN_NUMBER}) |"); \
# 	jq -n --arg username "RISC-V DevSecOps Bot" --arg text "$$TEXT" \
# 		'{username: $$username, text: $$text}' | \
# 	curl -f -s -S -X POST -H 'Content-Type: application/json' -d @- "$${CLEAN_URL}"


# chatops-fail:
# 	@CLEAN_URL=$$(printf '%s' "$${MATTERMOST_WEBHOOK_URL}" | tr -d '\r\n '); \
# 	if [ -z "$${CLEAN_URL}" ]; then \
# 		echo "MATTERMOST_WEBHOOK_URL не задан, пропускаем уведомление."; \
# 		exit 0; \
# 	fi; \
# 	TEXT=$$(printf '%s\n' \
# 		"#### :rotating_light: Провал CI/CD гейта безопасности!" \
# 		"| Параметр | Значение |" \
# 		"| :--- | :--- |" \
# 		"| **Репозиторий** | \`$${GITHUB_REPOSITORY}\` |" \
# 		"| **Ветка / Коммит** | \`$${GITHUB_REF_NAME}\` (\`$${GITHUB_SHA}\`) |" \
# 		"| **Инициатор** | @$${GITHUB_ACTOR} |" \
# 		"| **Лог ошибки** | [Открыть в Forgejo]($(FORGEJO_PUBLIC)/$${GITHUB_REPOSITORY}/actions/runs/$${GITHUB_RUN_NUMBER}) |"); \
# 	jq -n --arg username "RISC-V DevSecOps Bot" --arg text "$$TEXT" \
# 		'{username: $$username, text: $$text}' | \
# 	curl -f -s -S -X POST -H 'Content-Type: application/json' -d @- "$${CLEAN_URL}"

# ==============================================================================
# 5. ДОКУМЕНТАЦИЯ, ЛОКАЛЬНЫЙ ЗАПУСК И ОТЛАДКА
# ==============================================================================

docs:
	@mkdir -p docs/generated
	$(DOCKER_RUN) doxygen docs/Doxyfile
	@echo "Документация и Call-графы сгенерированы в папке: docs/generated/html/index.html"

run:
	qemu-system-riscv64 -M virt -bios none -kernel bin/kernel.bin -nographic

debug:
	$(DOCKER_RUN) sh -c "cmake -B build -DCMAKE_BUILD_TYPE=Debug -DCMAKE_TOOLCHAIN_FILE=cmake/riscv64-toolchain.cmake . && cmake --build build"
	@echo "========================================================="
	@echo "QEMU ожидает GDB на порту 1234. Откройте новый терминал и выполните: make gdb"
	@echo "========================================================="
	qemu-system-riscv64 -M virt -bios none -kernel bin/kernel.bin -nographic -s -S

gdb:
	gdb-multiarch -ex "target remote localhost:1234" bin/kernel.elf

# ==============================================================================
# 6. ПСЕВДОНИМЫ ДЛЯ СОВМЕСТИМОСТИ (docker-*)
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
