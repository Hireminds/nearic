# Tasks: Голосовое ядро и споттер устройства

**Input**: Design documents from `/specs/003-voice-core/`

**Prerequisites**: `plan.md`, `spec.md`, `research.md`, `data-model.md`, `contracts/device-voice-stream.md`, `quickstart.md`

**Tests**: Каждая задача включает детерминированные модульные/контрактные C11-проверки на хосте (`tests/firmware/`), а финальная задача фиксирует акустическую и ресурсную приёмку на физическом `ESP32-S3-BOX-3B` в соответствии с Конституцией (`Принцип II`, `Принцип VI`).

**Organization**: Задачи сгруппированы по фазам и пользовательским историям (`US1..US4`), снабжены якорями `### T001..T013` для прямой привязки из Linear и допускают независимую проверку каждого инкремента.

## Format: `[ID] [P?] [Story] Description`

- **[P]**: Можно выполнять параллельно (разные файлы, нет блокирующих зависимостей)
- **[Story]**: Принадлежность пользовательской истории (`[US1]`, `[US2]`, `[US3]`, `[US4]`)
- Каждая задача указывает точные пути файлов и канонические поля `data-model.md`

---

## Phase 1: Setup (Shared Infrastructure)

**Purpose**: Подключение компонентов `ESP-SR` (`ESP-AFE`), `esp-tflite-micro` и `esp_websocket_client` без изменения разметки `firmware/partitions.csv`.

### T001

- [x] T001 **Подключить компоненты `ESP-AFE`, `TFLite Micro` и `WebSocket` в сборку прошивки без переразметки OTA.** Обновить `firmware/main/idf_component.yml`, `firmware/sdkconfig.defaults`, `firmware/main/CMakeLists.txt` и подготовить базовые заглушки хост-тестов в `tests/firmware/stubs/voice_hal_stub.h`, сохранив таблицу `firmware/partitions.csv` (`ota_0` и `ota_1` по `7 МиБ`) неизменной.

---

## Phase 2: Foundational (Blocking Prerequisites)

**Purpose**: Постоянный синхронный полнодуплексный аудио-тракт `ES8311 + ES7210`, бинарный протокол `20 мс` кадров `WSS` и каркас автомата присутствия.

### T002

- [x] T002 **Реализовать полнодуплексный аудио-тракт `ES8311 + ES7210` с `ESP-AFE`, бинарный транспорт `WSS` (`20 мс`) и блокировку OTA.** Создать `firmware/main/audio_duplex.h`, `firmware/main/audio_duplex.c`, `firmware/main/voice_stream_wire.h`, `firmware/main/voice_stream_wire.c`, `firmware/main/voice_stream_client.h`, `firmware/main/voice_stream_client.c`, `firmware/main/voice_presence.h` и `firmware/main/voice_presence.c` по `contracts/device-voice-stream.md` и согласно `data-model.md` для `PresenceStateMachine.state`, `PresenceStateMachine.wssConnected`, `PresenceStateMachine.otaLocked`, `VoiceTurnState.turnId`, `VoiceTurnState.txSeq`, `VoiceTurnState.playbackStreamId`, `VoiceTurnState.outcome`.

**Checkpoint**: Дуплексный `I2S`/`ESP-AFE` на Ядре 1, защищённый поток `WSS` с `device_access` и каркас автомата присутствия готовы.

---

## Phase 3: User Story 1 - Пробуждение голосом, касанием и живое продолжение диалога (Priority: P1) 🎯 MVP

**Goal**: Локальное круглосуточное пробуждение (`0 байт` в сеть в покое), сохранение первых слогов через кольцевой пребуфер `500 мс`, окно продолжения диалога `3 с` по умолчанию без повтора имени и режим `Tap-to-Talk` (с резервом состояния `live_call` под Итерацию 2).

**Independent Test**: На `BOX-3B` подтвердить отсутствие исходящих аудио-кадров в `sleep`, слитное произнесение имени активации с запросом на `1,5 м`, продолжение диалога в окне `3 с` по умолчанию и запуск/остановку касанием экрана.

### T003

- [x] T003 [P] [US1] **Реализовать кольцевой PCM-пребуфер `500 мс` в PSRAM и локальный потоковый споттер `TFLite Micro`.** Создать `firmware/main/voice_preroll.h`, `firmware/main/voice_preroll.c`, `firmware/main/wake_spotter.h`, `firmware/main/wake_spotter.c`, встроенную резервную модель по умолчанию `firmware/main/models/wake_nearic_default.tflite` (**«Nearic | Ниарик»**) и модульные хост-тесты в `tests/firmware/test_voice_preroll.c` согласно `data-model.md` для `VoiceTurnState.prerollMs`, `WakeWordModel.thresholdScaled`.

