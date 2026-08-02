#!/usr/bin/env bash
set -euo pipefail

PORT="${1:-/dev/ttyACM0}"
ENV_FILE="${2:-env.json}"
SCHEMA_FILE="${3:-schema.json}"
PARTITION_SIZE="0x10000"
PARTITION_OFFSET="0x1C000"
OUT_DIR="build/provision"
CSV_FILE="$OUT_DIR/pepe_cfg.csv"
BIN_FILE="$OUT_DIR/pepe_cfg.bin"

: "${IDF_PATH:?IDF_PATH must point to an initialized ESP-IDF installation}"

for file in "$ENV_FILE" "$SCHEMA_FILE"; do
    if [[ ! -f "$file" ]]; then
        echo "Required configuration file not found: $file" >&2
        exit 1
    fi
done

mkdir -p "$OUT_DIR"
ENV_ABS="$(realpath "$ENV_FILE")"
SCHEMA_ABS="$(realpath "$SCHEMA_FILE")"

cat >"$CSV_FILE" <<EOF
key,type,encoding,value
pepeunit,namespace,,
env_json,file,binary,$ENV_ABS
schema_json,file,binary,$SCHEMA_ABS
EOF

python "$IDF_PATH/components/nvs_flash/nvs_partition_generator/nvs_partition_gen.py" \
    generate --version 2 "$CSV_FILE" "$BIN_FILE" "$PARTITION_SIZE"

if [[ "${GENERATE_ONLY:-0}" == "1" ]]; then
    echo "Generated $BIN_FILE"
    exit 0
fi

esptool.py --chip esp32c6 --port "$PORT" write_flash "$PARTITION_OFFSET" "$BIN_FILE"
echo "Provisioned env.json and schema.json into pepe_cfg"
