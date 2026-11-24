#!/bin/sh
# Build and run the standalone USB4 fabric test with the MSYS2 UCRT64
# toolchain (or any gcc with glib-2.0 development files).
#   scripts/msys2-shell.sh "/d/.../src/qemu/tests/usb4/run-fabric-test.sh"
# Copyright (c) 2026 usb4-emu contributors. SPDX-License-Identifier: GPL-2.0-only
set -e
here="$(cd "$(dirname "$0")" && pwd)"
top="$here/../.."
out="${OUT:-$here/build}"
mkdir -p "$out/trace"
python3 "$here/gen-trace-stub.py" "$top/hw/usb4/trace-events" \
    "$out/trace/trace-hw_usb4.h"
gcc -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter \
    -Wno-sign-compare -Wno-missing-field-initializers \
    -I"$here/stub" -I"$out" -I"$top/include" -I"$top" -I"$top/hw/usb4" \
    $(pkg-config --cflags glib-2.0) \
    "$here/fabric-test.c" \
    "$top/hw/usb4/usb4-ctl.c" "$top/hw/usb4/usb4-fabric.c" \
    "$top/hw/usb4/usb4-router.c" "$top/hw/usb4/usb4-router-tb3.c" \
    "$top/hw/usb4/usb4-router-adl.c" "$top/hw/usb4/usb4-router-asm.c" \
    "$top/hw/usb4/usb4-router-img.c" "$top/hw/usb4/usb4-router-asm2464.c" \
    "$top/hw/usb4/usb4-preos.c" \
    "$top/hw/usb4/usb4-drom.c" \
    "$top/hw/usb4/usb4-tunnel.c" "$top/hw/usb4/usb4-fabric-usb3.c" \
    $(pkg-config --libs glib-2.0) -o "$out/fabric-test"
"$out/fabric-test"
