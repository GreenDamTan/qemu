#!/usr/bin/env python3
# Generate hw/usb4/usb4-tb3-sw-data.h: the power-on state of the
# Thunderbolt 3 device router (CalDigit TS3 Plus, Alpine Ridge C 4C,
# router 8086:15d3) as a USB4 host's software connection manager finds
# it, from the Framework Laptop 13 (12th gen) Linux capture
# (tests/captures/framework13-12th/linux-ts3plus, extracted).
#
#   python3 tests/usb4/gen-tb3-sw-data.py <extracted capture dir> \
#       hw/usb4/usb4-tb3-data.h hw/usb4/usb4-tb3-sw-data.h
#
# The tb3 device router model resets to the register images of
# usb4-tb3-data.h, captured on the ThinkPad P14s under the Alpine Ridge
# firmware CM (docs/ICM-PROTOCOL.md 5): the state after the firmware CM
# configured the dock. Under a software CM the same dock starts from its
# power-on state. This script emits the Router CS dwords where the two
# differ, as an overlay on the P14s image.
#
# Rule: the device session starts at the re-plug after the host router
# reset (SESSION_START, "0:3: hotplug: scanning" in dmesg-live.txt); every
# Router CS dword of route 3 on domain 1 that Linux read in that session
# before it wrote it gives the power-on value. The accessible windows are
# those of the debugfs dump of 1-3 (snap-6-approved). Below MODEL_END
# (up to the second link controller port block) the model stores the
# dwords and the overlay lists where they differ from the P14s image.
# Above it are the vendor capabilities that follow the link controller
# (VSEC 7, 9 and 10), emitted as read-only values (the first read in the
# session, else the dump). Path CS power-on values are the session's
# first reads too. The link controller UUID (lc.c:tb_lc_read_uuid,
# router dwords 0x102-0x105) is emitted separately.
#
# Copyright (c) 2026 usb4-emu contributors
# SPDX-License-Identifier: GPL-2.0-only

import importlib.util
import os
import re
import sys

CS_PATH, CS_RTR = 0, 2
DOMAIN, ROUTE = 1, 3
SESSION_START = 85.30
MODEL_END = 0x2ed           # model storage: router dwords below this
LC_UUID = 0x102             # link controller common registers + 3

here = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location(
    'gen_asm2464', os.path.join(here, 'gen-asm2464-data.py'))
gen = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gen)


def first_reads(trace, cs):
    """{off} (Router CS) or {(adp, off)} (Path CS) values read before
    written, from SESSION_START."""
    written, first = set(), {}
    for f in gen.trace_records(trace):
        if f['t'] < SESSION_START or f.get('route') != ROUTE or \
                f.get('domain') != DOMAIN or f.get('config') != cs:
            continue
        for i in range(f['len']):
            key = f['offset'] + i if cs == CS_RTR else \
                (f['port'], f['offset'] + i)
            if f['k'] == 'tb_tx' and f.get('type') == 'TB_CFG_PKG_WRITE':
                if key not in first:
                    written.add(key)
            elif f['k'] == 'tb_rx' and f.get('type') == 'TB_CFG_PKG_READ':
                if key not in written and key not in first and \
                        3 + i < len(f['data']):
                    first[key] = f['data'][3 + i]
    return first


def windows(regs_path):
    """Accessible [start, end) ranges of a debugfs regs dump."""
    acc = []
    for line in open(regs_path):
        if line.startswith('#') or not line.strip():
            continue
        f = line.split()
        acc.append((int(f[0], 16), 'not' not in line))
    out, start = [], None
    for off, ok in acc:
        if ok and start is None:
            start = off
        elif not ok and start is not None:
            out.append((start, off))
            start = None
    if start is not None:
        out.append((start, acc[-1][0] + 1))
    return out


def p14s_image(hdr_path):
    src = open(hdr_path).read()
    m = re.search(r'tb3_rtr_dev_regs\[\] = \{(.*?)\};', src, re.S)
    return {int(a, 16): int(b, 16) for a, b in
            re.findall(r'\{ (0x[0-9a-f]+), (0x[0-9a-f]+) \}', m.group(1))}


def regs_c(name, items):
    s = 'static const USB4Tb3Reg %s[] = {\n' % name
    for i in range(0, len(items), 3):
        s += '    ' + ' '.join('{ 0x%03x, 0x%08x },' % r
                               for r in items[i:i + 3]) + '\n'
    return s + '};\n'


