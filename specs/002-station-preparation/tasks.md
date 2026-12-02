# Задачи подготовки

- [x] T001 [US1] Создавать подписанный USB-комплект в процессе выпуска, сверять Release.version, Release.appSha256 и Release.bundle.sha256 по [модели](data-model.md), проверять действующую подпись и отказ при подмене. Файлы в scripts/ и .github/workflows/. [HIR-461](https://linear.app/hireminds/issue/HIR-461)
- [x] T002 [US1] Добавить в firmware/main/usb_preparation.c и device_bootstrap.c доказательство для Preparation.deviceId и Preparation.operationId по [контракту](contracts/station.md) и тест повторов, другой платы и неправильного подтверждения. [HIR-462](https://linear.app/hireminds/issue/HIR-462)
- [x] T003 [US2] Реализовать в scripts/ команду станции для Station.token, Preparation.status и полей Label.serial и Label.qrPayload по [модели](data-model.md). Проверить запись, совместимость пакета, возобновление, отзыв станции и повторную печать. [HIR-463](https://linear.app/hireminds/issue/HIR-463)
- [ ] T004 [US3] Сверить весь контракт с сервисом, пройти физическую приёмку из quickstart.md и проверить выпуск и печать на станции. [HIR-464](https://linear.app/hireminds/issue/HIR-464)

- [ ] T005 [US2] Поддержать в scripts/nearic-station.py личный вход v2, проверку Preparation.hardwareId и сохранение канонических Preparation.operationId и Preparation.deviceId по [модели](data-model.md). Проверить продолжение другим оператором с чистым журналом, конфликт идентичности, совместимость v1 и повтор после готовности. [HIR-467](https://linear.app/hireminds/issue/HIR-467)

- [ ] T006 [US1, US2] Поддержать первичную подготовку без Config, сохранить физическое подтверждение смены ключа и продолжить ту же операцию без повторной записи установленного образа. Проверить обрыв и несовместимый выпуск. [HIR-484](https://linear.app/hireminds/issue/HIR-484)

T001 и T002 проверяются независимо. Для сквозного T003 нужны оба результата и HTTP API сервиса. T004 проходит после стендовых проверок.

- [ ] T007 [US4] Реализовать операторский сброс в USB-станции, проверить отмену, повтор между этапами, совместимость с персональным сервисом и первый запуск после очистки. [HIR-485](https://linear.app/hireminds/issue/HIR-485)
