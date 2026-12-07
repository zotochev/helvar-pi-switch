"""Extract BLE advertising commands (what the phone *sent*) from btsnoop_hci.log.

Usage:  python tools/btsnoop_adv.py logs/btsnoop_hci.log [--all]

Prints a timeline of LE Set Random Address / Advertising Params / Advertising
Data / Enable commands (legacy and extended), with byte-level diff of every new
advertising payload against the previous one, and a per-byte variability table.
"""
import struct
import sys
from datetime import datetime, timedelta

EPOCH_DELTA_US = 0x00DCDDB30F2F8000  # btsnoop epoch (year 0) -> unix epoch, microseconds

OPCODES = {
    0x2005: "LE_Set_Random_Address",
    0x2006: "LE_Set_Adv_Params",
    0x2008: "LE_Set_Adv_Data",
    0x2009: "LE_Set_Scan_Rsp_Data",
    0x200A: "LE_Set_Adv_Enable",
    0x2035: "LE_Set_AdvSet_Random_Address",
    0x2036: "LE_Set_Ext_Adv_Params",
    0x2037: "LE_Set_Ext_Adv_Data",
    0x2038: "LE_Set_Ext_Scan_Rsp_Data",
    0x2039: "LE_Set_Ext_Adv_Enable",
    0x203C: "LE_Remove_Adv_Set",
}


def records(path):
    with open(path, "rb") as f:
        hdr = f.read(16)
        if hdr[:8] != b"btsnoop\0":
            raise SystemExit("not a btsnoop file")
        _ver, dlt = struct.unpack(">II", hdr[8:])
        if dlt != 1002:
            raise SystemExit(f"unsupported datalink {dlt} (expected 1002 = H4)")
        while True:
            rh = f.read(24)
            if len(rh) < 24:
                return
            _orig, incl, flags, _drops, ts = struct.unpack(">IIIIq", rh)
            data = f.read(incl)
            t = datetime(1970, 1, 1) + timedelta(microseconds=ts - EPOCH_DELTA_US)
            yield t, flags, data


def mac(b):  # HCI is little-endian
    return ":".join(f"{x:02x}" for x in reversed(b))


def hexs(b):
    return " ".join(f"{x:02X}" for x in b)


def ad_structs(d):
    out, i = [], 0
    while i < len(d):
        ln = d[i]
        if ln == 0:
            break
        if i + 1 + ln > len(d):
            out.append(f"<malformed@{i}>")
            break
        out.append(f"[@{i} t=0x{d[i+1]:02X}: {hexs(d[i+2:i+1+ln])}]")
        i += 1 + ln
    return " ".join(out)


def main():
    path = sys.argv[1]
    show_all = "--all" in sys.argv
    prev = None
    payloads = []
    t0 = None
    for t, flags, data in records(path):
        if not data or data[0] != 0x01 or (flags & 1):  # only H4 commands host->controller
            continue
        opcode, plen = struct.unpack("<HB", data[1:4])
        p = data[4 : 4 + plen]
        name = OPCODES.get(opcode)
        if not name:
            continue
        t0 = t0 or t
        rel = (t - t0).total_seconds()
        ts = f"{t:%H:%M:%S.%f}"[:-3] + f" (+{rel:8.3f}s)"

        if opcode == 0x2005:
            print(f"{ts} {name}: {mac(p[:6])}")
        elif opcode == 0x2035:
            print(f"{ts} {name}: set={p[0]} {mac(p[1:7])}")
        elif opcode in (0x200A,):
            if show_all:
                print(f"{ts} {name}: {'ON' if p[0] else 'off'}")
        elif opcode == 0x2039:
            if show_all:
                print(f"{ts} {name}: {hexs(p)}")
        elif opcode in (0x2006, 0x2036):
            print(f"{ts} {name}: {hexs(p)}")
        elif opcode in (0x2008, 0x2009, 0x2037, 0x2038):
            if opcode in (0x2008, 0x2009):
                d = p[1 : 1 + p[0]]
                extra = ""
            else:
                d = p[4 : 4 + p[3]]
                extra = f" set={p[0]} op={p[1]}"
            if opcode in (0x2009, 0x2038):
                if d:
                    print(f"{ts} {name}{extra}: len={len(d)} {hexs(d)}")
                continue
            if d == prev and not show_all:
                continue
            print(f"{ts} {name}{extra}: len={len(d)}")
            print("    idx : " + " ".join(f"{i:2d}" for i in range(len(d))))
            print("    hex : " + hexs(d))
            if prev is not None and len(prev) == len(d):
                print("    diff: " + " ".join("^^" if a != b else "  " for a, b in zip(prev, d)))
            print("    AD  : " + ad_structs(d))
            prev = d
            payloads.append(d)

    if payloads:
        n = max(len(x) for x in payloads)
        print(f"\n{len(payloads)} distinct consecutive payloads. Per-byte: number of distinct values / values seen")
        for i in range(n):
            vals = [x[i] for x in payloads if len(x) > i]
            uniq = sorted(set(vals))
            sample = " ".join(f"{v:02X}" for v in uniq[:16]) + (" ..." if len(uniq) > 16 else "")
            print(f"  [{i:2d}] {len(uniq):3d}  {sample}")


if __name__ == "__main__":
    main()
