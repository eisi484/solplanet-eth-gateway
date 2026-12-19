#!/usr/bin/env python3
"""
Simulated Solplanet ASW2000S-S: Modbus RTU slave (ID 3, 9600 8N1, FC 0x04 only)
for testing the gateway without an inverter. Needs pyserial.

Wiring of a 3.3 V USB-UART adapter (no RS485 module, uart_swap_pins off):
adapter TX -> GPIO4, adapter RX -> GPIO33 (485_EN), GND -> GND.
Stop the script to simulate the night, start it again for the morning.
"""
import argparse
import struct
import time

import serial

def crc(b):
    c=0xFFFF
    for x in b:
        c^=x
        for _ in range(8): c=(c>>1)^0xA001 if c&1 else c>>1
    return struct.pack("<H",c)
R={}
def put(a,*v):
    for i,x in enumerate(v): R[a+i]=x&0xFFFF
def u32(v): return (v>>16)&0xFFFF,v&0xFFFF
def txt(s,n): s=s.ljust(n*2).encode(); return struct.unpack(f">{n}H",s)
put(1000,0x3100|0x20,3,*txt("SIMULATOR0000001",16),*txt("    SIM2000S-S",8))
put(1302,*u32(42),*u32(95182),*u32(19244),1,0,186)
put(1318,3126,74); put(1358,2255,11)
put(1367,5000,*u32(235),*u32(235),*u32(0),99); put(1376,0,0,30)
ap = argparse.ArgumentParser(description="Simulated Solplanet inverter (Modbus RTU slave)")
ap.add_argument("--port", default="/dev/ttyUSB0", help="Serial port of the USB-UART adapter")
args = ap.parse_args()


def log(t): print(time.strftime("[%H:%M:%S] ") + t, flush=True)


s=serial.Serial(args.port,9600,timeout=0.02); buf=b""; n=0; bad=0; log("Simulator started")
while True:
    d=s.read(64)
    if d: buf+=d; continue
    if not buf: continue
    q,buf=buf,b""
    if len(q)!=8 or crc(q[:6])!=q[6:]:
        bad+=1; log(f"invalid frame #{bad}: {q.hex()}"); continue
    i,fc,a,c=struct.unpack(">BBHH",q[:6])
    if i!=3: continue
    if fc!=4: r=bytes([3,fc|0x80,1])
    elif any(a+k not in R for k in range(c)): r=bytes([3,0x84,2])
    else: r=bytes([3,4,c*2])+b"".join(struct.pack(">H",R[a+k]) for k in range(c))
    time.sleep(.01); s.write(r+crc(r)); n+=1
    if n<=8 or n%100==0: log(f"#{n} FC{fc} addr={a} cnt={c} -> {len(r)} B")
