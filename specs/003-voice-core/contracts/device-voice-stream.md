# Контракт потокового голосового канала и смены модели споттера (`BOX ↔ Nearic Service`)

**Фича**: [spec.md](../spec.md) · **Модель данных**: [data-model.md](../data-model.md) · **Связанный сервис**: `nearic-service` (`specs/005-voice-channel/contracts/voice-gateway.md`)

## 1. Защищённый дуплексный транспорт `WSS`

- **Endpoint**: `wss://<service-host>/device/v1/voice/stream`
- **Аутентификация**: существующий отзываемый токен доступа устройства из `device_access` (`Authorization: Bearer <deviceAccessToken>`) с проверкой серверного TLS-сертификата и синхронизированных часов (`clock_sync`). Устройство никогда не хранит и не получает ключи провайдеров STT/TTS или токены агента.
- **Keepalive и восстановление**: WebSocket `ping/pong` каждые `15 с`; при отсутствии `pong` более `12 с` соединение закрывается, автомат переходит в `offline` и запускает экспоненциальный переподъём `500 мс .. 10 с` с джиттером.

---

## 2. Бинарные аудио-кадры (`20 мс`)

В обоих направлениях бинарный кадр WebSocket несёт `8`-байтовый заголовок фиксированной длины (little-endian) и полезную аудио-нагрузку ровно за `20 мс`:

| Смещение | Размер | Поле | Описание |
|---|---|---|---|
| `0` | `1 B` | `direction_flags` | Бит `0`: `0` = `uplink` (`BOX -> Service`), `1` = `downlink` (`Service -> BOX`); Бит `1`: `1` = кадр из кольцевого пребуфера `500 мс`; Бит `2`: `1` = финальный кадр потока (`eof`). |
| `1` | `1 B` | `codec_id` | `0x01` = `pcm_s16le_16k` (`640` байт, базовый обязательный кодек Итерации 1); `0x02` = `opus_16k` (опциональное согласование). |
| `2..3` | `2 B` | `turn_slot` | Младший 16-битный идентификатор текущего хода / `playbackStreamId` для мгновенной фильтрации устаревших пакетов после `barge-in`. |
| `4..7` | `4 B` | `seq` | Монотонный номер `20 мс` кадра (`0, 1, 2, ...`). |
| `8..N` | `640 B` (PCM) | `payload` | `320` моно-отсчётов `int16_t` (`16 кГц`) после локального `ESP-AFE` (`AEC + NS`) для `uplink` либо синтезированный голос ответа для `downlink`. |

**Правило приватности (`FR-001`)**: Пока `PresenceStateMachine.state` равен `sleep` или `offline`, устройство отправляет `0` бинарных `uplink`-кадров.

---

## 3. Текстовые JSON-кадры управления (`WSS`)

### 3.1. Рукопожатие и возможности (`BOX -> Service`: `voice.hello`)

Отправляется сразу после открытия `WSS`:

```json
{
  "type": "voice.hello",
  "protocolVersion": 1,
  "capabilities": [
    "voice_duplex_v1",
    "afe_aec_2mic_es7210",
    "wake_word_hotswap_tflite_v1",
    "barge_in_80ms",
    "local_wait_cues_v1"
  ],
  "codecs": ["pcm_s16le_16k"],
  "activeWakeWord": {
    "wordId": "nearic",
    "version": "1.0.0",
    "sha256": "3b9c8d2a4f1e6b7c8d9e0f1a2b3c4d5e6f7a8b9c0d1e2f3a4b5c6d7e8f9a0b1c"
  },
  "activationMode": "spotter_followup",
  "volumePercent": 65
}
```

### 3.2. Конфигурация сессии и назначенное слово активации (`Service -> BOX`: `voice.ready` / `voice.wake_word.assign`)

```json
{
  "type": "voice.ready",
  "codec": "pcm_s16le_16k",
  "followUpWindowMs": 3000,
  "waitCueDelayMs": 350,
  "desiredWakeWord": {
    "wordId": "tamagent",
    "displayName": "Тамагент",
    "version": "1.0.0",
    "sha256": "8f14e45fceea167a5a36dedd4bea25438f14e45fceea167a5a36dedd4bea2543",
    "sizeBytes": 61440,
    "downloadPath": "/device/v1/voice/wake-words/tamagent/1.0.0.tflite",
    "thresholdScaled": 82
  }
}
```

В `0.1.2-rc.44` устройство должно принимать `followUpWindowMs` в пределах `2000..10000 мс` и `waitCueDelayMs` в пределах `200..1500 мс`. В примере указаны значения по умолчанию. Диапазон задержки действует также для `voice.turn.eou`.

Если `desiredWakeWord.wordId` или `sha256` отличается от активного `WakeWordModel`, устройство скачивает пакет по HTTPS (`GET <downloadPath>`), сверяет `SHA-256` и размер `8192..122880` байт, сохраняет в свободный A/B-слот и применяет сразу (в `sleep`) либо по завершении текущего хода (`stagedPending = true`), подтверждая кадром `voice.wake_word.activated`.

