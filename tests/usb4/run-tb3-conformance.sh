#!/bin/sh
# Device router conformance check of the TB3 device router preset
# (usb4-device dialect=tb3 on a usb4-generic host, docs/USB4-HOSTS.md 8):
# replay the Linux software CM's requests to the host router (route 0)
# and the CalDigit TS3 Plus (route 3) on domain 1 of the Framework 13
# capture (tests/captures/framework13-12th/linux-ts3plus, extracted)
# against intel-adl with a tb3 device router, and compare every answer.
# The device router's figures are reported separately. ADL_VERBOSE /
# ADL_TOP as for run-adl-conformance.sh; ASM_MIN_MATCH=pct fails when the
# device router's share of matching dwords is below pct.
#   scripts/msys2-shell.sh ".../tests/usb4/run-tb3-conformance.sh <dir>"
# Copyright (c) 2026 usb4-emu contributors. SPDX-License-Identifier: GPL-2.0-only
set -e
here="$(cd "$(dirname "$0")" && pwd)"
cap="${1:-$TB3_CAPTURE}"
if [ -z "$cap" ]; then
    echo "usage: $0 <extracted capture dir>" >&2
    exit 2
fi
exec "$here/run-adl-conformance.sh" "$cap" --routes 0,3 --domains 1 \
    --device-model tb3
