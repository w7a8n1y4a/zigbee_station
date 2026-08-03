IDF_PY ?= idf.py
ESPTOOL ?= python -m esptool
PORT ?= /dev/ttyACM0
BAUD ?= 460800
FACTORY_BIN ?= build/zigbee_station.bin
ENV_FILE ?= env.json
SCHEMA_FILE ?= schema.json

.PHONY: all set-target build factory clean fullclean flash monitor erase upload menuconfig size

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

upload:
	./upload.sh "$(PORT)" "$(ENV_FILE)" "$(SCHEMA_FILE)"

menuconfig:
	$(IDF_PY) menuconfig

size:
	$(IDF_PY) size-components
