"""Short real HTTP + SQLite run with the configured mock, separate from simulation."""
import concurrent.futures
import http.client
import json
import pathlib
import platform
import socket
import subprocess
import sys
import tempfile
import time

root = pathlib.Path(__file__).resolve().parents[1]
if not (root / "configs").is_dir():
    root = root / "share/runtime"
server = pathlib.Path(sys.argv[1]).resolve()
duration = int(sys.argv[2]) if len(sys.argv) > 2 else 30
config = json.loads((root / "configs/runtime-capacity.json").read_text())
auth_file = root / "examples/demo.secret.json"
secrets = json.loads(auth_file.read_text())


def port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


app, admin = port(), port()
config["interface"] = {"listen": f"127.0.0.1:{app}", "admin": f"127.0.0.1:{admin}",
                       "credential_file": str(auth_file)}


def request(conn, method, path, body=None):
    auth = secrets["admin"] if path.startswith("/admin/") else secrets["clients"]["demo"]
    conn.request(method, path, json.dumps(body) if body else None,
                 {"Authorization": "Bearer " + auth, "Content-Type": "application/json"})
    r = conn.getresponse()
    data = r.read()
    if r.status != 200:
        raise RuntimeError((r.status, data))
    return data.decode() if path == "/metrics" else json.loads(data)


def register(chunk):
    conn = http.client.HTTPConnection("127.0.0.1", app, timeout=15)
    for name in chunk:
        request(conn, "PUT", "/v1/agents/" + name, {"version": 1, "profile": name[0]})
    conn.close()


def run():
    ctrl = http.client.HTTPConnection("127.0.0.1", admin, timeout=15)
    client = http.client.HTTPConnection("127.0.0.1", app, timeout=15)
    for _ in range(100):
        try:
            with socket.create_connection(("127.0.0.1", app), timeout=.2):
                break
        except OSError:
            time.sleep(.05)
    request(ctrl, "POST", "/admin/pause")
    ctrl.close()
    agents = [p["name"] + str(i) for p in config["profiles"] for i in range(p["count"])]
    start = time.monotonic()
    with concurrent.futures.ThreadPoolExecutor(8) as workers:
        list(workers.map(register, (agents[i::8] for i in range(8))))
    registration = time.monotonic() - start
    print(f"Registered {len(agents)} in {registration:.2f}s", file=sys.stderr, flush=True)
    request(ctrl, "POST", "/admin/resume")
    ctrl.close()
    start = time.monotonic()
    seen, acked = set(), set()
    while time.monotonic() - start < duration:
        batch = request(client, "POST", "/v1/work:poll", {"wait_ms": 250})
        for w in batch["items"]:
            tid = w["task_id"]
            if w["kind"] == "context":
                assert tid not in seen
                seen.add(tid)
                bucket = (int(tid) * 137) % 1000
                tier = 3 if bucket == 0 else 2 if bucket <= 10 else 1
                ctx = {"read_set": {"rev": w["version"]}, "actions": ["ok"],
                       "material": w["agent_id"], "min_tier": tier}
                request(client, "PUT", f"/v1/tasks/{tid}/context", {"nonce": w["nonce"], "context": ctx})
            else:
                assert tid in seen and tid not in acked and w["result"]["action"] == "ok"
                request(client, "PUT", f"/v1/results/{tid}/ack", {"status": "accepted", "commit_ref": tid})
                acked.add(tid)
    elapsed = time.monotonic() - start
    assert acked
    info = request(ctrl, "POST", "/admin/diagnose")
    metrics = request(client, "GET", "/metrics")
    print(json.dumps({"platform": platform.platform(), "registered": len(agents), "registration_s": registration,
                      "sample_s": elapsed, "contexts": len(seen), "acks": len(acked),
                      "at_stop": info["states"], "metrics": metrics.splitlines()}, indent=2))


with tempfile.TemporaryDirectory() as tmp:
    config["storage"]["path"] = str(pathlib.Path(tmp) / "test.db")
    path = pathlib.Path(tmp) / "config.json"
    path.write_text(json.dumps(config))
    proc = subprocess.Popen([server, path])
    try:
        run()
    finally:
        proc.kill()
        proc.wait()
