# Архитектура голосового ядра прошивки (`ESP32-S3-BOX-3B`)

Статус: Принято к реализации (Итерация 1). Связанные документы: [доменная спецификация](../../specs/003-voice-core/spec.md) · [план реализации](../../specs/003-voice-core/plan.md) · [контракт потока WSS](../../specs/003-voice-core/contracts/device-voice-stream.md) · [ADR 0003](../decisions/0003-voice-core.md).

## 1. Место устройства в общей сквозной архитектуре Nearic

```mermaid
flowchart LR
  subgraph BOX["1. Колонка ESP32-S3-BOX-3B (nearic)"]
    AFE["ES7210 (2 микр + референс ES8311) + ESP-AFE (AEC, NS, VAD)"]
    PRE["Кольцевой PCM-пребуфер 500 мс в PSRAM"]
    WW["TFLite Micro споттер (5 сменных моделей по 60 КБ в A/B Flash)"]
    FSM["Автомат PresenceStateMachine + позы 3D-героя и VoiceBar"]
    OUT["ES8311 динамик: старт 240 мс, восстановление 60 мс, ducking, сброс до 80 мс, клип 700 мс"]
    AFE --> PRE --> WW --> FSM
    FSM --> OUT
  end

  subgraph SVC["2. Nearic Service (nearic-service)"]
    WSS["Дуплексный WSS 20 мс + прогрев провайдеров при wake_start"]
    STT["SttProvider (Cloud: Soniox RU+EN / On-Prem: GigaAM + Smart-Turn)"]
    SGW["SpeechOutputGateway (стрим с 3-4 слов / пропуск кода / дайджест 6 стр)"]
    TTS["TtsProvider + кэш фраз (Cloud: ElevenLabs Flash / On-Prem: Qwen3-TTS)"]
    WSS --> STT
    SGW --> TTS --> WSS
  end

  subgraph CON["3. Живой разговор агента (nearic-connectors)"]
    BR["Фоновый мост nearic и OpenClaw Gateway (connector_session)"]
    RT["Codex / Claude Code / OpenClaw: steer между тиками + поток дельт"]
    BR --> RT
  end

  FSM -->|"uplink PCM 16 кГц (20 мс) + playedMs"| WSS
  WSS -->|"downlink PCM 16 кГц + duck / stop"| OUT
  STT -->|"T = 0 мс: дословный текст"| BR
  RT -->|"assistant_delta + inter_tick_progress"| SGW
```

---

## 2. Распределение ядер, памяти и Flash без изменения разделов OTA

На чипе `ESP32-S3` (`2× Xtensa LX7 @ 240 МГц`, `16 МиБ` Flash, `16 МиБ` Octal PSRAM) DSP-конвейер и рендеринг 3D-персонажа разнесены по ядрам, а сменные пакеты слов активации хранятся за пределами `ota_0`/`ota_1`, не затрагивая `firmware/partitions.csv`:

```mermaid
flowchart TD
  subgraph FLASH["Flash 16 МиБ (firmware/partitions.csv без изменений)"]
    NVS["nearic_cfg NVS (0x12000, 24 КиБ): активный wordId, SHA-256, режим"]
    OTA0["ota_0 (0x20000..0x720000, 7 МиБ): прошивка + резерв Nearic/Ниарик + клипы 700 мс"]
    OTA1["ota_1 (0x720000..0xE20000, 7 МиБ): резервный слот штатного OTA"]
    AB["Внешняя область wake_models (0xE20000..0xE60000, 2x128 КиБ A/B-слоты .tflite)"]
  end

  subgraph CORE1["Ядро 1: Реалтайм DSP и споттер (шаг 20 мс)"]
    I2S["Синхронный полнодуплексный I2S 16 кГц (ES7210 + ES8311)"]
    SR["ESP-AFE: эхоподавление AEC + шумоподавление NS + VAD (~1.4 МиБ PSRAM)"]
    TFL["TFLite Micro (microWakeWord int8, арена ~48 КиБ + веса ~60 КиБ в PSRAM)"]
    RING["Кольцевой пребуфер 1000 мс (выгрузка 500 мс) + буфер динамика 256 КиБ"]
    I2S --> SR --> TFL
    SR --> RING
  end

  subgraph CORE0["Ядро 0: Сеть, автомат присутствия и экран 320x240"]
    WS["Клиент WSS (esp_websocket_client + device_access)"]
    PRES["PresenceStateMachine (sleep / listen / work / speak / follow_up / offline)"]
    HERO["LVGL + hero_player (10 клипов 3D-героя ~1.13 МиБ PSRAM) + VoiceBar"]
    WS --> PRES --> HERO
  end

  NVS --> PRES
  OTA0 --> TFL
  AB -->|"Горячая подмена весов быстрее 1 с"| TFL
  RING --> WS
```

---

## 3. Захват и воспроизведение

На BOX-3B четыре 16-битных отсчёта в DMA при I2S STD приходят в порядке
`MIC3` (опора), `MIC1`, `MIC4` (не используется), `MIC2`. Для ESP-AFE это
`RMNM`, для резервного режима `MR` берутся слоты 1 и 0. Если пять блоков
подряд пик аппаратной опоры не превышает 32, а пик программной выше 200,
прошивка подставляет программную опору до нарушения любого из этих условий.

Плеер WSS ждёт двенадцать кадров (240 мс), конец потока или истечение двух секунд.
При опустошении буфера он выводит тишину до накопления трёх кадров (60 мс)
либо до конца потока. Тишина не увеличивает `playedMs`. Общий буфер I2S DMA —
шесть блоков по 160 отсчётов (60 мс). Задача вывода закреплена за ядром 1
с приоритетом выше задач ESP-AFE. При перебивании плеер ставит один нулевой кадр
за уже переданным в DMA звуком. Динамик замолкает не позже чем через 60 мс.

Во время ответа локальное перебивание срабатывает только по споттеру слова
активации, касанию экрана или кадру `voice.playback.stop` от сервиса.
Серия кадров VAD после AEC не останавливает воспроизведение: при громком ответе
эхо динамика давало ложные перебивания. Кадры речи во время ответа по-прежнему
уходят сервису для классификации поддакивания и перебивания.

## 4. Акустический цикл: поддакивание (*Ducking*), перебивание (*Barge-in*) и пауза `700 мс`

```mermaid
flowchart TD
  SPEAK["Состояние speak: звучит ответ агента (счётчик playedMs по отсчётам ЦАП)"] --> DET{"Речь владельца после AEC?"}
  DET -->|"Короткий импульс (угу / да / понял)"| DUCK["Плавный audio ducking (громкость 28% на 450 мс) без остановки ответа"]
  DUCK --> SPEAK
  DET -->|"Встречная фраза: сервис шлёт voice.playback.stop; слово активации или касание экрана"| BARGE["Мгновенный Barge-in (тишина в динамике быстрее 80 мс)"]
  BARGE --> FLUSH["Сброс буфера динамика + обнуление слота DMA + новый playbackStreamId"]
  FLUSH --> REPORT["Отправка voice.turn.start (interrupted.playedMs) + 25 кадров пребуфера (500 мс)"]
  REPORT --> EOU["Конец фразы владельца (voice.turn.eou) -> состояние work + таймер 700 мс"]
  EOU --> RACE{"Первый аудио-кадр ответа пришёл до 700 мс?"}
  RACE -->|"Да (быстрый ответ)"| FAST["Отмена таймера -> мгновенный переход в speak"]
  RACE -->|"Нет (агент думает над кодом)"| WAIT["На 700 мс играет локальный WaitingClip из памяти BOX до прихода первого кадра"]
  WAIT --> FAST
```