### T004

- [x] T004 [US1] **Реализовать режимы активации со споттером, окном `follow_up` (`3 с` по умолчанию) и касанием `Tap-to-Talk`.** Расширить `firmware/main/voice_presence.c`, привязать жест `Tap-to-Talk` на экране персонажа в `firmware/main/demo_ui.c` (сохраняя текстовые экраны чатов и сессий на демонстрационных моках в Итерации 1) и покрыть переходы хост-тестами в `tests/firmware/test_voice_presence.c` согласно `data-model.md` для `PresenceStateMachine.activationMode`, `PresenceStateMachine.followUpWindowMs`, `VoiceTurnState.triggerSource`.

### T009

- [x] T009 [US1] **Изолировать бюджет внутренней памяти `DIRAM` в PSRAM, сделать споттер `TFLite Micro` нефатальным и публиковать диагностику старта `voiceInitStatus`.** Обновить `firmware/sdkconfig.defaults` и `firmware/sdkconfig` (`CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=4096`, `CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY=y`), перенести кольцевой референс `ref_ring` и структуры споттера во внешнюю PSRAM в `firmware/main/audio_duplex.c`, `firmware/main/wake_spotter.c` и `firmware/main/voice_stream_client.c`, обеспечить резервный старт микрофонного тракта `ESP-AFE` и независимую работу `Tap-to-Talk` / `Follow-up` / `WSS` при деградации споттера, раздельно рекламировать `voice_duplex_v1` и `wake_word_hotswap_tflite_v1` и передавать `voiceInitStatus` (`state`, `stage`, `errCode`, `freeInternalBytes`) в `firmware/main/service_runtime.c` и `firmware/main/service_sync.c` с покрытием хост-тестами в `tests/firmware/`.

**Checkpoint**: Устройство пробуждается голосом и касанием без потери первых слогов и поддерживает живое продолжение беседы `3 с` по умолчанию.

---

## Phase 4: User Story 2 - Горячая смена слова активации без перепрошивки (Priority: P1)

**Goal**: Загрузка по HTTPS, проверка `SHA-256`, хранение во внешних A/B-слотах Flash (`0xE20000..0xE60000`) и горячее переключение между пятью стартовыми словами (**«Nearic | Ниарик»**, **«Claw»**, **«Claude»**, **«Codex»**, **«Тамагент»**) быстрее `1 с` без перезагрузки и без правки `partitions.csv`.

**Independent Test**: Переключить слово активации с «Nearic | Ниарик» на «Тамагент» и «Claw», проверить подмену `< 1 с` без перезагрузки, откат при неверном `SHA-256` и сохранение после отключения питания.

### T005

- [x] T005 [US2] **Реализовать A/B-хранилище моделей споттера во внешней области Flash (`0xE20000`) и горячую подмену слова активации быстрее `1 с`.** Создать `firmware/main/wake_word_store.h`, `firmware/main/wake_word_store.c`, интегрировать HTTPS-загрузку и отложенную подмену при активном ходе в `firmware/main/wake_spotter.c` и `firmware/main/voice_stream_client.c`, публиковать голосовые `capabilities` и активную модель в `firmware/main/service_sync.c` и `firmware/main/service_runtime.c`, покрыть хост-тестами в `tests/firmware/test_wake_word_store.c` согласно `data-model.md` для `WakeWordModel.wordId`, `WakeWordModel.displayName`, `WakeWordModel.version`, `WakeWordModel.sha256`, `WakeWordModel.weightsSize`, `WakeWordModel.slotIndex`, `WakeWordModel.stagedPending`.

**Checkpoint**: Любое из пяти стартовых имён активации применяется на лету без перепрошивки и сохраняется между перезапусками.

---

## Phase 5: User Story 3 - Одновременная речь, поддакивание и мгновенное перебивание (Priority: P1)

**Goal**: Сохранение громкости при поддакивании и прекращение звука динамика быстрее `80 мс` после подтверждения перебивания с передачей сервису точной прозвучавшей длительности `playedMs`.

**Independent Test**: На рабочей громкости проверить `0` самопрерываний за `1 час`, сохранение громкости на коротком «угу» и тишину в динамике `< 80 мс` при перебивании с отчётом `playedMs`.

### T006

