---

description: "Dependency-ordered task list for 004-hero-packs (Nearic BOX firmware)"
---

# Tasks: Сетевые пакеты и горячая смена 3D-персонажей на BOX

**Input**: Design documents from `/specs/004-hero-packs/`
**Prerequisites**: `plan.md`, `spec.md`, `research.md`, `data-model.md`, `contracts/hero-pack-format.md`, `contracts/device-hero-sync.md`

## Phase 1: Setup & Foundational Infrastructure

- [X] T001 Реализовать заголовок и строгий валидатор бинарного формата `NHP1` в `firmware/main/hero_pack.h` и `firmware/main/hero_pack.c`, покрывая `contracts/hero-pack-format.md` и ограничения `data-model.md` для `nearic_hero_pack_view_t.hero_id`, `nearic_hero_pack_view_t.version`, `nearic_hero_pack_view_t.width`, `nearic_hero_pack_view_t.height`, `nearic_hero_pack_view_t.crop_x`, `nearic_hero_pack_view_t.crop_y`, `nearic_hero_pack_view_t.clip_count`, `nearic_hero_pack_view_t.audio_speak_clip`, `nearic_hero_pack_view_t.mode_clip`, `nearic_hero_pack_view_t.clips`, а также пробросить сборку новых модулей в `firmware/main/CMakeLists.txt`.
- [X] T002 Экспортировать встроенного резервного Полярника (`explorer`) как `nearic_hero_pack_view_t` с эталонным `SHA-256` и геометрией `164×147+10+4` в `firmware/main/hero_clips.h` и `firmware/main/hero_clips.c` (сохраняя все 10 клипов и карту состояний `explorer`, `FR-001`).
- [X] T003 [P] Написать модульные хостовые C11-тесты парсера и валидатора `NHP1` в `tests/firmware/test_hero_pack.c` (валидные сборки, неверный magic/version, усечение, выход за `184×155`, переполнение смещений, невалидные `mode_clip`/`next_clip`/`fps`/`frame_count`) и добавить прогон теста в `.github/workflows/firmware-ci.yml`.

## Phase 2: User Story 1 — Загрузка, хранилище Flash `0xE60000` и горячая смена (Priority: P1)

**Goal**: Загружать назначенный `.nhp` по защищённому каналу, проверять `SHA-256`, сохранять во внешнем слоте `0xE60000` без изменения `partitions.csv`, восстанавливать при старте и мгновенно переключаться на встроенного `explorer`.

**Independent Test**: `test_hero_store.c` + `test_service_sync.c` + `test_service_runtime.c` + `test_voice_stream_wire.c` проверяют полный цикл старта, сохранения, рестарта, возврата на `explorer` и протокола `hero_pack_v1`.

- [X] T004 [US1] Реализовать хранилище `firmware/main/hero_store.h` и `firmware/main/hero_store.c` с мокируемым HAL (внешний слот `0xE60000` через `esp_partition_register_external`, NVS `nearic_cfg`/`hero_pack`, проверка `SHA-256` при записи и старте, мгновенный локальный возврат на встроенного `explorer`, ограниченный 4-слотовый PSRAM LRU-кэш и отложенная активация) согласно `data-model.md` для `nearic_hero_nvs_record_t.magic`, `nearic_hero_nvs_record_t.active_is_builtin`, `nearic_hero_nvs_record_t.flash_valid`, `nearic_hero_nvs_record_t.hero_id`, `nearic_hero_nvs_record_t.version`, `nearic_hero_nvs_record_t.sha256`, `nearic_hero_nvs_record_t.flash_hero_id`, `nearic_hero_nvs_record_t.flash_version`, `nearic_hero_nvs_record_t.flash_sha256`, `nearic_hero_nvs_record_t.flash_size`, `nearic_hero_desired_t.hero_id`, `nearic_hero_desired_t.version`, `nearic_hero_desired_t.sha256`, `nearic_hero_desired_t.size_bytes`, `nearic_hero_desired_t.is_builtin_fallback`, `nearic_hero_desired_t.download_path`, `nearic_hero_active_report_t.hero_id`, `nearic_hero_active_report_t.version`, `nearic_hero_active_report_t.sha256`, `nearic_hero_active_report_t.sync_status`, `nearic_hero_active_report_t.error_code`, `nearic_hero_cache_entry_t.last_used_seq`, `nearic_hero_cache_entry_t.size`.
- [X] T005 [US1] Расширить протокол синхронизации `firmware/main/service_sync.h` и `firmware/main/service_sync.c`: кодирование `activeHero` в `POST /device/v1/sync` и разбор `desiredHero` из ответа согласно `contracts/device-hero-sync.md`.
- [X] T006 [US1] Расширить `firmware/main/voice_stream_wire.h`, `firmware/main/voice_stream_wire.c` и `firmware/main/voice_stream_client.c`: разбор WSS-события `hero.assign`, кодирование `hero.status` и передача назначения в `hero_store` с пробуждением цикла `service_runtime`.
- [X] T007 [US1] Интегрировать рекламу capability `"hero_pack_v1"`, отчёт `activeHero`, потоковую загрузку `.nhp` в PSRAM через `nearic_https_stream_binary` (строго при `!nearic_voice_presence_ota_locked()`) и экспоненциальный retry backoff в `firmware/main/service_runtime.c`.

