#!/usr/bin/env bash
set -euo pipefail

station_dir=$(cd -- "$(dirname -- "$0")" && pwd)
port=${1:-/dev/ttyACM0}
env_file=${2:-$station_dir/.env}
default_firmware="$station_dir/dist/zigbee_station.bin"
firmware=${3:-$default_firmware}
[[ "$env_file" == /* ]] || env_file="$PWD/$env_file"
[[ "$firmware" == /* ]] || firmware="$PWD/$firmware"

if [[ ! -s "$env_file" ]]; then
    printf 'Missing Unit environment file: %s\n' "$env_file" >&2
    exit 1
fi
if [[ "$firmware" == "$default_firmware" && ! -s "$firmware" ]]; then
    make -C "$station_dir" release
fi
exec make -C "$station_dir" provision "PORT=$port" "ENV_FILE=$env_file" "FIRMWARE_BIN=$firmware"
