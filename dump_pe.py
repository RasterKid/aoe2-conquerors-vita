import struct
path = "/mnt/c/Users/Herbert/Desktop/D2Vita-0.2.3/EMPIRES2.EXE"
data = open(path, "rb").read()
pe = struct.unpack_from("<I", data, 0x3C)[0]
ns = struct.unpack_from("<H", data, pe + 6)[0]
oh = struct.unpack_from("<H", data, pe + 20)[0]
ib = struct.unpack_from("<I", data, pe + 24 + 28)[0]
so = pe + 24 + oh
print("pe=", hex(pe), "ib=", hex(ib), "ns=", ns, "len=", len(data))
for i in range(ns):
    s = so + i * 40
    name = data[s:s+8].rstrip(b"\x00").decode("ascii", "replace")
    vsz, va_sec, raw_sz, raw_ptr = struct.unpack_from("<IIII", data, s + 8)
    print(" ", i, name, "va=", hex(ib+va_sec), "vsz=", hex(vsz), "raw_sz=", hex(raw_sz), "raw_ptr=", hex(raw_ptr))
for va in (0x005116AC, 0x0054302C):
    rva = va - ib
    hit = None
    for i in range(ns):
        s = so + i * 40
        vsz, va_sec, raw_sz, raw_ptr = struct.unpack_from("<IIII", data, s + 8)
        if va_sec <= rva < va_sec + max(vsz, raw_sz):
            name = data[s:s+8].rstrip(b"\x00").decode("ascii", "replace")
            hit = (name, raw_ptr + (rva - va_sec))
            break
    print("va=", hex(va), "rva=", hex(rva), "hit=", hit)
    if hit:
        print("  hex:", data[hit[1]:hit[1]+64].hex(" "))
