# Contract: Протокол синхронизации и загрузки пакетов персонажей (`BOX ↔ Service`)

## 1. Объявление возможности (`capabilities`)

В запросе `POST /device/v1/sync` прошивка добавляет `"hero_pack_v1"` в массив `capabilities`.
Старые прошивки без `"hero_pack_v1"` не получают `desiredHero` в ответе синхронизации.

## 2. Поля `POST /device/v1/sync`

### Запрос BOX (добавляемое опциональное поле `activeHero`)

```json
{
  "activeHero": {
    "heroId": "gyrobot",
    "version": "1.0.0",
    "sha256": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
    "status": "synced",
    "errorCode": null
  }
}
```

- `heroId`: `^[a-z0-9_-]{2,31}$`
- `version`: `^[0-9A-Za-z._-]{1,23}$`
- `sha256`: `^[a-f0-9]{64}$`
- `status`: `"synced" | "pending" | "downloading" | "failed"`
- `errorCode`: `null` или короткий ASCII-код `^[a-z0-9_]{1,32}$` (например `"download_failed"`, `"sha256_mismatch"`, `"invalid_pack"`, `"flash_error"`)

### Ответ сервиса (добавляемое поле `desiredHero` для устройств с `"hero_pack_v1"`)

```json
{
  "desiredHero": {
    "heroId": "gyrobot",
    "displayName": "Робот",
    "version": "1.0.0",
    "sha256": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
    "sizeBytes": 1048576,
    "isBuiltinFallback": false,
    "downloadPath": "/device/v1/assets/hero_pack/gyrobot/1.0.0.nhp"
  }
}
```

## 3. Немедленные события по активному WSS-каналу (`/device/v1/voice/stream`)

### Сервис → BOX: `hero.assign` (отправляется при изменении выбора в кабинете)

```json
{
  "type": "hero.assign",
  "desiredHero": {
    "heroId": "gyrobot",
    "displayName": "Робот",
    "version": "1.0.0",
    "sha256": "...",
    "sizeBytes": 1048576,
    "isBuiltinFallback": false,
    "downloadPath": "/device/v1/assets/hero_pack/gyrobot/1.0.0.nhp"
  }
}
```

### BOX → Сервис: `hero.status` (отправляется после применения пакета или фиксации ошибки)

```json
{
  "type": "hero.status",
  "heroId": "gyrobot",
  "version": "1.0.0",
  "sha256": "...",
  "status": "synced",
  "errorCode": null
}
```

## 4. Защищённая загрузка бинарного пакета

- **Запрос**: `GET /device/v1/assets/hero_pack/:heroId/:version.nhp`
- **Авторизация**: `Authorization: Bearer <deviceAccessToken>`
- **Ошибки**: `401 device_access_required`, `403 device_access_revoked`, `404 asset_not_found`, `503 service_unavailable`.
- **Успех (`200 OK`)**:
  - `Content-Type: application/octet-stream`
  - `Cache-Control: no-store`
  - `X-Nearic-Asset-Kind: hero_pack`
  - `X-Nearic-Asset-Id: <heroId>`
  - `X-Nearic-Asset-Version: <version>`
  - `X-Nearic-Sha256: <sha256>`
  - Тело: бинарный файл формата `NHP1` длиной ровно `sizeBytes`.
