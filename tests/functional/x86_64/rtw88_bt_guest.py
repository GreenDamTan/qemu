# SPDX-License-Identifier: GPL-2.0-or-later
"""Run as root in an isolated Linux guest with two powered-down radios.

Use USB hci0 and H5 hci1 in the same otherwise empty radio group.
Attach hci1 with hciattach before running this script with python3.
"""

import ctypes
import os
import select
import socket
import struct
import time


def bind(i):
    s = socket.socket(socket.AF_BLUETOOTH, socket.SOCK_RAW, socket.BTPROTO_HCI)
    # sockaddr_hci with HCI_CHANNEL_USER for exclusive test access.
    a = struct.pack("HHH", socket.AF_BLUETOOTH, i, 1)
    lib = ctypes.CDLL(None, use_errno=True)
    if lib.bind(s.fileno(), a, len(a)):
        raise OSError(ctypes.get_errno())
    s.settimeout(3)
    return s


def cmd(s, op, h="", err=0):
    p = bytes.fromhex(h)
    s.send(struct.pack("<BHB", 1, op, len(p)) + p)
    while True:
        d = s.recv(1000)
        if d[:2] == bytes([4, 14]):
            assert d[6] == err, (hex(op), d.hex())
            return d[7:]
        if d[:2] == bytes([4, 15]):
            assert d[3] == err, (hex(op), d.hex())
            return


a, b = bind(0), bind(1)
for s in [a, b]:
    cmd(s, 0xC03)
    print("ADDR", cmd(s, 0x1009).hex())


def reports(s, t):
    end = time.monotonic() + t
    out = []
    while (
        time.monotonic() < end
        and select.select([s], [], [], max(0, end - time.monotonic()))[0]
    ):
        d = s.recv(1000)
        if d[1] == 62:
            out.append(d[5])
    return out


