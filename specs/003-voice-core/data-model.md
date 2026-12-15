# Модель данных и состояний: Голосовое ядро и споттер устройства

**Фича**: [spec.md](spec.md) · **План**: [plan.md](plan.md) · **Дата**: 2026-12-11

## 1. Сущности устройства

### `WakeWordModel` (Модель слова активации)

Описывает встроенную резервную или загруженную во внешний A/B-слот Flash (`0xE20000..0xE60000`) модель локального споттера и её метаданные в `nearic_cfg`.

| Поле (`Entity.field`) | Тип | Ограничения и правила валидации |
|---|---|---|
| `WakeWordModel.wordId` | `char[32]` | Обязательная ASCII-строка `2..31` символов (`^[a-z0-9_-]+$`); стартовый каталог: `nearic`, `claw`, `claude`, `codex`, `tamagent`. |
| `WakeWordModel.displayName` | `char[64]` | Обязательная UTF-8 строка `1..63` байт (для стартовой пятёрки: `Nearic | Ниарик`, `Claw`, `Claude`, `Codex`, `Тамагент`). |
| `WakeWordModel.version` | `char[24]` | Обязательная непустая строка ревизии модели `1..23` символов (`semver` или хеш сборки). |
| `WakeWordModel.sha256` | `uint8_t[32]` | Обязательный `32`-байтовый дайджест `SHA-256` бинарного пакета весов; должен строго совпадать перед активацией слота. |
| `WakeWordModel.weightsSize` | `uint32_t` | Размер бинарного `.tflite`-пакета в байтах; допустимый диапазон `8192..122880` (`8..120 КиБ`, целевой размер `~60 КиБ`). |
| `WakeWordModel.slotIndex` | `uint8_t` | Индекс источника весов: `0` — встроенный `.rodata` резерв (`nearic`), `1` — внешний Flash-слот A (`0xE20000`), `2` — внешний Flash-слот B (`0xE40000`). |
| `WakeWordModel.thresholdScaled` | `uint8_t` | Порог срабатывания споттера в сотых долях вероятности; диапазон `50..98` (по умолчанию `82`). |
| `WakeWordModel.stagedPending` | `bool` | Флаг отложенной активации: `true`, если новая модель загружена и проверена во время активного разговора и ждёт перехода автомата в `sleep`. |

---

### `PresenceStateMachine` (Автомат состояния голосового присутствия)

Единый конечный автомат голосового тракта, синхронизирующий захват звука, воспроизведение, блокировку OTA и визуальные позы 3D-персонажа.

| Поле (`Entity.field`) | Тип | Ограничения и правила валидации |
|---|---|---|
| `PresenceStateMachine.state` | `enum` | Одно из фиксированных значений: `sleep`, `listen`, `work`, `speak`, `follow_up`, `offline`. |
| `PresenceStateMachine.activationMode` | `enum` | Одно из значений: `spotter_followup` (по умолчанию в Итерации 1), `tap_to_talk` (активно в Итерации 1), `live_call` (зарезервировано для Итерации 2, в UI Итерации 1 выключено). |
| `PresenceStateMachine.followUpWindowMs` | `uint16_t` | Длительность окна продолжения диалога после завершения ответа; допустимый диапазон `2000..10000` мс (по умолчанию `3000` мс). |
| `PresenceStateMachine.waitCueDelayMs` | `uint16_t` | Порог запуска локальной звуковой реакции ожидания после окончания фразы владельца; по умолчанию `350` мс (допустимый диапазон `200..1500` мс). |
| `PresenceStateMachine.state_entered_ms` | `uint64_t` | Монотонное время входа в состояние. В `follow_up` от него отсчитываются первые `500 мс` защиты от эха. |
| `PresenceStateMachine.duckGainPermille` | `uint16_t` | Текущий множитель громкости приглушения в промилле; диапазон `200..1000` (`1000` — полная рабочая громкость, `280` — режим *audio ducking*). |
| `PresenceStateMachine.wssConnected` | `bool` | Признак установленного и аутентифицированного `WSS`-соединения с `Nearic Service`; при `false` блокирует переход в `listen`/`follow_up` и переводит индикацию в `offline`. |
| `PresenceStateMachine.otaLocked` | `bool` | Обязательно `true` во всех состояниях кроме `sleep` и `offline`; запрещает перезагрузку для применения OTA посреди диалога. |

---

### `VoiceTurnState` (Голосовой ход устройства)

В `0.1.2-rc.46` состояние персонажа и захват речи могут меняться независимо. Во время мягкого перебивания в `speak` одновременно действуют `playbackStreamId` прежнего ответа и `turnId` нового хода. При переходе в `listen` или `work` идентификатор нового хода сохраняется. Отмена фонового хода в `speak` очищает его неотправленные кадры и на `1200 мс` запрещает только повторную мягкую попытку.