## Phase 3: User Story 2 — Самоописываемый универсальный плеер и состояния `gyrobot` (Priority: P1)

**Goal**: Убрать хардкод размеров/состояний в `hero_player`, поддерживать произвольные `width/height/crop_x/crop_y` и `mode_clip[8]` из активного `NHP1`, включая все состояния `gyrobot` (`IDLE → idle`, `OFFLINE → sleep`, 3-клиповый `ask`, `alert_enter → alert`).

**Independent Test**: Универсальный плеер и `demo_ui.c` собираются в `ESP-IDF v5.5.6`, переключают геометрию `lv_obj_set_pos` и `frame_dsc` без перевыделения буферов PSRAM, а `test_hero_pack.c` проверяет реальный пакет `gyrobot-1.0.0.nhp` (либо синтетический пакет с маппингом `gyrobot`).

- [X] T008 [US2] Перевести `firmware/main/hero_player.h` и `firmware/main/hero_player.c` на универсальное воспроизведение `nearic_hero_pack_view_t` с однократным выделением PSRAM-буферов под `NEARIC_HERO_MAX_PIXELS` (`184×155`), позиционированием `lv_obj_set_pos(target_img, crop_x, crop_y)`, динамической таблицей `mode_clip[8]` и группами переходов (`ASK_GROUP`/`ALERT_GROUP`), а также потокобезопасной горячей заменой пакета в `nearic_hero_player_tick()` (обновив `firmware/main/demo_ui.c` при необходимости).

## Phase 4: User Story 3 — Отказоустойчивость, LRU-кэш и защита живого голоса (Priority: P2)

**Goal**: Подтвердить хостовыми C11-тестами все сценарии отказов, порчу Flash, LRU-вытеснение, отложенное применение во время голоса и обратную совместимость `service_runtime`/`service_sync`.

**Independent Test**: Полный прогон всех C11-тестов с `-Wall -Wextra -Werror` (включая новый `test_hero_store.c` и обновлённые `test_service_sync.c`, `test_service_runtime.c`, `test_voice_stream_wire.c`).

- [X] T009 [US3] Написать комплексные C11-тесты `tests/firmware/test_hero_store.c` (старт на `explorer`, загрузка/сохранение/рестарт `gyrobot`, порча байтов Flash → автоматический fallback на `explorer`, битый SHA-256 и битый `NHP1` → сохранение прежнего героя, LRU-кэш 4 слота и вытеснение, отложенная активация при `defer_until_idle=true`, мгновенный возврат на `explorer` без перезаписи Flash) и добавить в `.github/workflows/firmware-ci.yml`.
- [X] T010 [P] [US3] Дополнить хостовые тесты `tests/firmware/test_service_sync.c`, `tests/firmware/test_service_runtime.c` и `tests/firmware/test_voice_stream_wire.c` проверками `hero_pack_v1`, `activeHero`/`desiredHero` и WSS `hero.assign`/`hero.status`.

## Phase 5: Polish & Verification

- [X] T011 Выполнить полный прогон всех хостовых C11-тестов (`firmware-ci.yml`) и целевую сборку `idf.py -C firmware build` в контейнере `ESP-IDF v5.5.6`, проверить размер `firmware/build/nearic.bin` (`< 7 МиБ`) и неизменность `firmware/partitions.csv`, обновить `docs/decisions/README.md` и `specs/README.md` навигацией на `004-hero-packs` и `ADR 0004`.

## Dependencies & Execution Order

- **Phase 1 (`T001`–`T003`)** → блокирует остальные фазы (`hero_pack` и встроенный `explorer`).
- **Phase 2 (`T004`–`T007`)** и **Phase 3 (`T008`)** опираются на `T001`–`T002`; `T005` и `T006` независимы друг от друга; `T007` связывает `T004`–`T006`.
- **Phase 4 (`T009`–`T010`)** проверяет все требования US1–US3 на хосте.
- **Phase 5 (`T011`)** подтверждает сборку `ESP32-S3`, бюджет Flash и документацию.
