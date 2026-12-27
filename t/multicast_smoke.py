"""End-to-end host + SDL3 client + headless observer SSM multicast smoke test."""

import json
import os
from pathlib import Path
import select
import socket
import subprocess
import sys
import tempfile


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def read_line_timeout(pipe, timeout=8.0):
    ready, _, _ = select.select([pipe], [], [], timeout)
    assert ready, "timed out waiting for host output"
    return pipe.readline()


def stop_proc(proc):
    if proc and proc.poll() is None:
        proc.kill()
        proc.wait(timeout=5)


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
        for var in ("VULTITAP_STATE_DIR", "VULTITAP_SESSION_SECRET",
                    "VULTITAP_TLS_SERVER_NAME",
                    "VULTITAP_INVITE_ADDRESS", "VULTITAP_CODECS",
                    "VULTITAP_LOSS_TOLERANT", "VULTITAP_VIDEO_FPS",
                    "VULTITAP_APP_THREAD", "VULTITAP_MULTICAST",
                    "VULTITAP_MULTICAST_GROUP", "VULTITAP_MULTICAST_PORT",
                    "VULTITAP_MULTICAST_INTERFACE"):
            env.pop(var, None)

        inv_p1 = path / "p1.vti"
        inv_obs = path / "obs.vti"
        inv_fb = path / "fb.vti"
        children = []
        host = subprocess.Popen(
            [host_binary, "--listen-invites", str(port), cert, key, cert,
             "--multicast-group", "232.42.42.25", "--multicast-port", str(mport),
             "--multicast-interface", "127.0.0.1", "--no-tui", "--select", "dual-pad"],
            env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.PIPE, text=True,
        )
        try:
            assert read_line_timeout(host.stdout).startswith("running dual-pad")
            # One reply per select. TextIOWrapper may otherwise buffer the
            # second line while the underlying descriptor appears empty.
            for invite in (f"player dual-pad {inv_p1} 1", f"watch dual-pad {inv_obs}",
                           f"watch dual-pad {inv_fb}"):
                host.stdin.write(f"invite {invite}\n")
                host.stdin.flush()
                assert read_line_timeout(host.stdout).startswith("wrote ")

            p1_trace = path / "p1.jsonl"
            fb_trace = path / "fb.jsonl"
            p1 = subprocess.Popen(
                [client_binary, "--invite-file", str(inv_p1), "--mute",
                 "--multicast-interface", "127.0.0.1", "--frames", "20"],
                env=dict(env, VULTITAP_TRACE_FILE=str(p1_trace)),
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
            )
            children.append(p1)
            obs = subprocess.Popen(
                [client_binary, "--invite-file", str(inv_obs), "--observe",
                 "--name", "CamObs", "--multicast-interface", "127.0.0.1",
                 "--sample-hz", "10", "--frames", "20"],
                env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
            )
            children.append(obs)
            fb = subprocess.Popen(
                [client_binary, "--invite-file", str(inv_fb), "--mute",
                 "--multicast-interface", "192.0.2.99", "--frames", "20"],
                env=dict(env, VULTITAP_TRACE_FILE=str(fb_trace)),
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
            )
            children.append(fb)
            for proc in children:
                out, err = proc.communicate(timeout=15)
                assert proc.returncode == 0, out + err
                if proc is obs:
                    frames = [json.loads(line) for line in out.splitlines()
                              if line.startswith("{") and json.loads(line).get("event") == "frame"]
                    assert frames and any(f.get("delivery") == "native" for f in frames), out

            p1_rows = [json.loads(line) for line in p1_trace.read_text().splitlines()]
            fb_rows = [json.loads(line) for line in fb_trace.read_text().splitlines()]
            assert p1_rows and fb_rows
            assert any(r.get("qlinq_group_packets_received", 0) > 0 for r in p1_rows), p1_rows[-1]
            assert all(r.get("qlinq_group_fallbacks", 0) == 0 for r in p1_rows), p1_rows[-1]
            assert any(r.get("qlinq_group_fallbacks", 0) > 0 for r in fb_rows), fb_rows[-1]
            assert all(r.get("qlinq_group_packets_received", 0) == 0 for r in fb_rows), fb_rows[-1]

            host.stdin.write("stats\nstop\n")
            host.stdin.flush()
            out, err = host.communicate(timeout=5)
            assert host.returncode == 0, out + err
            stats_line = [line for line in out.splitlines() if line.startswith("{")][-1]
            stats = json.loads(stats_line)
            assert stats["multicast"] and stats["group_native_packets_sent"] > 0, stats
            print(f"Multicast client smoke passed (native_pkts={stats['group_native_packets_sent']}).")
        finally:
            for proc in children:
                stop_proc(proc)
            stop_proc(host)


if __name__ == "__main__":
    main(*sys.argv[1:])
