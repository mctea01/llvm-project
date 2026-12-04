# Print the records of an OMF object, one per line: name, checksum status
# and the record body in hexadecimal.
import sys

NAMES = {0x80: "THEADR", 0x88: "COMENT", 0x96: "LNAMES", 0x98: "SEGDEF",
         0x99: "SEGDEF32", 0x9A: "GRPDEF", 0x8C: "EXTDEF", 0x90: "PUBDEF",
         0x91: "PUBDEF32", 0xA0: "LEDATA", 0xA1: "LEDATA32", 0x9C: "FIXUPP",
         0x9D: "FIXUPP32", 0x8A: "MODEND", 0x8B: "MODEND32", 0xB0: "COMDEF"}

data = open(sys.argv[1], "rb").read()
pos = 0
while pos < len(data):
    kind = data[pos]
    length = data[pos + 1] | data[pos + 2] << 8
    record = data[pos:pos + 3 + length]
    status = "ok" if sum(record) % 256 == 0 else "bad-checksum"
    print(NAMES.get(kind, hex(kind)), status, record[3:-1].hex())
    pos += 3 + length
