# Application-owned build; activate a compatible Zephyr environment first.
.DEFAULT_GOAL := help
FW_ROOT := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
FW_OUT ?= $(FW_ROOT)/build
BOARD ?= frdm_imx95/mimx9596/m7
JOBS ?= $(shell nproc)

.PHONY: help check node
help:
	@printf '%s\n' 'make check  Check the active Zephyr development environment' 'make node   Build the generic intercore node app (framed channels)'

check:
	@test -n "$$ZEPHYR_BASE" && test -f "$$ZEPHYR_BASE/share/zephyr-package/cmake/ZephyrConfig.cmake" || { echo 'Activate a Zephyr environment (ZEPHYR_BASE and PATH) first.' >&2; exit 1; }
	@command -v west >/dev/null
	@command -v cmake >/dev/null
	@command -v ninja >/dev/null
	@python3 -c 'import west'

node: check
	@mkdir -p '$(FW_OUT)/logs'
	@bash -o pipefail -c 'env BOARD="$(BOARD)" JOBS="$(JOBS)" FW_SHM_ADDR="$(FW_SHM_ADDR)" FW_SHM_SIZE="$(FW_SHM_SIZE)" CORD_RTOS_MODULE_DIR="$(CORD_RTOS_MODULE_DIR)" bash "$(FW_ROOT)/scripts/build-app.sh" "$(FW_ROOT)/apps/node" "$(FW_OUT)/node" 2>&1 | tee "$(FW_OUT)/logs/node-build.log"'
	@python3 '$(FW_ROOT)/scripts/publish-zephyr.py' '$(FW_OUT)/node/zephyr' '$(FW_OUT)/artifacts/node'
