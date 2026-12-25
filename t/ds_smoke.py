"""Exercise vultitap-ds and general client compatibility over real QLINQ/SDL3."""

import json
import os
from pathlib import Path
import re
import socket
import subprocess
import sys
import tempfile
import time


def run_client(args, env):
    return subprocess.run(args, env=env, capture_output=True, text=True, timeout=16)


def parse_summary(output):
    match = re.search(
        r"Presented (\d+) top, (\d+) bottom frames and (\d+) audio blocks\.",
        output,
    )
    assert match, f"missing DS summary in output: {output!r}"
    return tuple(int(match.group(i)) for i in (1, 2, 3))


def query_participants(host):
    host.stdin.write("participants\n")
    host.stdin.flush()
    rows = {}
    while True:
        line = host.stdout.readline()
        assert line, "host exited while reading participants"
        line = line.strip()
        if line == "end participants":
            return rows
        row = json.loads(line)
        rows[row["name"]] = row


def wait_participants(host, predicate, timeout=8.0):
    deadline = time.monotonic() + timeout
    last = {}
    while time.monotonic() < deadline:
        last = query_participants(host)
        if predicate(last):
            return last
        time.sleep(0.05)
    raise AssertionError(f"timed out waiting for participants state: {last!r}")


def main(host_binary, client_binary, ds_binary):
    with tempfile.TemporaryDirectory(prefix="vultitap-ds-smoke-") as directory:
        root = Path(directory)
        cert = str(root / "test.crt")
        key = str(root / "test.key")
        subprocess.run(
            [
                "openssl",
                "req",
                "-x509",
                "-newkey",
                "rsa:2048",
                "-nodes",
                "-days",
                "2",
                "-subj",
                "/CN=Vultitap loopback",
                "-addext",
                "subjectAltName=IP:127.0.0.1",
                "-keyout",
                key,
                "-out",
                cert,
            ],
            check=True,
            capture_output=True,
        )
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
            probe.bind(("127.0.0.1", 0))
            port = str(probe.getsockname()[1])
        env = dict(
            os.environ,
            VULTITAP_BIND_ADDRESS="127.0.0.1",
            SDL_VIDEO_DRIVER="dummy",
            SDL_AUDIO_DRIVER="dummy",
        )
        with subprocess.Popen(
            [
                host_binary,
                "--listen-invites",
                port,
                cert,
                key,
                cert,
                "--no-tui",
                "--select",
                "nds-test",
            ],
            env=env,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        ) as host:
            error = None

            def issue(role, app, name, seat=None):
                path = root / name
                cmd = f"invite {role} {app} {path}"
                if seat:
                    cmd += f" {seat}"
                host.stdin.write(cmd + "\n")
                host.stdin.flush()
                line = host.stdout.readline()
                assert line.startswith(f"wrote {role} invite"), line
                return path

            def select_app(app):
                host.stdin.write(f"select {app}\n")
                host.stdin.flush()
                line = host.stdout.readline()
                assert line.startswith(f"running {app} "), line

            try:
                ready = host.stdout.readline()
                assert ready.startswith("running nds-test "), ready

                # 1. Wrong-client invite rejection preserves single-use VT1 token.
                nds_inv = issue("player", "nds-test", "nds.vti", seat=1)
                wrong_gen = run_client([client_binary, str(nds_inv), "--frames", "4"], env)
                assert wrong_gen.returncode != 0 and "vultitap-ds" in wrong_gen.stderr, (
                    wrong_gen.stdout + wrong_gen.stderr
                )
                good_ds = run_client([ds_binary, str(nds_inv), "--frames", "6"], env)
                assert good_ds.returncode == 0, good_ds.stdout + good_ds.stderr
                top, bot, audio = parse_summary(good_ds.stdout)
                assert top >= 6 and bot >= 6 and audio >= 1, (top, bot, audio)

                # 2. Split windows and top-only watch spectator.
                split_inv = issue("watch", "nds-test", "split.vti")
                split = run_client(
                    [ds_binary, str(split_inv), "--split-windows", "--frames", "6"],
                    env,
                )
                assert split.returncode == 0, split.stdout + split.stderr
                top, bot, _ = parse_summary(split.stdout)
                assert top >= 6 and bot >= 6, (top, bot)

                top_inv = issue("watch", "nds-test", "top.vti")
                top_only = run_client(
                    [ds_binary, str(top_inv), "--screen", "top", "--frames", "6"],
                    env,
                )
                assert top_only.returncode == 0, top_only.stdout + top_only.stderr
                top, bot, _ = parse_summary(top_only.stdout)
                assert top >= 6 and bot == 0, (top, bot)

                # 3. Dual-client --follow across nds-test -> dual-pad -> nds-test.
                ds_follow_inv = issue("player", "-", "ds-follow.vti", seat=1)
                gen_follow_inv = issue("player", "-", "gen-follow.vti", seat=1)
                with subprocess.Popen(
                    [
                        ds_binary,
                        str(ds_follow_inv),
                        "--follow",
                        "--layout",
                        "horizontal",
                        "--name",
                        "DSFollow",
                    ],
                    env=env,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    text=True,
                ) as ds_proc, subprocess.Popen(
                    [
                        client_binary,
                        str(gen_follow_inv),
                        "--follow",
                        "--name",
                        "GenFollow",
                    ],
                    env=env,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    text=True,
                ) as gen_proc:
                    try:
                        wait_participants(
                            host,
                            lambda p: "DSFollow" in p
                            and "GenFollow" in p
                            and p["DSFollow"]["online"]
                            and p["GenFollow"]["online"]
                            and p["DSFollow"]["seat"] == 1
                            and p["GenFollow"]["seat"] == 0,
                        )
                        select_app("dual-pad")
                        wait_participants(
                            host,
                            lambda p: p["GenFollow"]["seat"] == 1
                            and p["DSFollow"]["seat"] == 0,
                        )
                        # Reverse wrong-client invite check on dual-pad.
                        pad_inv = issue("player", "dual-pad", "pad.vti", seat=2)
                        wrong_ds = run_client(
                            [ds_binary, str(pad_inv), "--frames", "4"], env
                        )
                        assert (
                            wrong_ds.returncode != 0
                            and "vultitap-client" in wrong_ds.stderr
                        ), wrong_ds.stdout + wrong_ds.stderr
                        good_gen = run_client(
                            [client_binary, str(pad_inv), "--frames", "6"], env
                        )
                        assert good_gen.returncode == 0, (
                            good_gen.stdout + good_gen.stderr
                        )
                        assert "Presented 6 frames" in good_gen.stdout, good_gen.stdout

                        select_app("nds-test")
                        wait_participants(
                            host,
                            lambda p: p["DSFollow"]["seat"] == 1
                            and p["GenFollow"]["seat"] == 0,
                        )
                    finally:
                        for proc in (ds_proc, gen_proc):
                            proc.terminate()
                            try:
                                proc.wait(timeout=5)
                            except subprocess.TimeoutExpired:
                                proc.kill()
                                proc.wait(timeout=5)

                print(
                    "DS SDL smoke passed: invite pre-checks, split windows, "
                    "top-only spectator and dual-client --follow switching."
                )
            except BaseException as exc:
                error = exc
                raise
            finally:
                try:
                    output, errors = host.communicate("stop\n", timeout=5)
                except BrokenPipeError:
                    output, errors = host.communicate(timeout=5)
                if host.returncode and error is None:
                    raise RuntimeError(output + errors)


if __name__ == "__main__":
    main(*sys.argv[1:])
