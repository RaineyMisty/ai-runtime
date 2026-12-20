"""Exercise only the contents of an extracted Windows bundle from a clean copy."""
import json
import pathlib
import socket
import subprocess
import sys
import time

prefix = pathlib.Path(sys.argv[1]).resolve()
demo = prefix / "share/runtime"
server = prefix / "bin/runtimed.exe"
control = prefix / "bin/runtimectl.exe"
config = demo / "configs/v2.json"
settings = json.loads(config.read_text())


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return "127.0.0.1:" + str(sock.getsockname()[1])


assert not (demo / "runtime-v2.db").exists(), "use a fresh extraction"
settings["interface"].update(listen=free_port(), admin=free_port())
path = demo / "smoke.json"
path.write_text(json.dumps(settings))
subprocess.run([control, "validate", path], cwd=demo, check=True)
receipts = []
for _ in range(2):
    proc = subprocess.Popen([server, path], cwd=demo)
    try:
        for _ in range(60):
            assert proc.poll() is None
            if not subprocess.call([control, "ready", path], cwd=demo, timeout=5):
                break
            time.sleep(.1)
        else:
            raise TimeoutError("service not ready")
        url = "http://" + settings["interface"]["listen"]
        receipts.append(sorted(subprocess.check_output(
            ["node", "examples/demo.mjs", url], cwd=demo, timeout=30).splitlines()))
        print(receipts[-1])
        diag = json.loads(subprocess.check_output([control, "diagnose", path], cwd=demo))
        assert sum(r["n"] for r in diag["states"] if r["state"]=="Completed")>=2
    finally:
        proc.kill()
        proc.wait()
assert receipts[0] == receipts[1] and len(receipts[0]) == 2
