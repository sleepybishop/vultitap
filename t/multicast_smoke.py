"""End-to-end host + SDL3 client + headless observer SSM multicast smoke test."""

import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def main(host_binary, client_binary):
    with tempfile.TemporaryDirectory(prefix="vultitap-mcast-") as directory:
        path = Path(directory)
        cert = str(path / "host.crt")
        key = str(path / "host.key")
        subprocess.run(
            ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2",
             "-subj", "/CN=Vultitap multicast smoke",
             "-addext", "subjectAltName=IP:127.0.0.1",
             "-keyout", key, "-out", cert],
            check=True, capture_output=True,
        )
        port = free_port()
        mport = free_port()
        while mport == port:
            mport = free_port()

        env = dict(os.environ, VULTITAP_BIND_ADDRESS="127.0.0.1",
                   SDL_VIDEO_DRIVER="dummy", SDL_AUDIO_DRIVER="dummy")
        for var in ("VULTITAP_SESSION_SECRET", "VULTITAP_TLS_SERVER_NAME",
                    "VULTITAP_INVITE_ADDRESS", "VULTITAP_CODECS",
                    "VULTITAP_MULTICAST", "VULTITAP_MULTICAST_INTERFACE"):
            env.pop(var, None)

        inv_p1 = path / "p1.vti"
        inv_obs = path / "obs.vti"
        inv_fb = path / "fb.vti"
        with subprocess.Popen(
            [host_binary, "--listen-invites", str(port), cert, key, cert,
             "--multicast-group", "232.42.42.25", "--multicast-port", str(mport),
             "--multicast-interface", "127.0.0.1", "--no-tui", "--select", "dual-pad"],
            env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.PIPE, text=True,
        ) as host:
            try:
                assert host.stdout.readline().startswith("running dual-pad")
                host.stdin.write(f"invite player dual-pad {inv_p1} 1\n")
                host.stdin.write(f"invite watch dual-pad {inv_obs}\n")
                host.stdin.write(f"invite watch dual-pad {inv_fb}\n")
                host.stdin.flush()
                for _ in range(3):
                    assert host.stdout.readline().startswith("wrote ")

                p1_trace = path / "p1.jsonl"
                fb_trace = path / "fb.jsonl"
                p1 = subprocess.Popen(
                    [client_binary, "--invite-file", str(inv_p1), "--mute",
                     "--multicast-interface", "127.0.0.1", "--frames", "20"],
                    env=dict(env, VULTITAP_TRACE_FILE=str(p1_trace)),
                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                )
                obs = subprocess.Popen(
                    [client_binary, "--invite-file", str(inv_obs), "--observe",
                     "--multicast-interface", "127.0.0.1", "--sample-hz", "10",
                     "--frames", "20"],
                    env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                )
                fb = subprocess.Popen(
                    [client_binary, "--invite-file", str(inv_fb), "--mute",
                     "--multicast-interface", "192.0.2.99", "--frames", "20"],
                    env=dict(env, VULTITAP_TRACE_FILE=str(fb_trace)),
                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                )
                for proc in (p1, obs, fb):
                    out, err = proc.communicate(timeout=15)
                    assert proc.returncode == 0, out + err
                    if proc is obs:
                        frames = [json.loads(line) for line in out.splitlines()
                                  if line.startswith("{") and json.loads(line).get("event") == "frame"]
                        assert frames and any(f.get("delivery") == "native" for f in frames), out

                p1_rows = [json.loads(line) for line in p1_trace.read_text().splitlines()]
                fb_rows = [json.loads(line) for line in fb_trace.read_text().splitlines()]
                assert any(r.get("qlinq_group_packets_received", 0) > 0 for r in p1_rows), p1_rows[-1]
                assert any(r.get("qlinq_group_fallbacks", 0) > 0 for r in fb_rows), fb_rows[-1]

                host.stdin.write("stats\nstop\n")
                host.stdin.flush()
                out, err = host.communicate(timeout=5)
                assert host.returncode == 0, out + err
                stats_line = [line for line in out.splitlines() if line.startswith("{")][-1]
                stats = json.loads(stats_line)
                assert stats["multicast"] and stats["group_native_packets_sent"] > 0, stats
                print(f"Multicast client smoke passed (native_pkts={stats['group_native_packets_sent']}).")
            finally:
                if host.poll() is None:
                    host.kill()


if __name__ == "__main__":
    main(*sys.argv[1:])