def main():
    cap_dir, p14s_hdr, out_path = sys.argv[1], sys.argv[2], sys.argv[3]
    snap = os.path.join(cap_dir, 'snap-6-approved', 'debugfs-thunderbolt',
                        '1-3', 'regs')
    trace = os.path.join(cap_dir, 'trace-thunderbolt.txt')
    fr = first_reads(trace, CS_RTR)
    fpath = first_reads(trace, CS_PATH)
    path = sorted(((a << 8) | off, v) for (a, off), v in fpath.items() if v)
    if any((off & 0xff) >= 16 and not (off & 1) and v >> 31
           for off, v in path):
        raise SystemExit('a power-on path entry of HopID >= 8 is valid')
    allwin = windows(snap)
    win = [(s, min(e, MODEL_END)) for s, e in allwin if s < MODEL_END]
    xwin = [(s, e) for s, e in allwin if s >= MODEL_END]
    if len(win) != 2 or win[0][0] != 0 or not xwin:
        raise SystemExit('unexpected accessible windows %s' % allwin)
    dump = {}
    for line in open(snap):
        f = line.split()
        if line.startswith('#') or len(f) < 5:
            continue
        dump[int(f[0], 16)] = int(f[4], 16)
    xregs = []
    for s, e in xwin:
        for off in range(s, e):
            v = fr.get(off, dump.get(off, 0))
            if v:
                xregs.append((off, v))
    img = p14s_image(p14s_hdr)
    uuid = [fr.get(LC_UUID + i) for i in range(4)]
    if None in uuid:
        raise SystemExit('link controller UUID not read in the session')

    ov = []
    for off in sorted(fr):
        if not any(s <= off < e for s, e in win):
            continue
        if off == 0 or LC_UUID <= off < LC_UUID + 4:
            continue        # identity and UUID are set by the model
        if fr[off] != img.get(off, 0):
            ov.append((off, fr[off]))

    o = ['''/*
 * Thunderbolt 3 device router under a software connection manager:
 * power-on Router CS values
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * GENERATED by tests/usb4/gen-tb3-sw-data.py from the Framework Laptop
 * 13 (12th gen) capture with the CalDigit TS3 Plus attached,
 * tests/captures/framework13-12th/linux-ts3plus (observed data). The
 * Router CS dwords where the dock's power-on state, as the Linux
 * software CM read it after a re-plug, differs from the P14s image of
 * usb4-tb3-data.h (the state the Alpine Ridge firmware CM leaves). It is
 * an overlay on tb3_rtr_dev; values not listed are as in that image.
 * Do not edit by hand.
 */
''']
    o.append('/* Accessible Router CS windows (debugfs dump of 1-3) */')
    o.append('#define TB3_SW_RTR_WIN0_END   0x%03x' % win[0][1])
    o.append('#define TB3_SW_RTR_WIN1_START 0x%03x' % win[1][0])
    o.append('#define TB3_SW_RTR_WIN1_END   0x%03x' % win[1][1])
    o.append('/* Read-only windows above them, [start, end) */')
    o.append('static const struct { uint16_t start, end; } tb3_sw_xwin[] = {')
    o.append('    ' + ' '.join('{ 0x%03x, 0x%03x },' % w for w in xwin))
    o.append('};')
    o.append('#define TB3_SW_RTR_CS_SIZE    0x%03x\n' % xwin[-1][1])
    o.append('/* Link controller UUID, router dwords 0x102-0x105 */')
    o.append('static const uint32_t tb3_sw_lc_uuid[4] = {')
    o.append('    ' + ', '.join('0x%08x' % v for v in uuid) + ',')
    o.append('};\n')
    o.append(regs_c('tb3_rtr_dev_sw_regs', ov))
    o.append('/*')
    o.append(' * Non-zero dwords of the read-only windows (vendor capabilities')
    o.append(' * 7, 9 and 10 after the link controller), sorted by offset')
    o.append(' */')
    o.append(regs_c('tb3_rtr_dev_sw_xregs', xregs))
    o.append('/*')
    o.append(' * Non-zero power-on Path CS dwords, .off = adapter << 8 | dword')
    o.append(' * (HopID 0 of the lane adapters, and defaults in the other')
    o.append(' * entries; none of HopID 8 and above is valid)')
    o.append(' */')
    o.append(regs_c('tb3_dev_sw_path', path).rstrip('\n'))

    with open(out_path, 'w', newline='\n') as fp:
        fp.write('\n'.join(o) + '\n')


if __name__ == '__main__':
    main()
