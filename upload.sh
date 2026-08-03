#!/usr/bin/env bash
set -euo pipefail

PORT="${1:-/dev/ttyACM0}"
ENV_FILE="${2:-env.json}"
SCHEMA_FILE="${3:-schema.json}"
BAUD="${BAUD:-460800}"

[[ -f "$ENV_FILE" ]] || { echo "Missing $ENV_FILE" >&2; exit 1; }
[[ -f "$SCHEMA_FILE" ]] || { echo "Missing $SCHEMA_FILE" >&2; exit 1; }
(( $(wc -c < "$ENV_FILE") <= 16384 )) || { echo "env.json exceeds 16 KiB" >&2; exit 1; }
(( $(wc -c < "$SCHEMA_FILE") <= 32768 )) || { echo "schema.json exceeds 32 KiB" >&2; exit 1; }

make factory
python -m esptool --chip esp32c6 --port "$PORT" --baud "$BAUD" \
    write_flash 0x0 build/zigbee_station.bin
python -m esptool --chip esp32c6 --port "$PORT" --baud "$BAUD" \
    write_flash 0x1C000 "$ENV_FILE" 0x20000 "$SCHEMA_FILE"

echo "Firmware, env.json and schema.json uploaded to $PORT"
