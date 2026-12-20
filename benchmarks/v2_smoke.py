"""Run a local isolated v2 mock load and write raw client observations to CSV."""
import csv
import io
import json
import math
import pathlib
import socket
import subprocess
import sys
import tempfile
import time

root = pathlib.Path(__file__).resolve().parents[1]
if not (root / "configs").is_dir():
    root = root / "share/runtime"
server = pathlib.Path(sys.argv[1]).resolve()
bench = server.with_name("runtime-bench" + server.suffix)
ctl = server.with_name("runtimectl" + server.suffix)
cfg = json.loads((root / "configs/v2.json").read_text())
secret = root / "examples/demo.secret.json"
with tempfile.TemporaryDirectory() as tmp:
    tmp = pathlib.Path(tmp)
    token = tmp / "token"
    token.write_text(json.loads(secret.read_text())["clients"]["demo"])
    cfg["interface"]["credential_file"] = str(secret)
    with socket.socket() as app, socket.socket() as admin:
        for name, sock in (("listen", app), ("admin", admin)):
            sock.bind(("127.0.0.1", 0))
            cfg["interface"][name] = f"127.0.0.1:{sock.getsockname()[1]}"
    config = tmp / "cfg.json"
    config.write_text(json.dumps(cfg))
    proc = subprocess.Popen([server, config], cwd=tmp)
    try:
        for _ in range(80):
            if proc.poll() is not None:
                raise RuntimeError("startup failed")
            if not subprocess.call([ctl, "ready", config], cwd=tmp, timeout=5, stdout=subprocess.DEVNULL,
                                   stderr=subprocess.DEVNULL):
                break
            time.sleep(.1)
        else:
            raise TimeoutError("runtimed")
        run = subprocess.run([bench, "http://" + cfg["interface"]["listen"], token,
                              "40", "400", "10", "v2"], stdout=subprocess.PIPE, cwd=tmp, timeout=100)
        raw = run.stdout.decode().replace("\r\n", "\n")
        pathlib.Path(sys.argv[2]).write_bytes(raw.encode())
        run.check_returncode()
        rows = list(csv.DictReader(io.StringIO(raw)))
        if len(rows) != 400 or not all(r["status"] == "Completed" for r in rows):
            raise RuntimeError("partial run")
        times = sorted(float(r["result_ms"]) - float(r["send_ms"]) for r in rows)
        print("Successful requests:", len(rows))
        print("p50/p95/p99 ms:", *(round(times[math.ceil(q*len(times))-1], 3) for q in (.5,.95,.99)))
        print("Completions/s:", round(len(rows)*1000/max(float(r["result_ms"]) for r in rows), 3))
    finally:
        proc.kill()
        proc.wait(timeout=10)
