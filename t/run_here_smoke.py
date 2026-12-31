#!/usr/bin/env python3
"""End-to-end check for Slice B ('Run here') local device bootstrapper."""

import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def clean_env():
    return {k: v for k, v in os.environ.items() if not k.startswith("VULTITAP_")}


def run_json(cmd, cwd=None, expect_ok=True):
    proc = subprocess.run(
        cmd,
        cwd=cwd,
        env=clean_env(),
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        timeout=25,
    )
    if expect_ok:
        assert proc.returncode == 0, (cmd, proc.stdout, proc.stderr)
    else:
        assert proc.returncode != 0, (cmd, proc.stdout, proc.stderr)
    data = json.loads(proc.stdout)
    assert bool(data.get("ok")) is expect_ok, data
    return data


def read_host_conf(state_dir):
    conf = {}
    for line in (Path(state_dir) / "host.conf").read_text().splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            conf[k.strip()] = v.strip()
    return conf


def shutdown_host(admin_bin, state_dir):
    sock = Path(state_dir) / "control.sock"
    if sock.exists():
        subprocess.run(
            [admin_bin, "--socket", str(sock), "shutdown"],
            capture_output=True,
            text=True,
            timeout=10,
        )


def main(launcher_bin, host_bin, admin_bin, helper_bin):
    launcher_bin = os.path.abspath(launcher_bin)
    host_bin = os.path.abspath(host_bin)
    admin_bin = os.path.abspath(admin_bin)
    helper_bin = os.path.abspath(helper_bin)
    tmp = Path(tempfile.mkdtemp(prefix="vt-run-here-"))
    dev1 = tmp / "device-1"
    dev2 = tmp / "device-2"
    race_dirs = []
    pkg = tmp / "pkg"
    cwd_a = tmp / "cwd-a"
    cwd_b = tmp / "cwd-b"
    try:
        (pkg / "bin").mkdir(parents=True)
        cwd_a.mkdir()
        cwd_b.mkdir()
        pkg_helper = pkg / "bin" / "test-card"
        shutil.copy2(helper_bin, pkg_helper)
        os.chmod(pkg_helper, 0o555)

        # Reusable target-specific shortcut using relative helper path.
        shortcut = pkg / "test-card.ini"
        shortcut.write_text(
            "[app.test-card]\n"
            "type = helper\n"
            "executable = bin/test-card\n"
            "profile = av-v1\n"
            "config.layout = quad-pad\n"
        )
        # Second app shortcut (different ID) to exercise displacement guard.
        other_shortcut = pkg / "other-card.ini"
        other_shortcut.write_text(
            "[app.other-card]\n"
            "executable = bin/test-card\n"
            "profile = av-v1\n"
            "config.layout = keyboard-pointer\n"
        )
        # Bad helper shortcut (unsupported size 320x224 triggers open failure).
        bad_shortcut = pkg / "bad-card.ini"
        bad_shortcut.write_text(
            "[app.bad-card]\n"
            "executable = bin/test-card\n"
            "config.width = 320\n"
            "config.height = 224\n"
        )

        # Make the reusable package read-only: nothing may be written inside it.
        os.chmod(pkg / "bin", 0o555)
        os.chmod(pkg, 0o555)

        base_cmd = [launcher_bin, "run", str(shortcut), "--host-bin", host_bin, "--json"]

        # 1. Run the exact same read-only package on two clean devices.
        r1 = run_json(base_cmd + ["--state-dir", str(dev1), "--set-default"], cwd=cwd_a)
        r2 = run_json(base_cmd + ["--state-dir", str(dev2)], cwd=cwd_b)
        assert not r1["reused_host"] and not r1["reused_app"], r1
        assert not r2["reused_host"] and not r2["reused_app"], r2
        assert r1["app"] == "test-card" and r2["app"] == "test-card"
        assert r1["generation"] >= 1 and r2["generation"] >= 1
        assert r1["device_id"] and r2["device_id"]
        assert r1["device_id"] != r2["device_id"], (r1, r2)

        # Local-only default: no network port enabled until explicitly shared.
        conf1 = read_host_conf(dev1)
        conf2 = read_host_conf(dev2)
        assert conf1.get("port", "0") == "0", conf1
        assert conf2.get("port", "0") == "0", conf2
        assert conf1.get("default_app") == "test-card", conf1
        assert not conf2.get("default_app"), conf2

        # Separate writable save roots on each device.
        save1 = dev1 / "saves" / "test-card" / "slot.bin"
        save2 = dev2 / "saves" / "test-card" / "slot.bin"
        save1.parent.mkdir(parents=True, exist_ok=True)
        save2.parent.mkdir(parents=True, exist_ok=True)
        save1.write_bytes(b"dev1-save")
        save2.write_bytes(b"dev2-save")

        # 2. Rerun from another cwd: reuses host AND live app without restarting.
        r1_again = run_json(base_cmd + ["--state-dir", str(dev1)], cwd=cwd_b)
        assert r1_again["reused_host"] and r1_again["reused_app"], r1_again
        assert r1_again["generation"] == r1["generation"], (r1, r1_again)
        assert r1_again["device_id"] == r1["device_id"]

        # Reject oversized CLI fields before mutating the active app/catalog.
        catalog_before = (dev1 / "catalog.ini").read_bytes()
        for field, value in (("--app", "a" * 64),
                             ("--profile", "p" * 64),
                             ("--config", "label=" + "x" * 243),
                             ("--config", "config.label=" + "x" * 243)):
            failed = run_json(base_cmd + ["--state-dir", str(dev1), field, value],
                              expect_ok=False)
            assert "too long" in failed["error"], failed
            current = run_json([admin_bin, "--socket", str(dev1 / "control.sock"), "status"])
            assert current["app"] == "test-card" and current["generation"] == r1["generation"], current
        assert (dev1 / "catalog.ini").read_bytes() == catalog_before

        # Local-only hosts cannot silently accept an explicit listening port.
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp:
            udp.bind(("127.0.0.1", 0))
            port = udp.getsockname()[1]
        conflict = run_json(base_cmd + ["--state-dir", str(dev1), "--port", str(port)],
                            expect_ok=False)
        assert "restart" in conflict["error"].lower(), conflict

        # Deterministically enter the startup-wait path: the launched wrapper
        # starts a different host process, whose local-only status wins the race.
        race_host = tmp / "racing-host"
        race_host.write_text(
            "#!" + sys.executable + "\n"
            "import subprocess, sys\n"
            "state = sys.argv[sys.argv.index('--state-dir') + 1]\n"
            "raise SystemExit(subprocess.call([" + repr(host_bin) +
            ", '--state-dir', state]))\n"
        )
        race_host.chmod(0o755)
        for require_port in (True, False):
            race_dir = tmp / ("race-port" if require_port else "race-reuse")
            race_dirs.append(race_dir)
            race_cmd = [launcher_bin, "run", str(shortcut), "--host-bin",
                        str(race_host), "--state-dir", str(race_dir), "--json"]
            if require_port:
                race_cmd += ["--port", str(port)]
            result = run_json(race_cmd, expect_ok=not require_port)
            status = run_json([admin_bin, "--socket",
                               str(race_dir / "control.sock"), "status"])
            if require_port:
                assert "conflict" in result["error"].lower(), result
                assert status["idle"], status  # no deployment before validation
            else:
                assert result["reused_host"], result
                assert result["app"] == "test-card", result
            shutdown_host(admin_bin, race_dir)

        # 3. Displacing a different live app requires explicit confirmation.
        declined = run_json(
            [
                launcher_bin,
                "run",
                str(other_shortcut),
                "--host-bin",
                host_bin,
                "--state-dir",
                str(dev1),
                "--json",
            ],
            cwd=cwd_a,
            expect_ok=False,
        )
        assert declined.get("displaced_declined") is True, declined
        st = run_json([admin_bin, "--socket", str(dev1 / "control.sock"), "status"])
        assert st["app"] == "test-card" and st["generation"] == r1["generation"], st

        # Explicit --replace switches cleanly and preserves saves + default_app.
        switched = run_json(
            [
                launcher_bin,
                "run",
                str(other_shortcut),
                "--host-bin",
                host_bin,
                "--state-dir",
                str(dev1),
                "--replace",
                "--json",
            ],
            cwd=cwd_a,
        )
        assert switched["reused_host"] and not switched["reused_app"], switched
        assert switched["app"] == "other-card"
        assert switched["generation"] > r1["generation"]
        assert save1.read_bytes() == b"dev1-save"
        assert read_host_conf(dev1).get("default_app") == "test-card"

        # 4. Bad helper reports real startup error, leaves host reachable and
        #    never overwrites the saved boot default.
        bad = run_json(
            [
                launcher_bin,
                "run",
                str(bad_shortcut),
                "--host-bin",
                host_bin,
                "--state-dir",
                str(dev1),
                "--replace",
                "--set-default",
                "--json",
            ],
            cwd=cwd_a,
            expect_ok=False,
        )
        assert bad.get("error"), bad
        assert "320x224" in bad["error"] or "rejected" in bad["error"], bad
        assert read_host_conf(dev1).get("default_app") == "test-card"
        st_after_bad = run_json(
            [admin_bin, "--socket", str(dev1 / "control.sock"), "status"]
        )
        assert st_after_bad["idle"] and st_after_bad["role"] == "owner", st_after_bad

        # Recover cleanly back to test-card on the same live host.
        recovered = run_json(base_cmd + ["--state-dir", str(dev1)], cwd=cwd_a)
        assert recovered["reused_host"] and not recovered["reused_app"], recovered
        assert recovered["app"] == "test-card"
        assert save1.read_bytes() == b"dev1-save"
        assert save2.read_bytes() == b"dev2-save"

        # Attaching a nonexistent observer to an already-active local app must fail.
        bad_obs = run_json(
            base_cmd + ["--state-dir", str(dev1), "--observer", "nonexistent-observer"],
            cwd=cwd_a,
            expect_ok=False,
        )
        assert bad_obs.get("error"), bad_obs

        # Boundary values fit without truncation.
        profile = run_json(base_cmd + ["--state-dir", str(dev1), "--profile", "p" * 63])
        assert profile["ok"], profile
        for prefix in ("", "config."):
            fit = run_json(base_cmd + ["--state-dir", str(dev2), "--config",
                                      prefix + "label=" + "x" * 242])
            assert fit["ok"], fit
            assert "config.label=" + "x" * 242 in (dev2 / "catalog.ini").read_text()
        fit_app = run_json(base_cmd + ["--state-dir", str(dev2), "--app", "a" * 63,
                                      "--replace"])
        assert fit_app["app"] == "a" * 63, fit_app

        # Restart with a listener, then reuse it with matching and absent ports.
        shutdown_host(admin_bin, dev2)
        deadline = time.monotonic() + 5
        while (dev2 / "control.sock").exists() and time.monotonic() < deadline:
            time.sleep(0.05)
        listening = run_json(base_cmd + ["--state-dir", str(dev2), "--port", str(port),
                                        "--replace"])
        assert not listening["reused_host"], listening
        for args in (["--port", str(port)], []):
            reused = run_json(base_cmd + ["--state-dir", str(dev2)] + args)
            assert reused["reused_host"] and reused["reused_app"], reused
        conflict = run_json(base_cmd + ["--state-dir", str(dev2), "--port",
                                       str(port % 65535 + 1)], expect_ok=False)
        assert "restart" in conflict["error"].lower(), conflict

        # Matching ports must still honor each explicit listener identity option.
        for option, value in (("--bind", "127.0.0.2"),
                              ("--advertise", "different.invalid"),
                              ("--tls-name", "different.invalid")):
            conflict = run_json(base_cmd + ["--state-dir", str(dev2), "--port",
                                           str(port), option, value], expect_ok=False)
            assert "conflict" in conflict["error"].lower(), conflict
        matching = run_json(base_cmd + ["--state-dir", str(dev2), "--port", str(port)])
        assert matching["reused_host"] and matching["reused_app"], matching

        print(
            "Run-here smoke passed: two clean devices with distinct identities "
            "and saves, live-app reuse without restart, displacement guard, "
            "bad-helper recovery, and preserved boot default."
        )
    finally:
        shutdown_host(admin_bin, dev1)
        shutdown_host(admin_bin, dev2)
        for race_dir in race_dirs:
            shutdown_host(admin_bin, race_dir)
        if pkg.exists():
            os.chmod(pkg, 0o755)
            if (pkg / "bin").exists():
                os.chmod(pkg / "bin", 0o755)
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    if len(sys.argv) != 5:
        sys.exit("usage: run_here_smoke.py <vultitap> <vultitap-host> <vultitap-admin> <vultitap-test-app>")
    main(sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4])
