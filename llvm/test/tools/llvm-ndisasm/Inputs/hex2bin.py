# Write the bytes listed on "# HEX:" lines of a test file to a binary file.
import sys

data = bytearray()
with open(sys.argv[1]) as f:
    for line in f:
        line = line.strip()
        if line.startswith("# HEX:"):
            data += bytes.fromhex(line[len("# HEX:"):])
with open(sys.argv[2], "wb") as f:
    f.write(data)
