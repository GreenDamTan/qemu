#!/usr/bin/env python3
# Extract the Linux software CM's conversation with the host router (route
# 0) and, optionally, device routers from a Framework 13 (12th gen)
# capture's tracepoint log, as a replay script for
# tests/usb4/adl-conformance.c (docs/USB4-HOSTS.md,
# docs/captures/ORICO-ASM2464.md).
#
#   python3 tests/usb4/adl-replay.py <extracted capture dir> <out file> \
#       [--routes 0,3] [--domains 1] [--device-model asm2464] \
#       [--chain 303:asm2464]
#
# Without options: route 0 of both domains, format version 1 (as for the
# intel-adl check). With --routes listing a device router, format version
# 2: every R/W record carries the route (hex) after the time, and the D
# record names the device router model the replay attaches. --chain adds
# a device router of the given model, plugged in at the given route behind
# the first device router (a daisy chain, linux-ts3plus-orico).
#
# Output, one record per line, times in ms from the domain's first record:
#   V 2                        format version 2 (absent: version 1)
#   D <domain> [<model> [<route>:<model>]]   start of a domain, with the
#                              device router model and a chained one
#   P <usb4 port> <0|1>        device present on that port at the start
#   R <t> [<route>] <cs> <adp> <off> <len> OK/<hdr> <dw>...
#                              read and its answer
#   R <t> [<route>] <cs> <adp> <off> <len> ERR <code>   read answered by error
#   W <t> [<route>] <cs> <adp> <off> <len> <dw>... OK/<hdr>|ERR <code>
#   (<hdr>: the answer's DW2 in hex, Address, Length, Adapter Num and
#   Configuration Space of the response header, Spec Table 6-3)
#   E <t> <adp> <unplug>       hot plug event sent by the host router
#   F <t> <route> <adp> <unplug>  (version 2) hot plug event sent by a
#                              device router
#   A <t> <adp> <unplug>       hot plug acknowledgment sent by the CM
#   X <t>                      request with no answer in the trace
#   I <cs> <adp> <off> <dw>... state left by an earlier CM, written first
#   S <t>                      platform power cycle (host router and all
#                              routers behind it)
# Version 2 also recovers the complete second record of the few trace
# lines that hold two records (the first one is truncated and lost).
# Copyright (c) 2026 usb4-emu contributors
# SPDX-License-Identifier: GPL-2.0-only

import os
import re
import sys

TRACE = re.compile(r'\s([\d.]+): (tb_\w+): (.*)')
KV = re.compile(r'(\w+)=(\[[^\]]*\]|[^,]+)')
REC = re.compile(r'\s[\d.]+: tb_\w+: ')


def records(path, last_record=False):
    for line in open(path):
        # the task that sent it ("cat-11747 [007] ..." -> "cat")
        comm = line.split('[', 1)[0].strip().rsplit('-', 1)[0]
        if last_record:
            starts = [m.start() for m in REC.finditer(line)]
            if not starts:
                continue
            line = line[starts[-1]:]
        m = TRACE.search(line)
        if not m:
            continue
        f = dict(KV.findall(m.group(3)))
        f['t'] = float(m.group(1))
        f['k'] = m.group(2)
        f['comm'] = comm
        try:
            if 'data' in f:
                f['data'] = [int(x, 16) for x in
                             f['data'].strip('[]').split(',') if x.strip()]
            for k in ('offset', 'len', 'port', 'config', 'domain'):
                if k in f:
                    f[k] = int(f[k], 0)
            f['route'] = int(f['route'], 16) if 'route' in f else None
        except ValueError:
            if not last_record:
                raise
            continue
        yield f


def opts(argv):
    o = {'routes': [0], 'domains': [0, 1], 'model': None, 'chain': None}
    i = 0
    while i < len(argv):
        if argv[i] == '--routes':
            o['routes'] = [int(x, 16) for x in argv[i + 1].split(',')]
        elif argv[i] == '--domains':
            o['domains'] = [int(x) for x in argv[i + 1].split(',')]
        elif argv[i] == '--device-model':
            o['model'] = argv[i + 1]
        elif argv[i] == '--chain':
            o['chain'] = argv[i + 1]
        elif argv[i] == '--exclude-comm':
            # leave out the requests one task sent (P14s: "cat", the
            # capture tool's debugfs register dumps)
            o['exclude'] = argv[i + 1]
        elif argv[i] == '--icm':
            # Alpine Ridge firmware CM (run-ar-conformance.sh): also the
            # ICM commands (C), responses (Q) and events (N)
            o['icm'] = True
            i += 1
            continue
        else:
            raise SystemExit('unknown option ' + argv[i])
        i += 2
    return o


