"""Exercise the Linux mail transports without touching a user's account or keyring."""
import socket
import subprocess
import sys
import tempfile
from pathlib import Path


def main():
    root = Path(__file__).resolve().parents[1]
    build = root / "build"
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = str(sock.getsockname()[1])
    with tempfile.TemporaryDirectory(dir=build) as data, subprocess.Popen(
        [sys.executable, root / "blood/tools/imap_server.py", port, "4"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True,
    ) as server:
        try:
            assert server.stdout.readline().strip() == "ready"
            output = subprocess.check_output([
                build / "rehearsal", data, f"add {port}", "password", "~1000",
                "check", "~2500", "reload", "list", "read 1", "star 1", "~500", "list",
            ], timeout=20, text=True)
            assert "Probna poruka 4" in output and "Starred" in output, output
            print("Local IMAP sync, SMTP login, reading and starring passed")
        finally:
            server.terminate()


if __name__ == "__main__":
    main()
