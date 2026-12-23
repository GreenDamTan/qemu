# SPDX-License-Identifier: GPL-2.0-or-later
# Build a private hostapd with only the virtual RTW88 transport.
WPA_SOURCE ?= wpa_2.10.orig.tar.xz
WPA_SHA256 := b39f85be9d8fd58adee1acae3735ec0a1f7bdc460fe3f6fd76a1d57e9ac910c6
OUT ?= build

.PHONY: all
all: $(OUT)/hostapd/hostapd

$(OUT)/hostapd/hostapd: driver.c hostapd.config $(WPA_SOURCE)
	echo '$(WPA_SHA256)  $(WPA_SOURCE)' | sha256sum -c -
	mkdir -p $(OUT)
	tar -xf $(WPA_SOURCE) -C $(OUT) --strip-components=1
	cp driver.c $(OUT)/src/drivers/driver_none.c
	cp hostapd.config $(OUT)/hostapd/.config
	$(MAKE) -C $(OUT)/hostapd hostapd
