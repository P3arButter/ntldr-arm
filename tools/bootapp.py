#!/usr/bin/env python3
"""bootapp.py <EFI file> <result>: marks an ARM EFI file as a Windows boot application, with the checksum the boot manager looks at"""
import struct, sys
d = bytearray(open(sys.argv[1], 'rb').read()); pe = struct.unpack_from('<I', d, 60)[0]; opt = pe + 24
assert d[pe:pe + 4] == b'PE\0\0' and struct.unpack_from('<H', d, opt)[0] == 0x10b
struct.pack_into('<H', d, pe + 4, 0x1c4)            # ARMNT
struct.pack_into('<H', d, opt + 68, 16)             # subsystem: Windows boot application
struct.pack_into('<I', d, opt + 64, 0)
d += bytes(-len(d) % 2); s = 0
for w in struct.unpack('<%dH' % (len(d) // 2), d): s += w; s = (s >> 16) + (s & 0xffff)
struct.pack_into('<I', d, opt + 64, s + len(d)); open(sys.argv[2], 'wb').write(d)
