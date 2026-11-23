#!/usr/bin/env python3
"""Verify that an interrupted client releases its chunk instead of dropping it.

The client claims a window that is far too wide to finish in the test's
lifetime, then receives CTRL_BREAK_EVENT.  On Windows the console handler treats
Ctrl+Break exactly like Ctrl+C, so this exercises the real shutdown path:

  stop the GPU scan -> POST /api/chunks/{id}/release -> exit 130

  python tests/run_interrupt_test.py --exe x64\\Release\\VanitySearch.exe
"""

import argparse
import os
import signal
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from coincurve import PrivateKey  # noqa: E402

from mock_hub import MockHub, xonly  # noqa: E402
from run_mock_test import BUILD, ROOT, write_config  # noqa: E402

INTERRUPT_EXIT_CODE = 130


def fail(message):
    print("FAIL:", message)
    return 1


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--exe", default=r"x64\Release\VanitySearch.exe")
    parser.add_argument("--window", type=lambda s: int(s, 0), default=1 << 40,
                        help="keyspace width per claim (default 2^40: minutes of scanning, "
                             "so the interrupt always lands mid-scan)")
    parser.add_argument("--startup-timeout", type=int, default=120)
    parser.add_argument("--exit-timeout", type=int, default=120)
    args = parser.parse_args()

    exe = args.exe if os.path.isabs(args.exe) else os.path.join(ROOT, args.exe)
    if not os.path.exists(exe):
        return fail("missing %s (build Release|x64 first)" % exe)

    os.makedirs(BUILD, exist_ok=True)
    hub = MockHub(port=0, window_width=args.window)
    client = PrivateKey()
    hub.state.client_secret = client.secret
    hub.state.set_client(xonly(client.public_key).hex())
    hub.state.events_path = os.path.join(BUILD, "mock_events.log")
    if os.path.exists(hub.state.events_path):
        os.remove(hub.state.events_path)
    hub.start()

    config_path = os.path.join(BUILD, "mock_interrupt_config.toml")
    write_config(config_path, hub, client)
    print("mock hub : http://127.0.0.1:%d" % hub.port)
    print("config   :", config_path)
    print("exe      :", exe)

    flags = 0
    if os.name == "nt":
        flags = subprocess.CREATE_NEW_PROCESS_GROUP
    proc = subprocess.Popen(
        [exe, "-config", config_path, "-gpuId", "0"],
        cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        text=True, creationflags=flags,
    )
    print("client pid:", proc.pid)

    status = 0
    out = ""
    try:
        started = time.time()
        deadline = started + args.startup_timeout
        while time.time() < deadline:
            if proc.poll() is not None:
                break
            if hub.state.claims >= 1:
                break
            time.sleep(0.2)
        if hub.state.claims < 1:
            out = proc.communicate(timeout=30)[0] if proc.poll() is not None else ""
            return fail("client never claimed a chunk\n" + out[-2000:])

        print("claimed  : chunk after %.1fs; interrupting mid-scan" % (time.time() - started))
        time.sleep(2.0)

        if os.name == "nt":
            proc.send_signal(signal.CTRL_BREAK_EVENT)
        else:
            proc.send_signal(signal.SIGINT)

        try:
            out, _ = proc.communicate(timeout=args.exit_timeout)
        except subprocess.TimeoutExpired:
            proc.kill()
            out, _ = proc.communicate()
            return fail("client did not exit within %ds of the interrupt" % args.exit_timeout)

        print("exit code:", proc.returncode)
        print("\n".join(out.splitlines()[-25:]))

        if proc.returncode != INTERRUPT_EXIT_CODE:
            status = fail("expected exit code %d, got %s" % (INTERRUPT_EXIT_CODE, proc.returncode))
        if hub.state.releases != 1:
            status = fail("expected exactly one release, saw %d" % hub.state.releases)
        if hub.state.wins != 0 or hub.state.pow_verified != 0:
            status = fail("interrupted chunk must not finish (wins=%d pow_verified=%d)" % (
                hub.state.wins, hub.state.pow_verified))
        if "released (interrupted" not in out:
            status = fail("client did not log the release")
        events_path = os.path.join(BUILD, "mock_events.log")
        if os.path.exists(events_path):
            with open(events_path, "r", encoding="utf-8") as f:
                events = f.read().splitlines()
            print("mock events:")
            for line in events[-15:]:
                print("  " + line)
            if not any("/release" in line for line in events):
                status = fail("hub saw no /release request")
            if any("/done" in line for line in events):
                status = fail("hub saw a /done request for the interrupted chunk")
        print("claims=%d releases=%d" % (hub.state.claims, hub.state.releases))
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.communicate()
        hub.stop()

    if status:
        print("\nINTERRUPT TEST FAILED")
        return status
    print("\nINTERRUPT TEST PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
