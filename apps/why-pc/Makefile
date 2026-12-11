# SPDX-FileCopyrightText: 2024 Nicolai Electronics
# SPDX-FileCopyrightText: 2026 Anne Jan Brouwer
# SPDX-License-Identifier: CC0-1.0
#
# The WHY2025 badge PC (tab5-pc's tiny386 core): the Makefile of the port kit's example (tanmatsu-snes 8a0f99a).

# Device parameters
DEVICE ?= tanmatsu
PORT ?= /dev/ttyACM0

# Application metadata
APP_SLUG ?= com.github.sebastius.pc
APP_TITLE ?= PC (tiny386)
APP_REVISION ?= 1
APP_DIR ?= /int/apps/$(APP_SLUG)

# Build parameters
# RELEASE=1: no log or console (sdkconfigs/release, which keeps the crash
# record), in a build folder of its own.
RELEASE ?= 0
ifeq ($(RELEASE), 1)
VARIANT := -release
VARIANT_SDKCONFIG := ;sdkconfigs/release
endif
IDF_VERSION ?= v6.0.2
BUILD ?= build/$(DEVICE)$(VARIANT)
SDKCONFIG_DEFAULTS ?= sdkconfigs/general;sdkconfigs/$(DEVICE)$(VARIANT_SDKCONFIG)
SDKCONFIG ?= sdkconfig_$(DEVICE)$(VARIANT)

# SDK: a .IDF_PATH file, then ./esp-idf, then an EIM install
IDF_PATH ?= $(shell if [ -f .IDF_PATH ]; then cat .IDF_PATH; elif [ -d "`pwd`/esp-idf" ]; then echo "`pwd`/esp-idf"; else echo '$(HOME)/.espressif/$(IDF_VERSION)/esp-idf'; fi)
IDF_TOOLS_PATH ?= $(shell if [ -f .IDF_TOOLS_PATH ]; then cat .IDF_TOOLS_PATH; elif [ -d "`pwd`/esp-idf-tools" ]; then echo "`pwd`/esp-idf-tools"; else echo '$(HOME)/.espressif/tools'; fi)
IDF_SOURCE ?= $(shell if [ -f .IDF_PATH ] || [ -d "`pwd`/esp-idf" ]; then echo '$(IDF_PATH)/export.sh'; else echo '$(HOME)/.espressif/tools/activate_idf_$(IDF_VERSION).sh'; fi)
IDF_EXPORT_QUIET ?= 1
IDF_GITHUB_ASSETS ?= dl.espressif.com/github_assets

MAKEFLAGS += --silent
SHELL := /usr/bin/env bash

ifeq ($(DEVICE), why2025)
IDF_TARGET ?= esp32p4
else ifeq ($(DEVICE), tanmatsu)
IDF_TARGET ?= esp32p4
else
$(error "Unknown device $(DEVICE): tanmatsu or why2025")
endif

IDF_PARAMS := -B $(BUILD) -DDEVICE=$(DEVICE) -DSDKCONFIG_DEFAULTS="$(SDKCONFIG_DEFAULTS)" -DSDKCONFIG=$(SDKCONFIG) -DIDF_TARGET=$(IDF_TARGET)

export IDF_PATH
export IDF_TOOLS_PATH
export IDF_GITHUB_ASSETS
export IDF_EXPORT_QUIET

.PHONY: all
all: build

.PHONY: check-sdk
check-sdk:
	@if test -d $(IDF_PATH); then \
		printf '%s\n' "ESP-IDF $(IDF_VERSION) found!"; \
	else \
		printf 'ESP-IDF SDK not found. %s\n' "Install ESP-IDF $(IDF_VERSION) and put its path in .IDF_PATH." >&2; \
		exit 1; \
	fi

.PHONY: build
build: check-sdk
	source "$(IDF_SOURCE)" >/dev/null && idf.py $(IDF_PARAMS) build

.PHONY: reconfigure
reconfigure: check-sdk
	source "$(IDF_SOURCE)" >/dev/null && idf.py $(IDF_PARAMS) reconfigure

.PHONY: menuconfig
menuconfig:
	source "$(IDF_SOURCE)" && idf.py $(IDF_PARAMS) menuconfig

.PHONY: size
size:
	source "$(IDF_SOURCE)" && idf.py $(IDF_PARAMS) size

# An existing sdkconfig_<device> wins over the fragments: delete it with the
# build folder.
.PHONY: clean
clean:
	rm -rf $(BUILD)
	rm -f sdkconfig_*

.PHONY: fullclean
fullclean: clean
	rm -rf build managed_components

include ../tanmatsu-port-kit/port-kit.mk
