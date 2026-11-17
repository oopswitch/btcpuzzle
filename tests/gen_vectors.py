#!/usr/bin/env python3
"""Generate cross-language test vectors for the C++ lanhub crypto code.

Mirrors the reference implementations in
  C:\\Users\\taure\\Documents\\btcpuzzle\\envelope.py
  C:\\Users\\taure\\Documents\\btcpuzzle\\nostr.py
using coincurve + cryptography (the same primitives the Python worker uses).

Usage:
  python tests/gen_vectors.py            # writes tests/vectors.json
  python tests/gen_vectors.py --check build/v2_from_cpp.json
"""

import hashlib
import json
import os
import sys

from coincurve import PrivateKey, PublicKey
from cryptography.hazmat.primitives.ciphers.aead import AESGCM

CHARSET = "qpzry9x8gf2tvdw0s3jn54khce6mua7l"
GENERATORS = [0x3B6A57B2, 0x26508E6D, 0x1EA119FA, 0x3D4233DD, 0x2A1462B3]


def _polymod(values):
    chk = 1
    for v in values:
        top = chk >> 25
        chk = ((chk & 0x1FFFFFF) << 5) ^ v
        for i in range(5):
            if (top >> i) & 1:
                chk ^= GENERATORS[i]
    return chk


def _hrp_expand(hrp):
    return [ord(c) >> 5 for c in hrp] + [0] + [ord(c) & 31 for c in hrp]


def _convertbits(data, frombits, tobits, pad=True):
    acc = 0
    bits = 0
    ret = []
    maxv = (1 << tobits) - 1
    for value in data:
        acc = ((acc << frombits) | value) & ((1 << (frombits + tobits - 1)) - 1)
        bits += frombits
        while bits >= tobits:
            bits -= tobits
            ret.append((acc >> bits) & maxv)
    if pad and bits:
        ret.append((acc << (tobits - bits)) & maxv)
    return ret


def bech32_encode(hrp, payload):
    data = _convertbits(list(payload), 8, 5, True)
    values = _hrp_expand(hrp) + data + [0] * 6
    polymod = _polymod(values) ^ 1
    checksum = [(polymod >> (5 * (5 - i))) & 31 for i in range(6)]
    return hrp + "1" + "".join(CHARSET[d] for d in data + checksum)


def npub_of(pub_hex):
    return bech32_encode("npub", bytes.fromhex(pub_hex))


def nsec_of(sec_hex):
    return bech32_encode("nsec", bytes.fromhex(sec_hex))


def xonly(pubkey):
    return pubkey.point()[0].to_bytes(32, "big").hex()


def shared_x(secret, peer_x_hex):
    peer = PublicKey(b"\x02" + bytes.fromhex(peer_x_hex))
    return peer.multiply(secret).point()[0].to_bytes(32, "big")


def p2pkh(hash160_hex):
    payload = b"\x00" + bytes.fromhex(hash160_hex)
    checksum = hashlib.sha256(hashlib.sha256(payload).digest()).digest()[:4]
    alphabet = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz"
    n = int.from_bytes(payload + checksum, "big")
    out = ""
    while n > 0:
        n, r = divmod(n, 58)
        out = alphabet[r] + out
    for b in payload + checksum:
        if b == 0:
            out = "1" + out
        else:
            break
    return out


def main():
    client = PrivateKey()
    hub = PrivateKey()
    client_secret = client.secret.hex()
    client_pub = xonly(client.public_key)
    hub_pub = xonly(hub.public_key)

    shared = shared_x(client.secret, hub_pub)
    key = hashlib.sha256(shared).digest()

    # v1 auth: hub encrypts to the client with a one-time ephemeral key.
    eph = PrivateKey()
    eph_shared = shared_x(eph.secret, client_pub)
    eph_key = hashlib.sha256(eph_shared).digest()
    auth_nonce = os.urandom(12)
    auth_plain = json.dumps(
        {"hub_pubkey": hub_pub, "server_time": "2026-11-17 08:00:00"},
        separators=(",", ":"),
    ).encode()
    auth_ct = AESGCM(eph_key).encrypt(auth_nonce, auth_plain, bytes.fromhex(client_pub))

    # v2 static channel: hub -> client message.
    v2_nonce = bytes.fromhex("000102030405060708090a0b")
    v2_plain = b'{"ok":true,"solved":false,"keys_scanned":1099511627776}'
    v2_ct = AESGCM(key).encrypt(v2_nonce, v2_plain, bytes.fromhex(hub_pub))

    hash160 = "739437bb3dd6d1983e66629c5f08c70e52769371"
    vectors = {
        "secret_hex": client_secret,
        "pubkey_hex": client_pub,
        "npub": npub_of(client_pub),
        "nsec": nsec_of(client_secret),
        "peer_secret_hex": hub.secret.hex(),
        "peer_pubkey_hex": hub_pub,
        "shared_x_hex": shared.hex(),
        "static_key_hex": key.hex(),
        "hash160": hash160,
        "address": p2pkh(hash160),
        "auth": {
            "ephemeral_pubkey": xonly(eph.public_key),
            "nonce": auth_nonce.hex(),
            "ciphertext": auth_ct.hex(),
            "plaintext": auth_plain.decode(),
        },
        "v2_hub_to_client": {
            "aad_pubkey": hub_pub,
            "nonce": v2_nonce.hex(),
            "ciphertext": v2_ct.hex(),
            "plaintext": v2_plain.decode(),
        },
    }

    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    out_path = os.path.join(root, "tests", "vectors.json")
    with open(out_path, "w", encoding="utf-8") as f:
        json.dump(vectors, f, indent=2)
        f.write("\n")
    print("wrote", out_path)


def check(path):
    with open(path, "r", encoding="utf-8") as f:
        doc = json.load(f)
    with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "vectors.json"),
              "r", encoding="utf-8") as f:
        vectors = json.load(f)
    key = bytes.fromhex(vectors["static_key_hex"])
    pt = AESGCM(key).decrypt(
        bytes.fromhex(doc["nonce"]),
        bytes.fromhex(doc["ciphertext"]),
        bytes.fromhex(doc["aad_pubkey"]),
    ).decode()
    if pt != doc["plaintext"]:
        print("MISMATCH:", pt, "!=", doc["plaintext"])
        return 1
    print("C++ v2 envelope decrypts correctly in the Python reference")
    return 0


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--check":
        sys.exit(check(sys.argv[2]))
    main()
