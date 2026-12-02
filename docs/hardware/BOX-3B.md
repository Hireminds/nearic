# ESP32-S3-BOX-3B

Референсная аппаратная платформа Nearic — ESP32-S3-BOX-3B. Вариант 3B отличается комплектом аксессуаров; основной блок относится к BOX-3.

## Характеристики по документации

- ESP32-S3, Wi-Fi 2,4 ГГц и Bluetooth LE.
- Сенсорный экран 2,4 дюйма, 320×240.
- Два микрофона, динамик, кнопки, акселерометр и гироскоп.
- 16 МБ flash и 16 МБ PSRAM.
- USB-C основного блока: питание и прошивка/отладка.
- USB-C подставки DOCK: только питание.
- Стандартный комплект 3B не содержит SENSOR с отсеком 18650. Для работы требуется USB-питание или внешний источник.

Источники: [обзор Espressif](https://github.com/espressif/esp-box/blob/master/docs/hardware_overview/esp32_s3_box_3/hardware_overview_for_box_3.md), [BSP](https://github.com/espressif/esp-bsp/blob/master/bsp/esp-box-3/README.md), [комплектации](https://github.com/espressif/esp-box/blob/master/docs/getting_started.md#contents-of-the-kit).

## Загрузка

Первая собственная установка — USB-кабелем с данными в основной блок. Официальный [ESP Launchpad](https://espressif.github.io/esp-launchpad/?flashConfigURL=https://espressif.github.io/esp-box/launchpad.toml) позволяет выбрать готовый образ или загрузить свой. Для этого устройства выбираются сборки ESP-BOX-3, а не ESP-BOX или Lite.

### Подготовка BOX для сервиса

Для первоначальной подготовки подключите основной блок USB-кабелем с данными и выполните
`nearic operator prepare`. На выпусках с автоматической USB-подготовкой BOX может уже
показывать экран подключения Wi-Fi. Оставьте кабель подключённым, пока CLI получает этикетку.

Для ручного восстановления идентичности используется отдельный режим. После
начала загрузки нажмите и удерживайте аппаратную кнопку Config, пока на экране
не появится «Подготовка BOX по USB». Запустите скрипт из окружения ESP-IDF.
`DEVICE_ID` и `OPERATION_ID` — по 16 байт в base64url без заполнения.
Идентификатор BOX выдаётся и хранится на станции.

```bash
python scripts/prepare-box.py --port "$PORT" --device-id "$DEVICE_ID" --operation-id "$OPERATION_ID"
```

Станция передаёт JSON-ответ в сервисную операцию подготовки. В нём есть
`deviceId`, `operationId`, `previousKeySha256` и `publicKey`. При первом
запуске `previousKeySha256` равен `null`. `publicKey` содержит DER
SubjectPublicKeyInfo в base64url.
При замене передайте тот же `DEVICE_ID`, новый `OPERATION_ID` и
`--previous-key-sha256 "$PREVIOUS_KEY_SHA256"`. Хеш вычисляется от DER прежнего
открытого ключа и передаётся как 32 байта в base64url. При потере ответа войдите
в режим USB-подготовки повторно и отправьте те же три значения.

### Сборка для стенда

Подготовьте HTTPS-адрес сервиса и его CA в PEM, адрес и порт Roughtime,
32 байта корневого публичного ключа Ed25519 в hex и публичную HTTPS-ссылку
на `/box`. Выполните команды из корня репозитория в среде ESP-IDF v5.5.6.
Укажите параметры своего стенда. Значения таймаутов ниже приведены для примера.

```bash
nearic_profile_dir=$(mktemp -d)
python scripts/make-pilot-profile.py --output "$nearic_profile_dir/nearic-pilot.h" \
  --https-host "$SERVICE_HOST" --https-port 443 --https-ca "$SERVICE_CA_PEM" \
  --https-timeout-ms 5000 --roughtime-host "$ROUGHTIME_HOST" --roughtime-port "$ROUGHTIME_PORT" \
  --roughtime-root-key-hex "$ROUGHTIME_PUBLIC_KEY_HEX" \
  --roughtime-max-radius-seconds 2 --roughtime-max-round-trip-ms 2000 \
  --registration-url "$REGISTRATION_URL"

idf.py -C firmware set-target esp32s3
idf.py -C firmware -D "NEARIC_PILOT_PROFILE=$nearic_profile_dir/nearic-pilot.h" build
```

Профиль содержит только открытые параметры. BOX получает свой токен по сети
после USB-подготовки и проверки времени. Для локальной сборки без сервиса
оставьте `NEARIC_PILOT_PROFILE` пустым при конфигурации чистого каталога сборки.

Сборочная станция может включить согласованную иллюстрацию для экрана «Мой BOX».
Передайте абсолютный путь к локальному C-файлу LVGL 9.4, который определяет
`const lv_image_dsc_t nearic_home_character`. Изображение должно укладываться в
поле 296 × 155 px. Профиль и иллюстрацию можно передать в одной команде.

```bash
idf.py -C firmware -D "NEARIC_PILOT_PROFILE=$nearic_profile_dir/nearic-pilot.h" \
  -D "NEARIC_HOME_CHARACTER_SOURCE=$nearic_home_character_source" build
```

Без параметра `NEARIC_HOME_CHARACTER_SOURCE` действуют заголовок, статус и настройки.
Для сборки с иллюстрацией используйте выделенный каталог сборки станции.

### Сборочный архив из CI

Для PR из самого репозитория CI может собрать пилотный образ по открытым GitHub
Actions variables. `NEARIC_PILOT_HTTPS_HOST` включает этот режим и задаёт
DNS-имя HTTPS origin на порту 443. Передайте PEM доверенного CA в
`NEARIC_PILOT_CA_PEM`. Источник времени задают `NEARIC_PILOT_ROUGHTIME_HOST`,
`NEARIC_PILOT_ROUGHTIME_PORT` и `NEARIC_PILOT_ROUGHTIME_KEY` с открытым ключом
в hex. `NEARIC_PILOT_ROUGHTIME_RADIUS_SECONDS` задаёт допустимую
неопределённость по фактическому радиусу источника. Необязательный
`NEARIC_PILOT_VERSION` задаёт версию приложения.

Успешный прогон публикует `nearic-box-unsigned-<SHA сборки>-<номер попытки>` с архивом
`nearic-box-unsigned.tar.gz`. Внутри пять файлов сборки с путями из
`flasher_args.json`. Распакуйте их и передайте каталог в `--build-dir`
[упаковщика комплекта](../../specs/001-device-connection/quickstart.md#комплект-usb-и-ota-из-одной-сборки).
Оператор подписывает образ своим ключом вне CI. Первую USB-установку и OTA
выполняют одним подписанным образом из готового комплекта.

Если порт не обнаружен, проверьте разъём, поддержку передачи данных кабелем и разрешения операционной системы и браузера на доступ к устройству. При необходимости зажмите BOOT, кратко нажмите RESET и отпустите BOOT. Кнопка Connect устанавливает соединение; запись запускается отдельно. [Инструкция Espressif](https://github.com/espressif/esp-box/blob/master/docs/firmware_update.md).

## Заводские демонстрационные прошивки

Демонстрационные образы Espressif позволяют проверить исходное состояние устройства и восстановить штатную прошивку. Их установка не подтверждает совместимость с сервисом Nearic.

Образы и инструкция установки прошивки Nearic публикуются вместе с соответствующим релизом. Текущая готовность компонентов указана в [README](../../README.md#состояние); результаты квалификации должны сопровождать выпуск соответствующей сборки.

## Обязательные измерения

Звук и микрофон на реальном устройстве; touch; доступная память при одновременном голосе и экране; восстановление соединения; передача и обновление кадров; разметка двух образов для OTA; загрузка и откат; USB-восстановление. Числа FPS и задержки до измерений не заявляются.
