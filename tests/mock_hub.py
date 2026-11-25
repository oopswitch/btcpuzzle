#!/usr/bin/env python3
"""Minimal lanhub-compatible mock hub for end-to-end client tests.

Implements just enough of docs/remote-api.md:
  GET  /api/status                  -> meta + pow_enabled
  POST /api/auth                    -> v1 ECIES envelope with hub_pubkey
  POST /api/chunks/claim            -> one window; a 6-proof task only when the
                                       claim carries "pow": true (v2 sealed)
  POST /api/chunks/{id}/heartbeat   -> ok; records proofs_done telemetry (v2 sealed)
  POST /api/chunks/{id}/release     -> ok (v2 sealed)
  POST /api/chunks/{id}/done        -> ok (v2 sealed)
  POST /api/pow                     -> verifies SHA256(sorted 32B proof keys)
  POST /api/win                     -> ok

The mock tracks `claim_pows` and `proof_updates` so the test runner can assert
that the client opted into pow and emitted per-proof progress heartbeats.

All crypto mirrors the reference implementation byte for byte, so a client that
talks to this mock is speaking the same protocol as the real hub.

Standalone use:
  python tests/mock_hub.py --port 42100 --config build/mock_config.toml
"""

import argparse
import hashlib
import json
import os
import random
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from coincurve import PrivateKey, PublicKey
from cryptography.hazmat.primitives.ciphers.aead import AESGCM

CHARSET = "qpzry9x8gf2tvdw0s3jn54khce6mua7l"
GENERATORS = [0x3B6A57B2, 0x26508E6D, 0x1EA119FA, 0x3D4233DD, 0x2A1462B3]

PROOF_COUNT = 6
TARGET = "1PWo3JeB9jrGwfHDNpdGK54CRas7fsVzXU"


# ---- NIP-19 bech32 (same code as tests/gen_vectors.py) ---------------------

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
    return pubkey.point()[0].to_bytes(32, "big")


def hash160_of_key(key_int):
    pub = PrivateKey(key_int.to_bytes(32, "big")).public_key.format(compressed=True)
    return hashlib.new("ripemd160", hashlib.sha256(pub).digest()).digest()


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


