"""Run the SDL3 client against the actual QLINQ host with dummy A/V devices."""

import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile


def main(host_binary, client_binary, mode=None):
    with tempfile.TemporaryDirectory(prefix="vultitap-client-") as directory:
        cert = str(Path(directory) / "test.crt")
        key = str(Path(directory) / "test.key")
        subprocess.run(
            ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2",
             "-subj", "/CN=Vultitap loopback", "-addext", "subjectAltName=IP:127.0.0.1",
             "-keyout", key, "-out", cert],
            check=True, capture_output=True,
        )
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
            probe.bind(("127.0.0.1", 0))
            port = str(probe.getsockname()[1])
        env = dict(
            os.environ,
            VULTITAP_BIND_ADDRESS="127.0.0.1",
            SDL_VIDEO_DRIVER="dummy", SDL_AUDIO_DRIVER="dummy",
        )
        env.pop("VULTITAP_STATE_DIR", None)
        env["VULTITAP_CODECS"] = {None: "0", "--codecs": "1", "--codecs-444": "444", "--codecs-zmbv": "zmbv"}[mode]
        codecs = mode is not None
        invite = str(Path(directory) / "watch.vti")
        trace = Path(directory) / "client.jsonl"
        host_trace = Path(directory) / "host.jsonl"
        with subprocess.Popen(
            [host_binary, "--listen-invites", port, cert, key, cert, "--no-tui", "--select", "dual-pad"],
            env=dict(env, VULTITAP_TRACE_FILE=str(host_trace)),
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        ) as host:
            client_error = None
            try:
                ready = host.stdout.readline()
                if not ready.startswith("running dual-pad"):
                    raise RuntimeError(f"host did not start dual-pad: {ready!r}")
                host.stdin.write(f"invite watch dual-pad {invite}\n")
                host.stdin.flush()
                wrote = host.stdout.readline()
                if not wrote.startswith("wrote watch invite"):
                    raise RuntimeError(f"host did not issue invite: {wrote!r}")
                result = subprocess.run(
                    [client_binary, "--invite-file", invite, "--frames", "12"],
                    env=dict(env, VULTITAP_TRACE_FILE=str(trace)),
                    capture_output=True, text=True, timeout=15,
                )
                if result.returncode:
                    raise RuntimeError(result.stdout + result.stderr)
                if codecs:
                    assert "Opus blocks" in result.stdout
                    video = [row for line in trace.read_text().splitlines()
                             if (row := json.loads(line))["event"] == "video_rx"]
                    expected = "zmbv" if mode == "--codecs-zmbv" else "h264"
                    assert len(video) == 12 and all(row["codec"] == expected for row in video)
                print(result.stdout, end="")
            except BaseException as exc:
                client_error = exc
                raise
            finally:
                try:
                    output, errors = host.communicate("stop\n", timeout=5)
                except BrokenPipeError:
                    output, errors = host.communicate(timeout=5)
                if host.returncode and client_error is None:
                    raise RuntimeError(output + errors)
        if codecs:
            # The decoder can replace a decoded keyframe with a newer frame
            # before SDL presents it. Verify the start of the encoded chain.
            first = next(row for line in host_trace.read_text().splitlines()
                         if (row := json.loads(line))["event"] == "video_tx"
                         and row["h264_bytes"] and row["h264_send"] in (0, 1, 3))
            assert first["keyframe"] and first["h264_sequence"] <= video[0]["sequence"], first
            assert video[0]["keyframe"] or video[0]["decoder_output_replaced"] > 0, video[0]


if __name__ == "__main__":
    main(*sys.argv[1:])
