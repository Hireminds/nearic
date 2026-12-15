# Implementation Plan: Сетевые пакеты и горячая смена 3D-персонажей на BOX

**Branch**: `codex/004-hero-packs` | **Date**: 2026-12-15 | **Spec**: [spec.md](spec.md)
**Input**: Feature specification from `/specs/004-hero-packs/spec.md`

## Summary

Перевести подсистему 3D-персонажа прошивки `Nearic BOX` (`ESP32-S3-BOX-3B`) со статического единственного Полярника на универсальный самоописываемый движок пакетов `NHP1` (`.nhp`): встроенный Полярник (`explorer`) остаётся гарантированным оффлайн-fallback в `.rodata`, а сетевые пакеты (начиная с Робота `gyrobot`) загружаются по защищённому HTTPS, проверяются по `SHA-256` и структурным ограничениям, сохраняются во внешнем слоте Flash `0xE60000..0x1000000` (`1,625 МиБ`, без изменения `partitions.csv` и с полной совместимостью OTA), кэшируются в 4-слотовом LRU-кэше в Octal PSRAM и применяются на лету без прерывания активного голосового диалога.

## Technical Context

**Language/Version**: C11 (`ESP-IDF v5.5.6`, `esp32s3`, `-Wall -Wextra -Werror`)
**Primary Dependencies**: LVGL 9.4, `miniz` (`tinfl_decompress` в PSRAM), `mbedtls/sha256`, `cJSON`, `nvs_flash`, `esp_partition_register_external`, `nearic_https_stream_binary`
**Storage**: Встроенный `.rodata` (`explorer`) + внешний слот Flash `0xE60000` (`0x1A0000` байт, `hero_a`) + `nearic_cfg` NVS (`hero_pack`) + PSRAM LRU-кэш (`<= 4` слота / `<= 5,5 МиБ`)
**Testing**: Хостовые C11-тесты с мок-HAL (`tests/firmware/test_hero_pack.c`, `test_hero_store.c`, обновлённые `test_service_sync.c`, `test_service_runtime.c`, `test_voice_stream_wire.c`) + целевая сборка `idf.py -C firmware build` в контейнере `ESP-IDF v5.5.6`
**Target Platform**: `ESP32-S3-BOX-3B` (16 МБ Flash, 16 МБ Octal PSRAM, 512 КБ SRAM, 320×240 LCD)
**Project Type**: Embedded firmware (`firmware/main/`) + host C11 tests (`tests/firmware/`)
**Performance Goals**: Переключение из PSRAM-кэша `< 250 мс` (`0` байт сети); загрузка и смена нового пакета по Wi-Fi `< 10 с`; восстановление из Flash при старте `< 1 с`; `0` обрывов речи во время активного голосового хода
**Constraints**: `partitions.csv` не меняется; `total_size <= 1,5 МиБ`; `width <= 184`, `height <= 155`, `frame_count <= 24`, `clip_count <= 16`; zero stack `tinfl_decompressor`; zero concurrent TLS downloads during active voice turns
**Scale/Scope**: Итерация 1 — привязка героя к устройству (BOX), встроенный `explorer` + сетевой `gyrobot` (с заделом PSRAM LRU-кэша для будущих сессионных переопределений)

## Constitution Check

*GATE: Must pass before Phase 0 research. Re-check after Phase 1 design.*

