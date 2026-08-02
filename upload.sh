#!/usr/bin/env bash
set -euo pipefail

PORT="${1:-/dev/ttyACM0}"
ENV_FILE="${2:-env.json}"
SCHEMA_FILE="${3:-schema.json}"
BAUD="${BAUD:-460800}"

idf.py build
idf.py -p "$PORT" -b "$BAUD" flash
"$(dirname "$0")/tools/provision.sh" "$PORT" "$ENV_FILE" "$SCHEMA_FILE"

echo "Firmware and Pepeunit configuration uploaded to $PORT"
