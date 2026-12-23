import struct
data = open("/mnt/c/Users/Herbert/Desktop/D2Vita-0.2.3/EMPIRES2.EXE", "rb").read()
pe = struct.unpack_from("<I", data, 0x3C)[0]
opt_magic = struct.unpack_from("<H", data, pe + 24)[0]
ib = struct.unpack_from("<I", data, pe + 24 + 28)[0]
num_rva = struct.unpack_from("<I", data, pe + 24 + 92)[0]
dd_off = pe + 24 + 96
print("magic=", hex(opt_magic), "ib=", hex(ib), "num_rva=", num_rva)
for idx in range(min(num_rva, 16)):
    rva, sz = struct.unpack_from("<II", data, dd_off + idx * 8)
    if rva or sz:
        print(f"  dd[{idx}]: rva=0x{rva:08x} va=0x{ib+rva:08x} size=0x{sz:x}")
for needle in (0x005116AC, 0x006E782C):
    pat = struct.pack("<I", needle)
    hits = []
    pos = 0
    while True:
        pos = data.find(pat, pos)
        if pos == -1: break
        hits.append(hex(pos))
        pos += 1
    print(f"Raw 32-bit matches for 0x{needle:08x} (count={len(hits)}):", hits[:20])