- **I. Агент и адресованный разговор**: Пройден — загрузка и смена персонажа не затрагивают маршрутизацию реплик и адресацию разговора.
- **II. Физическое устройство и доступные возможности**: Пройден — прошивка явно рекламирует `"hero_pack_v1"` в `capabilities`; программная проверка и аппаратная проверка на физическом BOX-3B разделены явно.
- **III. Экран и обновляемая прошивка**: Пройден — `firmware/partitions.csv` не изменяется, `ota_0`/`ota_1` и откат OTA не затрагиваются, слот `0xE60000` переживает OTA.
- **IV. Явные состояния и разделение доступа**: Пройден — устройство различает `synced`, `pending`, `downloading`, `failed` + `errorCode`, использует только отзываемый токен устройства, не хранит и не публикует секреты.
- **V. Согласованная итерация и Living Spec**: Пройден — строго в согласованных границах (герой на устройство, `explorer` fallback, `gyrobot` сетевой пак с `IDLE=idle` и `OFFLINE=sleep`), решение фиксируется в [ADR 0004](../../docs/decisions/0004-hero-packs.md).
- **VI. Проверяемый результат**: Пройден — хостовые C11-тесты (включая негативные тесты битых/усечённых пакетов, порчи Flash, LRU-вытеснения и отложенной активации) + CI сборка `idf.py` + `analyze`/`converge`.

## Project Structure

### Documentation (this feature)

```text
specs/004-hero-packs/
├── plan.md
├── research.md
├── data-model.md
├── quickstart.md
├── contracts/
│   ├── hero-pack-format.md
│   └── device-hero-sync.md
└── checklists/
    └── requirements.md
docs/decisions/
└── 0004-hero-packs.md
```

### Source Code (repository root)

```text
firmware/main/
├── hero_pack.h              # Заголовок формата NHP1, структуры view и валидатор
├── hero_pack.c              # Детерминированный парсер и строгий валидатор NHP1 (C11, host-testable)
├── hero_store.h             # Интерфейс хранилища: Flash 0xE60000 + NVS + PSRAM LRU + HAL для тестов
├── hero_store.c             # Реализация хранилища, проверки SHA-256, fallback и staged-активации
├── hero_clips.h / .c        # Встроенный резервный explorer (+ SHA-256 и адаптер в hero_pack_view_t)
├── hero_player.h / .c       # Универсальный LVGL-плеер (динамические w/h/crop_x/crop_y и mode_clip[8])
├── service_sync.h / .c      # Кодирование activeHero и парсинг desiredHero в /device/v1/sync
├── service_runtime.c        # capability hero_pack_v1, потоковая загрузка .nhp в покое, retry backoff
├── voice_stream_wire.h / .c # Разбор WSS hero.assign и кодирование hero.status
├── voice_stream_client.c    # Приём hero.assign → передача в hero_store и пробуждение service_runtime
├── demo_ui.c                # Размещение hero_img внутри 184x155 hero_btn под управлением hero_player
└── CMakeLists.txt           # Подключение hero_pack.c и hero_store.c

tests/firmware/
├── test_hero_pack.c         # Валидация NHP1: валидные explorer/gyrobot, обрезки, переполнения, битые ссылки
├── test_hero_store.c        # Мок-HAL Flash/NVS: запись, SHA-256, порча Flash → fallback, LRU, defer_until_idle
├── test_service_sync.c      # Расширение: activeHero в запросе и desiredHero в ответе sync
├── test_voice_stream_wire.c # Расширение: разбор hero.assign и кодирование hero.status
└── test_service_runtime.c   # Расширение: реклама capability hero_pack_v1 и проброс activeHero
```

**Structure Decision**: Чистое разделение логики на host-testable C11-модули (`hero_pack.c`, `hero_store.c` с HAL-таблицей по образцу `wake_word_store.c`) и тонкую обвязку ESP-IDF/LVGL (`hero_player.c`, `service_runtime.c`).

## Post-Design Constitution Check

Повторная проверка после Phase 1 (`research.md`, `data-model.md`, `contracts/`):
- Все `FR-001..FR-010` и `SC-001..SC-005` полностью покрыты проектом без ослабления требований.
- `partitions.csv` не затронут; `DIRAM` защищён размещением всех буферов (`indices_buf`, `frame_rgb565`, `tinfl_decompressor`, `LRU cache`, staging-буфер загрузки) в Octal PSRAM и запретом загрузки во время активного голосового обмена.
- Нарушений конституции нет.
