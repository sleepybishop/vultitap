"""Exercise the VT1 listener with real QLINQ peers and the SDL spectator."""

import base64
import os
import select
from pathlib import Path
import socket
import subprocess
import sys
import tempfile


def run(args, env):
    return subprocess.run(args, env=env, capture_output=True, text=True, timeout=16)


def run_test(host_binary, client_binary, probe):
    with tempfile.TemporaryDirectory(prefix="vultitap-vt1-") as directory:
        path = Path(directory)
        cert = str(path / "host.crt")
        key = str(path / "host.key")
        subprocess.run(
            ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2",
             "-subj", "/CN=Vultitap invite test", "-addext", "subjectAltName=IP:127.0.0.1",
             "-keyout", key, "-out", cert],
            check=True, capture_output=True,
        )
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as socket_probe:
            socket_probe.bind(("127.0.0.1", 0))
            port = str(socket_probe.getsockname()[1])
        env = dict(os.environ, VULTITAP_BIND_ADDRESS="127.0.0.1",
                   SDL_VIDEO_DRIVER="dummy", SDL_AUDIO_DRIVER="dummy")
        for variable in ("VULTITAP_SESSION_SECRET", "VULTITAP_TLS_SERVER_NAME", "VULTITAP_INVITE_ADDRESS"):
            env.pop(variable, None)

        subprocess.run([probe, "expiry", cert, str(path / "expired.vti")], env=env, check=True)
        with subprocess.Popen(
            [host_binary, "--listen-invites", port, cert, key, cert, "--select", "dual-pad"],
            env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        ) as host:
            def host_line():
                readable, _, _ = select.select([host.stdout], [], [], 5)
                assert readable, "invite host did not respond"
                return host.stdout.readline()

            def issue(name, role="watch", app="dual-pad", seat=None):
                invite_file = path / name
                hint = f" {seat}" if seat else ""
                host.stdin.write(f"invite {role} {app} {invite_file}{hint}\n")
                host.stdin.flush()
                assert host_line() == f"wrote {role} invite to {invite_file}\n"
                assert invite_file.stat().st_mode & 0o777 == 0o600
                return invite_file

            def playback(args):
                return run([client_binary, *args, "--frames", "12"], env)

            test_error = None
            try:
                assert host_line() == "running dual-pad (generation 1)\n"

                invalid = path / "bad.vti"
                for bad_text in ("VT2-abcd", "VT1-!", "VT1-" + "A" * 7000):
                    invalid.write_text(bad_text)
                    failed = playback(["--invite-file", str(invalid)])
                    assert failed.returncode and "Invalid VT1 invite" in failed.stderr

                invite_file = issue("live.vti")
                token = invite_file.read_text().strip()
                # Preserve the credential and trust anchor while changing the expected TLS name.
                encoded = token[4:]
                data = bytearray(base64.urlsafe_b64decode(encoded + "=" * (-len(encoded) % 4)))
                offset = 39 + data[2]
                assert data[3] == len(b"wrong.tld")
                data[offset : offset + data[3]] = b"wrong.tld"
                wrong = "VT1-" + base64.urlsafe_b64encode(data).decode().rstrip("=")
                failed = playback([wrong])
                assert failed.returncode and "QLINQ connected" not in failed.stdout

                result = playback([token])
                assert result.returncode == 0, result.stdout + result.stderr
                assert "Presented 12 frames and received" in result.stdout
                print(result.stdout, end="")
                subprocess.run([probe, "reject", str(invite_file)], env=env, check=True, timeout=10)

                revoked = issue("revoked.vti")
                host.stdin.write(f"revoke-invite {revoked}\n")
                host.stdin.flush()
                assert host_line() == "invite revoked\n"
                subprocess.run([probe, "reject", str(revoked)], env=env, check=True, timeout=10)

                denied = issue("watch.vti")
                subprocess.run([probe, "watch", str(denied)], env=env, check=True, timeout=10)

                race = issue("race.vti")
                command = [client_binary, "--invite-file", str(race), "--frames", "12"]
                with subprocess.Popen(command, env=env, stdout=subprocess.PIPE,
                                      stderr=subprocess.PIPE, text=True) as a, \
                     subprocess.Popen(command, env=env, stdout=subprocess.PIPE,
                                      stderr=subprocess.PIPE, text=True) as b:
                    messages = [a.communicate(timeout=16), b.communicate(timeout=16)]
                    assert sorted((a.returncode, b.returncode)) == [0, 1], messages
                    assert sum("Presented 12 frames" in out for out, _ in messages) == 1
                    assert sum("authentication failed" in err for _, err in messages) == 1

                menu = issue("catalog.vti", app="-")
                spectator = issue("spectator.vti")
                player = issue("player.vti", "player", seat=2)

                def wait_line(process, expected):
                    readable, _, _ = select.select([process.stdout], [], [], 12)
                    assert readable, f"client did not report {expected}"
                    assert process.stdout.readline().strip() == expected

                def start_client(invite):
                    return subprocess.Popen(
                        ["stdbuf", "-oL", client_binary, "--invite-file", str(invite), "--mute"],
                        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env,
                    )

                with start_client(menu) as menu_client:
                    try:
                        wait_line(menu_client, "QLINQ connected")
                        # stdout can have buffered the next line in the same read.
                        assert menu_client.stdout.readline().strip() == "App catalog opened"
                    finally:
                        menu_client.terminate()

                with start_client(spectator) as watcher, subprocess.Popen(
                    [probe, "player", str(player)], stdout=subprocess.PIPE, text=True, env=env,
                ) as joined:
                    try:
                        wait_line(watcher, "QLINQ connected")
                        wait_line(joined, "Seat 2 input echoed after reconnect with a fresh grant")
                        busy = issue("busy.vti", "player", seat=2)
                        subprocess.run([probe, "busy", str(busy)], env=env, check=True, timeout=10)
                        host.stdin.write("members\n")
                        host.stdin.flush()
                        member_id = None
                        line = host_line()
                        while line.strip() != "end members":
                            if line.endswith(" player online\n"):
                                member_id = line.split()[1]
                            line = host.stdout.readline()
                            assert line
                        assert member_id, "player membership is missing"
                        host.stdin.write(f"remove-member {member_id}\n")
                        host.stdin.flush()
                        assert host_line() == f"removed member {member_id}\n"
                        assert joined.wait(timeout=12) == 0
                        assert watcher.poll() is None
                    finally:
                        watcher.terminate()
                        if joined.poll() is None:
                            joined.terminate()
            except BaseException as exc:
                test_error = exc
                raise
            finally:
                try:
                    out, err = host.communicate("stop\n", timeout=5)
                except BrokenPipeError:
                    out, err = host.communicate(timeout=5)
                if host.returncode and test_error is None:
                    raise RuntimeError(out + err)
    print("VT1 checks passed: admission, catalog, Seat 2 input, busy seat, reconnect and member removal.")


if __name__ == "__main__":
    run_test(*sys.argv[1:])
