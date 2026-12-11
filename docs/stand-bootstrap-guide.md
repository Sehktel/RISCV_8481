# Памятка переноса стенда (`RISCV_8481`, QEMU `virt`)

## 1. Состав контура

- Сборочный образ: `riscv_os_devsecops:latest`
- Общая Docker-сеть: `devsecops_net`
- Сервисы: Forgejo, раннер Forgejo Actions, MantisBT (с БД), Mattermost
- Таргет запуска: `qemu-system-riscv64 -M virt -bios none -kernel bin/kernel.bin -nographic`

## 2. Границы модели исполнения

- Один харт, без SMP. Параллельности нет — есть вытеснение прерыванием в одной точке.
- По `timer_ticks_count` и флагам гонки не лечим:
  - Shell не крутит ожидание по `timer_ticks_count`;
  - `time` читает аппаратный `rdtime`;
  - 64-битный доступ на RV64 неделим;
  - двухстороннего `read-modify-write` (`flags |= ...` / `flags &= ...`) нет.
- Атомики и `volatile` на разделяемых счётчиках понадобятся только при цикле ожидания вне IRQ, втором харте или изменении битовых масок с двух сторон.
- Контракт сборки: `-march=rv64imac_zicsr_zifencei -mabi=lp64` (`soft-float ABI`, без `F`/`D`).
- Таргет — `QEMU virt` (UART0 `0x10000000`). Sophgo SG2000 (`0x04140000`) и 8051 — вне стенда.

## 3. Подъём с нуля

### Шаг 1. Docker без `sudo`

```sh
sudo usermod -aG docker "$USER"
newgrp docker
```

### Шаг 2. Клон и образ раннера

```sh
git clone <url> RISCV_8481 && cd RISCV_8481
docker build -t riscv_os_devsecops:latest -f .infrastructure/Dockerfile .
```

### Шаг 3. Сервисы и сеть

```sh
docker compose -f .infrastructure/docker-compose.yml up -d
```

Проверь, что раннер запускает джобы в `devsecops_net` — иначе имена контейнеров не резолвятся.

### Шаг 4. Токены и секреты (не едут с Git)

- Раннер Forgejo: зарегистрировать токеном из настроек Actions в Forgejo.
- MantisBT: создать пользователя с ролью `developer`, выпустить API-токен в `My Account -> API Tokens`.
- Mattermost: создать Incoming Webhook.
- Секреты Forgejo (удобнее на уровне организации, а не каждого репозитория):
  - `MANTIS_TOKEN` — голый токен без `Authorization:` и без `\r\n`;
  - `MATTERMOST_WEBHOOK_URL` — внутренний адрес контейнера (`http://devsecops_mattermost:8065/...`), не `localhost`.

### Шаг 5. Что не переносить

- `build/` и `bin/*`
- локальные пути в `compile_commands.json`
- старые пакеты в Forgejo Packages

## 4. Проверка снизу вверх

```sh
make clear && make build && make size && make tidy && make test-smoke
```

Ожидаемо:

- `.text`, `.data`, `.bss`, `.pgtables` — `OK`, без orphan-секций `.sbss.*` / `.sdata.*` / `.srodata.*`;
- `clang-tidy --warnings-as-errors="*"` — без ошибок по `src/`;
- `smoke_test.py` — `pmptest` даёт `PMP Violation` + `mcause=7` + `mtval=0x10000000`, `multitask` гоняет оба адресных пространства.

Сквозная проверка CI: пустой коммит в `issue/<id>` должен довести `sast-report` (заметка в MantisBT), `chatops-ok` (карточка в Mattermost) и публикацию пакета. На `main` без номера `issue/` `sast-report` обязан молча пропускать отправку.

## 5. Типовые сбои при переносе

| Симптом | Причина | Что проверить |
| --- | --- | --- |
| `401` в `sast-report` | Пустой, старый или не в том скоупе `MANTIS_TOKEN` | Секрет на уровне репо/организации, без `\(\r\\)n` |
| `curl: (7)` в `chatops-*` | `localhost` вместо имени контейнера или чужая сеть | `http://devsecops_mattermost:8065/...` и `devsecops_net` |
| `400` в `chatops-*` | Пустое тело JSON | Сборка JSON через `python3`, не `jq` |
| `mcause=15` вместо `7` в `pmptest` | Адрес не прошёл Sv39 до проверки PMP | Маппинг `0x10000000` в `mmu_create_pmp_demo_aspace()` |
| VS Code не видит `compile_commands.json` | Внутри `/workspace` вместо пути хоста | Подмена `/workspace` на `\$(pwd)` локально, без коммита |
