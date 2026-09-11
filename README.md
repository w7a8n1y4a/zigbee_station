# Zigbee2Mqtt Station ESP32-C6

Parameter | Implementation
-- | --
Description | Поднимает `Zigbee Coordinator` на `ESP32-C6` и пробрасывает сырые `APS` кадры между `Zigbee` сетью и `MQTT`. Синхронизирует состав сети с хранилищем `Pepeunit`, чтобы новая плата с теми же кредами подняла ту же сеть
Lang | `C (ESP-IDF)`
Hardware | `esp32c6`
Firmware | [zigbee_station.bin](https://git.pepemoss.com/pepe/pepeunit/units/esp32/zigbee_station/-/releases)
Stack | [ESP-IDF 5.4](https://docs.espressif.com/projects/esp-idf/en/v5.4.2/esp32c6/index.html), [esp-zigbee-lib 1.6.8](https://components.espressif.com/components/espressif/esp-zigbee-lib), [pepeunit_esp_idf_client](https://git.pepemoss.com/pepe/pepeunit/libs/pepeunit_esp_idf_client)
Version | 1.3.0
License | AGPL v3 License
Authors | Ivan Serebrennikov <admin@silberworks.com>

## Env variable assignment

Variable | Description
-- | --
`ZIGBEE_CHANNEL` | Канал `Zigbee` от `11` до `26`
`ZIGBEE_PERMIT_JOIN_SECONDS` | Время открытия сети для подключения устройств в секундах, максимум `254`
`ZIGBEE_MAX_CHILDREN` | Максимальное количество непосредственных дочерних устройств `Coordinator`
`ZIGBEE_TX_QUEUE_SIZE` | Размер очереди `MQTT` → `Zigbee`
`ZIGBEE_RX_QUEUE_SIZE` | Размер очереди `Zigbee` → `MQTT`
`ZIGBEE_REGISTRY_SYNC_INTERVAL` | Интервал резервного копирования registry в `Pepeunit`, секунды
`ZIGBEE_DEFAULT_TX_RADIUS` | Максимальное число `Zigbee` hops, `0` выбирает значение стека
`ZIGBEE_DEFAULT_TX_ACK` | Запрашивать `APS ACK` по умолчанию: `true` или `false`
`ZIGBEE_TIMEZONE_OFFSET` | Смещение локального времени от `UTC` в секундах для ответов `Time` cluster, например `10800` для `UTC+3`
`PUC_WIFI_SSID` | Имя сети `WiFi`
`PUC_WIFI_PASS` | Пароль от сети `WiFi`

## Assignment of Device Topics

Topic | Description
-- | --
`zigbee_command/pepeunit` | Принимает JSON-команды (входящие). Примеры: `{"type": "permit_join", "seconds": 180}`, `{"type": "remove_device", "ieee": "aabbccddeeff0011"}`, `{"type": "get_state"}`, `{"type": "aps_send", "destination": {"mode": "short", "address": 4660, "endpoint": 1}, "cluster_id": 6, "aps_payload_hex": "010102"}`
`zigbee_state/pepeunit` | Публикует JSON состава сети (исходящий): канал, PAN, IEEE координатора, `permit_join_seconds` и список доверенных устройств. `network_key` в `MQTT` не отправляется
`zigbee_event/pepeunit` | Публикует события (исходящие): сырой кадр `aps_received` с `source_address`, `source_ieee`, `aps_payload_hex`; статусы `permit_join`, `remove_device`, `tx_rejected`, `tx_error`, `command_rejected`

## Work algorithm

1. При первом старте `env.json` и `schema.json` копируются из flash в `NVS`
2. Подключение к `WiFi`
3. Подключение к `MQTT` брокеру
4. Из хранилища `Pepeunit` загружается снимок `Zigbee` сети: ключ, PAN, IEEE координатора и список устройств
5. Если снимка нет — создаётся новая сеть, join открыт на `ZIGBEE_PERMIT_JOIN_SECONDS` секунд
6. Если снимок есть — поднимается та же сеть; устройства, которых нет в снимке, удаляются
7. В `zigbee_state/pepeunit` публикуется состав сети без `network_key`; полный снимок с зашифрованным ключом пишется в хранилище `Pepeunit`
8. Подписка на входящие `MQTT` топики
9. Устройство ожидает активности в `zigbee` и `mqtt`
10. Далее описаны команды получаемые устройством из mqtt топика `zigbee_command/pepeunit`
11. `permit_join` - открывает сеть для подключения новых устройств. Без `seconds` берётся `ZIGBEE_PERMIT_JOIN_SECONDS`, `0` закрывает сеть. Пример: `{"type": "permit_join", "seconds": 180}`
12. `remove_device` - удаляет устройство из сети по `ieee` или `short_address`. Примеры: `{"type": "remove_device", "ieee": "aabbccddeeff0011"}`, `{"type": "remove_device", "short_address": 4660}`
13. `aps_send` - передаёт `APS` кадр во внутрь `zigbee` сети. Пример: `{"type": "aps_send", "destination": {"mode": "short", "address": 4660, "endpoint": 1}, "cluster_id": 6, "aps_payload_hex": "010102"}`
14. `aps_send` - то же через объект `zcl`. Пример: `{"type": "aps_send", "destination": {"mode": "short", "address": 4660, "endpoint": 1}, "cluster_id": 6, "zcl": {"frame_control": 1, "command_id": 2}}`
15. `get_state` - заставляет устройство опубликовать текущее состояние `zigbee` сети в топик `zigbee_state/pepeunit`. Пример: `{"type": "get_state"}`
16. Устройство постоянно ожидает активности в `zigbee` сети
17. Если другие `zigbee` устройства отправляют `APS` кадры, они пересылаются в топик `zigbee_event/pepeunit`; ответы `ZCL Time Read Attributes` обрабатываются локально и в `MQTT` не уходят
18. Любое локальное изменение состава (`join`, `leave`, `remove`) сразу записывается в хранилище `Pepeunit`

## Installation

1. Установите `esptool` командой `python -m pip install esptool`
2. Создайте `Unit` в `Pepeunit`
3. Установите переменные окружения в `Pepeunit`
4. Скачайте архив с `env.json` и `schema.json` из `Pepeunit`; распакуйте архив
5. Скачайте `zigbee_station.bin` из [releases](https://git.pepemoss.com/pepe/pepeunit/units/esp32/zigbee_station/-/releases) в ту же директорию
6. Подключите `esp32c6` по `USB`
7. Выдайте права `sudo chmod 777 /dev/ttyACM0`
8. Выполните `esptool --chip esp32c6 --port /dev/ttyACM0 --baud 460800 write-flash 0x0 zigbee_station.bin && esptool --chip esp32c6 --port /dev/ttyACM0 --baud 460800 write-flash 0x1C000 env.json 0x20000 schema.json`
9. Перезагрузите устройство кнопкой `reset`