| Поле (`Entity.field`) | Тип | Ограничения и правила валидации |
|---|---|---|
| `VoiceTurnState.turnId` | `char[37]` | Обязательный идентификатор хода (`UUIDv4` или монотонный токен сессии `1..36` ASCII-символов). |
| `VoiceTurnState.triggerSource` | `enum` | Источник старта хода: `wake_word`, `follow_up`, `tap_to_talk`, `barge_in`. |
| `VoiceTurnState.prerollMs` | `uint16_t` | Фактическая длительность выгруженного из кольцевого пребуфера аудио перед точкой детекции; не менее `500` мс (`500..1000` мс) для `wake_word` и `barge_in`, `0..500` мс для `tap_to_talk`. |
| `VoiceTurnState.txSeq` | `uint32_t` | Монотонно возрастающий номер исходящего `20 мс` аудио-кадра внутри хода (`0..UINT32_MAX`). |
| `VoiceTurnState.playbackStreamId` | `uint32_t` | Идентификатор активного входного аудио-потока ответа (`>= 1` при `speak`); после остановки воспроизведения все кадры со старым `playbackStreamId` немедленно отбрасываются. |
| `VoiceTurnState.playedMs` | `uint32_t` | Фактически воспроизведённая через ЦАП `ES8311` длительность текущего ответа в миллисекундах (`played_samples / 16`); монотонна `0..3600000` мс. |
| `VoiceTurnState.interruptedStreamId` | `uint32_t` | `0`, если при старте хода звук не остановлен (включая мягкий `barge_in`); иначе `playbackStreamId` прерванного ответа, передаваемый сервису вместе с `interruptedAtMs`. |
| `VoiceTurnState.interruptedAtMs` | `uint32_t` | Фактическая позиция `playedMs` прерванного ответа на момент очистки буфера динамика (`0`, если перебивания не было). |
| `VoiceTurnState.outcome` | `enum` | Итог хода: `in_progress`, `completed`, `barge_in_interrupted`, `cancelled_by_tap`, `offline_aborted`. |

---

### `WaitingClip` (Локальный клип реакции ожидания)

Описывает встроенный в прошивку короткий невербальный аудио-ресурс персонажа для отклика на паузу размышления агента дольше `waitCueDelayMs`.

| Поле (`Entity.field`) | Тип | Ограничения и правила валидации |
|---|---|---|
| `WaitingClip.clipId` | `char[24]` | Обязательный идентификатор клипа `1..23` ASCII-символов (например, `hmm_soft_01`, `work_keys_loop`). |
| `WaitingClip.sampleRateHz` | `uint16_t` | Частота дискретизации клипа; строго `16000` Гц (`16-bit signed LE mono PCM`). |
| `WaitingClip.durationMs` | `uint16_t` | Длительность клипа в миллисекундах; диапазон `150..2500` мс. |
| `WaitingClip.loopable` | `bool` | `false` для однократной голосовой реакции (*«Хмм...»*), `true` для тихого фонового звука работы за ноутбуком до прихода первого кадра ответа. |

---

## 2. Переходы конечного автомата `PresenceStateMachine`

```mermaid
stateDiagram-v2
    [*] --> sleep
    sleep --> listen: "wake_word (с пребуфером 500 мс) или tap_to_talk"
    sleep --> offline: "Потеря Wi-Fi или WSS"
    offline --> sleep: "Восстановление WSS"
    listen --> work: "Конец фразы владельца (EOU от сервиса или повторный tap)"
    listen --> offline: "Обрыв WSS"
    work --> speak: "Первый аудио-кадр ответа (до истечения waitCueDelayMs отменяет WaitingClip)"
    work --> work: "Таймер waitCueDelayMs -> локальный WaitingClip"
    work --> listen: "Встречная реплика / tap_to_talk"
    work --> offline: "Обрыв WSS"
    speak --> speak: "Короткое поддакивание -> duckGainPermille 280..1000"
    speak --> speak: "Фоновый barge_in или его отмена без остановки звука"
    speak --> listen: "spotter_hit либо playback.stop при фоновом захвате"
    speak --> listen: "Ответ доигран при фоновом захвате"
    speak --> work: "EOU фонового хода + listen_end"
    listen --> sleep: "Отмена после playback.stop + listen_end"
    speak --> work: "Промежуточный поток доигран без фонового захвата (при document_work включаются клавиши)"
    speak --> follow_up: "Конец финального потока ответа без фонового захвата (окно 2000..10000 мс)"
    speak --> offline: "Обрыв WSS"
    follow_up --> listen: "Подтверждение речи, слово активации или tap_to_talk"
    follow_up --> sleep: "Тихое истечение followUpWindowMs или аппаратный Mute"
    follow_up --> offline: "Обрыв WSS"
```

## 3. Соответствие состояний звука и 3D-персонажа (`hero_player` + `VoiceBar`)

| `PresenceStateMachine.state` | Режим `hero_player` (`nearic_demo_mode_t`) | Состояние `VoiceBar` | Отправка микрофона в `WSS` |
|---|---|---|---|
| `sleep` | `NEARIC_DEMO_MODE_IDLE` | Скрыт / нули | Выключена (`0 байт` в сеть, только локальный споттер + пребуфер) |
| `listen` | `NEARIC_DEMO_MODE_LISTEN` | Живая амплитуда речи владельца (9 полос) | Включена (`500 мс` пребуфер + поток `20 мс` кадров) |
| `work` | `NEARIC_DEMO_MODE_WORK` | Мягкая индикация ожидания / клипа `WaitingClip` | Фоновый контроль новой реплики |
| `speak` | `NEARIC_DEMO_MODE_SPEAK` | Живая амплитуда голоса ответа из `audio_player` | Включён дуплексный контроль `ducking` / `barge-in` |
| `follow_up` | `NEARIC_DEMO_MODE_LISTEN` | Готовность к ответной реплике (`3 с` по умолчанию) | Автостарт с пребуфером `500 мс` после защиты от эха и подтверждения речи по [FR-003](spec.md) |
| `offline` | `NEARIC_DEMO_MODE_OFFLINE` | Явный статус отсутствия связи | Выключена |
