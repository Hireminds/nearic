# Contract: Бинарный формат пакета 3D-персонажа `NHP1` (`.nhp`)

Формат общий для генератора пакетов `nearic-service` и парсера прошивки `nearic`. Все многобайтовые целые числа кодируются в **little-endian**.

## 1. Заголовок пакета (`128` байт)

| Смещение | Размер | Тип | Поле | Ограничения |
|---:|---:|---|---|---|
| `0` | `4` | `char[4]` | `magic` | Ровно `"NHP1"` (`4E 48 50 31`) |
| `4` | `2` | `uint16` | `format_version` | Ровно `1` |
| `6` | `2` | `uint16` | `header_size` | Ровно `128` |
| `8` | `4` | `uint32` | `total_size` | Точный размер файла (`152 <= total_size <= 1572864`) |
| `12` | `32` | `char[32]` | `hero_id` | NUL-терминированный ASCII `^[a-z0-9_-]{2,31}$` |
| `44` | `24` | `char[24]` | `version` | NUL-терминированный ASCII `^[0-9A-Za-z._-]{1,23}$` |
| `68` | `2` | `uint16` | `width` | `1..184` |
| `70` | `2` | `uint16` | `height` | `1..155` |
| `72` | `2` | `uint16` | `crop_x` | `crop_x + width <= 184` |
| `74` | `2` | `uint16` | `crop_y` | `crop_y + height <= 155` |
| `76` | `1` | `uint8` | `clip_count` | `1..16` |
| `77` | `1` | `uint8` | `audio_speak_clip` | `< clip_count` |
| `78` | `8` | `uint8[8]` | `mode_clip[8]` | Каждый `< clip_count` (индексы режимов ниже) |
| `86` | `2` | `uint16` | `flags` | `0` в версии `1` |
| `88` | `4` | `uint32` | `clip_table_offset` | Ровно `128` |
| `92` | `4` | `uint32` | `blob_offset` | Ровно `128 + clip_count * 24` |
| `96` | `32` | `uint8[32]` | `reserved` | Нули (`0x00`) |

### Индексы таблицы `mode_clip[8]` (соответствуют `nearic_demo_mode_t`)

| Индекс | Режим BOX | Полярник (`explorer`) | Робот (`gyrobot`) |
|---:|---|---|---|
| `0` | `IDLE` | `sleep` | `idle` |
| `1` | `LISTEN` | `listen` | `listen` |
| `2` | `WORK` | `work` | `work` |
| `3` | `SPEAK` | `speak` | `speak` |
| `4` | `ASK` | `ask` | `ask` |
| `5` | `BUSY` | `ask` | `ask` |
| `6` | `ALERT` | `alert_enter` | `alert_enter` |
| `7` | `OFFLINE` | `offline` | `sleep` |

## 2. Таблица клипов (`24` байта × `clip_count`, начиная со смещения `128`)

| Смещение | Размер | Тип | Поле | Ограничения |
|---:|---:|---|---|---|
| `0` | `1` | `uint8` | `frame_count` | `1..24` |
| `1` | `1` | `uint8` | `fps` | `1..30` |
| `2` | `1` | `uint8` | `flags` | Бит `0` (`0x01`): `LOOP`; Бит `1` (`0x02`): `ASK_GROUP`; Бит `2` (`0x04`): `ALERT_GROUP`; биты `3..7` = `0` |
| `3` | `1` | `uint8` | `next_clip` | `< clip_count` |
| `4` | `4` | `uint32` | `palette_offset` | `>= blob_offset`, кратно `2`, `palette_offset + 512 <= total_size` |
| `8` | `4` | `uint32` | `deflate_offset` | `>= blob_offset`, `deflate_offset + deflate_size <= total_size` |
| `12` | `4` | `uint32` | `deflate_size` | `>= 1` |
| `16` | `4` | `uint32` | `raw_size` | Ровно `frame_count * width * height` |
| `20` | `4` | `uint32` | `reserved` | `0` |

## 3. Область данных (`blob_offset .. total_size`)

- Каждая палитра — ровно `512` байт (`256` записей `uint16` в little-endian RGB565: `((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)`). Цвет фона `#070809` соответствует `0x0041`.
- Каждый сжатый поток кадров — `raw-deflate` (RFC 1951, без zlib/gzip заголовков, `wbits=-15`), распаковываемый в `frame_count * width * height` байт 8-битных индексов палитры (построчно, кадр за кадром).
- Целостность всего файла от байта `0` до `total_size - 1` защищается внешним `SHA-256` (передаётся в `desiredHero` и сверяется прошивкой до сохранения и при каждой загрузке из Flash).

## 4. Обязательные правила валидации парсером прошивки

Парсер `nearic_hero_pack_validate()` обязан отклонить пакет, если нарушено любое из условий:
1. `len < 152` или `len > 1572864` или `total_size != len`.
2. `magic != "NHP1"`, `format_version != 1`, `header_size != 128`, `flags != 0`.
3. `hero_id` или `version` не NUL-терминированы в пределах поля или не проходят проверку символов.
4. `width == 0`, `height == 0`, `crop_x + width > 184`, `crop_y + height > 155`.
5. `clip_count == 0` или `clip_count > 16`, `clip_table_offset != 128`, `blob_offset != 128 + clip_count * 24`, `blob_offset > total_size`.
6. `audio_speak_clip >= clip_count` или любой `mode_clip[i] >= clip_count`.
7. Для любого клипа: `frame_count == 0` или `> 24`, `fps == 0` или `> 30`, неизвестные биты в `flags`, `next_clip >= clip_count`, `raw_size != frame_count * width * height`, `palette_offset` не кратно `2` или выходит за `[blob_offset, total_size - 512]`, `deflate_size == 0` или `[deflate_offset, deflate_offset + deflate_size]` выходит за `[blob_offset, total_size]` (с защитой от целочисленного переполнения).
