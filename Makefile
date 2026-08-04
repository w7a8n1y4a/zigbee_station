IDF_PY ?= idf.py
ESPTOOL ?= python -m esptool
PORT ?= /dev/ttyACM0
BAUD ?= 460800
FACTORY_BIN ?= build/zigbee_station.bin
FIRMWARE_BIN ?= $(if $(wildcard zigbee_station.bin),zigbee_station.bin,$(FACTORY_BIN))
ENV_FILE ?= env.json
SCHEMA_FILE ?= schema.json

.PHONY: all set-target build factory clean fullclean flash monitor erase install upload menuconfig size

all: factory

set-target:
	$(IDF_PY) set-target esp32c6

build:
	$(IDF_PY) build

factory: build
	$(ESPTOOL) --chip esp32c6 merge_bin -o "$(FACTORY_BIN)" \
		--flash_mode dio --flash_freq 80m --flash_size 4MB \
		0x0 build/bootloader/bootloader.bin \
		0x8000 build/partition_table/partition-table.bin \
		0x1A000 build/ota_data_initial.bin \
		0x40000 build/pepeunit_zigbee_station.bin

clean:
	$(IDF_PY) clean

fullclean:
	$(IDF_PY) fullclean

flash:
	$(IDF_PY) -p "$(PORT)" -b "$(BAUD)" flash

monitor:
	$(IDF_PY) -p "$(PORT)" monitor

erase:
	$(IDF_PY) -p "$(PORT)" erase-flash

install:
	@test -f "$(FIRMWARE_BIN)" || { echo "Missing firmware: $(FIRMWARE_BIN)"; exit 1; }
	@test -f "$(ENV_FILE)" || { echo "Missing config: $(ENV_FILE)"; exit 1; }
	@test -f "$(SCHEMA_FILE)" || { echo "Missing config: $(SCHEMA_FILE)"; exit 1; }
	@test "$$(wc -c < "$(ENV_FILE)")" -le 16384 || { echo "$(ENV_FILE) exceeds 16 KiB"; exit 1; }
	@test "$$(wc -c < "$(SCHEMA_FILE)")" -le 32768 || { echo "$(SCHEMA_FILE) exceeds 32 KiB"; exit 1; }
	$(ESPTOOL) --chip esp32c6 --port "$(PORT)" --baud "$(BAUD)" \
		write_flash 0x0 "$(FIRMWARE_BIN)"
	$(ESPTOOL) --chip esp32c6 --port "$(PORT)" --baud "$(BAUD)" \
		write_flash 0x1C000 "$(ENV_FILE)" 0x20000 "$(SCHEMA_FILE)"

upload:
	./upload.sh "$(PORT)" "$(ENV_FILE)" "$(SCHEMA_FILE)"

menuconfig:
	$(IDF_PY) menuconfig

size:
	$(IDF_PY) size-components
