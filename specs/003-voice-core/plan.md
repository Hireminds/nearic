# Implementation Plan: Голосовое ядро и споттер устройства

**Branch**: `[codex/003-voice-core-spec]` | **Date**: 2026-12-11 | **Spec**: [spec.md](spec.md) | **Architecture**: [docs/architecture/voice-core.md](../../docs/architecture/voice-core.md) | **ADR**: [0003-voice-core.md](../../docs/decisions/0003-voice-core.md)

**Input**: Feature specification from `/specs/003-voice-core/spec.md`

## Summary

Реализовать на плате `ESP32-S3-BOX-3B` постоянное полнодуплексное голосовое ядро с аппаратным эхоподавлением (`ES7210` 2 микрофона + референс динамика `ES8311`, `ESP-AFE` `AEC + NS + VAD`), локальным потоковым споттером `TFLite Micro` со сменными моделями слов активации без изменения разделов OTA, кольцевым пребуфером `500 мс`, единым автоматом активации (`spotter + follow-up 4 с по умолчанию`, `Tap-to-Talk` и задел под «Живой созвон»), разделением мягкого приглушения (*audio ducking*) и мгновенного перебивания быстрее `80 мс` с отчётом `playedMs`, локальными звуками ожидания и двусторонним потоком `20 мс` кадров по `WSS` одновременно с 3D-анимацией персонажа в PSRAM (при сохранении текстовых экранов чатов на демонстрационных моках в Итерации 1).

Для FR-010 объявить `server_wait_cue_v1` в обоих вариантах `voice.hello`. При подтверждении конца текущего хода с `serverWaitCue: true` снять флаг `wait_cue_armed` этого хода. Для запасной реакции использовать существующую команду `voice.wait.cue`. Проверить старый и новый режимы, ручное завершение и отложенные сообщения с чужим идентификатором.

Для FR-015 и FR-016 синхронно обновлять живое кольцо `rel_q2_history` и две гистограммы хвоста в 32 кадра на каждом `20 мс` кадре без очереди сырых PCM-кадров, отсекать остаточное эхо динамика относительно огибающей `ref_rms` (`clean_rms >= 250` и `clean_rms >= 0.25 * ref_rms`), сохранять максимумы для ретроспективной проверки и формировать тензор `int8` только при фактическом вызове графа на `Core 0` с `preferred_scratch_buf` во внутренней SRAM и PIE SIMD `mult8_1x1` для входных `H×1` свёрток (освободив внутреннюю `DIRAM` выносом неиспользуемых `.bss`-таблиц `libnsnet3` в `.ext_ram.bss` через `linker.lf`, а `Core 0` — двойным DMA-буфером экрана и семафорным `flush_wait_cb`). Времена измерять монотонным таймером в задачах захвата и классификации, суммировать отдельно от статистики хода и передавать в диагностике попытки. Проверять на хосте совпадение входов графа и решений, на BOX — частоту кадров и нулевые потери в непрерывном `SPEAK`.

Для FR-007 и SC-002 сборка по умолчанию допускает голосовое перебивание только по имени. Опция `CONFIG_NEARIC_VOICE_SOFT_BARGE` в `firmware/main/Kconfig.projbuild` возвращает запуск фонового хода в `voice_stream_client.c`. Обе сборки используют один споттер и один протокол. Тесты клиента выполняются в обоих режимах. Уровни эхоподавления, окно продолжения и определение конца реплики на сервисе от этой опции не зависят.

Для FR-014 задача плеера синтезирует три сигнала порциями в существующем буфере вывода. Сигнал начала диктовки следует за постановкой пребуфера в очередь, обратная пара нот отмечает завершение ввода. Сигнал ответа предшествует первому непустому фрагменту хода после обычной буферизации, без изменения PCM сервиса и `playedMs`. Все три проходят через общий тракт громкости и опоры AEC. Проверки на хосте охватывают отсчёты, переходы автомата и вывод на заглушку ЦАП.

## Technical Context

**Language/Version**: C11, `ESP-IDF v5.5.6`

**Primary Dependencies**: `espressif/esp-box-3 == 3.2.1` (`ES8311` + `ES7210`), `espressif/esp-sr` (`ESP-AFE`: `AEC`, `NS`, `VAD`), `espressif/esp-tflite-micro` (потоковый `int8` споттер `microWakeWord`), `espressif/esp_websocket_client` поверх `mbedTLS`, `lvgl/lvgl == 9.4.0`, `esphome/libsodium == 1.10021.12`