- [x] T006 [US3] **Реализовать потоковый вывод `60 мс`, плавный *audio ducking*, сброс буфера динамика быстрее `80 мс` и отчёт `playedMs` при `Barge-in`.** Доработать `firmware/main/audio_player.h`, `firmware/main/audio_player.c`, `firmware/main/voice_presence.c` и `firmware/main/voice_stream_client.c`, добавить контрактные хост-тесты в `tests/firmware/test_voice_stream_wire.c` согласно `data-model.md` для `PresenceStateMachine.duckGainPermille`, `VoiceTurnState.playedMs`, `VoiceTurnState.interruptedStreamId`, `VoiceTurnState.interruptedAtMs`.

### T016

- [x] T016 [US3] Для FR-007 и SC-002 поддерживать обе сборки с помощью опции в `firmware/main/Kconfig.projbuild`. Проверять оба режима в `tests/firmware/test_voice_stream_client.c` и `.github/workflows/firmware-ci.yml`. См. [проверку на устройстве](quickstart.md).

### T017

- [x] T017 [US3] Для FR-015 и FR-016 сократить работу при подготовке входов споттера в `firmware/main/wake_spotter.c`, добавить замеры очереди и этапов обработки в `audio_duplex.c`, `voice_stream_client.c` и `voice_stream_wire.c`. Проверить неизменность тензоров и срабатываний, включение диагностики и её истечение в `tests/firmware/`. Обновить [сценарий сравнения на BOX](quickstart.md).

Для `0.1.2-rc.65` в рамках T004 и T016 включить мягкое перебивание по умолчанию в `firmware/main/Kconfig.projbuild` и `firmware/sdkconfig.defaults`. По FR-003 и FR-007 учитывать фон комнаты в `firmware/main/voice_audio.h` и `firmware/main/voice_stream_client.c`. Проверить пороги и переходы между тишиной, шумом и речью в `tests/firmware/test_voice_audio.c` и `tests/firmware/test_voice_stream_client.c`.

**Checkpoint**: Установившийся шум не открывает ход. При встречной речи стандартная сборка открывает фоновый ход, сборка с отключённой опцией ждёт имени. При срабатывании споттера обе сборки сохраняют позицию воспроизведения.

---

## Phase 6: User Story 4 - Реакция ожидания в паузах, синхронизация 3D-персонажа и явные состояния связи (Priority: P2)

**Goal**: Локальная невербальная звуковая реакция персонажа при паузе размышления агента свыше `350 мс`, синхронные позы 3D-героя и `VoiceBar` без просадки анимации и честная индикация потери связи (`offline`).

**Independent Test**: При настройках по умолчанию проверить отмену клипа ожидания при ответе `< 350 мс`, запуск клипа ровно на `350 мс` при долгой задаче, индикацию `offline` при обрыве сети и `30+` последовательных ходов с 3D-персонажем.

### T007

- [x] T007 [US4] **Встроить локальные клипы реакции ожидания по таймеру `350 мс` и синхронизировать 3D-персонажа, `VoiceBar` и индикацию `offline`.** Создать `firmware/main/voice_waiting_clips.h` и `firmware/main/voice_waiting_clips.c`, подключить таймер `350 мс` в `firmware/main/voice_presence.c` и синхронизацию поз/амплитуды/громкости в `firmware/main/hero_player.c`, `firmware/main/demo_ui.c` и `firmware/main/main.c` согласно `data-model.md` для `WaitingClip.clipId`, `WaitingClip.sampleRateHz`, `WaitingClip.durationMs`, `WaitingClip.loopable`, `PresenceStateMachine.waitCueDelayMs`.

### T018

- [x] T018 [US4] Для FR-010 передавать управление первой реакцией сервису по запросу в `firmware/main/voice_stream_wire.c` и `firmware/main/voice_stream_client.c`. Проверить отключение таймера на один ход, явный запасной клип и совместимость в `tests/firmware/test_voice_stream_wire.c` и `tests/firmware/test_voice_stream_client.c`.

### T010

- [x] T010 [US1] [US4] **Добавить сигналы начала диктовки и ответа по FR-014.** После T004, T006 и T007 реализовать синтез в `firmware/main/voice_earcon.c`, запуск в `firmware/main/voice_stream_client.c` и вывод с опорой AEC в `firmware/main/audio_player.c` и `firmware/main/audio_duplex.c`. Сохранить правила `data-model.md` для `VoiceTurnState.triggerSource`, `VoiceTurnState.turnId` и `VoiceTurnState.playedMs`. Проверить форму сигналов, переходы и непрерывность PCM в `tests/firmware/`, описать проверку SC-006 в `quickstart.md`.

### T011

