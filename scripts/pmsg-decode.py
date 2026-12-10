#!/usr/bin/env python3
"""Decode Android's pmsg records (pstore pmsg-ramoops-0) into logcat-like lines.

liblog's pmsg writer: android_pmsg_log_header_t {u8 magic 'l'; u16 len;
u16 uid; u16 pid} + android_log_header_t {u8 log id; u16 tid; u32 sec;
u32 nsec}, packed little-endian, len counting both headers and the payload.
Text logs carry priority, tag\\0, message\\0; binary buffers (events, stats,
security) are skipped. The ring may start in the middle of a record: scan
for the magic and keep what parses.
usage: pmsg-decode.py <pmsg-ramoops-0>
"""
import struct
import sys
import time

PRIO = " ?VDIWEFS"
BUFFERS = {0: "main", 1: "radio", 3: "system", 4: "crash", 7: "kernel"}
HDR = struct.Struct("<BHHH")
LOG = struct.Struct("<BHII")


def main():
    data = open(sys.argv[1], "rb").read()
    i = 0
    while i + HDR.size + LOG.size < len(data):
        magic, length, uid, pid = HDR.unpack_from(data, i)
        if magic != ord("l") or not HDR.size + LOG.size < length <= 4096 or i + length > len(data):
            i += 1
            continue
        log_id, tid, sec, nsec = LOG.unpack_from(data, i + HDR.size)
        payload = data[i + HDR.size + LOG.size:i + length]
        i += length
        if log_id not in BUFFERS or len(payload) < 3:
            continue
        prio = payload[0]
        parts = payload[1:].split(b"\0")
        tag = parts[0].decode(errors="replace")
        msg = parts[1].decode(errors="replace") if len(parts) > 1 else ""
        stamp = time.strftime("%m-%d %H:%M:%S", time.gmtime(sec)) + f".{nsec // 1000000:03d}"
        p = PRIO[prio] if prio < len(PRIO) else "?"
        for line in msg.rstrip("\n").split("\n"):
            print(f"{stamp} {pid:5d} {tid:5d} {p} {tag}: {line}")


if __name__ == "__main__":
    main()
