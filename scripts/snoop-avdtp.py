#!/usr/bin/env python3
"""Timeline of an Android btsnoop_hci.log (H4): AVDTP signalling, link mode
changes, disconnections, and per-second counts of A2DP media packets sent and
of Number Of Completed Packets credits returned by the controller.
usage: snoop-avdtp.py btsnoop_hci.log
"""
import struct
import sys
from collections import defaultdict

SIG = {1: "DISCOVER", 2: "GET_CAPS", 3: "GET_CAPS", 4: "SET_CONFIG", 5: "GET_CONFIG",
       6: "OPEN", 7: "START", 8: "CLOSE", 9: "SUSPEND", 10: "ABORT", 12: "GET_ALL_CAPS",
       13: "DELAYREPORT"}
MSG = {0: "cmd", 1: "gen-reject", 2: "accept", 3: "REJECT"}
EPOCH = 0x00E03AB44A676000          # btsnoop: microseconds since year 0


def main():
    d = open(sys.argv[1], "rb").read()
    assert d[:8] == b"btsnoop\0"
    i = 16
    avdtp_cids = {}                  # (handle, cid) -> "sig" / "media" (both sides' CIDs)
    pending = {}                     # (handle, our source cid) -> psm
    media_tx = defaultdict(int)
    nocp = defaultdict(int)
    t0 = None
    while i + 24 <= len(d):
        olen, ilen, flags, drops, ts = struct.unpack(">IIIIq", d[i:i + 24])
        p = d[i + 24:i + 24 + ilen]
        i += 24 + ilen
        if not p:
            continue
        t = (ts - EPOCH) / 1e6
        if t0 is None:
            t0 = t
        rx = flags & 1
        arrow = "<-" if rx else "->"
        stamp = f"{t - t0:9.3f}"
        sec = int(t - t0)
        kind = p[0]
        if kind == 4 and len(p) >= 3:                    # event
            code = p[1]
            if code == 0x13:                             # Number Of Completed Packets
                n = p[3]
                for k in range(n):                       # handle / count pairs
                    nocp[sec] += struct.unpack_from("<H", p, 6 + 4 * k)[0]
            elif code == 0x14:                           # Mode Change
                st, h, mode, iv = struct.unpack_from("<BHBH", p, 3)
                print(f"{stamp} <- MODE_CHANGE status={st:#x} mode={['active', 'hold', 'sniff'][mode] if mode < 3 else mode} interval={iv}")
            elif code == 0x05:                           # Disconnection Complete
                st, h, reason = struct.unpack_from("<BHB", p, 3)
                print(f"{stamp} <- DISCONNECTION handle={h:#x} reason={reason:#x}")
            elif code == 0x0F:                           # Command Status
                st, _, op = struct.unpack_from("<BBH", p, 3)
                if st:
                    print(f"{stamp} <- CMD_STATUS opcode={op:#06x} status={st:#x}")
            elif code == 0x0E:                           # Command Complete
                _, op, st = struct.unpack_from("<BHB", p, 3)
                if st and op != 0:
                    print(f"{stamp} <- CMD_COMPLETE opcode={op:#06x} status={st:#x}")
            elif code == 0x2E:                           # Sniff Subrating
                print(f"{stamp} <- SNIFF_SUBRATING status={p[3]:#x}")
        elif kind == 1 and len(p) >= 3:                  # command
            op = struct.unpack_from("<H", p, 1)[0]
            if op in (0x0803, 0x0804, 0x0811, 0x0406):
                name = {0x0803: "SNIFF_MODE", 0x0804: "EXIT_SNIFF", 0x0811: "SNIFF_SUBRATING", 0x0406: "DISCONNECT"}[op]
                print(f"{stamp} -> {name}")
        elif kind == 2 and len(p) >= 9:                  # ACL
            hf, alen = struct.unpack_from("<HH", p, 1)
            h, pb = hf & 0xFFF, (hf >> 12) & 3
            if pb == 1:                                  # continuation fragment
                continue
            llen, cid = struct.unpack_from("<HH", p, 5)
            pl = p[9:]
            if cid == 1 and len(pl) >= 4:                # L2CAP signalling
                code, ident, ln = struct.unpack_from("<BBH", pl, 0)
                if code == 2 and len(pl) >= 8:           # connection request
                    psm, scid = struct.unpack_from("<HH", pl, 4)
                    pending[(h, rx, ident)] = (psm, scid)
                elif code == 3 and len(pl) >= 12:        # connection response
                    dcid, scid, res = struct.unpack_from("<HHH", pl, 4)
                    req = pending.get((h, 1 - rx, ident))
                    if req and req[0] == 0x19 and res == 0:
                        kindname = "sig" if not any(v == "sig" for (hh, _), v in avdtp_cids.items() if hh == h) else "media"
                        avdtp_cids[(h, dcid)] = kindname
                        avdtp_cids[(h, scid)] = kindname
                        print(f"{stamp}    AVDTP {kindname} channel cids {dcid:#x}/{scid:#x}")
                elif code == 6 and len(pl) >= 8:         # disconnection request
                    dcid, scid = struct.unpack_from("<HH", pl, 4)
                    print(f"{stamp} {arrow} L2CAP DISCONNECT_REQ dcid={dcid:#x} scid={scid:#x}")
            elif avdtp_cids.get((h, cid)) == "sig" and len(pl) >= 2:
                mt, sid = pl[0] & 3, pl[1] & 0x3F
                label = pl[0] >> 4
                print(f"{stamp} {arrow} AVDTP {SIG.get(sid, sid)} {MSG[mt]} label={label}")
            elif avdtp_cids.get((h, cid)) == "media" and not rx:
                media_tx[sec] += 1
    print("\nper second: media packets sent / ACL credits returned (NOCP)")
    for s in sorted(set(media_tx) | set(nocp)):
        print(f"  {s:4d}s  {media_tx.get(s, 0):4d} / {nocp.get(s, 0):4d}")


if __name__ == "__main__":
    main()