### 3.3. Старт реплики или голосового перебивания (`BOX -> Service`: `voice.turn.start`)

Немедленно при срабатывании споттера, `tap_to_talk`, подтверждении речи в `follow_up` по [FR-003](../spec.md) или локальном `barge_in` устройство отправляет `voice.turn.start` (по которому сервис мгновенно прогревает STT, TTS и канал коннектора), а следом выгружает `25` бинарных кадров пребуфера (`500 мс`, флаг `bit 1 = 1`) и живой поток:

Пример жёсткого перебивания по имени в `0.1.2-rc.46`. BOX уже остановил ответ и передаёт позицию в `interrupted`.

```json
{
  "type": "voice.turn.start",
  "turnId": "<turnId>",
  "turnSlot": 14,
  "trigger": "barge_in",
  "prerollMs": 500,
  "wakeWordId": "tamagent",
  "interrupted": {
    "playbackStreamId": 13,
    "playedMs": 4180
  }
}
```

Для обычного старта из `sleep` или `follow_up` поле `interrupted` равно `null`.

При мягком перебивании в `spotter_followup` с включённым микрофоном BOX отправляет `voice.turn.start` с `trigger: "barge_in"` и `prerollMs: 500`. Поле `interrupted` **отсутствует**. В `speak` продолжается прежний поток ответа, параллельно BOX передаёт PCM после AEC кадрами по `20 мс`. Если срабатывает споттер, BOX локально сбрасывает звук примерно за `40 мс`, подаёт `listen` и продолжает тот же `turnId` в `listen` без второго `voice.turn.start`.

### 3.4. Реакция поддакивания, перебивания и воспроизведения (`Service <-> BOX`)

- **`Service -> BOX`: `voice.playback.duck`** — `{ "type": "voice.playback.duck", "playbackStreamId": 13, "gainPermille": 280, "holdMs": 450 }` — мягкое приглушение без сброса буфера при коротком подтверждении («угу», «понял»).
- **`Service -> BOX`: `voice.playback.stop`** — `{ "type": "voice.playback.stop", "playbackStreamId": 13, "reason": "barge_in" }` — сервис подтверждает обращение или команду остановки/паузы. BOX сбрасывает указанный поток быстрее `80 мс`, сообщает `voice.playback.progress` с фактическим `playedMs` и `finished: false` и продолжает фоновый ход в `listen`.
- **`Service -> BOX`: `voice.playback.start` / `voice.playback.end`** — открывает и завершает поток `downlink` с новым `playbackStreamId` (`turn_slot`). При приходе первого аудио-кадра устройство мгновенно останавливает локальный `WaitingClip` и переводит героя в `speak`. Необязательное `cue: true` помечает короткую системную реакцию ожидания: её можно перебить только именем или касанием. Пока BOX в `listen`, новый поток игнорируется.
- **`Service -> BOX`: `voice.turn.heard`** — `{ "type": "voice.turn.heard", "turnId": "..." }` — в фоновом `barge_in` распознаны настоящие слова (не эхо и не поддакивание). Если ответ доиграет раньше остановки, BOX продолжает этот ход в `listen`.
- **`BOX -> Service`: `voice.playback.progress`** — каждые `200 мс` во время `speak` и по завершении/остановке потока сообщает `{ "type": "voice.playback.progress", "playbackStreamId": 13, "playedMs": 4200, "finished": false }`, чтобы сервис точно знал последнее реально услышанное слово ответа (`FR-008`).
- **`Service -> BOX`: `voice.turn.eou`** — `{ "type": "voice.turn.eou", "turnId": "...", "waitCueDelayMs": 350 }` — подтверждает смысловой конец фразы владельца (`listen -> work`) и запускает локальный отсчёт `waitCueDelayMs` до `WaitingClip`.
- **`Service -> BOX`** — команда `voice.turn.document_work` включает `work_keys_loop` сразу или после EOF и вывода последнего кадра текущего вступления. Вступление считается промежуточным даже при `final: true` в `voice.playback.end`.

| Событие при фоновом захвате в `speak` | Действие BOX |
|---|---|
| `voice.turn.cancelled` для фонового `turnId` | Закрыть отправку, удалить неотправленный PCM этого хода, запретить мягкие попытки на `1200 мс`. Ответ продолжается без сигнала. |
| `voice.turn.eou` для фонового `turnId` | Подать `listen_end` и перейти сразу в `work` с таймером ожидания. |
| После конца потока доиграл последний кадр | Продолжить тот же ход в `listen` без открытия `follow_up`. |

Если за `voice.playback.stop` сразу следует `voice.turn.cancelled` для команды «стоп», BOX уже в `listen` и переходит в `sleep` с сигналом `listen_end`. В `listen` отмена `wake_word`, `barge_in` или `tap_to_talk` завершает диктовку со звуком. С `0.1.2-rc.49` отмена пустого или неадресованного `follow_up` и истечение окна без речи тоже сопровождаются сигналом `listen_end`. Открытие и истечение окна не создают `voice.turn.start`.

