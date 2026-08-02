IDF_PY ?= idf.py
PORT ?= /dev/ttyACM0
BAUD ?= 460800
ENV_FILE ?= env.json
SCHEMA_FILE ?= schema.json

.PHONY: all set-target build clean fullclean flash monitor erase provision upload menuconfig size

all: build

set-target:
	$(IDF_PY) set-target esp32c6

build:
	$(IDF_PY) build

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

provision:
	./tools/provision.sh "$(PORT)" "$(ENV_FILE)" "$(SCHEMA_FILE)"

upload:
	./upload.sh "$(PORT)" "$(ENV_FILE)" "$(SCHEMA_FILE)"

menuconfig:
	$(IDF_PY) menuconfig

size:
	$(IDF_PY) size-components
