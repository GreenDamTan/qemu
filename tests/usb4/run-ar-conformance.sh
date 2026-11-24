#!/bin/sh
# Conformance check of the tb3-alpine-ridge profile against the P14s Gen 1
# (docs/ICM-PROTOCOL.md, R17-R21): replay the Linux ICM client's
# conversation from the Assist off / pre-boot off capture
# (tests/captures/p14s-gen1/linux-assistOFF_prebootOFF/*.tar.gz in the
# outer repository, extracted, passed as $1 or in AR_CAPTURE) against the
# fabric with the emulated firmware CM: its ICM commands (driver ready,
# approve, ...), and every config read and write of the host router
# (route 0) and the dock (route 1), the tb3 dialect checklist of
# docs/ARCHITECTURE.md 4.2. Answers, ICM responses and ICM events are
# compared with the captured ones; the device router's figures are
# reported separately. ADL_VERBOSE / ADL_TOP as for
# run-adl-conformance.sh; ADL_MIN_MATCH / ASM_MIN_MATCH thresholds as
# there; AR_STRICT_ICM=1 fails on any ICM response or event difference.
#   scripts/msys2-shell.sh ".../tests/usb4/run-ar-conformance.sh <dir>"
# Copyright (c) 2026 usb4-emu contributors. SPDX-License-Identifier: GPL-2.0-only
set -e
here="$(cd "$(dirname "$0")" && pwd)"
top="$here/../.."
out="${OUT:-$here/build}"
cap="${1:-$AR_CAPTURE}"
[ $# -gt 0 ] && shift
if [ -z "$cap" ]; then
    echo "usage: $0 <extracted capture dir>" >&2
    exit 2
fi
mkdir -p "$out/trace"
python3 "$here/gen-trace-stub.py" "$top/hw/usb4/trace-events" \
    "$out/trace/trace-hw_usb4.h"
python3 "$here/adl-replay.py" "$cap" "$out/ar-replay.txt" --routes 0,1 \
    --domains 0 --device-model ar --icm "$@"
gcc -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter \
    -Wno-sign-compare -Wno-missing-field-initializers -Wno-unused-function \
    -DFABRIC_TEST_ICM \
    -I"$here" -I"$here/stub" -I"$out" -I"$top/include" -I"$top" \
    -I"$top/hw/usb4" $(pkg-config --cflags glib-2.0) \
    "$here/adl-conformance.c" \
    "$top/hw/usb4/usb4-ctl.c" "$top/hw/usb4/usb4-fabric.c" \
    "$top/hw/usb4/usb4-router.c" "$top/hw/usb4/usb4-router-tb3.c" \
    "$top/hw/usb4/usb4-router-adl.c" "$top/hw/usb4/usb4-router-asm.c" \
    "$top/hw/usb4/usb4-router-img.c" "$top/hw/usb4/usb4-router-asm2464.c" \
    "$top/hw/usb4/usb4-preos.c" "$top/hw/usb4/usb4-icm.c" \
    "$top/hw/usb4/usb4-drom.c" \
    "$top/hw/usb4/usb4-tunnel.c" "$top/hw/usb4/usb4-fabric-usb3.c" \
    $(pkg-config --libs glib-2.0) -o "$out/ar-conformance"
"$out/ar-conformance" "$out/ar-replay.txt"
