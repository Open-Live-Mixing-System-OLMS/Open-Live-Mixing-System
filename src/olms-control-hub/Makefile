# Copyright (C) 2026 Francesco Nano
#
# This file is part of the Open Live Mixing System (OLMS).
#
# OLMS is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
# GNU General Public License for more details.
#
# Created with AI collaboration. Visit: https://openlivemixingsystem.org/

# Offline-capable build helper for olms-control-hub.
# Override OLMS_CARGO_VENDOR to point to an external cargo-vendor directory.
VENDOR_DIR ?= $(if $(OLMS_CARGO_VENDOR),$(OLMS_CARGO_VENDOR),$(if $(wildcard vendor),vendor,$(HOME)/olms-cargo-vendor))
CARGO_OFFLINE_FLAGS := --offline --config 'source.crates-io.replace-with="vendored-sources"' --config 'source.vendored-sources.directory="$(VENDOR_DIR)"'

.PHONY: all release test check clean

all: release

release:
	cargo build --release $(CARGO_OFFLINE_FLAGS)

test:
	cargo test $(CARGO_OFFLINE_FLAGS)

check:
	cargo check $(CARGO_OFFLINE_FLAGS)

clean:
	cargo clean