**Storage**: Существующий раздел NVS `nearic_cfg` (метаданные активного слова активации, `SHA-256`, режим активации) + два A/B-слота по `128 КиБ` в свободной хвостовой области Flash `0xE20000..0xE60000` (регистрируемой через `esp_partition_register_external` без изменения `firmware/partitions.csv`) + встроенная резервная модель `Nearic | Ниарик` и клипы ожидания `WaitingClip` в `.rodata`

**Testing**: Модульные и контрактные C11-тесты на хосте (`tests/firmware/test_voice_*.c`), проверки процесса Spec Kit (`tests/process/`), целевая сборка `idf.py build` и акустическая приёмка на физическом `ESP32-S3-BOX-3B` по [quickstart.md](quickstart.md)

**Target Platform**: `ESP32-S3-BOX-3B` (`esp32s3`, 2× Xtensa LX7 @ 240 МГц, `16 МиБ` Flash, `16 МиБ` Octal PSRAM @ 80 МГц, дисплей `320×240`)

**Project Type**: Встраиваемая прошивка физического устройства (`firmware`) с модульными тестами на хосте

**Performance Goals**: Сброс локального буфера динамика при `barge-in` `< 80 мс` (полный акустический цикл `< 250 мс`); горячая загрузка и переключение модели споттера `< 1 с` без перезагрузки; локальный отклик ожидания ровно на `700 мс` при паузе агента; плавная работа 3D-героя (`25–30 FPS`) параллельно с дуплексным аудио `16 кГц` (`20 мс` кадры)

**Constraints**: `0 байт` аудио с микрофонов в сеть до подтверждённой активации (`FR-001`); сохранение таблицы разделов `firmware/partitions.csv` (`ota_0`/`ota_1` по `7 МиБ`) и штатного отката OTA (`FR-004`); изоляция бюджета внутренней `DIRAM` за счёт размещения крупных кольцевых буферов (`preroll`, `ref_ring`), арены и буферов `TFLite Micro` и обычных динамических выделений `>= 4 КБ` во внешней Octal PSRAM с предпочтением PSRAM для стеков передачи WSS и вывода AFE (`FR-013`), а также опциональность споттера с раздельной публикацией `voice_duplex_v1` / `wake_word_hotswap_tflite_v1` и диагностики `voiceInitStatus` в `/device/v1/sync` (`FR-004`, `FR-012`); суммарный бюджет PSRAM голосового ядра и 3D-героя `~3,2 МиБ` из `16 МиБ`; текстовые экраны чатов/сессий на дисплее `320×240` в Итерации 1 остаются на моках (`demo_ui.c`)

**Scale/Scope**: 1 целевая аппаратная ревизия (`BOX-3B`), 5 стартовых независимых от диктора слов активации (`nearic`, `claw`, `claude`, `codex`, `tamagent`), непрерывные сессии `30+` последовательных голосовых ходов без перезагрузок

## Constitution Check

*GATE: Must pass before Phase 0 research. Re-check after Phase 1 design.*

- **I. Агент и адресованный разговор — PASS**: Голосовой поток `WSS` передаёт речь в привязанный сервисом разговор владельца; устройство не содержит собственной разговорной LLM-логики и поддерживает инициативу как владельца, так и агента.
- **II. Физическое устройство и доступные возможности — PASS**: Приёмка строится на реальном `ESP32-S3-BOX-3B` ([quickstart.md](quickstart.md)); прошивка явно сообщает сервису фактические голосовые `capabilities` и ревизию активного слова активации в `voice.hello` и `/device/v1/sync`; соединение `WSS` идёт напрямую из сети устройства в `Nearic Service` без обязательного локального моста в одной LAN.
- **III. Экран и обновляемая прошивка — PASS**: Разметка `firmware/partitions.csv`, подпись образов и безопасный откат OTA полностью сохраняются; перезагрузка для OTA блокируется (`otaLocked = true`) на время активного диалога и окна `follow_up`; архитектура экрана не блокирует будущий HTML/CSS/JS-слой с токенами Nearic.
- **IV. Явные состояния и разделение доступа — PASS**: Автомат `PresenceStateMachine` строго различает покой (`sleep`), захват (`listen`), ожидание (`work`), реальное воспроизведение с позицией `playedMs` (`speak`), перебивание и обрыв канала (`offline`); аутентификация использует только отзываемый доступ устройства `device_access` без ключей STT/TTS и токенов агента; записи речи и секреты исключены из репозитория и логов.
- **V. Согласованная итерация и Living Spec — PASS**: Скоуп Итерации 1 (включая пятёрку слов активации и моки текстовых чатов) согласован с владельцем в [spec.md](spec.md), а ключевые архитектурные решения закреплены в [ADR 0003](../../docs/decisions/0003-voice-core.md).
- **VI. Проверяемый результат — PASS**: Проектирование следует `speckit` + `project:nearic-quality` с контрактными проверками на хосте, анализом согласованности до кода и отдельной аппаратной верификацией на `BOX-3B`.

