"""Run the SDL3 client against the actual QLINQ host with dummy A/V devices."""

import json
from pathlib import Path
import subprocess
import sys
import tempfile

from host_service import issue_invite, loopback_env, running_host, write_pattern_catalog
from provision_smoke import pick_port


def main(host_binary, client_binary, mode=None):
    with tempfile.TemporaryDirectory(prefix="vultitap-client-") as directory:
        path = Path(directory)
        env = dict(loopback_env(), SDL_VIDEO_DRIVER="dummy", SDL_AUDIO_DRIVER="dummy")
        env["VULTITAP_CODECS"] = {None: "0", "--codecs": "1", "--codecs-444": "444", "--codecs-zmbv": "zmbv"}[mode]
        codecs = mode is not None
        invite = path / "watch.vti"
        trace = path / "client.jsonl"
        host_trace = path / "host.jsonl"
        catalog = write_pattern_catalog(path, host_binary)
        args = ["--state-dir", str(path), "--catalog", str(catalog),
                "--port", pick_port(), "--select", "quad-pad"]
        with running_host(host_binary, path, args, dict(env, VULTITAP_TRACE_FILE=str(host_trace))) as admin:
            assert admin("status")["app"] == "quad-pad"
            issue_invite(admin, invite)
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