def main():
    cap, out = sys.argv[1], sys.argv[2]
    o = opts(sys.argv[3:])
    v2 = o['routes'] != [0]
    recs = [f for f in records(os.path.join(cap, 'trace-thunderbolt.txt'),
                               last_record=v2)
            if f['route'] in o['routes']]
    lines = ['V 2'] if v2 else []
    # Every requested domain and route must have traffic: a typo or the
    # wrong capture would otherwise compare nothing and pass.
    for dom in o['domains']:
        if not any(f.get('domain') == dom for f in recs):
            raise SystemExit('domain %d: no records for routes %s' %
                             (dom, ','.join('%x' % r for r in o['routes'])))
    for route in o['routes']:
        if not any(f['route'] == route and f.get('domain') in o['domains']
                   for f in recs):
            raise SystemExit('route %x: no records in domains %s' %
                             (route, ','.join(map(str, o['domains']))))
    for dom in o['domains']:
        rs = [f for f in recs if f.get('domain') == dom]
        t0 = rs[0]['t']
        lines.append('D %d' % dom + (' ' + o['model'] if o['model'] else '') +
                     (' ' + o['chain'] if o['chain'] else ''))
        # Device presence at the start: first read of ADP_CS_4 (Plugged,
        # bit 30) of each lane 0 adapter (1: port 1, 3: port 2).
        for port, adp in ((1, 1), (2, 3)):
            pres = 0
            for f in rs:
                if (f['k'] == 'tb_rx' and f['type'] == 'TB_CFG_PKG_READ' and
                        f['route'] == 0 and
                        f['config'] == 1 and f['port'] == adp and
                        f['offset'] <= 4 < f['offset'] + f['len']):
                    pres = (f['data'][3 + 4 - f['offset']] >> 30) & 1
                    break
            if o.get('icm'):
                # Under the firmware CM the lane adapters have the tb3
                # layout: the dock was there if the first ICM event is
                # its device connected (code 3), and only on port 1.
                ev = [f for f in rs if f.get('type') ==
                      'TB_CFG_PKG_ICM_EVENT']
                pres = int(port == 1 and bool(ev) and
                           (ev[0]['data'][0] & 0xff) == 3)
            lines.append('P %d %d' % (port, pres))
        pending = []    # requests awaiting their answer, in order
        out_recs = []

        def ms(f):
            return '%.3f' % ((f['t'] - t0) * 1000)

        for f in rs:
            k, ty = f['k'], f.get('type')
            if o.get('icm') and ty in ('TB_CFG_PKG_ICM_CMD',
                                       'TB_CFG_PKG_ICM_RESP',
                                       'TB_CFG_PKG_ICM_EVENT'):
                tag = {'TB_CFG_PKG_ICM_CMD': 'C', 'TB_CFG_PKG_ICM_RESP': 'Q',
                       'TB_CFG_PKG_ICM_EVENT': 'N'}[ty]
                out_recs.append(['%s %s %s' % (tag, ms(f), ' '.join(
                    '%x' % x for x in f['data']))])
                continue
            if k == 'tb_event':
                if f['route'] == 0:
                    out_recs.append(['E %s %d %d' % (ms(f), f['port'],
                                     int(f.get('unplug', '0'), 0))])
                elif v2:
                    out_recs.append(['F %s %x %d %d' % (
                        ms(f), f['route'], f['port'],
                        int(f.get('unplug', '0'), 0))])
                continue
            if k == 'tb_tx' and ty == 'TB_CFG_PKG_ERROR':
                if f['route'] == 0:
                    dw2 = f['data'][2]
                    out_recs.append(['A %s %d %d' % (ms(f), (dw2 >> 8) & 0x3f,
                                     1 if (dw2 >> 30) == 3 else 0)])
                continue
            if (k == 'tb_tx' and o.get('exclude') and
                    f['comm'] == o['exclude']):
                continue
            if k == 'tb_tx' and ty in ('TB_CFG_PKG_READ', 'TB_CFG_PKG_WRITE'):
                cs, adp = f['config'], f['port']
                if cs == 2:
                    adp = 0
                head = '%s %s%s %d %d %d %d' % (
                    'R' if ty == 'TB_CFG_PKG_READ' else 'W', ms(f),
                    ' %x' % f['route'] if v2 else '', cs, adp,
                    f['offset'], f['len'])
                if ty == 'TB_CFG_PKG_WRITE':
                    head += ' ' + ' '.join('%x' % x for x in
                                           f['data'][3:3 + f['len']])
                rec = [head, None]
                out_recs.append(rec)
                if o.get('icm'):
                    # The firmware CM delays config requests and the
                    # client retries them with the same 2-bit sequence
                    # number: a new request retires an unanswered one with
                    # its number (it timed out, X record).
                    pending[:] = [(q, r) for q, r in pending
                                  if not (q['route'] == f['route'] and
                                          q.get('seq') == f.get('seq'))]
                pending.append((f, rec))
                continue
            if k != 'tb_rx':
                continue
            # Match the answer to the oldest pending request it fits; with
            # --icm by sequence number, and an error (which has none) to
            # the newest request on its route, the one in flight.
            order = list(enumerate(pending))
            if o.get('icm') and ty == 'TB_CFG_PKG_ERROR':
                order.reverse()
            for i, (q, rec) in order:
                if (o.get('icm') and ty != 'TB_CFG_PKG_ERROR' and
                        q.get('seq') != f.get('seq')):
                    continue
                if v2 and q['route'] != f['route']:
                    continue
                if ty == 'TB_CFG_PKG_ERROR':
                    if f['port'] != q['port'] and q['config'] != 2:
                        continue
                    rec[1] = 'ERR %d' % int(f.get('error', '0'), 0)
                elif (ty == q['type'] and f['offset'] == q['offset'] and
                      f['len'] == q['len'] and f['config'] == q['config'] and
                      (f['port'] == q['port'] or q['config'] == 2)):
                    # Keep the response header (Adapter Num included);
                    # outside Router CS it names the requested adapter,
                    # so a lost answer does not shift the others.
                    rec[1] = 'OK/%x' % f['data'][2]
                    if ty == 'TB_CFG_PKG_READ':
                        rec[1] += ' ' + ' '.join(
                            '%x' % x for x in f['data'][3:3 + f['len']])
                else:
                    continue
                del pending[i]
                break
        # The previous CM instance left the router configured when it was
        # not powered off before the trace (observed on domain 1): seed
        # ROUTER_CS_1-4 from their first reads.
        first = {}
        for f in rs:
            if (f['k'] == 'tb_rx' and f.get('type') == 'TB_CFG_PKG_READ' and
                    f['route'] == 0 and f['config'] == 2 and
                    f['offset'] == 0 and f['len'] >= 5):
                first = {i: f['data'][3 + i] for i in range(1, 5)}
                break
        if first.get(3, 0) >> 31:
            lines.append('I 2 0 1 %x %x %x %x' % (first[1], first[2],
                                                  first[3], first[4]))
        # A host router that was told to sleep and then left alone is
        # powered off by the platform (runtime D3cold): every Enter Sleep
        # write followed by a pause of 5 ms or more is a power cycle.
        recs2 = []
        armed = False
        c = 3 if v2 else 2      # index of the cs field in a W record
        for i, rec in enumerate(out_recs):
            recs2.append(rec)
            h = rec[0].split()
            if (h[0] == 'W' and (not v2 or h[2] == '0') and
                    h[c] == '2' and h[c + 2] == '5'):
                armed = bool(int(h[c + 4], 16) & 1)
            if (armed and i + 1 < len(out_recs) and
                    float(out_recs[i + 1][0].split()[1]) - float(h[1]) >= 5):
                recs2.append(['S %.3f' % (float(h[1]) + 1)])
                armed = False
        out_recs = recs2
        for rec in out_recs:
            if len(rec) == 1:
                lines.append(rec[0])
            elif rec[1] is None:
                lines.append('X ' + rec[0].split()[1])
            else:
                lines.append(rec[0] + ' ' + rec[1])
    with open(out, 'w', newline='\n') as fp:
        fp.write('\n'.join(lines) + '\n')


if __name__ == '__main__':
    main()
