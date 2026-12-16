# SPDX-License-Identifier: GPL-2.0-or-later
"""Run with python3 tests/qtest/board-speaker-kvm.py /path/to/qemu-kvm."""
import json
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def run(binary, tmp, incoming):
    stream = 'file:' + str(tmp / 'migration')
    args = [binary, '-accel', 'kvm', '-machine', 'q35,kernel-irqchip=on',
            '-global', 'mc146818rtc.alarm-day-at-reg-d=on',
            '-bios', str(tmp / 'bios'), '-display', 'none', '-nodefaults',
            '-S', '-qmp', 'stdio']
    if incoming:
        args.extend(['-incoming', 'defer'])
    proc = subprocess.Popen(args, stdin=-1, stdout=-1, text=True)

    def cmd(name, **kwargs):
        request = {'execute': name, 'arguments': kwargs}
        print(json.dumps(request), file=proc.stdin, flush=True)
        while True:
            msg = json.loads(proc.stdout.readline())
            if 'event' not in msg:
                assert 'return' in msg, msg
                return msg['return']

    def wait_for(fn):
        for _ in range(500):
            if fn():
                return
            time.sleep(0.01)
        raise AssertionError('timed out waiting for guest or migration')

    def speaker():
        return cmd('qom-get', path='/machine', property='speaker-status')

    try:
        assert 'QMP' in json.loads(proc.stdout.readline())
        cmd('qmp_capabilities')
        if incoming:
            cmd('migrate-incoming', uri=stream)
        else:
            cmd('cont')
            wait_for(lambda: speaker()['value'] == 1000)
            cmd('migrate', uri=stream)
        wait_for(lambda: cmd('query-migrate')['status'] == 'completed')
        if incoming:
            assert speaker()['value'] == 1000
            cmd('cont')
            assert speaker()['value'] == 1000
            events = cmd('query-hardware-events', after=0, limit=10,
                         device='speaker', kind='beep')['items']
            assert [(e['source'], e['value']) for e in events] == [
                ('system', 1000)]
        cmd('quit')
        assert proc.wait(timeout=5) == 0
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        # Real mode: CLI, program PIT channel 2, enable the speaker, halt.
        code = bytes.fromhex('fa b0 b6 e6 43 b0 a9 e6 42 b0 04 e6 42 '
                             'b0 03 e6 61 f4 eb fd')
        reset = bytes.fromhex('ea 00 00 00 f0')
        (root / 'bios').write_bytes(code.ljust(65520, b'\0') +
                                    reset.ljust(16, b'\0'))
        for restore in (False, True):
            run(sys.argv[1], root, restore)
