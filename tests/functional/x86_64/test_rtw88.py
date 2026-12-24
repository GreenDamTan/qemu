#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check mixed RTW88 transports, runtime RSSI and reset semantics."""

import binascii
import json
import os
import socket
import sys
import time
import unittest

from qemu.machine import QEMUQtestMachine
from qemu_test import QemuSystemTest


class WirelessTest(QemuSystemTest):
    def test_wake_pmbase(self):
        for keep in (False, True):
            with QEMUQtestMachine(self.qemu_bin) as vm:
                vm.add_args('-machine', 'q35', '-nodefaults', '-S')
                if keep:
                    vm.add_args('-global', 'ICH9-LPC.x-s3-keep-pmbase=on')
                vm.launch()

                def base():
                    vm.qtest('outl 0xcf8 0x8000f840')
                    return int(vm.qtest('inl 0xcfc').split()[1], 0)

                self.assertEqual(base(), 1)
                vm.qtest('outl 0xcfc 0x701')
                vm.qtest('outl 0xcf8 0x8000f844')
                vm.qtest('outb 0xcfc 0x80')
                vm.qtest('outw 0x704 0x2401')
                vm.event_wait('SUSPEND', timeout=3)
                vm.cmd('system_wakeup')
                vm.event_wait('WAKEUP', timeout=3)
                self.assertEqual(base(), 0x701 if keep else 1)
                vm.cmd('system_reset')
                vm.event_wait('RESET', timeout=3)
                self.assertEqual(base(), 1)

    @unittest.skipUnless(sys.platform == 'linux', 'Linux abstract sockets')
    def test_group_mpdu(self):
        group = f'frame{os.getpid()}'
        prefix = f'\0rtw88-wifi-{os.geteuid()}-{group}-'
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as peer, \
                QEMUQtestMachine(self.qemu_bin) as vm:
            peer.bind(prefix + '1')
            vm.add_args('-machine', 'q35', '-nodefaults', '-S', '-device',
                        f'rtw88-pcie,chip=8822ce,addr=4,group={group}')
            vm.launch()
            for reg, value in [(0x18, 0xe0000000), (4, 6)]:
                vm.qtest(f'outl 0xcf8 {0x80002000 + reg}')
                vm.qtest(f'outl 0xcfc {value}')
            for i in range(4):
                vm.qtest(f'writel {0x20000 + i * 8} 12288')
                vm.qtest(f'writel {0x20004 + i * 8} {0x30000 + i * 12288}')
            vm.qtest('writel 0xe0000338 0x20000')
            vm.qtest('writew 0xe0000382 4')
            vm.qtest('writeb 0xe0000100 255')
            vm.qtest('writel 0xe0000c90 0x1800030')
            # The group prefix carries the channel, not part of the MPDU.
            for length in (11455, 11454, 3000):
                frame = bytes([48, 0x88]) + bytes(length - 2) + b'Z'
                peer.sendto(frame, prefix + '0')
            for _ in range(100):
                if int(vm.qtest('readw 0xe00003b6').split()[1], 0) == 2:
                    break
                time.sleep(.01)
            for base, size in [(0x30000, 11454), (0x33000, 3000)]:
                header = int(vm.qtest(f'readl {base}').split()[1], 0)
                self.assertEqual(header & 0x3fff, size)
                end = vm.qtest(f'readb {base + 56 + size - 1}')
                self.assertEqual(int(end.split()[1], 0), ord('Z'))

    def test_thermal_meter(self):
        for chip in ('8723de', '8812ae', '8821ae', '8814ae',
                     '8821ce', '8822be', '8822ce'):
            with self.subTest(chip=chip), QEMUQtestMachine(self.qemu_bin) as vm:
                vm.add_args('-machine', 'q35', '-nodefaults', '-S',
                            '-device', f'rtw88-pcie,chip={chip},addr=4')
                vm.launch()
                for reg, value in [(0x18, 0xe0000000), (4, 6)]:
                    vm.qtest(f'outl 0xcf8 {0x80002000 + reg}')
                    vm.qtest(f'outl 0xcfc {value}')
                shift = 10
                if chip == '8723de':
                    vm.qtest('writel 0xe0000824 0xa1000000')
                    regs = (0x8a0, 0x8b8)
                elif chip in ('8812ae', '8821ae'):
                    vm.qtest('writel 0xe00008b0 0x42')
                    regs = (0xd04, 0xd08)
                elif chip == '8822ce':
                    shift = 1
                    regs = (0x3d08, 0x4d08)
                    for reg in regs:
                        vm.qtest(f'writel {0xe0000000 + reg} 0x80000')
                else:
                    vm.qtest('writel 0xe0000c90 0x4280000')
                    regs = (0x2908,)
                for reg in regs:
                    result = vm.qtest(f'readl {0xe0000000 + reg}')
                    self.assertEqual(int(result.split()[1], 0) >> shift & 63,
                                     32)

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
                if chip != '8814ae':
                    for trigger, ready in [(0xfa, 0), (0xf8, 0x400)]:
                        vm.qtest(f'writel 0xe0000980 {trigger << 24}')
                        for reg in (0xd00, 0xd40):
                            dual = chip == '8812ae'
                            expected = ready if reg == 0xd00 or dual else 0
                            result = vm.qtest(f'readl {0xe0000000 + reg}')
                            self.assertEqual(int(result.split()[1], 0) & 0x400,
                                             expected)
                    for ctl, end in [(0xcb8, 0xd00), (0xeb8, 0xd40)]:
                        active = ctl == 0xcb8 or chip == '8812ae'
                        for sel in (2, 4, 6, 8):
                            vm.qtest(f'writel {0xe0000000 + ctl} {sel << 24}')
                            result = vm.qtest(f'readl {0xe0000000 + end}')
                            value = int(result.split()[1], 0)
                            x = active and sel in (2, 6)
                            self.assertEqual((value >> 16) & 0x7ff,
                                             0x200 if x else 0)
                            self.assertEqual(bool(value & 0x400), active)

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

    def test_rfk_and_rate_feedback(self):
        with QEMUQtestMachine(self.qemu_bin) as vm:
            vm.add_args('-machine', 'q35', '-nodefaults', '-S',
                        '-device', 'rtw88-pcie,chip=8822ce,addr=4')
            vm.launch()
            for reg, value in [(0x18, 0xe0000000), (4, 6)]:
                vm.qtest(f'outl 0xcf8 {0x80002000 + reg}')
                vm.qtest(f'outl 0xcfc {value}')
            for cmd in (0x16d, 0x6d):
                vm.qtest('writeb 0xe000049c 0x80')
                vm.qtest(f'writel 0xe00001d0 {cmd}')
                result = vm.qtest('readb 0xe000049c')
                self.assertEqual(int(result.split()[1], 0), 0x81)
            for path in (0x1800, 0x4100):
                vm.qtest('writel 0xe0001c3c 0x88103')
                vm.qtest(f'writel {0xe0000068 + path} 0x4011')
                result = vm.qtest('readl 0xe0002dbc')
                self.assertEqual(int(result.split()[1], 0), 0x11010)
            # MAC ID 7 permits only 6 and 24 Mbit/s.
            vm.qtest('writew 0xe0000382 4')
            for addr, value in [(0x10000, 2048), (0x10004, 0x11000),
                                (0xe0000338, 0x10000), (0xe00001fc, 0x110),
                                (0xe00001dc, 0x740)]:
                vm.qtest(f'writel {addr} {value}')
            for addr, value in [(0x11018, 12), (0x1101a, 8), (0x1101b, 7)]:
                result = vm.qtest(f'readb {addr}')
                self.assertEqual(int(result.split()[1], 0), value)

    def test_coex_mailbox(self):
        with QEMUQtestMachine(self.qemu_bin) as vm:
            vm.add_args('-machine', 'q35', '-nodefaults', '-S',
                        '-device', 'rtw88-pcie,id=wlan0,chip=8822ce,addr=4')
            vm.launch()
            for reg, value in [(0x18, 0xe0000000), (4, 6)]:
                vm.qtest(f'outl 0xcf8 {0x80002000 + reg}')
                vm.qtest(f'outl 0xcfc {value}')
            # Firmware commands span the main and extended mailbox.
            for low, high in [(0x03206160, 0x1111), (0xc10b69, 0),
                              (0x03020166, 0), (0x462, 0), (0x163, 0),
                              (0x11000d69, 0x443322)]:
                vm.qtest(f'writel 0xe00001f0 {high}')
                vm.qtest(f'writel 0xe00001d0 {low}')
            state = json.loads(vm.cmd('qom-get',
                                      path='/machine/peripheral/wlan0',
                                      property='radio-profile'))
            self.assertEqual(state['tdma'], 0x1111032061)
            self.assertEqual(state['tdma-slot'], 0xc1)
            self.assertEqual(state['toggle-a'], 0x44332211)
            self.assertEqual(state['coex-channel'], 0x030201)
            self.assertEqual(state['bt-power'], 4)
            self.assertEqual(state['bt-ignore'], 1)

    def test_scan_channels(self):
        with QEMUQtestMachine(self.qemu_bin) as vm:
            vm.add_args('-machine', 'q35', '-nodefaults', '-S',
                        '-device', 'rtw88-pcie,chip=8822ce,addr=4')
            vm.launch()
            for reg, value in [(0x18, 0xe0000000), (4, 6)]:
                vm.qtest(f'outl 0xcf8 {0x80002000 + reg}')
                vm.qtest(f'outl 0xcfc {value}')
            for i in range(16):
                vm.qtest(f'writel {0x20000 + i * 8} 2048')
                vm.qtest(f'writel {0x20004 + i * 8} {0x30000 + i * 2048}')
            vm.qtest('writew 0xe0000382 16')
            # Channel 52 with DFS extension followed by channel 48.
            for addr, value in [(0xe0000338, 0x20000), (0xe0000308, 0x12000),
                                (0x12008, 11), (0x1200c, 0x13000),
                                (0x13000, 0x80000034), (0x13004, 0x30140101),
                                (0x13008, 0), (0xe0000204, 0x8054),
                                (0xe0000380, 0x10100000),
                                (0xe0000204, 0x8050), (0x10008, 32),
                                (0x1000c, 0x11000), (0x11002, 0x19),
                                (0x11008, 0x000b0201), (0x1100c, 4),
                                (0xe0001320, 0x10000), (0xe0001328, 4),
                                (0xe000132c, 1)]:
                vm.qtest(f'writel {addr} {value}')
            # Only one matching beacon, then C2H scan completion.
            for addr, value in [(0xe00003b6, 2), (0x3001e, 48),
                                (0x30818, 0xff), (0x3081a, 3)]:
                result = vm.qtest(f'readb {addr}')
                self.assertEqual(int(result.split()[1], 0), value)

    def test_firmware_backpressure(self):
        with QEMUQtestMachine(self.qemu_bin) as vm:
            vm.add_args('-machine', 'q35', '-nodefaults', '-S',
                        '-device', 'rtw88-pcie,chip=8822ce,addr=4')
            vm.launch()
            for reg, value in [(0x18, 0xe0000000), (4, 6)]:
                vm.qtest(f'outl 0xcf8 {0x80002000 + reg}')
                vm.qtest(f'outl 0xcfc {value}')
            # RF-on fills the only slot. Return buffers one at a time.
            for addr, value in [(0x20000, 2048), (0x20004, 0x30000),
                                (0x20008, 2048), (0x2000c, 0x30800),
                                (0xe0000338, 0x20000), (0xe0000380, 2 << 16),
                                (0xe00000b0, 1), (0xe00001d0, 0x20),
                                (0xe00001d4, 0x59), (0xe00001f8, 1),
                                (0xe00001d8, 0x140), (0xe00001f8, 0x80),
                                (0xe00001d8, 0x140)]:
                vm.qtest(f'writel {addr} {value}')
            vm.qtest('writew 0xe00003b4 1')
            self.assertEqual(int(vm.qtest('readb 0x30818').split()[1], 0), 0x38)
            vm.qtest('writew 0xe00003b4 0')
            self.assertEqual(int(vm.qtest('readb 0x3001a').split()[1], 0), 7)
            # A new scan invalidates the previous pending density report.
            vm.qtest('writel 0xe00001d4 0x59')
            vm.qtest('writel 0xe00001d4 0x159')
            vm.qtest('writew 0xe00003b4 1')
            self.assertEqual(int(vm.qtest('readw 0xe00003b6').split()[1], 0), 1)

    def test_passive_tuning(self):
        with QEMUQtestMachine(self.qemu_bin) as vm:
            vm.add_args('-machine', 'q35', '-nodefaults',
                        '-device', 'rtw88-pcie,chip=8822ce,addr=4')
            vm.launch()
            for reg, value in [(0x18, 0xe0000000), (4, 6)]:
                vm.qtest(f'outl 0xcf8 {0x80002000 + reg}')
                vm.qtest(f'outl 0xcfc {value}')
            for i in range(4):
                vm.qtest(f'writel {0x20000 + i * 8} 2048')
                vm.qtest(f'writel {0x20004 + i * 8} {0x30000 + i * 2048}')
            vm.qtest('writel 0xe0000338 0x20000')
            vm.qtest('writew 0xe0000382 4')
            vm.qtest('writel 0xe00000b0 1')
            vm.qtest('writeb 0xe0000100 255')
            # RF calibration before the driver restores its port MAC.
            vm.qtest('writel 0xe0000c90 0x1800006')
            vm.qtest('clock_step 35000000')
            vm.qtest('writel 0xe0000610 0x452')
            vm.qtest('writel 0xe0003c60 0x1')
            vm.qtest('clock_step 10000000')
            vm.qtest('writel 0xe0000c90 0x1800030')
            vm.qtest('clock_step 35000000')
            self.assertEqual(int(vm.qtest('readw 0xe00003b6').split()[1], 0), 1)
            self.assertEqual(int(vm.qtest('readb 0x3001e').split()[1], 0), 48)

            # Repeat on the same channel with RCR.APP_FCS enabled.
            length = int(vm.qtest('readw 0x30000').split()[1], 0) & 0x3fff
            vm.qtest('writeb 0xe000060b 128')
            vm.qtest('writel 0xe0000c90 0x1800030')
            vm.qtest('clock_step 35000000')
            size = int(vm.qtest('readw 0x30800').split()[1], 0) & 0x3fff
            self.assertEqual(size, length + 4)
            raw = vm.qtest(f'read 0x30838 {size}').split()[1]
            frame = bytes.fromhex(raw[2:])
            self.assertEqual(int.from_bytes(frame[-4:], 'little'),
                             binascii.crc32(frame[:-4]))
            # The density report bypasses the 802.11 receive path.
            vm.qtest('writel 0xe00001d0 0x59')
            self.assertEqual(int(vm.qtest('readw 0x31000').split()[1], 0), 8)
            self.assertEqual(int(vm.qtest('readb 0x31018').split()[1], 0), 0x38)

    def test_8723d_iqk(self):
        with QEMUQtestMachine(self.qemu_bin) as vm:
            vm.add_args('-machine', 'q35', '-nodefaults', '-S',
                        '-device', 'rtw88-pcie,chip=8723de,addr=4')
            vm.launch()
            for reg, value in [(0x18, 0xe0000000), (4, 6)]:
                vm.qtest(f'outl 0xcf8 {0x80002000 + reg}')
                vm.qtest(f'outl 0xcfc {value}')
            for path in (0xfa, 0xf9):
                vm.qtest(f'writel 0xe0000e48 {path << 24}')
                result = vm.qtest('readl 0xe0000eac')
                self.assertEqual(int(result.split()[1], 0), 0)
                vm.qtest('writel 0xe0000e48 0xf8000000')
                for reg, value in [(0xe94, 1 << 24), (0xe9c, 0),
                                   (0xea4, 1 << 24), (0xeac, 1 << 26)]:
                    result = vm.qtest(f'readl {0xe0000000 + reg}')
                    self.assertEqual(int(result.split()[1], 0), value)

    def test_old_beacon_queue(self):
        with QEMUQtestMachine(self.qemu_bin) as vm:
            vm.add_args('-machine', 'q35', '-nodefaults', '-S',
                        '-device', 'rtw88-pcie,chip=8821ae,addr=4')
            vm.launch()
            for reg, value in [(0x18, 0xe0000000), (4, 6)]:
                vm.qtest(f'outl 0xcf8 {0x80002000 + reg}')
                vm.qtest(f'outl 0xcfc {value}')
            for addr, value in [(0xe0000308, 0x10000), (0x1001c, 64),
                                (0x10028, 0x11000), (0x10000, 0x80000040)]:
                vm.qtest(f'writel {addr} {value}')
            vm.qtest('writew 0xe0000300 16')
            self.assertEqual(int(vm.qtest('readl 0x10000').split()[1], 0), 64)
            self.assertEqual(int(vm.qtest('readb 0xe000020a').split()[1], 0), 1)
            vm.qtest('writeb 0xe000020a 0')
            vm.qtest('writew 0xe0000300 16')
            self.assertEqual(int(vm.qtest('readb 0xe000020a').split()[1], 0), 0)

    def test_probe_template(self):
        with QEMUQtestMachine(self.qemu_bin) as vm:
            vm.add_args('-machine', 'q35', '-nodefaults', '-S',
                        '-device', 'rtw88-pcie,id=wlan0,chip=8822ce,addr=4')
            vm.launch()
            air = dict(path='/machine/peripheral/wlan0', property='air')
            ap = json.loads(vm.cmd('qom-get', **air))[0]
            ap.update(hidden=True, ssid='Lab')
            vm.cmd('qom-set', value=json.dumps([ap]), **air)
            for reg, value in [(0x18, 0xe0000000), (4, 6)]:
                vm.qtest(f'outl 0xcf8 {0x80002000 + reg}')
                vm.qtest(f'outl 0xcfc {value}')
            for i in range(8):
                vm.qtest(f'writel {0x20000 + i * 8} 2048')
                vm.qtest(f'writel {0x20004 + i * 8} {0x30000 + i * 2048}')
            # UPDATE_PKT, reserved probe, channel list and SCAN_OFFLOAD.
            for addr, val in [(0xe0000338, 0x20000), (0xe0000308, 0x12000),
                              (0xe0001320, 0x10000), (0xe0001328, 4),
                              (0x10008, 32), (0x1000c, 0x11000),
                              (0x11002, 12), (0x11008, 0x0500004d),
                              (0xe000132c, 1), (0x12008, 592),
                              (0x1200c, 0x13000), (0x13080, 0x40),
                              (0x1308a, 0x11223302), (0x13098, 0x614c0300),
                              (0x1309c, 0x62), (0xe0000204, 0x8054),
                              (0xe0000380, 0x10080000), (0x12008, 4),
                              (0x13000, 0x01000001), (0xe0000204, 0x8059),
                              (0xe0000380, 0x10080000), (0xe0000204, 0x8050),
                              (0x10018, 32), (0x1001c, 0x11100),
                              (0x11102, 0x19), (0x11108, 0x00040101),
                              (0x1110c, 9), (0x11114, 0x510), (0xe000132c, 2)]:
                op = 'writew' if addr == 0xe000132c else 'writel'
                vm.qtest(f'{op} {addr} {val}')
            for addr, val in [(0x30038, 0x50), (0x3003c, 2), (0x3005d, 3),
                              (0x3005e, 76), (0x3005f, 97), (0x30060, 98)]:
                self.assertEqual(int(vm.qtest(f'readb {addr}').split()[1], 0),
                                 val)

    def test_high_queue(self):
        for chip in ('8821ce', '8812ae'):
            with self.subTest(chip=chip), QEMUQtestMachine(self.qemu_bin) as vm:
                vm.add_args('-machine', 'q35', '-nodefaults', '-S',
                            '-device', f'rtw88-pcie,chip={chip},addr=4')
                vm.launch()
                for reg, value in [(0x18, 0xe0000000), (4, 6)]:
                    vm.qtest(f'outl 0xcf8 {0x80002000 + reg}')
                    vm.qtest(f'outl 0xcfc {value}')
                if chip == '8812ae':
                    writes = [(0xe0000310, 0x12000), (0x12000, 0x80000010),
                              (0x1201c, 16), (0x12028, 0x14000)]
                    for addr, val in writes:
                        vm.qtest(f'writel {addr} {val}')
                    vm.qtest('writew 0xe0000300 128')
                    result = vm.qtest('readl 0x12000')
                    self.assertEqual(int(result.split()[1], 0), 16)
                else:
                    writes = [(0xe0000340, 0x12000), (0xe000038c, 4),
                              (0x12004, 0x13000), (0x12008, 16),
                              (0x1200c, 0x14000), (0xe00003b8, 1)]
                    for addr, val in writes:
                        vm.qtest(f'writel {addr} {val}')
                    result = vm.qtest('readw 0xe00003ba')
                    self.assertEqual(int(result.split()[1], 0), 1)
                result = vm.qtest('readl 0xe00000b4')
                self.assertEqual(int(result.split()[1], 0), 128)

    def test_report_backpressure(self):
        with QEMUQtestMachine(self.qemu_bin) as vm:
            vm.add_args('-machine', 'q35', '-nodefaults', '-S',
                        '-device', 'rtw88-pcie,chip=8821ce,addr=4')
            vm.launch()
            for reg, value in [(0x18, 0xe0000000), (4, 6)]:
                vm.qtest(f'outl 0xcf8 {0x80002000 + reg}')
                vm.qtest(f'outl 0xcfc {value}')
            # Two reports for a ring with just one free slot.
            vm.qtest('writew 0xe0000382 2')
            for addr, value in [(0x10000, 2048), (0x10004, 0x11000),
                                (0x10008, 2048), (0x1000c, 0x15000),
                                (0x12004, 0x13000), (0x12008, 16),
                                (0x1200c, 0x14000), (0x13008, 8 << 16),
                                (0x13018, 4), (0x12014, 0x13100),
                                (0x12018, 16), (0x1201c, 0x14000),
                                (0x13108, 8 << 16), (0x13118, 8),
                                (0xe0000338, 0x10000), (0xe0000318, 0x12000),
                                (0xe0000384, 4), (0xe00003a0, 2),
                                (0xe00000b4, 4), (0xe00000b0, 1)]:
                vm.qtest(f'writel {addr} {value}')
            self.assertEqual(int(vm.qtest('readb 0x11020').split()[1], 0), 4)
            self.assertEqual(int(vm.qtest('readb 0x15020').split()[1], 0), 0)
            vm.qtest('writew 0xe00003b4 1')
            self.assertEqual(int(vm.qtest('readb 0x15020').split()[1], 0), 8)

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

    def test_wake_cam(self):
        with QEMUQtestMachine(self.qemu_bin) as vm:
            vm.add_args('-machine', 'q35', '-nodefaults', '-S',
                        '-device', 'rtw88-pcie,chip=8822ce,addr=4')
            vm.launch()
            for reg, value in [(0x18, 0xe0000000), (4, 6)]:
                vm.qtest(f'outl 0xcf8 {0x80002000 + reg}')
                vm.qtest(f'outl 0xcfc {value}')

            def read(addr):
                return int(vm.qtest(f'readl {0xe0000000 + addr}').split()[1], 0)

            vm.qtest('writel 0xe0000284 0x40000')
            self.assertEqual(read(0x284) & 0x60000, 0x60000)
            vm.qtest('writel 0xe000069c 0x84001234')
            vm.qtest('writel 0xe0000698 0x80015c00')
            self.assertFalse(read(0x698) & 0x80000000)
            vm.qtest('writel 0xe000069c 0')
            vm.qtest('writel 0xe0000698 0x80005c00')
            self.assertEqual(read(0x69c), 0x84001234)
            vm.qtest('writel 0xe0000698 0xc0000000')
            vm.qtest('writel 0xe0000698 0x80005c00')
            self.assertEqual(read(0x69c), 0)
            vm.qtest('writel 0xe00001d0 0x80')
            self.assertEqual(read(0x284) & 0x60000, 0)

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

    def test_radio_settings(self):
        self.set_machine('q35')
        preset = {'interference': 1, 'rx-loss': 2, 'tx-loss': 3,
                  'coex-rate': 80}
        dev = {'driver': 'rtw88-pcie', 'id': 'wlan0', 'chip': '8822ce',
               'radio-profile': json.dumps(preset)}
        self.vm.add_args('-nodefaults', '-S', '-device', json.dumps(dev),
                         '-device', 'qemu-xhci,id=x',
                         '-device', 'rtw88-usb,id=wlan1,chip=8821cu,bus=x.0',
                         '-device', 'sdhci-pci,id=sdhci,sd-spec-version=3',
                         '-device', 'rtw88-sdio,id=wlan2,chip=8723ds')
        self.vm.launch()

        def profile(index):
            return dict(path=f'/machine/peripheral/wlan{index}',
                        property='radio-profile')

        def read(index):
            data = json.loads(self.vm.cmd('qom-get', **profile(index)))
            return {key: data[key] for key in preset}

        startup = [preset, dict.fromkeys(preset, 0), dict.fromkeys(preset, 0)]
        for index in range(3):
            self.assertEqual(read(index), startup[index])
            values = {**preset, 'rx-loss': 100}
            self.vm.cmd('qom-set', **profile(index), value=json.dumps(values))
            for invalid in [[], {}, {**values, 'rx-loss': 101},
                            {**values, 'coex-rate': -1},
                            {**values, 'tx-loss': '2'}]:
                result = self.vm.qmp('qom-set', **profile(index),
                                     value=json.dumps(invalid))
                self.assertIn('error', result)
            self.vm.cmd('system_reset')
            self.vm.event_wait('RESET')
            self.assertEqual(read(index), values)
            self.assertEqual(read((index + 1) % 3), startup[(index + 1) % 3])
            self.vm.cmd('qom-set', **profile(index), value='restore')
            self.assertEqual(read(index), startup[index])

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