class HubState:
    def __init__(self, window_width=0x100000, known_target=False):
        self.hub = PrivateKey()
        self.hub_pub = xonly(self.hub.public_key).hex()
        self.known_target = known_target
        # A deterministic test key near 0x9000... (well below the curve order).
        self.target_key = 0x9000000000000000123456789ABCDEF
        self.target_hash160 = hash160_of_key(self.target_key).hex()
        self.target_address = p2pkh(self.target_hash160)
        self.client_pub = None
        self.client_secret = None  # only used by the orchestrator for config
        self.pair_key = None
        self.window_width = window_width
        self.next_id = 1
        self.tasks = {}
        self.solved = False
        self.pow_verified = 0
        self.claims = 0
        self.releases = 0
        self.wins = 0
        self.claim_pows = []       # per-claim "pow" opt-in flag
        self.proof_updates = []    # proofs_done values seen on heartbeats
        self.heartbeat_keys = []   # keys telemetry seen on heartbeats
        self.heartbeat_rates = []  # rate telemetry seen on heartbeats
        self.last_pow = None
        self.task_file = None
        self.events_path = None
        self.lock = threading.Lock()

    def log_event(self, message):
        if not self.events_path:
            return
        with open(self.events_path, "a", encoding="utf-8") as f:
            f.write(message + "\n")

    # ---- crypto ----
    def auth_envelope(self, client_pub_hex, plaintext: bytes):
        eph = PrivateKey()
        shared = shared_x(eph.secret, client_pub_hex)
        key = hashlib.sha256(shared).digest()
        nonce = os.urandom(12)
        ct = AESGCM(key).encrypt(nonce, plaintext, bytes.fromhex(client_pub_hex))
        return {
            "v": 1,
            "ephemeral_pubkey": xonly(eph.public_key).hex(),
            "nonce": nonce.hex(),
            "ciphertext": ct.hex(),
        }

    def set_client(self, client_pub_hex):
        self.client_pub = client_pub_hex
        self.pair_key = hashlib.sha256(shared_x(self.hub.secret, client_pub_hex)).digest()

    def unwrap(self, body):
        """Return the plaintext inner JSON (or the body itself for plaintext)."""
        if "enc" not in body:
            return body
        if body.get("pubkey") != self.client_pub:
            raise ValueError("envelope pubkey is not the registered client")
        env = body["enc"]
        if env.get("v") != 2:
            raise ValueError("bad envelope version")
        pt = AESGCM(self.pair_key).decrypt(
            bytes.fromhex(env["nonce"]),
            bytes.fromhex(env["ciphertext"]),
            bytes.fromhex(self.client_pub),
        )
        return json.loads(pt.decode("utf-8"))

    def seal(self, payload):
        nonce = os.urandom(12)
        pt = json.dumps(payload, separators=(",", ":")).encode()
        ct = AESGCM(self.pair_key).encrypt(nonce, pt, bytes.fromhex(self.hub_pub))
        return {"enc": {"v": 2, "nonce": nonce.hex(), "ciphertext": ct.hex()}}

    # ---- puzzle ----
    def build_task(self, chunk_id):
        # Keep windows in a small, fixed area so the GPU scan is quick.
        base = 0x8000000000000000 + chunk_id * (self.window_width * 4)
        if self.known_target and chunk_id == 1:
            x = self.target_key - self.window_width // 2
        else:
            x = base
        y = x + self.window_width
        inner = [x + 1, y - 1]
        rng = 0x9E3779B97F4A7C15
        state = chunk_id
        while len(inner) < PROOF_COUNT:
            state = (state * 6364136223846793005 + 1442695040888963407) & ((1 << 64) - 1)
            cand = x + 2 + (state % (self.window_width - 4))
            if cand not in inner:
                inner.append(cand)
        keys = sorted(inner)
        proof_hashes = [hash160_of_key(k).hex() for k in keys]
        random.shuffle(proof_hashes)
        digest = hashlib.sha256(b"".join(k.to_bytes(32, "big") for k in keys)).hexdigest()
        task_id = chunk_id
        self.tasks[task_id] = {
            "task_id": task_id,
            "chunk_id": chunk_id,
            "x": x,
            "y": y,
            "keys": keys,
            "digest": digest,
            "verified": False,
        }
        return {
            "task_id": task_id,
            "x_hex": "%064x" % x,
            "y_hex": "%064x" % y,
            "proof_hash160s": proof_hashes,
        }, {
            "task_id": task_id,
            "chunk_id": chunk_id,
            "x_hex": "%064x" % x,
            "y_hex": "%064x" % y,
            "proof_keys": [
                {"key": "%064x" % k, "hash160": hash160_of_key(k).hex()} for k in keys
            ],
            "expected_digest": digest,
        }

    def write_task_file(self, doc):
        if not self.task_file:
            return
        with open(self.task_file, "w", encoding="utf-8") as f:
            json.dump(doc, f, indent=2)
            f.write("\n")


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    @property
    def hub(self):
        return self.server.hub

    def _read_json(self):
        length = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(length) if length else b"{}"
        return json.loads(raw.decode("utf-8")) if raw else {}

    def _send(self, code, payload):
        data = json.dumps(payload, separators=(",", ":")).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(data)
        self.close_connection = True

    def _status(self):
        return {
            "meta": {
                "puzzle_number": 71,
                "total_bits": 70,
                "chunk_bits_used": 20,
                "total_chunks": 100,
                "completed_chunks": 0,
                "target": self.hub.target_address,
                "hash160": None,
                "range_start": "%064x" % 0x4000000000000000,
                "range_end": "%064x" % 0x8000000000000000,
                "next_id": self.hub.next_id,
                "solved": self.hub.solved,
                "win": None,
                "check_compressed_pk": True,
                "check_uncompressed_pk": False,
            },
            "summary": {"total": 100, "pending": 100, "running": 0, "finished": 0},
            "workers": [],
            "pow_enabled": True,
            "vault": "",
            "terminated": False,
        }

    def do_GET(self):
        self.hub.log_event("GET " + self.path)
        if self.path == "/api/health":
            self._send(200, {"ok": True})
        elif self.path == "/api/status":
            self._send(200, self._status())
        else:
            self._send(404, {"detail": "not found"})

    def do_POST(self):
        hub = self.hub
        hub.log_event("POST " + self.path)
        try:
            body = self._read_json()
        except Exception as exc:  # noqa: BLE001
            self._send(400, {"detail": "bad json: %s" % exc})
            return

        try:
            if self.path == "/api/auth":
                pub = body.get("pubkey", "")
                if len(pub) != 64:
                    self._send(422, {"detail": "bad pubkey"})
                    return
                hub.set_client(pub)
                plaintext = json.dumps(
                    {"hub_pubkey": hub.hub_pub, "server_time": "2026-11-17 08:00:00"},
                    separators=(",", ":"),
                ).encode()
                self._send(200, {
                    "ok": True,
                    "pubkey": pub,
                    "auth": hub.auth_envelope(pub, plaintext),
                    "client": {"pubkey": pub, "name": body.get("name")},
                })
                return

            inner = hub.unwrap(body)

            if self.path == "/api/chunks/claim":
                if hub.client_pub is None:
                    self._send(403, {"detail": "auth required"})
                    return
                if inner.get("worker_id") != hub.client_pub:
                    self._send(403, {"detail": "worker_id must be the registered pubkey"})
                    return
                with hub.lock:
                    if hub.solved:
                        self._send(200, {"granted": 0, "chunks": [], "solved": True})
                        return
                    want_pow = bool(inner.get("pow"))
                    hub.claim_pows.append(want_pow)
                    chunk_id = hub.next_id
                    hub.next_id += 1
                    hub.claims += 1
                    task, doc = hub.build_task(chunk_id)
                    hub.write_task_file(doc)
                chunk_payload = {
                    "id": chunk_id,
                    "current_hex": "%064x" % (int(doc["x_hex"], 16)),
                    "end_hex": "%064x" % (int(doc["y_hex"], 16)),
                }
                if want_pow:
                    chunk_payload["task"] = task
                self._send(200, hub.seal({
                    "granted": 1,
                    "chunks": [chunk_payload],
                    "solved": False,
                }))
                return

            if self.path.startswith("/api/chunks/") and self.path.endswith("/heartbeat"):
                chunk_id = int(self.path.split("/")[3])
                proofs_done = inner.get("proofs_done")
                if isinstance(proofs_done, int) and not isinstance(proofs_done, bool):
                    with hub.lock:
                        hub.proof_updates.append(proofs_done)
                keys = inner.get("keys")
                if isinstance(keys, int) and not isinstance(keys, bool):
                    with hub.lock:
                        hub.heartbeat_keys.append(keys)
                rate = inner.get("rate")
                if isinstance(rate, (int, float)) and not isinstance(rate, bool):
                    with hub.lock:
                        hub.heartbeat_rates.append(float(rate))
                self._send(200, hub.seal({"ok": True, "solved": False}))
                return

            if self.path.startswith("/api/chunks/") and self.path.endswith("/release"):
                with hub.lock:
                    hub.releases += 1
                self._send(200, hub.seal({"ok": True}))
                return

            if self.path.startswith("/api/chunks/") and self.path.endswith("/done"):
                self._send(200, hub.seal({"ok": True}))
                return

            if self.path == "/api/pow":
                task = hub.tasks.get(inner.get("task_id"))
                if task is None:
                    self._send(404, hub.seal({"detail": "pow task not found"}))
                    return
                if task["verified"]:
                    self._send(409, hub.seal({"detail": "task already verified"}))
                    return
                if inner.get("chunk_id") != task["chunk_id"]:
                    self._send(409, hub.seal({"detail": "chunk mismatch"}))
                    return
                if inner.get("hashed_proof_key") != task["digest"]:
                    self._send(400, {"detail": "digest mismatch"})
                    return
                task["verified"] = True
                with hub.lock:
                    hub.pow_verified += 1
                    hub.last_pow = inner
                    hub.solved = True
                self._send(200, hub.seal({
                    "ok": True,
                    "task_id": task["task_id"],
                    "chunk_id": task["chunk_id"],
                    "keys_scanned": task["y"] - task["x"],
                    "solved": False,
                }))
                return

            if self.path == "/api/win":
                key_hex = inner.get("private_key")
                if hub.known_target and key_hex:
                    try:
                        derived = hash160_of_key(int(key_hex, 16)).hex()
                    except Exception:  # noqa: BLE001
                        self._send(400, {"detail": "bad private key"})
                        return
                    if derived != hub.target_hash160:
                        self._send(400, {"detail": "private key does not match the target"})
                        return
                with hub.lock:
                    hub.wins += 1
                    hub.solved = True
                self._send(200, hub.seal({"ok": True, "solved": True, "puzzle_number": 71}))
                return

            self._send(404, {"detail": "not found"})
        except Exception as exc:  # noqa: BLE001
            self._send(400, {"detail": "mock hub error: %s" % exc})


