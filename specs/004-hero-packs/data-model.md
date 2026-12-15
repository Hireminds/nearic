# Data Model: Сетевые пакеты 3D-персонажей (`004-hero-packs`)

## 1. Константы и лимиты безопасности

| Константа | Значение | Назначение |
|---|---:|---|
| `NEARIC_HERO_STAGE_W` | `184` | Ширина области героя на экране `320×240` |
| `NEARIC_HERO_STAGE_H` | `155` | Высота области героя на экране `320×240` |
| `NEARIC_HERO_MAX_PIXELS` | `28 520` | `184 × 155` — верхняя граница буфера кадра |
| `NEARIC_HERO_MAX_CLIPS` | `16` | Максимум клипов в одном `.nhp` пакете |
| `NEARIC_HERO_MAX_CLIP_FRAMES` | `24` | Максимум кадров в одном клипе |
| `NEARIC_HERO_MAX_PACK_BYTES` | `1 572 864` | `1,5 МиБ` — лимит одного `.nhp` пакета |
| `NEARIC_HERO_FLASH_SLOT_OFFSET` | `0xE60000` | Смещение внешнего слота в 16 МБ Flash |
| `NEARIC_HERO_FLASH_SLOT_CAPACITY` | `0x1A0000` | `1 664 КиБ` (`1 703 936` байт) свободного хвоста Flash |
| `NEARIC_HERO_CACHE_MAX_SLOTS` | `4` | Максимум сжатых сетевых пакетов в PSRAM LRU-кэше |
| `NEARIC_HERO_CACHE_MAX_BYTES` | `5 767 168` | `5,5 МиБ` — верхний лимит PSRAM LRU-кэша |

## 2. Сущности прошивки

### 2.1. `nearic_hero_pack_view_t` (разобранный и валидированный пакет)
- `hero_id`: `char[32]` (`^[a-z0-9_-]{2,31}$`)
- `version`: `char[24]` (`^[0-9A-Za-z._-]{1,23}$`)
- `sha256`: `uint8_t[32]`
- `width`, `height`, `crop_x`, `crop_y`: `uint16_t` (`1 <= width <= 184`, `1 <= height <= 155`, `crop_x + width <= 184`, `crop_y + height <= 155`)
- `clip_count`: `uint8_t` (`1..16`)
- `audio_speak_clip`: `uint8_t` (`< clip_count`)
- `mode_clip[8]`: `uint8_t[8]` — индексы входных клипов для `IDLE`, `LISTEN`, `WORK`, `SPEAK`, `ASK`, `BUSY`, `ALERT`, `OFFLINE` (каждый `< clip_count`)
- `clips[16]`: `nearic_hero_clip_view_t` (`frame_count`, `fps`, `flags`, `next_clip`, `palette_rgb565`, `deflate_data`, `deflate_size`, `raw_size`)
- `is_builtin`: `bool` (`true` для встроенного `explorer` в `.rodata`)

### 2.2. `nearic_hero_nvs_record_t` (энергонезависимая запись в `nearic_cfg` / `"hero_pack"`)
- `magic`: `uint32_t` (`0x4E485031`, `"NHP1"`)
- `active_is_builtin`: `uint8_t` (`1` = выбран встроенный `explorer`, `0` = выбран сетевой слот Flash)
- `flash_valid`: `uint8_t` (`1` = во внешнем слоте `0xE60000` лежит проверенный пакет)
- `reserved[2]`: `uint8_t[2]`
- `hero_id`: `char[32]` — активный `hero_id`
- `version`: `char[24]` — активная версия
- `sha256`: `uint8_t[32]` — SHA-256 активного пакета
- `flash_hero_id`: `char[32]` — `hero_id`, физически записанный в слоте `0xE60000`
- `flash_version`: `char[24]` — версия в слоте `0xE60000`
- `flash_sha256`: `uint8_t[32]` — SHA-256 данных в слоте `0xE60000`
- `flash_size`: `uint32_t` — точный размер данных в слоте `0xE60000`

Разделение `active_*` и `flash_*` позволяет мгновенно переключаться `gyrobot → explorer → gyrobot` без стирания и повторной записи сектора Flash (`0xE60000`), если во Flash уже лежит нужный `gyrobot`!

### 2.3. `nearic_hero_desired_t` (назначение от сервиса)
- `present`: `bool`
- `hero_id`: `char[32]`
- `display_name`: `char[64]`
- `version`: `char[24]`
- `sha256`: `uint8_t[32]`
- `size_bytes`: `uint32_t`
- `is_builtin_fallback`: `bool`
- `download_path`: `char[128]` (валидный относительный путь `^/device/v1/assets/hero_pack/...`)

### 2.4. `nearic_hero_active_report_t` (отчёт BOX в `/device/v1/sync` и WSS)
- `hero_id`: `char[32]`
- `version`: `char[24]`
- `sha256`: `uint8_t[32]`
- `sync_status`: enum (`SYNCED`, `PENDING`, `DOWNLOADING`, `FAILED`)
- `error_code`: `char[32]` (пусто при успехе, иначе например `"download_failed"`, `"sha256_mismatch"`, `"invalid_pack"`, `"flash_error"`, `"oom"`)

### 2.5. `nearic_hero_cache_entry_t` (слот PSRAM LRU-кэша)
- `in_use`: `bool`
- `last_used_seq`: `uint64_t` (монотонный счётчик для LRU-вытеснения неактивного слота)
- `hero_id`: `char[32]`
- `version`: `char[24]`
- `sha256`: `uint8_t[32]`
- `data`: `uint8_t *` (буфер в PSRAM, владеет `hero_store`)
- `size`: `size_t`
- `view`: `nearic_hero_pack_view_t` (указатели внутрь `data`)

## 3. Жизненный цикл и переходы состояний

1. **Старт (`init`)**:
   - Инициализируется встроенный `explorer` (`view` указывает на `.rodata`).
   - Читается `nearic_hero_nvs_record_t`. Если `!active_is_builtin && flash_valid`: читается слот `0xE60000` в PSRAM-кэш, проверяются `SHA-256 == flash_sha256` и `nearic_hero_pack_validate()`. При успехе активным становится сохранённый пакет; при любом сбое — мгновенный fallback на встроенный `explorer` (`error_code = "flash_corrupt"`).
2. **Приход назначения (`set_desired`)**:
   - Если `desired` совпадает с активным `(hero_id, sha256)` → `no-op` (`SYNCED`).
   - Если `desired.is_builtin_fallback && strcmp(desired.hero_id, "explorer") == 0` → пометить встроенный `explorer` к активации, обновить `active_is_builtin = 1` в NVS, `0` сетевых байт.
   - Если `(desired.hero_id, desired.sha256)` уже в PSRAM-кэше или во Flash-слоте (`flash_valid`) → перенести в активный/staged без сети; при необходимости дописать в Flash (только если `flash_sha256 != desired.sha256`).
   - Иначе → поставить в очередь загрузки (`PENDING` → `DOWNLOADING`), дождаться `!voice_busy`, скачать потоком в PSRAM, проверить `SHA-256` + `nearic_hero_pack_validate`, записать и перепроверить во Flash `0xE60000`, закоммитить NVS, поместить в LRU-кэш и выставить `staged_pack`.
3. **Активация на экране (`hero_player_tick`)**:
   - Если есть `staged_pack` и `!voice_busy`: атомарно переключить `active_pack`, обновить позицию `lv_obj_set_pos(hero_img, crop_x, crop_y)` и геометрию `frame_dsc`, декодировать клип для текущего режима, выставить `SYNCED` и инициировать отчёт сервису.
