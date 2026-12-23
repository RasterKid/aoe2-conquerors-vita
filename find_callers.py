import struct
data = open("/mnt/c/Users/Herbert/Desktop/D2Vita-0.2.3/EMPIRES2.EXE", "rb").read()
pe = struct.unpack_from("<I", data, 0x3C)[0]
ib = struct.unpack_from("<I", data, pe + 24 + 28)[0]
imp_rva, imp_sz = struct.unpack_from("<II", data, pe + 24 + 128)
print("Import Dir RVA=", hex(imp_rva), "VA=", hex(ib+imp_rva), "size=", imp_sz)
text_off, text_rva, text_sz = 0x400, 0x1000, 0x12550b
target = 0x005116AC
hits = []
for i in range(text_sz - 5):
    if data[text_off + i] == 0xE8:
        rel = struct.unpack_from("<i", data, text_off + i + 1)[0]
        call_va = ib + text_rva + i
        dst_va = call_va + 5 + rel
        if dst_va == target:
            hits.append(hex(call_va))
print("Direct calls to 0x5116ac:", hits[:20], "count=", len(hits))