*Повторная проверка после Phase 1 (`research.md`, `data-model.md`, `contracts/device-voice-stream.md`, `quickstart.md`)*: **PASS** — нарушений принципов Конституции нет, таблица `Complexity Tracking` не требует исключений.

## Project Structure

### Documentation (this feature)

```text
specs/003-voice-core/
├── plan.md                              # Архитектурный план реализации
├── research.md                          # Решения Phase 0 (AFE, TFLite Micro, A/B слоты, WSS, бюджет PSRAM)
├── data-model.md                        # Канонические сущности, поля с ограничениями и автомат состояний
├── quickstart.md                        # Модульные проверки на хосте и акустическая приёмка на BOX-3B
├── contracts/
│   └── device-voice-stream.md           # Протокол WSS (20 мс кадры + JSON управление) и HTTPS-загрузка моделей
└── tasks.md                             # Пошаговый список задач ($speckit-tasks)

docs/decisions/
└── 0003-voice-core.md                   # Долгоживущий ADR голосового ядра прошивки
```

### Source Code (repository root)

```text
firmware/
├── CMakeLists.txt
├── partitions.csv                       # Без изменений (сохранение совместимости OTA)
├── sdkconfig.defaults                   # Конфигурация PSRAM, ESP-AFE, TFLite Micro и WebSocket TLS
└── main/
    ├── CMakeLists.txt
    ├── idf_component.yml                # Зависимости esp-sr, esp-tflite-micro, esp_websocket_client
    ├── audio_duplex.c                   # Полнодуплексный I2S (ES8311 + ES7210) и конвейер ESP-AFE (AEC/NS/VAD)
    ├── audio_duplex.h
    ├── audio_player.c                   # Старт 240 мс, восстановление 60 мс, ducking, сброс буфера < 80 мс и счётчик playedMs
    ├── audio_player.h
    ├── voice_preroll.c                  # Кольцевой PCM-пребуфер 500..1800 мс в PSRAM
    ├── voice_preroll.h
    ├── wake_spotter.c                   # Инференс TFLite Micro (microWakeWord int8) и горячая подмена модели
    ├── wake_spotter.h
    ├── wake_word_store.c                # Встроенный резерв nearic + A/B Flash-слоты 0xE20000 + SHA-256 + NVS
    ├── wake_word_store.h
    ├── voice_waiting_clips.c            # Локальные клипы реакции ожидания 700 мс (WaitingClip)
    ├── voice_waiting_clips.h
    ├── voice_presence.c                 # Единый конечный автомат PresenceStateMachine и VoiceTurnState
    ├── voice_presence.h
    ├── voice_stream_wire.c              # Кодирование/декодирование 8-байтовых бинарных кадров 20 мс и JSON-событий
    ├── voice_stream_wire.h
    ├── voice_stream_client.c            # Постоянный клиент WSS с авторизацией device_access и реконнектом
    ├── voice_stream_client.h
    ├── demo_ui.c                        # Привязка Tap-to-Talk, поз 3D-героя и VoiceBar (чаты остаются на моках)
    ├── hero_player.c                    # Синхронизация поз sleep/listen/work/speak/offline с PresenceStateMachine
    ├── service_sync.c                   # Публикация голосовых capabilities, activeWakeWord и блокировки otaLocked
    └── models/
        └── wake_nearic_default.tflite   # Встроенная базовая модель по умолчанию «Nearic | Ниарик» (~60 КБ)

tests/
├── firmware/
│   ├── stubs/                           # Заглушки ESP-IDF/кодеков для детерминированных хост-тестов
│   ├── test_voice_preroll.c             # Тесты кольцевого пребуфера >= 500 мс
│   ├── test_wake_word_store.c           # Тесты проверки SHA-256, A/B-слотов, отката и отложенной смены
│   ├── test_voice_presence.c            # Тесты переходов автомата, follow-up 7–10 с, таймера 700 мс и otaLocked
│   └── test_voice_stream_wire.c         # Контрактные тесты 20 мс кадров, ducking, barge-in и отчёта playedMs
└── process/                             # Тесты целостности Spec Kit workflows и состояния задач
```

**Structure Decision**: Голосовое ядро добавляется модульными C-компонентами внутри существующего `firmware/main/` с чётким разделением чистой логики протокола/автомата/хранилища (покрываемой быстрыми хост-тестами в `tests/firmware/`) и аппаратных адаптеров `ESP-AFE`/`I2S`/`TFLite Micro`/`WSS` для `ESP32-S3-BOX-3B`.

## Complexity Tracking

Нарушений Конституции нет.