def payload(s, op, h):
    data = bytes([len(h) // 2]) + bytes.fromhex(h)
    cmd(s, op, data.ljust(32, bytes(1)).hex())


for s in (a, b):
    assert cmd(s, 0x1002)[26] & 0x78 == 0x78
    assert cmd(s, 0x200F) == b"\x10"
    cmd(s, 0x2011, "00", 18)
    for i in range(16):
        cmd(s, 0x2011, f"01{i:012x}")
    cmd(s, 0x2011, "00010000118802", 7)
    cmd(s, 0x2012, "01000000000000")
    cmd(s, 0x2012, "01000000000000", 18)
    cmd(s, 0x2011, "00010000118802")
    cmd(s, 0x2011, "00010000118802", 18)
    cmd(s, 0x2010)
    cmd(s, 0x2011, "01010000118802")
    cmd(s, 0x200B, "00100010000001")
    cmd(s, 0x200C, "0101")
    cmd(s, 0x2010, "", 12)
    assert not reports(s, 0.45)
    cmd(s, 0x200C, "0000")
    cmd(s, 0x2011, "00010000118802")
    cmd(s, 0x200C, "0101")
    assert reports(s, 0.45) == [0]
    cmd(s, 0xC03)
    cmd(s, 0x200B, "00100010000001")
    cmd(s, 0x200C, "0101")
    assert not reports(s, 0.45)
    cmd(s, 0xC03)
print("LE accept list")

payload(a, 0x2008, "020106")
payload(a, 0x2009, "03094142")
cmd(a, 0x200A, "01")
cmd(b, 0x200B, "00100010000000")
cmd(b, 0x200C, "0101")
r = reports(b, 1.1)
print("PASSIVE", r)
assert sorted(r) == [0, 0]
print(1, "passive duplicates")
cmd(b, 0x200B, "01100010000000", 12)
cmd(b, 0x200C, "0000")
cmd(b, 0x200B, "01100010000000")
cmd(b, 0x200C, "0101")
r = reports(b, 0.85)
assert sorted(r) == [0, 0, 4], r
print(2, "active scan")
payload(a, 0x2008, "020105")
assert reports(b, 0.6) == [0]
print(3, "changed payload")
cmd(a, 0x200A, "00")
cmd(a, 0x2006, "a000a0000300000000000000000700")
cmd(a, 0x200A, "01")
assert reports(b, 0.45) == [3]
print(4, "non scannable")
cmd(b, 0x200C, "0100")
assert reports(b, 0.51).count(3) >= 4
print(5, "100ms interval")
cmd(b, 0x200C, "0000")
cmd(a, 0x200A, "00")
cmd(b, 0x200B, "01100011000000", 18)
cmd(b, 0x200B, "01030003000000", 18)
cmd(b, 0x200C, "0102", 18)
print(6, "scan limits")
cmd(a, 0x2006, "a00090000300000000000000000700", 18)
cmd(a, 0x2006, "a000a0000300000000000000000000", 18)
cmd(a, 0x200A, "02", 18)
print(7, "invalid advertising")
cmd(a, 0x2006, "a000a0000201000000000000000700")
cmd(a, 0x200A, "01", 18)
cmd(a, 0x2005, "1122334455c1")
cmd(a, 0x200A, "01")
cmd(a, 0x2005, "1122334455c2", 12)
cmd(b, 0x200C, "0101")
assert sorted(reports(b, 0.65)) == [0, 2, 4]
print(8, "random scannable")
cmd(a, 0xC03)
cmd(b, 0xC03)
cmd(b, 0x200C, "0101")
assert reports(b, 0.7) == [0]
cmd(b, 0x200C, "0000")
print(9, "controller reset")
cmd(a, 0xC1A, "03")
cmd(a, 0xC1A, "04", 18)
assert cmd(a, 0xC19) == bytes([3])
print(10, "classic scan")


def expect_event(s, event):
    packet = s.recv(1000)
    assert packet[:2] == bytes([4, event]), packet.hex()
    assert packet[2] == len(packet) - 3
    return packet[3:]


def classic_service(s, handle, name):
    def send(cid, data):
        s.send(struct.pack("<BHHHH", 2, handle, len(data) + 4,
                           len(data), cid) + data)

    def receive(cid):
        while True:
            packet = s.recv(1024)
            if packet[0] == 2:
                break
        link, size, length, channel = struct.unpack_from("<HHHH", packet, 1)
        assert link & 0xfff == handle and channel == cid
        assert length == len(packet) - 9 and size == length + 4
        return packet[9:]

    channels = [1, {2: 3, 3: 17, 4: 17, 5: 25}[handle]]
    if handle in (3, 4) and os.getenv("RTW_HID_TEST"):
        channels.append(19)
    if handle == 5:
        channels.append(25)
    for offset, psm in enumerate(channels):
        local = 80 + offset
        send(1, struct.pack("<BBHHH", 2, 1, 4, psm, local))
        reply = receive(1)
        assert reply[:4] == bytes.fromhex("03010800") and not any(reply[8:])
        remote = int.from_bytes(reply[4:6], "little")
        request = receive(1)
        assert request[0] == 4
        send(1, struct.pack("<BBHHHH", 5, request[1], 6, remote, 0, 0))
        send(1, struct.pack("<BBHHH", 4, 2, 4, remote, 0))
        assert receive(1) == struct.pack("<BBHHHH", 5, 2, 6, local, 0, 0)
        if psm == 1:
            query = "060001000f3503191002ffff35050a0000ffff00"
            send(remote, bytes.fromhex(query))
            record = receive(local)
            assert record[0] == 7 and name in record, record.hex()
        elif psm == 3:
            send(remote, bytes.fromhex("033f011c"))
            assert receive(local)[:3] == bytes.fromhex("037301")
            send(remote, bytes.fromhex("0bef0752545700"))
            assert receive(local)[3:-1] == b"RTW"
        elif psm == 17:
            send(remote, bytes([0x71]))
            assert receive(local) == bytes(1)
        elif psm == 19:
            print("HID ready", handle, flush=True)
            if handle == 3:
                assert receive(local) == bytes.fromhex("a10000040000000000")
                assert receive(local) == bytes.fromhex("a10000000000000000")
            else:
                assert receive(local) == bytes.fromhex("a1000a00")
        elif offset == 1:
            send(remote, bytes.fromhex("0001"))
            assert receive(local) == bytes.fromhex("02010408")
            send(remote, bytes.fromhex("100204"))
            assert receive(local)[:6] == bytes.fromhex("120201000706")
            send(remote, bytes.fromhex("2003040801000706000021150235"))
            assert receive(local) == bytes.fromhex("2203")
            send(remote, bytes.fromhex("300604"))
            assert receive(local) == bytes.fromhex("3206")
            signalling = remote
            control = local
        else:
            send(signalling, bytes.fromhex("400704"))
            assert receive(control) == bytes.fromhex("4207")
            # A synthetic RTP header and sentinel bytes test accounting.
            frame = bytes([0x80, 0x60]) + bytes(11) + b"test"
            send(remote, frame)
            send(signalling, bytes.fromhex("500904"))
            assert receive(control) == bytes.fromhex("5209")
            send(remote, frame)
            send(signalling, bytes.fromhex("600804"))
            assert receive(control) == bytes.fromhex("6208")


def classic_peers(s):
    names = [b"RTW Serial", b"RTW Keyboard", b"RTW Mouse", b"RTW Headphones"]
    cmd(s, 0x0401, "338b9e0400")
    peers = [expect_event(s, 2)[1:7] for _ in names]
    assert expect_event(s, 1) == bytes(1)
    assert len(set(peers)) == len(names)
    for addr, name in zip(peers, names):
        cmd(s, 0x0419, addr.hex() + "01000000")
        reply = expect_event(s, 7)
        assert reply[:7] == bytes(1) + addr
        assert reply[7:].rstrip(b"\x00") == name
        cmd(s, 0x0405, addr.hex() + "18cc0100000001")
        link = expect_event(s, 3)
        assert link[0] == 0 and link[3:9] == addr
        handle = link[1:3].hex()
        cmd(s, 0x041B, handle)
        assert expect_event(s, 11)[:3] == link[:3]
        classic_service(s, int.from_bytes(link[1:3], "little"), name)
        cmd(s, 0x0406, handle + "13")
        assert expect_event(s, 5)[:3] == link[:3]
        cmd(s, 0x041B, handle, 2)


for controller in (a, b):
    classic_peers(controller)
print("Classic inquiry and links")


def connect(s):
    cmd(s, 0x200D, "10001000000001000011880200180028000000f40100000000")
    d = s.recv(1000)
    assert d[1] == 62 and d[4] == 0, d.hex()


def att(s, h, expected):
    p = bytes.fromhex(h)
    s.send(struct.pack("<BHHHH", 2, 1, 4 + len(p), len(p), 4) + p)
    if not expected:
        return
    while True:
        d = s.recv(1024)
        if d[0] == 2:
            break
    assert d[9:].hex() == expected, (h, d.hex(), expected)


connect(b)
att(b, "020002", "031700")
att(b, "0a0300", "0b5254572053656e736f72")
print(11, "H5 MTU+name")
att(b, "100100ffff0028", "1106010003000018040007000f1808000b001a18")
print(12, "service groups")
att(b, "100100ffff0328", "0110010010")
att(b, "100100ffff0128", "011001000a")
print(13, "unsupported and absent groups")
att(b, "040000ffff", "0104000001")
att(b, "08090007000328", "0108090001")
print(14, "handle ranges")
att(b, "080100fffffb349b5f8000008000100000192a0000", "0903060055")
print(15, "128-bit UUID")
att(b, "12070001", "011207000d")
att(b, "120b000200", "01120b0013")
att(b, "12060000", "0112060003")
print(16, "CCC errors")
att(b, "5207000100", None)
att(b, "0a0700", "0b0100")
att(b, "0a0b00", "0b0000")
print(17, "write command")
cmd(b, 0x406, "010013")
assert b.recv(1024)[1] == 5
connect(b)
att(b, "0a0700", "0b0000")
print(18, "reconnect")
connect(a)
att(a, "0a0a00", "0b2e09")
att(a, "120b000100", "13")
att(b, "0a0b00", "0b0000")
print(19, "USB isolation")
att(a, "0407000b00", "05010700022908000028090003280a006e2a0b000229")
att(a, "0a", "010a000004")
print(20, "descriptor enumeration and malformed read")
print("PASS")
