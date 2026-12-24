#!/usr/bin/env python3
"""gen-embed.py OUT.h NAME=FILE...  Puts files into the program. *.pem becomes DER."""
import base64, re, sys
out = ["// Written by tools/gen-embed.py."]
for a in sys.argv[2:]:
    name, path = a.split("=", 1)
    d = open(path, "rb").read()
    if path.endswith(".pem"):
        d = base64.b64decode(re.search(rb"BEGIN CERTIFICATE-----(.*?)-----END", d, re.S).group(1))
    else:
        d += b"\0"  # so that it can be used as a text
    out.append(f"static const unsigned char {name}[{len(d)}] __attribute__((aligned(8))) = {{")
    out += [",".join(map(str, d[i:i + 32])) + "," for i in range(0, len(d), 32)]
    out.append("};")
open(sys.argv[1], "w").write("\n".join(out) + "\n")
