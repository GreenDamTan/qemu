#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check mixed RTW88 transports, runtime RSSI and reset semantics."""

import json

from qemu.machine import QEMUQtestMachine
from qemu_test import QemuSystemTest


class WirelessTest(QemuSystemTest):
    def test_local_calibration(self):
        for chip in ('8812ae', '8821ae', '8814ae'):
            with self.subTest(chip=chip), QEMUQtestMachine(self.qemu_bin) as vm:
                vm.add_args('-machine', 'q35', '-nodefaults', '-S',
                            '-device', f'rtw88-pcie,chip={chip},addr=4')
                vm.launch()
                for reg, value in [(0x18, 0xe0000000), (4, 6)]:
                    vm.qtest(f'outl 0xcf8 {0x80002000 + reg}')
                    vm.qtest(f'outl 0xcfc {value}')
                if chip == '8814ae':
                    vm.qtest('writel 0xe0001b00 0xf8000011')
                    result = vm.qtest('readl 0xe0001b00')
                    self.assertEqual(int(result.split()[1], 0), 0xf8000010)
                else:
                    result = vm.qtest('readw 0xe000041a')
                    self.assertEqual(int(result.split()[1], 0) & 0x30, 0x30)
                if chip == '8812ae':
                    for trigger, ready in [(0xfa, 0), (0xf8, 0x400)]:
                        vm.qtest(f'writel 0xe0000980 {trigger << 24}')
                        for reg in (0xd00, 0xd40):
                            result = vm.qtest(f'readl {0xe0000000 + reg}')
                            self.assertEqual(int(result.split()[1], 0) & 0x400,
                                             ready)

    def test_iqk_completion(self):
        for chip in ('8821ce', '8822be', '8822ce'):
            with self.subTest(chip=chip), QEMUQtestMachine(self.qemu_bin) as vm:
                vm.add_args('-machine', 'q35', '-nodefaults', '-S',
                            '-device', f'rtw88-pcie,chip={chip},addr=4')
                vm.launch()
                for reg, value in [(0x18, 0xe0000000), (4, 6)]:
                    vm.qtest(f'outl 0xcf8 {0x80002000 + reg}')
                    vm.qtest(f'outl 0xcfc {value}')
                # One H2C descriptor pointing to an IQK command.
                for addr, value in [(0x10008, 9), (0x1000c, 0x11000),
                                    (0x11002, 14), (0xe0001320, 0x10000),
                                    (0xe0001328, 4), (0xe000132c, 1)]:
                    vm.qtest(f'writel {addr} {value}')
                rf = vm.qtest('readl 0xe0002820')
                cip = vm.qtest('readb 0xe0002d9c')
                self.assertEqual(int(rf.split()[1], 0),
                                 0 if chip == '8822ce' else 0xabcde)
                self.assertEqual(int(cip.split()[1], 0),
                                 0xaa if chip == '8822ce' else 0)

    def test_high_dma(self):
        # Keep both rings and all buffers above the signed 32-bit boundary.
        with QEMUQtestMachine(self.qemu_bin) as vm:
            vm.add_args('-machine', 'q35', '-nodefaults', '-S', '-m', '2560M',
                        '-device', 'rtw88-pcie,chip=8821ce,addr=4')
            vm.launch()
            for reg, value in [(0x18, 0xe0000000), (4, 6)]:
                vm.qtest(f'outl 0xcf8 {0x80002000 + reg}')
                vm.qtest(f'outl 0xcfc {value}')
            vm.qtest('writew 0xe0000382 4')
            for addr, value in [(0x80000000, 2048), (0x80000004, 0x94424040),
                                (0x81000004, 0x82000000), (0x81000008, 16),
                                (0x8100000c, 0x83000000), (0x82000008, 8 << 16),
                                (0x82000018, 0x4c), (0xe0000338, 0x80000000),
                                (0xe0000318, 0x81000000), (0xe0000384, 4),
                                (0xe00003a0, 1), (0xe00000b4, 4),
                                (0xe00000b0, 1)]:
                vm.qtest(f'writel {addr} {value}')
            for addr, value in [(0xe00003a2, 1), (0xe00003b6, 1),
                                (0x94424060, 0x4c)]:
                result = vm.qtest(f'readw {addr}')
                self.assertEqual(int(result.split()[1], 0), value)

    def test_power_ack(self):
        with QEMUQtestMachine(self.qemu_bin) as vm:
            vm.add_args('-machine', 'q35', '-nodefaults', '-S',
                        '-device', 'rtw88-pcie,chip=8822ce,addr=4')
            vm.launch()
            # Map BAR2 on 00:04.0 and enable memory decoding.
            vm.qtest('outl 0xcf8 0x80002018')
            vm.qtest('outl 0xcfc 0xe0000000')
            vm.qtest('outl 0xcf8 0x80002004')
            vm.qtest('outw 0xcfc 2')
            for request, expected in [(0xc1, 0x81), (0x00, 0x81),
                                      (0x40, 0x00), (0xd1, 0x91)]:
                vm.qtest(f'writeb 0xe00003d9 {request}')
                result = vm.qtest('readb 0xe00003da')
                self.assertEqual(int(result.split()[1], 0), expected)
            vm.qtest('writeb 0xe0000604 0x81')
            for mode, expected in [(0x120, 0x81), (0x20, 1)]:
                vm.qtest(f'writel 0xe00001d0 {mode}')
                result = vm.qtest('readb 0xe0000604')
                self.assertEqual(int(result.split()[1], 0), expected)

    def test_tx_pages(self):
        for chip, pages in [
            ('8821ce', [(i, i + 2) for i in range(0x230, 0x240, 4)]),
            ('8812ae', [(0x200, 0x204), (0x201, 0x205),
                        (0x214, 0x215), (0x216, 0x217)]),
        ]:
            with QEMUQtestMachine(self.qemu_bin) as vm:
                vm.add_args('-machine', 'q35', '-nodefaults', '-S',
                            '-device', f'rtw88-pcie,chip={chip},addr=4')
                vm.launch()
                vm.qtest('outl 0xcf8 0x80002018')
                vm.qtest('outl 0xcfc 0xe0000000')
                vm.qtest('outl 0xcf8 0x80002004')
                vm.qtest('outw 0xcfc 2')
                for n, (reserved, avail) in enumerate(pages, 1):
                    vm.qtest(f'writeb {0xe0000000 + reserved} {n}')
                for n, (_, avail) in enumerate(pages, 1):
                    result = vm.qtest(f'readb {0xe0000000 + avail}')
                    self.assertEqual(int(result.split()[1], 0), n)

    def test_pci_ccx(self):
        with QEMUQtestMachine(self.qemu_bin) as vm:
            vm.add_args('-machine', 'q35', '-nodefaults', '-S',
                        '-device', 'rtw88-pcie,chip=8821ce,addr=4')
            vm.launch()
            for reg, value in [(0x18, 0xe0000000), (4, 6)]:
                vm.qtest(f'outl 0xcf8 {0x80002000 + reg}')
                vm.qtest(f'outl 0xcfc {value}')
            # One RX buffer and a short TX control frame requesting CCX.
            for addr, value in [(0x10000, 2048), (0x10004, 0x11000),
                                (0x12004, 0x13000), (0x12008, 16),
                                (0x1200c, 0x14000), (0x13008, 8 << 16),
                                (0x13018, 0x4c), (0xe0000338, 0x10000),
                                (0xe0000318, 0x12000), (0xe0000384, 4),
                                (0xe00003a0, 1)]:
                vm.qtest(f'writel {addr} {value}')
            vm.qtest('writew 0xe0000382 4')
            for reg, value, pos in [(0xb4, 8, 0), (0xb0, 1, 0),
                                    (0xb0, 0, 0), (0xb4, 4, 0),
                                    (0xb0, 1, 1), (0xb0, 1, 1)]:
                vm.qtest(f'writel {0xe0000000 + reg} {value}')
                result = vm.qtest('readw 0xe00003b6')
                self.assertEqual(int(result.split()[1], 0), pos)
            result = vm.qtest('readb 0x11020')
            self.assertEqual(int(result.split()[1], 0), 0x4c)

    def test_mixed_radios(self):
        self.set_machine('q35')
        self.vm.add_args(
            '-nodefaults', '-S',
            '-device', 'qemu-xhci,id=x',
            '-device', 'sdhci-pci,id=sdhci,sd-spec-version=3',
            '-device', 'rtw88-pcie,id=wlan0,chip=8822ce',
            '-device', 'rtw88-usb,id=wlan1,chip=8821cu,bus=x.0',
            '-device', 'rtw88-sdio,id=wlan2,chip=8723ds',
            '-chardev', 'rtw88-h5,id=h5,path=8723ds:028800000002:test',
            '-device', 'pci-serial,chardev=h5',
            '-device', 'rtw88-bt,id=bt-wlan0,chip=8822ce,bus=x.0')
        self.vm.launch()
        radios = [dict(path=f'/machine/peripheral/wlan{i}', property='air')
                  for i in range(3)]

        def read(radio):
            return json.loads(self.vm.cmd('qom-get', **radio))

        for radio, count in zip(radios, (12, 12, 6)):
            self.assertEqual(len(read(radio)), count)
        bt = dict(path='/machine/peripheral/bt-wlan0', property='sensor')
        self.assertEqual(read(bt), {'battery': 85, 'temperature': 2350})
        serial = dict(path='/chardevs/h5', property='sensor')
        self.assertEqual(read(serial), read(bt))
        for endpoint in (bt, serial):
            peers = {**endpoint, 'property': 'peripherals'}
            self.assertEqual([p['id'] for p in read(peers)], [2, 3, 4, 5])
            self.vm.cmd('qom-set', value='forget-3', **peers)
            self.assertIn('error', self.vm.qmp('qom-set', value='keyboard',
                                               **peers))
            self.assertEqual(read({**endpoint, 'property': 'radio-events'}), [])
        changed = {'battery': 0, 'temperature': -4000}
        self.vm.cmd('qom-set', value=json.dumps(changed), **bt)
        for key, value in [('battery', 101), ('temperature', 12501)]:
            result = self.vm.qmp('qom-set', **bt,
                                 value=json.dumps({**changed, key: value}))
            self.assertIn('error', result)
        original = read(radios[0])
        for radio in radios:
            saved = read(radio)
            status = dict(radio, property='air-status')
            for ap in read(status):
                self.assertFalse(ap.pop('connected'))
                if ap['security'] != 'open':
                    self.assertEqual(ap.pop('password'), 'password12345')
                self.assertIn(ap, read(radio))
            custom = dict(original[0], security='wpa2', password='temporary')
            self.vm.cmd('qom-set', value=json.dumps([custom]), **radio)
            self.assertEqual(read(status), [dict(custom, connected=False)])
            self.assertNotIn('password', read(radio)[0])
            self.vm.cmd('qom-set', value='[]', **radio)
            self.assertEqual(read(status), [])
            self.vm.cmd('qom-set', value=json.dumps(saved), **radio)
        edited = read(radios[0])
        edited[0].update(ssid='测试', rssi=-100)
        self.vm.cmd('qom-set', value=json.dumps(edited), **radios[0])
        for invalid in (edited * 2, [dict(edited[0], rssi=0)],
                        [dict(edited[0], channel=35)]):
            result = self.vm.qmp('qom-set', value=json.dumps(invalid),
                                 **radios[0])
            self.assertIn('error', result)
        self.vm.cmd('system_reset')
        self.vm.event_wait('RESET')
        self.assertEqual(read(bt), changed)
        self.assertEqual(read(serial), {'battery': 85, 'temperature': 2350})
        self.assertEqual(read(radios[0]), edited)
        self.assertEqual(read(radios[1]), original)
        self.vm.cmd('qom-set', value=json.dumps(original), **radios[0])
        self.assertEqual(read(radios[0]), original)


if __name__ == '__main__':
    QemuSystemTest.main()
