# Pepeunit Zigbee Station

Двунаправленный Zigbee ↔ MQTT шлюз для Seeed Studio XIAO ESP32-C6 (4 MB).
Устройство формирует собственную Zigbee-сеть в роли Coordinator, подключается к
Pepeunit через Wi-Fi/MQTT и передаёт APS/ZCL кадры без привязки к конкретному
производителю устройств.

## Стек

- ESP-IDF 5.4.x
- ESP Zigbee SDK (`esp-zigbee-lib` 1.6.8)
- ESP-MQTT, `esp_http_client`, ESP-IDF OTA
- Zigbee и Wi-Fi работают на общем 2.4 GHz радиотракте ESP32-C6 с software coexistence

Для большой сети или интенсивного Wi-Fi-трафика Espressif рекомендует двухчиповый
шлюз. Одночиповый XIAO подходит для домашней сети с умеренной нагрузкой.

## Flash layout

| Partition | Size | Purpose |
|---|---:|---|
| `nvs` | 64 KiB | Wi-Fi, Zigbee network state, device registry |
| `pepe_cfg` | 64 KiB | `env.json` and `schema.json` NVS blobs |
| `coredump` | 64 KiB | Crash diagnostics |
| `ota_0` | 1792 KiB | Active/inactive application image |
| `ota_1` | 1792 KiB | Active/inactive application image |

Limits enforced by firmware:

- `env.json`: 16 KiB
- `schema.json`: 32 KiB

Zigbee network keys and stack state remain local in NVS. Pepeunit state storage is
used as a backup of the human-readable device registry, not as a replacement for
the Zigbee stack persistence.

## Build

Initialize ESP-IDF 5.4.x first:

```bash
. "$HOME/esp/esp-idf/export.sh"
make set-target
make build
```

For release builds, set the version embedded in the image:

```bash
PU_COMMIT_VERSION="$(git rev-parse HEAD)" make build
```

Useful targets:

```bash
make build
make flash PORT=/dev/ttyACM0
make monitor PORT=/dev/ttyACM0
make upload PORT=/dev/ttyACM0 ENV_FILE=env.json SCHEMA_FILE=schema.json
make size
```

`upload.sh` builds and flashes the firmware, then generates and flashes the
`pepe_cfg` NVS image from instance-specific `env.json` and `schema.json`.

## Release asset and firmware update

Upload `build/pepeunit_zigbee_station.bin` as the compiled firmware asset.
The `update/pepeunit` payload follows the compiled-client contract:

```json
{
  "PU_COMMIT_VERSION": "new-version",
  "COMPILED_FIRMWARE_LINK": "https://example/pepeunit_zigbee_station.bin"
}
```

The running image downloads the raw ESP-IDF application image into the inactive
OTA partition, validates it, changes the boot partition and restarts. The
bootloader starts the new image and rolls back if it is not confirmed after a
successful application startup.

Do not use a merged `flash.bin`, bootloader image or partition-table image as
`COMPILED_FIRMWARE_LINK`; it must reference the application `.bin`.

## Pepeunit topics

System topics are unchanged:

- input: `update/pepeunit`, `env_update/pepeunit`,
  `schema_update/pepeunit`, `log_sync/pepeunit`
- output: `state/pepeunit`, `log/pepeunit`

Zigbee uses two universal topics:

- `zigbee_command/pepeunit`: all commands sent to the Coordinator
- `zigbee_event/pepeunit`: received frames, registry snapshots, network events and errors

The `type` field inside each JSON payload identifies the operation or event.

Runtime `schema.json` uses the normal Pepeunit map form
`topic-key -> [full MQTT URLs]`. `schema_example.json` declares the topic keys
used when a Unit is created.

## Universal transmit contract

Raw APS:

```json
{
  "type": "aps_send",
  "destination": {"mode": "short", "address": 4660, "endpoint": 1},
  "source_endpoint": 1,
  "profile_id": 260,
  "cluster_id": 6,
  "radius": 0,
  "ack": true,
  "aps_payload_hex": "010001"
}
```

ZCL envelope (firmware creates the ZCL header):

```json
{
  "type": "aps_send",
  "destination": {"mode": "short", "address": 4660, "endpoint": 1},
  "source_endpoint": 1,
  "profile_id": 260,
  "cluster_id": 6,
  "zcl": {
    "frame_control": 1,
    "transaction_sequence": 1,
    "command_id": 1,
    "payload_hex": ""
  }
}
```

For manufacturer-specific ZCL add `manufacturer_code` and set the manufacturer
specific bit (`0x04`) in `frame_control`. Group addressing uses:

```json
{"type": "aps_send", "destination": {"mode": "group", "address": 1}}
```

Incoming frames are published as:

```json
{
  "type": "aps_received",
  "status": 0,
  "source_address": 4660,
  "destination_address": 0,
  "source_endpoint": 1,
  "destination_endpoint": 1,
  "profile_id": 260,
  "cluster_id": 6,
  "aps_payload_hex": "18010a00001001"
}
```

The APS payload remains raw so standard and manufacturer-specific clusters can
be decoded by any server-side implementation.

## Joining and registry

Open the network:

```json
{"type": "permit_join", "seconds": 180}
```

Send this to `zigbee_command/pepeunit`. Device announcements are persisted
locally by IEEE address and published as `device_announce` events. A periodic
snapshot is written through Pepeunit `set_state_storage`; an explicit
`{"type":"registry_sync"}` command publishes and uploads it immediately.

The Zigbee stack itself restores PAN parameters, keys and child relationships
from local NVS after reboot.
