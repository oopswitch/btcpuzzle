#!/usr/bin/env python3
"""Run the C++ lanhub client against the local mock hub.

  python tests/run_mock_test.py                 # PoolClient protocol test
  python tests/run_mock_test.py --exe build\\VanitySearch.exe   # full scan test
"""

import argparse
import json
import os
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from coincurve import PrivateKey  # noqa: E402

from mock_hub import MockHub, nsec_of, npub_of, xonly  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")


def write_config(path, hub, client_secret):
    client_pub = xonly(client_secret.public_key).hex()
    with open(path, "w", encoding="utf-8") as f:
        f.write("[remote]\n")
        f.write('uri = "http://127.0.0.1:%d"\n' % hub.port)
        f.write('worker_name = "mock-worker"\n')
        f.write("capability = 1048576\n")
        f.write("heartbeat_seconds = 5\n")
        f.write("\n[identity]\n")
        f.write('nsec = "%s"\n' % nsec_of(client_secret.secret.hex()))
        f.write('hub_npub = "%s"\n' % npub_of(hub.state.hub_pub))
        f.write("\n[btc]\n")
        f.write("check_compressed_pk = true\n")
        f.write("check_uncompressed_pk = false\n")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--exe", default="", help="run the full VanitySearch exe")
    parser.add_argument("--window", type=lambda s: int(s, 0), default=0x100000)
    parser.add_argument("--timeout", type=int, default=240)
    parser.add_argument("--known-target", action="store_true",
                        help="put a known private key in the window and test the win path")
    args = parser.parse_args()

    os.makedirs(BUILD, exist_ok=True)
    hub = MockHub(port=0, window_width=args.window, known_target=args.known_target)
    client = PrivateKey()
    hub.state.client_secret = client.secret
    hub.state.set_client(xonly(client.public_key).hex())
    hub.state.task_file = os.path.join(BUILD, "mock_task.json")
    hub.state.events_path = os.path.join(BUILD, "mock_events.log")
    if os.path.exists(hub.state.events_path):
        os.remove(hub.state.events_path)
    hub.start()

    config_path = os.path.join(BUILD, "mock_config.toml")
    write_config(config_path, hub, client)
    print("mock hub: http://127.0.0.1:%d" % hub.port)
    print("config   :", config_path)

    failed = False
    try:
        if args.exe:
            cmd = [os.path.abspath(args.exe), "-config", config_path, "-gpuId", "0"]
            print("running  :", " ".join(cmd))
            proc = subprocess.Popen(cmd, cwd=ROOT, stdout=subprocess.PIPE,
                                    stderr=subprocess.PIPE, text=True)
            try:
                out, err = proc.communicate(timeout=args.timeout)
            except subprocess.TimeoutExpired:
                proc.kill()
                out, err = proc.communicate()
                print("TIMEOUT: exe did not exit in %ds" % args.timeout)
                failed = True
            tail = "\n".join(out.splitlines()[-45:])
            print(tail)
            if err:
                print("stderr:", err[-2000:])
            if proc.returncode != 0:
                print("exe exit code:", proc.returncode)
                failed = True
        else:
            exe = os.path.join(BUILD, "test_pool_client.exe")
            if not os.path.exists(exe):
                print("missing", exe, "-- run tests/build_protocol_test.ps1 first")
                return 2
            proc = subprocess.run([exe, config_path, hub.state.task_file],
                                  cwd=ROOT, capture_output=True, text=True, timeout=120)
            print(proc.stdout)
            if proc.returncode != 0:
                print(proc.stderr)
                failed = True

        if args.known_target:
            if hub.state.wins != 1:
                print("FAIL: expected one verified win, got", hub.state.wins)
                failed = True
            if hub.state.pow_verified != 0:
                print("FAIL: a win should end the run before a pow submission")
                failed = True
        else:
            if hub.state.pow_verified != 1:
                print("FAIL: expected one verified pow submission, got", hub.state.pow_verified)
                failed = True
            if not hub.state.claim_pows or not all(hub.state.claim_pows):
                print("FAIL: claim did not opt into pow ('pow': true); flags =",
                      hub.state.claim_pows)
                failed = True
            if 6 not in hub.state.proof_updates:
                print("FAIL: expected proofs_done=6 on a heartbeat, saw",
                      hub.state.proof_updates)
                failed = True
            if hub.state.last_pow is None:
                print("FAIL: no pow request was received")
                failed = True
            else:
                task = hub.state.tasks.get(hub.state.last_pow.get("task_id"))
                if task is None or task["digest"] != hub.state.last_pow.get("hashed_proof_key"):
                    print("FAIL: submitted digest does not match the task")
                    failed = True
        if not args.exe:
            # The protocol test installs a fixed provider after the first
            # heartbeat, so every later heartbeat (the explicit one plus the
            # six proof-progress ones) must carry exactly these values.
            if not hub.state.heartbeat_keys or any(
                    k != 123456789 for k in hub.state.heartbeat_keys):
                print("FAIL: heartbeat keys telemetry mismatch:", hub.state.heartbeat_keys)
                failed = True
            if not hub.state.heartbeat_rates or any(
                    abs(r - 3686500000.0) > 0.5 for r in hub.state.heartbeat_rates):
                print("FAIL: heartbeat rate telemetry mismatch:", hub.state.heartbeat_rates)
                failed = True
            # Exactly one heartbeat (the one sent before the provider was set)
            # must be telemetry-free.
            if len(hub.state.proof_updates) - len(hub.state.heartbeat_keys) != 1:
                print("FAIL: expected one heartbeat without telemetry; proofs=%d telemetry=%d"
                      % (len(hub.state.proof_updates), len(hub.state.heartbeat_keys)))
                failed = True
        elif not args.known_target:
            # The real client reports its own numbers: keys must be present,
            # non-negative and monotonic; rates non-negative.
            if not hub.state.heartbeat_keys:
                print("FAIL: no heartbeat carried keys telemetry")
                failed = True
            elif any(a > b for a, b in zip(hub.state.heartbeat_keys, hub.state.heartbeat_keys[1:])):
                print("FAIL: keys telemetry went backwards:", hub.state.heartbeat_keys)
                failed = True
            if not hub.state.heartbeat_rates:
                print("FAIL: no heartbeat carried rate telemetry")
                failed = True
            elif any(r < 0 for r in hub.state.heartbeat_rates):
                print("FAIL: negative rate telemetry:", hub.state.heartbeat_rates)
                failed = True
        if args.exe and hub.state.wins and not args.known_target:
            print("note: exe reported a win (unexpected for this window)")
        print("claims=%d releases=%d pow_verified=%d wins=%d" % (
            hub.state.claims, hub.state.releases, hub.state.pow_verified, hub.state.wins))
        print("claim_pows=%s proof_updates=%s" % (
            hub.state.claim_pows, hub.state.proof_updates))
        print("heartbeat_keys=%s heartbeat_rates=%s" % (
            hub.state.heartbeat_keys, hub.state.heartbeat_rates))
        events_path = os.path.join(BUILD, "mock_events.log")
        if os.path.exists(events_path):
            with open(events_path, "r", encoding="utf-8") as f:
                print("mock events:")
                for line in f.read().splitlines()[-40:]:
                    print("  " + line)
    finally:
        hub.stop()

    if failed:
        print("\nMOCK TEST FAILED")
        return 1
    print("\nMOCK TEST PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
