# SPDX-License-Identifier: GPL-2.0-or-later
"""Run with python3 tests/qtest/board-monitor.py /path/to/qemu-system-x86_64."""
import base64
import json
import socket
import subprocess
import sys
import tempfile
from pathlib import Path


def run(binary, tmp, rtc_only=None):
    path = str(tmp / 'monitor')
    args = [binary, '-accel', 'qtest', '-display', 'none', '-nodefaults',
            '-machine', 'q35,sata=off,fygo-hwm=2608,fygo-pm1=6144,coretemp=on',
            '-rtc', 'base=2026-01-30T12:00:00,clock=vm',
            '-global', 'mc146818rtc.alarm-day-at-reg-d=on',
            '-device', 'it8613e-superio,id=sio,hwm-addr=2608,pme-f4-default=128',
            '-device', 'gpio,id=key,addr=0xfd6d0960,size=2,gpio-mask=2,default=2',
            '-device', 'gpio,id=led,addr=0xfd6d0970,size=1,gpio-mask=0,write-mask=1',
            '-device', 'it5570,id=ec,sio-addr=78,mailbox=on',
            '-device', 'gpio,id=pio,pio=1,addr=0x5100,size=2,gpio-mask=0,'
                       'write-mask=65535,read-mask=4095,w1c=15,default=65535',
            '-device', 'pcie-ahci,id=ctl,ports=30',
            '-device', 'ide-cd,bus=ctl.29,unit=0',
            '-qtest', 'stdio', '-qtest-log', '/dev/null',
            '-qmp', 'unix:' + path + ',server=on,wait=off']
    if rtc_only:
        args[args.index('-machine') + 1] = rtc_only
        del args[args.index('-device'):args.index('-qtest')]
        disk = str(tmp / (rtc_only + '.qcow2'))
        subprocess.run(['qemu-img', 'create', '-q', '-f', 'qcow2', disk,
                        '16M'], check=True)
        args.extend(['-drive', 'if=none,format=qcow2,file=' + disk])
    proc = subprocess.Popen(args, stdin=-1, stdout=-1, text=True)

    def test(cmd):
        print(cmd, file=proc.stdin, flush=True)
        reply = proc.stdout.readline().split()
        assert reply and reply[0] == 'OK', (cmd, reply)
        if len(reply) > 1:
            return int(reply[1], 0)

    def reg(port, key, value=None):
        test(f'outb {port} {key}')
        if value is not None:
            test(f'outb {port+1} {value}')
        return test(f'inb {port+1}')

    def qmp(command, **kw):
        print(json.dumps(dict(execute=command, arguments=kw)), file=q, flush=True)
        while True:
            response = json.loads(q.readline())
            if 'event' not in response:
                return response['return']

    def get(dev, key):
        return qmp('qom-get', path='/machine/peripheral/' + dev, property=key)

    def events(after=0, limit=100, **kw):
        return qmp('query-hardware-events', after=after, limit=limit, **kw)

    try:
        test('inb 0x61')
        sock = socket.socket(socket.AF_UNIX)
        sock.connect(path)
        q = sock.makefile('rw')
        q.readline()
        qmp('qmp_capabilities')
        sensor = dict(path='/machine', property='cpu-temperature')
        props = qmp('qom-list', path='/machine')
        present = any(p['name'] == sensor['property'] for p in props)
        assert present == (not rtc_only)
        if rtc_only:
            reg(112, 1, 0x25)
            assert events(device='rtc')['items'][-1]['value'] == 0x25
            def snapshot(command):
                result = qmp('human-monitor-command',
                             **{'command-line': command})
                assert not result, result

            speaker = dict(path='/machine', property='speaker-status')
            for cmd in ('outb 67 182', 'outb 66 169', 'outb 66 4'):
                test(cmd)
            snapshot('savevm quiet')
            test('outb 97 3')
            snapshot('savevm sounding')
            snapshot('loadvm quiet')
            assert qmp('qom-get', **speaker)['value'] == 0
            test('outb 97 3')
            test('outb 97 0')
            snapshot('loadvm sounding')
            assert qmp('qom-get', **speaker)['value'] == 1000
            test('clock_step 25000000')
            test('outb 97 0')
            assert qmp('qom-get', **speaker) == {
                'value': 0, 'completed': 2, 'last-hz': 1000, 'last-ms': 25}
            tones = events(device='speaker', kind='beep')['items']
            assert [(e['source'], e['value']) for e in tones] == [
                ('guest', 1000), ('system', 0), ('guest', 1000),
                ('guest', 0), ('system', 1000), ('guest', 0)]
            snapshot('loadvm quiet')
            snapshot('loadvm sounding')
            snapshot('loadvm sounding')
            qmp('system_reset')
            sync = events(device='speaker', kind='beep')['items'][-4:]
            assert [(e['previous'], e['value']) for e in sync] == [
                (0, 0), (0, 1000), (1000, 1000), (1000, 0)]
            assert all(e['source'] == 'system' for e in sync)
            qmp('quit')
            assert proc.wait(timeout=5) == 0
            return

        assert qmp('qom-get', **sensor) == 40
        speaker = dict(path='/machine', property='speaker-status')
        assert qmp('qom-get', **speaker) == {'value': 0, 'completed': 0}
        for divisor in (1193, 795, 795):
            test('outb 0x43 0xb6')
            test(f'outb 0x42 {divisor & 255}')
            test(f'outb 0x42 {divisor >> 8}')
            test('outb 0x61 3')
            test('clock_step 50000000')
        test('outb 0x61 0')
        assert qmp('qom-get', **speaker) == {
            'value': 0, 'completed': 1, 'last-hz': 1500, 'last-ms': 150}
        tones = events(device='speaker', kind='beep')['items']
        assert [(e['previous'], e['value']) for e in tones] == [
            (0, 1000), (1000, 1500), (1500, 0)]

        # Reprogram PIT channel 2 with the speaker gate left open.
        test('outb 0x61 3')
        test('outb 0x42 169')
        test('outb 0x42 4')
        test('clock_step 20000000')
        tones = events(device='speaker', kind='beep')['items']
        assert tones[-1]['value'] == 1000
        # A last change followed by an immediate stop precedes the next poll.
        test('outb 0x42 27')
        test('outb 0x42 3')
        test('outb 0x61 0')
        assert qmp('qom-get', **speaker) == {
            'value': 0, 'completed': 2, 'last-hz': 1500, 'last-ms': 20}
        tones = events(device='speaker', kind='beep')['items']
        assert [(e['previous'], e['value']) for e in tones[3:]] == [
            (0, 1500), (1500, 1000), (1000, 1500), (1500, 0)]
        qmp('qom-set', **sensor, value=73)
        sample = events(device='cpu')['items'][-1]
        assert (sample['kind'], sample['previous'], sample['value']) == (
            'temperature', 40, 73)
        test('outb 0x5100 0x43')
        assert test('inw 0x5100') == 0xf4c
        reg(112, 0x6e, 250)
        reg(112, 0x6f, 0)
        alarm = qmp('qom-get', path='/machine', property='rtc-alarm')
        assert base64.b64decode(alarm['extended-cmos'])[46:48] == bytes([250, 0])
        test('outb 178 126')
        assert events(device='apm')['items'][-1]['value'] == 126
        assert [(e['index'], e['value']) for e in events(kind='cmos')['items'][-2:]] == [
            (0x6e, 250), (0x6f, 0)]

        # IT5570 D2EC and the firmware mailbox share EC memory.
        for key in (0x87, 1, 0x55, 0xaa):
            test(f'outb 78 {key}')
        assert (reg(78, 32), reg(78, 33)) == (0x55, 0x70)

        def ec_read(addr):
            for index, value in [(0x11, addr >> 8), (0x10, addr & 255)]:
                reg(78, 0x2e, index)
                reg(78, 0x2f, value)
            reg(78, 0x2e, 0x12)
            return reg(78, 0x2f)

        qmp('qom-set', path='/machine/peripheral/ec',
            property='fan2-rpm', value=1500)
        assert (ec_read(0x90f3) << 8 | ec_read(0x90f4)) == 1500
        assert (ec_read(0x1821) << 8 | ec_read(0x1820)) == 1438
        assert ec_read(0x1944) == 255
        for key, value in [(6, 0x91), (7, 0x33), (8, 63)]:
            reg(0x360, key, value)
        test('outb 0x6c 2')
        assert test('inb 0x68') == 0xfa
        assert ec_read(0x1803) == 63
        assert get('ec', 'fan2-rpm') == 1500
        assert base64.b64decode(get('ec', 'registers'))[0x9133] == 63

        test('outw 0x1802 0x400')
        test('outw 0x1802 0')
        test('outw 0x1800 0x400')
        writes = events(device='pm1')['items']
        assert [(e['index'], e['value']) for e in writes] == [
            (2, 1024), (2, 0), (0, 1024)]
        assert writes[1]['previous'] == 1024
        # Day 31 must not fire on day 30 at the same time.
        for index, val in [(1, 2), (3, 0), (5, 0x12), (13, 0x31), (11, 0x22)]:
            reg(112, index, val)
        reg(112, 12)
        test('clock_step 3000000000')
        assert not reg(112, 12) & 32
        test('clock_step 86400000000000')
        assert reg(112, 12) & 32
        reg(112, 13, 1)
        test('clock_step 86400000000000')
        assert reg(112, 12) & 32

        qmp('qom-set', path='/machine/peripheral/sio', property='fan2-rpm', value=900)
        assert reg(0xa35, 14) + 256 * reg(0xa35, 25) == 750
        reg(0xa35, 6, 64)
        reg(0xa35, 32, 67)
        state = get('sio', 'hardware-state')
        assert base64.b64decode(state['banks'][2])[32] == 67
        assert test('inb 0xa36') == 67
        for b in (135, 1, 85, 85):
            test(f'outb 46 {b}')
        reg(46, 7, 4)
        reg(46, 244, 160)
        assert get('sio', 'hardware-state')['pme-f4'] == 160
        test('writeb 0xfd6d0970 255')
        assert get('led', 'current-value') == 1
        qmp('gpio', id='key', value=0, duration=1)
        assert get('key', 'current-value') == 0
        test('clock_step 1000000000')
        assert get('key', 'current-value') == 2

        for cmd in ('outb 67 182', 'outb 66 169', 'outb 66 4', 'outb 97 3',
                    'clock_step 25000000', 'outb 97 0'):
            test(cmd)
        assert events(kind='duration-ms')['items'][-1]['value'] == 25
        qmp('system_reset')
        assert qmp('qom-get', **sensor) == 73
        assert get('ec', 'fan2-rpm') == 1500
        assert base64.b64decode(get('ec', 'registers'))[0x1803] == 0
        assert get('sio', 'hardware-state')['pme-f4'] == 128
        assert get('sio', 'hardware-state')['inputs']['fan2-rpm'] == 900
        assert len(events(kind='reset')['items']) >= 2
        for i in range(4100):
            test(f'writeb 0xfd6d0970 {i % 2}')
        page = events(limit=2)
        assert page['latest'] - page['oldest'] == 4095
        assert events(page['cursor'], 1)['items'][0]['seq'] == page['cursor'] + 1
        qmp('quit')
        assert proc.wait(timeout=5) == 0
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as directory:
        for mode in [None, 'q35', 'pc']:
            run(sys.argv[1], Path(directory), mode)