- [X] T011 [US1] **Освободить внутреннюю SRAM, сделать OTA неблокирующей для интерфейса и не уводить с главного экрана при недоступном голосовом канале.** Снизить `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL` до `512` в `firmware/sdkconfig.defaults`, чтобы обычные выделения больше `512` байт размещались в PSRAM, а DMA, Wi-Fi и мелкие структуры оставались во внутренней SRAM. В `firmware/main/update.c` открывать слот через `OTA_WITH_SEQUENTIAL_WRITES` вместо стирания всего слота, писать посекторно по `4 КиБ` и уступать процессор каждые `16 КиБ`, сохранив проверки размера, выравнивания, SHA-256 и подписи. В `firmware/main/service_runtime.c` закрывать голосовой `WSS` перед загрузкой образа, не открывать его повторно и не ждать долгий опрос перед активацией подготовленного образа. В `firmware/main/demo_ui.c` касание героя при доступном голосовом ядре не переключает экран сессий, даже если голосовой канал переподключается. Покрыть отключение голосового канала, блокировку активным ходом и отказ от долгого опроса в `tests/firmware/test_service_runtime.c`.

### T012

- [X] T012 [US1] [US4] **Добавить двухнотные сигналы микрофона, сохранить вступление перед работой с документом и снизить нагрузку на PSRAM.** После T010 и T011 реализовать FR-010, FR-013 и FR-014 в `firmware/main/voice_earcon.c`, `firmware/main/audio_player.c`, `firmware/main/voice_stream_client.c`, `firmware/main/audio_duplex.c` и `firmware/main/voice_stream_wire.c`. Сохранить правила `data-model.md` для `PresenceStateMachine.state`, `VoiceTurnState.playbackStreamId` и `VoiceTurnState.playedMs`. Проверить сигналы, переходы и поля `boot` в `tests/firmware/`, дополнить `quickstart.md` и `docs/architecture/voice-core.md`.

### T013

- [X] T013 [US1] [US4] **Сохранить запас SRAM для Wi-Fi, исключить ложные разрывы WSS во время ответа и восстановить захват после аппаратного Mute.** Перенести стеки вывода AFE и передачи WSS в PSRAM с резервом в SRAM, отключить модемный сон, расширить буферы TCP и WSS, выделить 5 с на запись в сокет без холостой блокировки управления, исключить отправку осиротевших кадров захвата в `SPEAK` и доигрывать принятую до EOF речь при переподключении. Восстанавливать ES7210 по I2C без остановки I2S, включая старт с Mute. Проверить автомат, размещение стеков и [диагностику WSS](contracts/device-voice-stream.md) в `tests/firmware/`.

### T014

- [X] T014 [US1] [US2] [US3] **Изолировать вычисления споттера от приёма аудио WSS, стабилизировать дальний приём и перебивание и устранить заикания на ретрансмитах Wi-Fi.** Включить рабочую частоту `240 МГц` и оптимизацию производительности `-O2` в `firmware/sdkconfig.defaults`, сохранив внутреннюю SRAM для Wi-Fi и AFE. Вынести оценку и перезагрузку TFLite Micro под отдельный мьютекс `spotter_lock` вне `voice_lock` в `firmware/main/voice_stream_client.c`. В `firmware/main/wake_spotter.c` вести поканальную оценку шума по 40 мел-полосам с заморозкой роста при активном динамике, нормализовать динамический диапазон окна для речи на расстоянии `1,5–2,5 м` и оценивать граф на каждом прошедшем фильтры речевом кадре `20 мс` (`stride = 1`, включая нечётные кадры). Увеличить буфер старта потока до `300 мс` и буфер восстановления после опустошения до `400 мс` в `firmware/main/voice_audio.h`. Обновить резервную модель по умолчанию и модульные проверки в `tests/firmware/`.

### T015

- [X] T015 [US1] [US2] **Стабилизировать срабатывание споттера в шумном помещении и после вступительных обращений перед словом активации.** В `firmware/main/wake_spotter.c` добавить четырёхблочную оценку шумовой полки Minimum Statistics (`4 × 15 кадров = 1,20 с`) для адаптации к выросшему фоновому шуму помещения при непрерывно активном VAD без разморозки при активном динамике, измерять контраст и устойчивую 60-миллисекундную формантную энергию (`>= +4,0 дБ`) по хвостовым 32 кадрам (`640 мс`) окна и подтверждать срабатывание с гистерезисом (`thr - 8`, допуск одного промежуточного кадра `20 мс`). Обновить встроенную резервную модель `nearic@1.0.3` со сглаженным откликом на соседних кадрах `20 мс` и модульные тесты в `tests/firmware/test_wake_spotter.c` и `tests/firmware/test_wake_word_store.c`.

В `0.1.2-rc.39` для T015 реализованы также следующие изменения.

