#!/usr/bin/env python3
"""Modbus RTU slaves on a pseudo terminal, for test/integration.sh.

Unit 3: a 4-channel relay (coils 0..3; functions 1, 5, 15).
Unit 4: a temperature/humidity sensor (input registers 1, 2; function 4),
        215 = 21.5 °C and 456 = 45.6 %; the file named by argv[2] may hold
        "silent" to make it stop answering.
Other units stay silent. The slave end's name is linked at argv[1].
"""
import os, pty, select, sys, time, tty

def crc16(data):
    c = 0xFFFF
    for b in data:
        c ^= b
        for _ in range(8):
            c = (c >> 1) ^ 0xA001 if c & 1 else c >> 1
    return bytes([c & 0xFF, c >> 8])

master, slave = pty.openpty()
tty.setraw(master)
os.symlink(os.ttyname(slave), sys.argv[1])
control = sys.argv[2] if len(sys.argv) > 2 else None
coils = [0, 0, 0, 0]
inputs = {1: 215, 2: 456}

while True:
    buf = os.read(master, 256)
    time.sleep(0.003)
    while select.select([master], [], [], 0)[0]:
        buf += os.read(master, 256)
    if len(buf) < 8 or crc16(buf[:-2]) != buf[-2:]:
        print("bad frame", buf.hex(), flush=True)
        continue
    unit, fn = buf[0], buf[1]
    addr = int.from_bytes(buf[2:4], "big")
    def reply(body):
        out = bytes([unit]) + body
        os.write(master, out + crc16(out))
    if unit == 4 and not (control and os.path.exists(control) and open(control).read().strip() == "silent"):
        n = int.from_bytes(buf[4:6], "big")
        if fn == 4 and all(addr + i in inputs for i in range(n)):
            reply(bytes([4, 2 * n]) + b"".join(inputs[addr + i].to_bytes(2, "big") for i in range(n)))
        else:
            reply(bytes([fn | 0x80, 2]))
    elif unit == 3:
        if fn == 1:
            n = int.from_bytes(buf[4:6], "big")
            bits = 0
            for i in range(n):
                if addr + i < 4 and coils[addr + i]:
                    bits |= 1 << i
            reply(bytes([1, (n + 7) // 8]) + bits.to_bytes((n + 7) // 8, "little"))
        elif fn == 5:
            coils[addr] = 1 if buf[4] == 0xFF else 0
            reply(buf[1:6])
        elif fn == 15:
            n = int.from_bytes(buf[4:6], "big")
            bits = int.from_bytes(buf[7:7 + buf[6]], "little")
            for i in range(n):
                coils[addr + i] = (bits >> i) & 1
            reply(buf[1:6])
        else:
            reply(bytes([fn | 0x80, 1]))
    print("unit", unit, "fn", fn, "addr", addr, "coils", coils, flush=True)
