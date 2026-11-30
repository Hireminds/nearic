# Подготовка со станции v1

Станция обращается к одному настроенному HTTPS origin со служебным Bearer-токеном. При POST /station/v1/preparations она передаёт operationId и model со значением esp32-s3-box-3b. Резерв содержит deviceId, operationId, status и release с полями version, appSha256, appSize и bundle {path, sha256, size}. Относительно пути /station/v1/preparations/{operationId} доступны GET bundle, POST challenge с пустым объектом, POST complete и GET label. ZIP содержит шесть обычных файлов в корне: bootloader.bin, partition-table.bin, ota-data.bin, nearic.bin, ota.json, flash_args.

Ответ challenge содержит challengeId, challenge и expiresAt. В complete станция передаёт challengeId, publicKey и proof. Устройство подписывает сообщение ECDSA P-256 с SHA-256. Все поля в следующей строке, кроме начального ASCII без NUL, — сырые байты.

```
"nearic-station-prepare-v1" || deviceId[16] || operationId[16] || challengeId[16] || challenge[32] || SHA256(SPKI_DER)[32] || appSha256[32]
```

SPKI и подпись ECDSA закодированы DER; двоичные поля HTTP используют base64url без заполнения, хеши выпуска — lowercase hex. Успешный complete и GET label возвращают operationId, deviceId, status со значением ready и label {serial, qrPayload}. Повтор резерва возвращает исходную версию. До печати станция сверяет оба ID и QR. Ошибка авторизации закрывает операцию; новый challenge допускается для того же резерва. При утрате ответа complete повторный резерв показывает готовность.

USB-подготовка проверяет заводской MAC текущей платы перед созданием идентичности. Версия из запущенного приложения передаётся станции и сверяется до complete. Доказательство относится к первичной подготовке. Сетевой доступ устройства описан [отдельно](../../001-device-connection/contracts/device-service.md).