class MockHub:
    def __init__(self, port=0, window_width=0x100000, known_target=False):
        self.state = HubState(window_width, known_target)
        self.server = ThreadingHTTPServer(("127.0.0.1", port), Handler)
        self.server.hub = self.state
        self.thread = None

    @property
    def port(self):
        return self.server.server_address[1]

    def start(self):
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()
        return self

    def stop(self):
        self.server.shutdown()
        self.server.server_close()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--port", type=int, default=42100)
    parser.add_argument("--config", default="")
    parser.add_argument("--task-file", default="")
    args = parser.parse_args()

    hub = MockHub(args.port).start()
    client = PrivateKey()
    client_pub = xonly(client.public_key).hex()
    hub.state.client_secret = client.secret
    hub.state.set_client(client_pub)
    hub.state.task_file = args.task_file or ""
    print("mock hub on http://127.0.0.1:%d" % hub.port)
    print("client pubkey:", client_pub)
    print("hub npub:", npub_of(hub.state.hub_pub))

    if args.config:
        with open(args.config, "w", encoding="utf-8") as f:
            f.write("[remote]\n")
            f.write('uri = "http://127.0.0.1:%d"\n' % hub.port)
            f.write('worker_name = "mock-worker"\n')
            f.write("capability = 1048576\n")
            f.write("heartbeat_seconds = 5\n")
            f.write("\n[identity]\n")
            f.write('nsec = "%s"\n' % nsec_of(client.secret.hex()))
            f.write('hub_npub = "%s"\n' % npub_of(hub.state.hub_pub))
        print("wrote", args.config)

    try:
        while True:
            threading.Event().wait(1)
    except KeyboardInterrupt:
        hub.stop()


if __name__ == "__main__":
    main()
