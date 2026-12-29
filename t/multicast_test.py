"""Check native and mixed multicast delivery, SSM flags and admin stats."""

from pathlib import Path
import subprocess
import sys
import tempfile

from host_service import loopback_env, loopback_identity, running_host, write_pattern_catalog
from provision_smoke import pick_port


def multicast_ports():
    port = pick_port()
    group_port = pick_port()
    while group_port == port:
        group_port = pick_port()
    return port, group_port


def main(test_binary, host_binary):
    env = loopback_env()
    with tempfile.TemporaryDirectory(prefix="vultitap-ssm-") as directory:
        path = Path(directory)
        cert, key = loopback_identity(path)
        subprocess.run([test_binary, cert, key], env=env, check=True)

        port, group_port = multicast_ports()
        listener = ["--listen-invites", port, cert, key, cert, "--bind", "127.0.0.1"]
        group = "232.42.42.19"

        def expect_failure(error, address, *options):
            proc = subprocess.run(
                [host_binary, *listener, "--multicast-group", address, *options],
                env=env, stdin=subprocess.DEVNULL, capture_output=True, text=True,
                timeout=5,
            )
            assert proc.returncode != 0 and error in proc.stderr, proc.stderr

        expect_failure("invalid SSM multicast group address", "127.0.0.1")
        expect_failure("invalid SSM multicast group address", "239.1.2.3")
        expect_failure("multicast port must differ from the listener port",
                       group, "--multicast-port", port)
        expect_failure("same IP version", "ff32::8000:19", "--multicast-port", group_port)
        expect_failure("invalid multicast interface address", group,
                       "--multicast-port", group_port, "--multicast-interface", "0.0.0.0")

        catalog = write_pattern_catalog(path, host_binary)
        args = [*listener, "--catalog", str(catalog),
                "--multicast-group", group, "--multicast-port", group_port,
                "--multicast-interface", "127.0.0.1", "--select", "quad-pad"]
        with running_host(host_binary, path, args, env) as admin:
            stats = admin("stats")
            assert stats["multicast"] is True and stats["group"] == group, stats
            assert stats["port"] == int(group_port) and stats["interface"] == "127.0.0.1", stats
    print("Host SSM startup validation and admin stats passed.")


if __name__ == "__main__":
    main(*sys.argv[1:])
