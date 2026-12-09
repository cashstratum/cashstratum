#!/usr/bin/env python3
"""Print a P2SH32 CashAddr for the regtest suites: "<hash hex> <prefix:address>".

A P2SH32 address carries a 32-byte script hash (version byte 0x0b: type P2SH,
size bits 3) and pays OP_HASH256 <32> OP_EQUAL. Node wallets never hand one
out, so the suites encode their own. The script hash is HASH256 of a one-byte
redeem script; pass that byte as the second argument to get distinct addresses
(default 0x51, OP_TRUE). A third argument overrides the version byte, to mint
an address with a valid checksum that must still be refused (03: a 32-byte
P2PKH, which nothing can spend).

Usage: p2sh32_addr.py PREFIX [REDEEM_BYTE_HEX [VERSION_HEX]]
"""
import hashlib
import sys

CHARSET = "qpzry9x8gf2tvdw0s3jn54khce6mua7l"


def polymod(values):
    gens = (0x98F2BC8E61, 0x79B76D99E2, 0xF33E5FB3C4, 0xAE2EABE2A8, 0x1E4F43E470)
    c = 1
    for d in values:
        c0 = c >> 35
        c = ((c & 0x07FFFFFFFF) << 5) ^ d
        for i in range(5):
            if (c0 >> i) & 1:
                c ^= gens[i]
    return c ^ 1


def encode(prefix, version, payload):
    acc = bits = 0
    data = []
    for b in bytes([version]) + payload:
        acc = (acc << 8) | b
        bits += 8
        while bits >= 5:
            bits -= 5
            data.append((acc >> bits) & 31)
    if bits:
        data.append((acc << (5 - bits)) & 31)
    chk = polymod([ord(c) & 31 for c in prefix] + [0] + data + [0] * 8)
    data += [(chk >> (5 * (7 - i))) & 31 for i in range(8)]
    return prefix + ":" + "".join(CHARSET[d] for d in data)


def main():
    prefix = sys.argv[1]
    redeem = bytes([int(sys.argv[2], 16) if len(sys.argv) > 2 else 0x51])
    version = int(sys.argv[3], 16) if len(sys.argv) > 3 else 0x0B
    h = hashlib.sha256(hashlib.sha256(redeem).digest()).digest()
    print(h.hex(), encode(prefix, version, h))


if __name__ == "__main__":
    main()