После одного слова активации сервис ждёт продолжения до `6 с`. Пустой ход `wake_word` и `tap_to_talk` закрывается через `7 с` от старта. Автоматический `follow_up` и мягкий `barge_in` без слов закрываются только после `1,5 с` тишины в микрофоне, но не раньше `3 с` и `3,5 с` от старта соответственно и не позже `8 с`. По промежуточному результату распознавания (`interim`) серверная проверка адресованности речи (DDSD) может отправить `voice.turn.cancelled` ещё во время захвата, до EOU.

Локальные сигналы диктовки и ответа не требуют сообщений WSS. В `playedMs` и
`interrupted.playedMs` входят только отсчёты ответа. До начала речи, включая
сигнал и паузу, позиция равна нулю.

### 3.5. Завершение ввода и диагностика (`BOX -> Service`)

При повторном касании в `listen` устройство ставит `voice.turn.audio_end` с `turnId`
в очередь после уже принятых кадров речи. Отмена хода по-прежнему удаляет неотправленную речь.

Кадры `voice.diag` содержат только поля верхнего уровня. Помимо `type` и `event`
разрешены следующие поля для каждого события.

| `event` | Когда отправляется | Поля |
|---|---|---|
| `boot` | После `voice.hello` при каждом подключении | `fw`, `tickHz`, `afeFormat`, `afeChannels`, `freeInt`, `minFreeInt`, `resetReason`, `feedAlive`, `fetchAlive`, `hwMuted`, `micRecoveries`, `wsConnects` |
| `turn_end` | При окончании ввода и затем при завершении или отмене хода | `turnId`, `trigger`, `rawRms0`…`rawRms3`, `cleanRms`, `cleanPeak`, `vadFrames`, `rxFrames`, `rxErrors`, `txSent`, `txDropped`, `txErrors`, `downlinkFrames`, `ringUnderruns`, `insertedSilenceMs`, `dacWriteErrors`, `hwMuted`, `micRecoveries` |
| `barge_in` | При локальном перебивании по споттеру, с идентификаторами прерванного хода и потока | `turnId`, `streamId`, `reason`, `playedMs`, `vadStreak`, `rawRms0`…`rawRms3`, `cleanRms`, `cleanPeak`, `ringUnderruns` |

`minFreeInt` — минимум свободной внутренней памяти в байтах с загрузки,
`resetReason` — числовой код `esp_reset_reason()`. Счётчик `wsConnects` равен 1
при первом подключении после загрузки и растёт на единицу при каждом
следующем подключении WSS. Поле `hwMuted` содержит текущее логическое
состояние аппаратного Mute. Счётчик `micRecoveries` отражает число успешных
повторных настроек ES7210 с момента загрузки, включая отложенный старт
после Mute. При смене хода и переподключении счётчики сохраняются.

Текущая прошивка отправляет `reason: "spotter"` и `vadStreak: 0`. Значение
`reason: "vad_streak"` с ненулевым `vadStreak` приходит только от прежних прошивок
и остаётся допустимым при разборе.

Показатели звука и передачи накапливаются с начала хода. Значения RMS
относятся к исходным слотам DMA до подмены опоры и к выходу AFE. `rxFrames` считает блоки DMA, `vadFrames` — кадры
речи по 20 мс, `ringUnderruns` — отдельные эпизоды опустошения буфера.
Счётчики TX учитывают аудио и управляющие сообщения до снимка, исключая саму
диагностику. Неполная отправка считается ошибкой, удаление из очереди — потерей.
При заполненной очереди устройство может пропустить диагностику. Аудиоданные,
текст речи, токены и конфигурация подключения в эти кадры не входят.

---

## 4. Расширение синхронизации `/device/v1/sync`

В периодическом HTTPS-обмене `service_sync` устройство:
- раздельно рекламирует в `capabilities` готовность дуплексного голосового канала (`voice_duplex_v1` — доступен сразу при успешном старте `ESP-AFE` и `WSS`-клиента, включая `Tap-to-Talk` и `Follow-up`) и готовность локального споттера (`wake_word_hotswap_tflite_v1` — добавляется только при успешной привязке модели `TFLite Micro`);
- передаёт `activeWakeWord` (`wordId`, `version`, `sha256`), когда споттер активен, чтобы сервис и кабинет видели текущее слово активации даже при временно неактивном `WSS`;
- передаёт диагностическое поле старта голосового тракта `voiceInitStatus` (`state`: `"ready" | "spotter_degraded" | "failed"`, `stage`, `errCode`, `freeInternalBytes`), позволяя однозначно диагностировать аппаратный старт на физическом устройстве;
- в колбэке `can_update` возвращает `false`, пока `PresenceStateMachine.otaLocked == true`.
