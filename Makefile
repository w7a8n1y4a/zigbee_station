.DEFAULT_GOAL := build

TARGET ?= esp32c6
PORT ?= /dev/ttyACM0
BAUD ?= 460800
ESP32_IMAGE ?= espressif/idf:v5.4.2
ENV_FILE ?= .env
SDK_COMMIT := e6c340e64a4cf39359e4ca57647e76322aeed00d
SDK_URL ?= https://git.pepemoss.com/pepe/pepeunit/libs/pepeunit_esp_idf_client.git
LOCAL_SDK := $(abspath ../../../libs/pepeunit_esp_idf_client)
SDK_DIR ?= $(if $(wildcard $(LOCAL_SDK)/.git),$(LOCAL_SDK),$(CURDIR)/.deps/pepeunit_esp_idf_client)

ifneq ($(TARGET),esp32c6)
$(error Zigbee Station supports TARGET=esp32c6)
endif

PROJECT := $(CURDIR)/build/$(TARGET)/project
SDK_STAGE := $(PROJECT)/pepeunit_esp_idf_client
DIST := $(CURDIR)/dist
ARTIFACT := $(DIST)/zigbee_station.bin
FIRMWARE_BIN ?= $(ARTIFACT)
DOCKER := docker run --rm --user $(shell id -u):$(shell id -g) --env HOME=/tmp
IDF := $(DOCKER) --mount "type=bind,source=$(PROJECT),target=/project" \
       --mount "type=bind,source=$(SDK_STAGE),target=/opt/pepeunit_esp_idf_client,readonly" \
       --workdir /project $(ESP32_IMAGE) idf.py -B /project/out \
       -D IDF_TARGET=$(TARGET) -D PEPEUNIT_CLIENT_DIR=/opt/pepeunit_esp_idf_client
FLASH := $(DOCKER) --device="$(PORT)" --group-add "$$(stat -c %g "$(PORT)")"

.PHONY: sdk prepare build release ota factory provision install upload targets

targets:
	@printf '%s\n' $(TARGET)

sdk:
	@if [ ! -e "$(SDK_DIR)/.git" ]; then \
	  mkdir -p "$(dir $(SDK_DIR))" && git clone --no-checkout "$(SDK_URL)" "$(SDK_DIR)"; \
	fi
	@if ! git -C "$(SDK_DIR)" cat-file -e '$(SDK_COMMIT)^{commit}'; then \
	  git -C "$(SDK_DIR)" fetch "$(SDK_URL)" "$(SDK_COMMIT)"; \
	fi

prepare: sdk
	mkdir -p "$(SDK_STAGE)"
	cp CMakeLists.txt sdkconfig.defaults partitions.csv dependencies.lock "$(PROJECT)/"
	cp -R main "$(PROJECT)/"
	git -C "$(SDK_DIR)" archive "$(SDK_COMMIT)" CMakeLists.txt Kconfig idf_component.yml include src | \
	  tar -x -C "$(SDK_STAGE)"
	patch --batch --forward --quiet -p1 -d "$(SDK_STAGE)" < patches/esp-idf-client-console-log.patch
	patch --batch --forward --quiet -p1 -d "$(SDK_STAGE)" < patches/esp-idf-client-transport-memory.patch

build: prepare
	$(IDF) build

release: prepare
	mkdir -p "$(DIST)"
	$(IDF) build merge-bin -o /project/out/release.bin
	cp "$(PROJECT)/out/release.bin" "$(ARTIFACT)"

ota factory: release

# The merged image is for initial provisioning. Existing mesh data is kept by OTA.
provision:
	@test -s "$(ENV_FILE)" || { echo 'Set ENV_FILE to the downloaded Unit .env'; exit 1; }
	@test "$$(wc -c < "$(ENV_FILE)")" -le 16384 || { echo '.env exceeds the staging partition'; exit 1; }
	@test -s "$(FIRMWARE_BIN)" || { echo 'Set FIRMWARE_BIN or run make release first'; exit 1; }
	$(FLASH) --mount "type=bind,source=$(abspath $(FIRMWARE_BIN)),target=/firmware.bin,readonly" \
	  $(ESP32_IMAGE) python -m esptool --chip $(TARGET) --port "$(PORT)" --baud $(BAUD) \
	  --after no_reset write_flash 0x0 /firmware.bin
	$(FLASH) --mount "type=bind,source=$(abspath $(ENV_FILE)),target=/provision.env,readonly" \
	  $(ESP32_IMAGE) python -m esptool --chip $(TARGET) --port "$(PORT)" --baud $(BAUD) \
	  write_flash 0x1C000 /provision.env

install: provision

upload:
	./upload.sh "$(PORT)" "$(ENV_FILE)" "$(FIRMWARE_BIN)"
