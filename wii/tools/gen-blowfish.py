#!/usr/bin/env python3
"""Writes source/blowfish_pi.h: the tables of Blowfish are the digits of pi."""
def arctan_inv(x, one):
    t = one // x; s = t; n = 3; sign = -1
    while t:
        t //= x * x; s += sign * (t // n); sign = -sign; n += 2
    return s
bits = 32 * (18 + 1024)
one = 1 << (bits + 64)
pi = 4 * (4 * arctan_inv(5, one) - arctan_inv(239, one))
frac = (pi - 3 * one) >> 64
w = [(frac >> (bits - 32 * (i + 1))) & 0xFFFFFFFF for i in range(18 + 1024)]
assert w[0] == 0x243F6A88 and w[18] == 0xD1310BA6 and w[-1] == 0x3AC372E6
with open(__file__.rsplit("/", 2)[0] + "/source/blowfish_pi.h", "w") as f:
    f.write("// Written by tools/gen-blowfish.py.\nstatic const uint32_t PI[18 + 1024] = {\n")
    for i in range(0, len(w), 8):
        f.write("\t" + " ".join("0x%08x," % x for x in w[i:i + 8]) + "\n")
    f.write("};\n")
