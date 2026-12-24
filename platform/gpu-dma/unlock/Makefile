# SPDX-License-Identifier: GPL-2.0-only
NV         := 610.43.03
PYTHON     ?= python3
INPUTS     ?= $(HOME)/.cache/gpu-unlock/inputs
ASSETS     ?= $(HOME)/.cache/gpu-unlock/assets
NV_SOURCE  := NVIDIA-kernel-module-source-$(NV)
NV_INSTALLER := NVIDIA-Linux-x86_64-$(NV)-no-compat32.run

.PHONY: firmware
firmware:
	rm -rf $(ASSETS).src
	mkdir -p $(ASSETS).src
	tar -xf $(INPUTS)/$(NV_SOURCE).tar.xz -C $(ASSETS).src
	$(PYTHON) firmware/extract_gsp.py "$$(realpath $(INPUTS)/$(NV_INSTALLER))" $(ASSETS)
	$(PYTHON) firmware/extract_boot_assets.py $(ASSETS).src/$(NV_SOURCE) $(ASSETS)
