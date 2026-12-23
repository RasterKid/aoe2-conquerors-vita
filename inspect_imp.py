import struct
data = open("/mnt/c/Users/Herbert/Desktop/D2Vita-0.2.3/EMPIRES2.EXE", "rb").read()
pe = struct.unpack_from("<I", data, 0x3C)[0]
ib = struct.unpack_from("<I", data, pe + 24 + 28)[0]
ns = struct.unpack_from("<H", data, pe + 6)[0]
oh = struct.unpack_from("<H", data, pe + 20)[0]
so = pe + 24 + oh
def rva_to_off(rva):
    for i in range(ns):
        s = so + i * 40
        vsz, va_sec, raw_sz, raw_ptr = struct.unpack_from("<IIII", data, s + 8)
        if va_sec <= rva < va_sec + max(vsz, raw_sz):
            return raw_ptr + (rva - va_sec)
    return None
def cstr(off):
    if off is None or off < 0 or off >= len(data): return "?"
    end = data.find(b"\x00", off)
    return data[off:end].decode("ascii", "replace") if end != -1 else "?"
imp_off = rva_to_off(0x2E7000)
for idx in range(12):
    d_off = imp_off + idx * 20
    ilt, tds, fchain, name_rva, iat_rva = struct.unpack_from("<IIIII", data, d_off)
    if name_rva == 0 and iat_rva == 0: break
    dll = cstr(rva_to_off(name_rva))
    th_rva = ilt if ilt else iat_rva
    th_off = rva_to_off(th_rva)
    slot = 0
    while th_off is not None:
        thunk = struct.unpack_from("<I", data, th_off + slot * 4)[0]
        if thunk == 0: break
        iat_va = ib + iat_rva + slot * 4
        if thunk & 0x80000000:
            sym = f"ord#{thunk & 0xFFFF}"
        else:
            h_off = rva_to_off(thunk)
            sym = cstr(h_off + 2) if h_off is not None else "?"
        if iat_va == 0x006E782C:
            print(f"MATCH 0x006e782c -> {dll}!{sym} (slot={slot})")
        slot += 1
off_5116ac = rva_to_off(0x5116AC - ib)
print("Bytes [-64..0] before 0x5116ac (file_off=", hex(off_5116ac), "):", data[off_5116ac-64:off_5116ac].hex(" "))
for fo in (0x110AB0, 0x110F26):
    rva_hit = 0x1000 + (fo - 0x400)
    print(f"Ref at file_off=0x{fo:x} va=0x{ib+rva_hit:08x}:", data[fo-8:fo+16].hex(" "))