- В `wake_spotter_tflm.cc` и `wake_spotter.c` окно выбирается по входу модели в пределах `32..64` кадров. Для `1.x` это `49×40` (`980 мс`), для `2.x` — `64×40` (`1280 мс`). Арена занимает `96 КиБ` в Octal PSRAM, пакет весов — до `120 КиБ`.
- В `voice_stream_client.c` и `voice_stream_wire.c` сервис управляет диагностикой без перепрошивки через `voice.spotter.diag` (`enabled`, `ttlSec`) и `spotterDiagTtlSec` в `voice.ready`. По умолчанию она выключена (`0 байт` дополнительного трафика). При включении `voice.diag` с `event: "spotter_attempt"` передаёт `triggered`, `peakScore`, `secondScore`, `threshold`, `speechMs`, `evalFrames`, `sustPeakQ2`, `cleanRms`, `cleanPeak`, `speakerActive`.
- В `0.1.2-rc.40` приёмная задача `esp_websocket_client` (`+6`), `LVGL` (`+4`) и `nearic_service` (`+3`) закреплены за `Core 0`, а споттер получил адаптивный шаг.

Для `0.1.2-rc.44` уточнены проверки существующих задач.

- T004 — проверить тихое окно `follow_up` (`2000..10000 мс`, по умолчанию `3000 мс`), защиту от эха по `state_entered_ms` в первые `500 мс`, подтверждение речи за 10 кадров с одним допустимым пропуском и немедленный выход в `sleep` при `Mute`.
- T007 — проверить `waitCueDelayMs` на границах `200..1500 мс` и при значении по умолчанию `350 мс`.
- T010 и T012 — проверить по FR-014 обе квинты без приглушения, остановку с `VoiceBar`, бесшумную отмену автоматического хода и неизменный вводный тон ответа.
- T015 — проверить сокращение шага при активном динамике с `60 мс` до `40 мс` (`stride = 2`, как в фоне), мгновенный переход на `20 мс` и допроверку пропущенных кадров из `rel_q2_history`.

**Checkpoint**: Все 4 пользовательские истории работают совместно с 3D-героем в рамках бюджета PSRAM (`~3,2 МиБ / 16 МиБ`).

---

## Phase 7: Polish & Cross-Cutting Concerns

**Purpose**: Сквозная программная и аппаратная приёмка на `ESP32-S3-BOX-3B`.

### T008

- [ ] T008 **Обновить документацию прошивки и провести аппаратную приёмку `SC-001..SC-005` на физическом `ESP32-S3-BOX-3B`.** Обновить навигацию в `README.md`, выполнить полный прогон модульных тестов `tests/firmware/`, целевую сборку `idf.py build` и акустические/ресурсные проверки (`1 час` тишины от самопрерываний, смена 5 слов активации `< 1 с`, `barge-in < 80 мс`, `30+` ходов подряд) по `specs/003-voice-core/quickstart.md`.

---

## Dependencies & Execution Order

- **T001 (Setup)** -> **T002 (Foundational)** блокируют пользовательские истории `T003..T007`.
- **T003 (`[P] [US1]`)** и подготовка хранилища **T005 (`[US2]`)** могут выполняться параллельно после `T002`.
- **T004 (`[US1]`)** зависит от `T002` и `T003`.
- **T006 (`[US3]`)** зависит от `T002` и пребуфера `T003`.
- **T007 (`[US4]`)** интегрирует состояния `T004` и `T006`.
- **T008 (Polish & Hardware Acceptance)** завершает итерацию после `T003..T007` совместно с сервисом и коннекторами.

## Parallel Example

```bash
Task: "T003 [P] [US1] Реализовать кольцевой PCM-пребуфер 500 мс и локальный потоковый споттер TFLite Micro"
Task: "T005 [US2] Реализовать A/B-хранилище моделей споттера во внешней области Flash (0xE20000)"
```

## Implementation Strategy

1. **MVP (`T001..T004`)**: Дуплексный `I2S`/`ESP-AFE`, поток `WSS 20 мс`, базовый споттер «Nearic | Ниарик» с пребуфером `500 мс`, окно `3 с` по умолчанию и `Tap-to-Talk`.
2. **Индивидуальность и живой дуплекс (`T005..T007`)**: Горячая смена пятёрки слов активации без OTA, *ducking* и *barge-in* `< 80 мс` с `playedMs`, реакция ожидания `350 мс` и синхронизация 3D-героя.
3. **Аппаратная приёмка (`T008`)**: Подтверждение всех метрик `SC-001..SC-005` на реальном `BOX-3B`.
