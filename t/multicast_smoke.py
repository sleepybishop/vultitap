"""End-to-end host + SDL3 client + headless observer SSM multicast smoke test."""

from contextlib import ExitStack
import json
from pathlib import Path
import subprocess
import sys
import tempfile

from host_service import issue_invite, loopback_env, loopback_identity, running_host, write_pattern_catalog
from multicast_test import multicast_ports


def stop_proc(proc):
    if proc and proc.poll() is None:
        proc.kill()
        proc.wait(timeout=5)


def main(host_binary, client_binary):
    with tempfile.TemporaryDirectory(prefix="vultitap-mcast-") as directory:
        path = Path(directory)
        cert, key = loopback_identity(path)
        port, mport = multicast_ports()
        env = dict(loopback_env(), SDL_VIDEO_DRIVER="dummy", SDL_AUDIO_DRIVER="dummy")

        catalog = write_pattern_catalog(path, host_binary)
        args = ["--listen-invites", port, cert, key, cert, "--bind", "127.0.0.1",
                "--catalog", str(catalog),
                "--multicast-group", "232.42.42.25", "--multicast-port", mport,
                "--multicast-interface", "127.0.0.1", "--select", "quad-pad"]
        with running_host(host_binary, path, args, env) as admin, ExitStack() as children:
            assert admin("status")["app"] == "quad-pad"
            inv_p1 = path / "p1.vti"
            inv_obs = path / "obs.vti"
            inv_fb = path / "fb.vti"
            issue_invite(admin, inv_p1, role="player", seat=1)
            issue_invite(admin, inv_obs)
            issue_invite(admin, inv_fb)

            p1_trace = path / "p1.jsonl"
            fb_trace = path / "fb.jsonl"
            p1 = subprocess.Popen(
                [client_binary, "--invite-file", str(inv_p1), "--mute",
                 "--multicast-interface", "127.0.0.1", "--frames", "20"],
                env=dict(env, VULTITAP_TRACE_FILE=str(p1_trace)),
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
            )
            children.callback(stop_proc, p1)
            obs = subprocess.Popen(
                [client_binary, "--invite-file", str(inv_obs), "--observe",
                 "--name", "CamObs", "--multicast-interface", "127.0.0.1",
                 "--sample-hz", "10", "--frames", "20"],
                env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
            )
            children.callback(stop_proc, obs)
            fb = subprocess.Popen(
                [client_binary, "--invite-file", str(inv_fb), "--mute",
                 "--multicast-interface", "192.0.2.99", "--frames", "20"],
                env=dict(env, VULTITAP_TRACE_FILE=str(fb_trace)),
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
            )
            children.callback(stop_proc, fb)
            for proc in (p1, obs, fb):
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

            stats = admin("stats")
            assert stats["multicast"] and stats["group_native_packets_sent"] > 0, stats
            print(f"Multicast client smoke passed (native_pkts={stats['group_native_packets_sent']}).")


if __name__ == "__main__":
    main(*sys.argv[1:])
