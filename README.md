# zigbee-station

Runs a Zigbee coordinator on ESP32-C6 and bridges APS messages between its Zigbee network and Pepeunit over MQTT.

Parameter | Implementation
-- | --
Type | gateway
Platforms | esp32c6
Contract version | v1

## Work algorithm

The Station joins Wi-Fi and starts its Zigbee coordinator. It forwards APS frames received on its network to `zigbee_event` with addressing, profile, cluster and hexadecimal payload fields. It answers supported ZCL Time attribute reads locally using the synchronized clock and `ZIGBEE_TIMEZONE_OFFSET`.

Send a JSON object to `zigbee_command`. Use `aps_send` to send an APS message to a short or group address, `permit_join` to open or close pairing, `remove_device` to remove a device by IEEE or short address, and `get_state` to request `zigbee_state`. For `aps_send`, provide `aps_payload_hex` or a `zcl` object. For `permit_join`, omit `seconds` to use the configured duration or send `0` to close pairing.

`zigbee_state` reports the coordinator and device roster. The Station publishes it on request, when the roster changes, after a successful backup, and after a minute without another update while MQTT is connected. The Station saves network keys and radio data in an encrypted backup in Unit storage. Keep the same Unit and encryption key to restore the backup to another board. A coordinator with an existing local network can start while Unit storage is unavailable. A board with blank Zigbee storage waits for a verified backup or confirmation that Unit storage is empty. A new coordinator uses the configured Zigbee channel and pairing duration. An existing coordinator starts on the channel saved in its network configuration.

`EnvUpdate` applies the pairing duration, synchronization interval, transmit defaults and time zone. Channel, child capacity and queue sizes are read when the coordinator starts. `IOTopicsUpdate` refreshes MQTT addresses while running.

## Installation

1. Create a Zigbee Station Unit in Pepeunit. Select a tag and `zigbee_station.bin` for the ESP32-C6. The firmware expects at least 4 MB of flash and configures the onboard antenna on the Seeed XIAO ESP32-C6.
2. In **Environment variables**, set `PUC_WIFI_SSID` and `PUC_WIFI_PASS`. Leave the password empty for an open network. Review the Zigbee channel and pairing duration.
3. Download `zigbee_station.bin` and the Unit's `.env` from **Installation**. Connect the board to your computer with a USB-C data cable. Erase its flash, then write both files. [Install esptool](https://docs.espressif.com/projects/esptool/en/latest/esp32c6/installation.html).

   Use OTA for firmware updates on a running V1 Station. Erasing the flash deletes the local Zigbee data. Before a full USB reinstall of an existing station, verify that its encrypted backup is available in Unit storage and use the same Unit credentials in the new `.env`.

   ```sh
   esptool --chip esp32c6 --port PORT --after no-reset erase-flash &&
   esptool --chip esp32c6 --port PORT --after no-reset write-flash 0x0 zigbee_station.bin &&
   esptool --chip esp32c6 --port PORT write-flash 0x1C000 .env
   ```

   Replace `PORT` with the board's serial port. The Station downloads `io_topics.yml` on its first connection.
4. Check that the Unit appears online. Send **Get network state** from `zigbee_command` and check `zigbee_state`.

## Environment

| Name | Type | Default | Description |
| --- | --- | --- | --- |
| `ZIGBEE_CHANNEL` | `int` | `20` | Radio channel for a new Zigbee network. |
| `ZIGBEE_PERMIT_JOIN_SECONDS` | `int` | `180` | Default duration of the pairing window. Use 0 to keep pairing closed. |
| `ZIGBEE_MAX_CHILDREN` | `int` | `32` | Maximum number of direct children of the coordinator. |
| `ZIGBEE_TX_QUEUE_SIZE` | `int` | `16` | Number of pending frames from MQTT to Zigbee. |
| `ZIGBEE_RX_QUEUE_SIZE` | `int` | `32` | Number of pending frames from Zigbee to MQTT. |
| `ZIGBEE_REGISTRY_SYNC_INTERVAL` | `int` | `900` | Interval for synchronizing the coordinator backup in Unit storage. |
| `ZIGBEE_DEFAULT_TX_RADIUS` | `int` | `0` | Maximum transmit radius in hops. Use 0 for the Zigbee stack default. |
| `ZIGBEE_DEFAULT_TX_ACK` | `bool` | `true` | Request APS acknowledgements by default. |
| `ZIGBEE_TIMEZONE_OFFSET` | `int` | `0` | Local offset from UTC used in replies to the ZCL Time cluster. |
| `PUC_WIFI_SSID` | `string` | — | Wi-Fi network name. |
| `PUC_WIFI_PASS` | `string` | — | Wi-Fi password. Leave empty for an open network. |

## Input

| Topic | Type | QoS | Description |
| --- | --- | --- | --- |
| `zigbee_command` | `object` | `0` | Send an APS frame or manage the coordinator's Zigbee network. |
| `update` | `object` | `1` | Update the Unit program to the specified version. |
| `env_update` | `object` | `1` | Download and apply the current .env. |
| `io_topics_update` | `object` | `1` | Download the current io_topics.yml and update subscriptions. |
| `log_sync` | `object` | `1` | Send stored logs through the log Output. |
| `reset` | `object` | `1` | Restart the device or program. |

### Commands

- `zigbee_command` · `Get network state`, `Open pairing for 60 seconds`, `Close pairing`

## Output

| Topic | Type | QoS | Description |
| --- | --- | --- | --- |
| `zigbee_event` | `object` | `0` | APS payloads received from the Zigbee network and results of coordinator commands. |
| `zigbee_state` | `object` | `0` | Zigbee coordinator settings and device roster for monitoring. |
| `state` | `object` | `0` | Report the program version and system state. |
| `log` | `array` | `0` | Send a batch of log entries. |
