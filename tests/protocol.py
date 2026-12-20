"""Black-box contract and fault tests. Requires only Python and runtimed."""
import concurrent.futures
import contextlib
import http.client
import json
import http.server
import shutil
import threading
import pathlib
import socket
import sqlite3
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
SERVER = pathlib.Path(sys.argv.pop(1)).resolve()
A, B, ADMIN = ("token-for-test-only-" + c for c in "abc")


def port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def context(action="approve"):
    return {"material": action, "actions": [action], "read_set": {"rev": 1}}


class Protocol(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = pathlib.Path(tmp.name)
        self.app, self.admin = port(), port()
        secret = self.dir / "auth"
        secret.write_text(json.dumps({"admin": ADMIN, "clients": {"a": A, "b": B}}))
        self.config = self.dir / "config.json"
        self.cfg = json.loads((ROOT / "configs/runtime.json").read_text())
        self.cfg["interface"] = {"listen": f"127.0.0.1:{self.app}", "admin": f"127.0.0.1:{self.admin}",
                                 "credential_file": str(secret)}
        self.cfg["storage"]["path"] = str(self.dir / "state.db")
        self.cfg["mock"].update(mean_service_ms=40, service_cv=0)
        self.proc = None
        self.addCleanup(self.kill)

    def kill(self):
        if self.proc:
            self.proc.kill()
            self.proc.wait(timeout=5)
            self.proc = None

    def start(self):
        self.kill()
        self.config.write_text(json.dumps(self.cfg))
        self.proc = subprocess.Popen([SERVER, self.config], cwd=self.dir)
        for _ in range(200):
            self.assertIsNone(self.proc.poll(), "runtimed exited")
            with contextlib.suppress(OSError):
                if self.req("/readyz", method="GET")["ready"]:
                    return
            time.sleep(.025)
        self.fail("startup timeout")

    def req(self, path, body=None, auth=A, method="POST", key="", status=200, conn=None):
        c = conn or http.client.HTTPConnection("127.0.0.1", self.admin if path.startswith("/admin/") else self.app, timeout=.2 if path == "/readyz" else 12)
        try:
            headers = {"Authorization": "Bearer " + auth, "Content-Type": "application/json"}
            if key:
                headers["Idempotency-Key"] = key
            c.request(method, path, None if method == "GET" else json.dumps(body or {}), headers)
            r = c.getresponse()
            data = r.read()
            self.assertEqual(r.status, status, (path, data))
            return json.loads(data)
        finally:
            if not conn:
                c.close()

    def admin_call(self, action, status=200):
        return self.req("/admin/" + action, auth=ADMIN, status=status)

    def agent(self, auth=A, version=1, **extra):
        self.req("/v1/agents/x", dict(version=version, **extra), auth, "PUT")

    def event(self, event_id="first", auth=A, **extra):
        return self.req("/v1/agents/x/events", dict(event_id=event_id, type="trigger", version=1, **extra), auth)["task_id"]

    def task(self, key="task", **options):
        return self.req("/v1/tasks", dict(context=context(), **options), key=key)["task_id"]

    def wait(self, tid, state, auth=A):
        for _ in range(200):
            t = self.req("/v1/tasks/" + tid, auth=auth, method="GET")
            if t["state"] == state:
                return t
            time.sleep(.02)
        self.fail((tid, state, t))

    def work(self, auth=A):
        return self.req("/v1/work:poll", {"wait_ms": 3000}, auth)["items"][0]

    def prepare(self, auth=A, action="approve"):
        w = self.work(auth)
        self.assertEqual(w["kind"], "context")
        self.req("/v1/tasks/" + w["task_id"] + "/context",
                 {"nonce": w["nonce"], "context": context(action)}, auth, "PUT")
        return w

    def ack(self, tid, status=200, auth=A):
        self.req("/v1/results/" + tid + "/ack", {"status": "accepted", "commit_ref": tid}, auth, "PUT", status=status)

    def test_A01_A15(self):
        self.start()
        conn = http.client.HTTPConnection("127.0.0.1", self.app, timeout=3)
        self.addCleanup(conn.close)
        for auth in (A, B):
            self.req("/v1/agents/x", {"version": 1}, auth, "PUT", conn=conn)
            self.event(auth=auth)
            self.prepare(auth, auth[-1])
        for auth in (B, A):
            w = self.work(auth)
            self.assertEqual(w["result"]["action"], auth[-1])
            self.req("/v1/tasks/" + w["task_id"], auth=B if auth == A else A, method="GET", status=404, conn=conn)
            self.ack(w["task_id"], auth=auth)
        self.start()
        self.wait(w["task_id"], "accepted")
        self.req("/admin/pause", status=401)
        self.req("/v1/tasks", auth="bad", status=401)

    def test_A04(self):
        self.start()
        self.agent()
        with concurrent.futures.ThreadPoolExecutor(max_workers=16) as pool:
            ids = list(pool.map(lambda _: self.event(), range(500)))
        self.assertEqual(len(set(ids)), 1)
        self.prepare()
        self.assertEqual(self.wait(ids[0], "AwaitingCommit")["attempt"], 1)
        self.req("/v1/agents/x/events", {"event_id": "first", "type": "changed", "version": 1}, status=409)

    def test_A05(self):
        self.cfg["scheduler"]["max_ready"] = 12
        self.start()
        self.admin_call("pause")
        codes = []
        for start in (0, 250):
            batch = [{"key": str(n), "task": {"context": context()}} for n in range(start, start + 250)]
            codes.extend(x["status"] for x in self.req("/v1/tasks:batch", {"items": batch})["items"])
        self.assertEqual(codes.count(200), 12)
        self.assertEqual(codes.count(429), 488)
        self.admin_call("resume")
        self.wait("1", "AwaitingCommit")

    def test_distinct_agents_burst(self):
        self.cfg["scheduler"]["max_ready"] = 100
        self.start()
        self.admin_call("pause")
        def register(n):
            self.req("/v1/agents/a" + str(n), {"version": 1}, method="PUT")
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
            list(pool.map(register, range(500)))
        replies = []
        for start in (0, 250):
            batch = [{"agent_id": f"a{n}", "event": {"event_id": "1", "type": "burst", "version": 1}}
                     for n in range(start, start + 250)]
            replies.extend(self.req("/v1/events:batch", {"items": batch})["items"])
        self.assertEqual(sum(r["status"] == 429 for r in replies), 400)
        self.assertEqual(len({r["receipt"]["task_id"] for r in replies if r["status"] == 200}), 100)
        self.admin_call("resume")
        self.assertEqual(self.work()["kind"], "context")

    def test_A07(self):
        self.cfg["mock"]["mean_service_ms"] = 300
        self.start()
        self.agent()
        tid = self.event()
        self.prepare()
        self.wait(tid, "Running")
        self.agent(version=2)
        self.wait(tid, "stale")
        self.ack(tid, 409)
        self.req("/v1/agents/x", {"version": 1}, method="PUT", status=409)

    def test_A08(self):
        self.start()
        self.agent()
        tid = self.event()
        self.start()
        self.assertEqual(tid, self.event())
        self.prepare()
        result = self.work()
        effects = sqlite3.connect(":memory:")
        self.addCleanup(effects.close)
        effects.execute("CREATE TABLE effects(id TEXT PRIMARY KEY)")
        with effects:
            effects.execute("INSERT INTO effects VALUES(?)", (result["result"]["result_id"],))
        self.start()
        replay = self.work()
        self.assertEqual(replay, result)
        with effects:
            effects.execute("INSERT OR IGNORE INTO effects VALUES(?)", (replay["result"]["result_id"],))
        self.assertEqual(effects.total_changes, 1)
        self.ack(tid)
        self.start()
        self.ack(tid)
        self.wait(tid, "accepted")
        self.admin_call("checkpoint")
        self.assertEqual(len(list(self.dir.glob("*.backup.*"))), 1)
        self.kill()
        restored = self.dir / "restored.db"
        shutil.copyfile(next(self.dir.glob("*.backup.*")), restored)
        self.cfg["storage"]["path"] = str(restored)
        self.start()
        self.assertEqual(self.wait(tid, "accepted")["ack"]["commit_ref"], tid)

    def test_A09(self):
        self.cfg["models"]["L1"]["flat_micro_usd"] = 5
        self.cfg["billing"]["daily_micro_usd"]["task"] = 5
        self.cfg["mock"]["mean_service_ms"] = 3000
        self.start()
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
            ids = list(pool.map(lambda n: self.task(str(n)), range(100)))
        live = [t for t in ids if self.req("/v1/tasks/" + t, method="GET")["state"] == "Running"]
        self.assertEqual(len(live), 1)
        self.start()
        self.assertEqual(self.wait(live[0], "Failed")["error"], "unknown_outcome")
        self.assertEqual(self.wait(self.task("extra"), "Failed")["error"], "budget")
        self.assertEqual(self.admin_call("diagnose")["billing"][0]["status"], "unknown")
        # Move only this temporary, offline ledger into the preceding day.
        self.kill()
        with contextlib.closing(sqlite3.connect(self.cfg["storage"]["path"])) as db:
            with db:
                db.execute("UPDATE ledger SET day=day-1")
        self.cfg["mock"]["mean_service_ms"] = 40
        self.start()
        self.wait(self.task("new-day"), "AwaitingCommit")
        self.assertEqual(self.admin_call("diagnose")["billing"][1]["status"], "unknown")

    def test_A10(self):
        self.cfg["mock"]["fault"] = "once"
        self.start()
        t = self.wait(self.task(), "AwaitingCommit")
        self.assertEqual((t["tier"], t["attempt"]), ("L1", 2))
        self.cfg["mock"]["fault"] = "invalid"
        self.config.write_text(json.dumps(self.cfg))
        self.admin_call("reload")
        t = self.wait(self.task("invalid"), "Failed")
        self.assertEqual((t["tier"], t["attempt"]), ("L2", 2))
        self.cfg["mock"]["fault"] = "timeout"
        self.config.write_text(json.dumps(self.cfg))
        self.admin_call("reload")
        self.assertEqual(self.wait(self.task("timeout"), "Failed")["tier"], "L1")
        self.cfg["mock"]["fault"] = "none"
        self.config.write_text(json.dumps(self.cfg))
        self.admin_call("reload")
        probe = self.task("probe")
        time.sleep(.15)
        self.assertEqual(self.req("/v1/tasks/" + probe, method="GET")["attempt"], 0)
        self.assertEqual(self.wait(probe, "AwaitingCommit")["attempt"], 1)

    def test_atomic_limits(self):
        self.cfg["scheduler"]["rate_limits"] = {
            "instance_rps": 4, "namespace_rps": 1, "tier_rps": 4,
            "namespace_tokens_per_minute": 10000}
        self.start()
        self.wait(self.task("first"), "AwaitingCommit")
        limited = self.task("second")
        self.assertEqual(self.wait(limited, "Backoff")["attempt"], 0)
        other = self.req("/v1/tasks", {"context": context()}, B, key="first")["task_id"]
        self.wait(other, "AwaitingCommit", B)
        self.assertEqual(self.wait(limited, "AwaitingCommit")["attempt"], 1)

    def test_A11(self):
        self.cfg["activation"]["max_hops"] = 1
        self.start()
        self.agent()
        tid = self.event()
        self.prepare()
        self.work()
        self.ack(tid)
        self.req("/v1/agents/y", {"version": 1}, method="PUT")
        child = self.req("/v1/agents/y/events", dict(event_id="child", type="trigger",
                         version=1, parent_result_id=tid))["task_id"]
        self.assertEqual(self.prepare()["root"], tid)
        self.work()
        self.ack(child)
        self.req("/v1/agents/x/events", dict(event_id="limit", type="trigger", version=1, parent_result_id=child), status=409)

    def test_A12(self):
        self.start()
        old = self.task()
        self.cfg["scheduler"]["background_weights"]["base"] = 33
        self.config.write_text(json.dumps(self.cfg))
        self.admin_call("reload", 422)
        self.cfg["scheduler"]["background_weights"]["base"] = 20
        self.cfg["activation"]["timer_tick_sim_ms"] = 100
        self.config.write_text(json.dumps(self.cfg))
        self.admin_call("reload", 422)
        self.cfg["activation"]["timer_tick_sim_ms"] = 1000
        self.cfg["scheduler"]["max_ready"] = 8
        self.config.write_text(json.dumps(self.cfg))
        rev = self.admin_call("reload")["policy_version"]
        self.assertLess(self.wait(old, "AwaitingCommit")["policy_version"], rev)

    def test_A13(self):
        self.cfg["clock"]["scale"] = 30
        self.cfg["profiles"][0]["mean_sim_seconds"] = 3
        self.start()
        self.agent(profile="S", period_sim_seconds=20)
        time.sleep(.6)
        self.start()
        w = self.work()
        self.assertIn(w["reason"], ("autonomous", "periodic"))
        self.assertEqual(self.work()["nonce"], w["nonce"])

    def test_A14(self):
        self.cfg["models"]["L1"]["slots"] = 1
        self.cfg["mock"]["mean_service_ms"] = 350
        self.start()
        self.wait(self.task("borrow", pool="base"), "Running")
        bg = self.task("waiting", pool="base")
        foreground = self.task("foreground")
        self.wait(foreground, "Running")
        self.assertEqual(self.req("/v1/tasks/" + bg, method="GET")["state"], "Prepared")
        self.wait(bg, "AwaitingCommit")

    def test_cancel_merge_and_validation(self):
        self.start()
        self.agent()
        self.event()
        self.work()
        a = self.event("a", merge_key="x")
        self.assertEqual(a, self.event("b", merge_key="x"))
        self.req("/v1/tasks/" + a + ":cancel")
        self.wait(a, "Cancelled")
        self.req("/v1/tasks", {"context": context()}, status=422)
        self.req("/v1/tasks", {"context": {"actions": []}}, key="x", status=422)
        self.req("/v1/tasks", {"context": context(), "namespace": "b"}, key="x", status=422)
        self.req("/v1/tasks", {"context": context(), "ttl_ms": -1}, key="x", status=422)
        self.wait(self.task("short", ttl_ms=1), "Expired")

    @unittest.skipUnless(shutil.which("node"), "Node 24+ required")
    def test_sdk_restart_and_bench(self):
        self.cfg["interface"]["credential_file"] = str(ROOT / "examples/demo.secret.json")
        url = f"http://127.0.0.1:{self.app}"
        for _ in range(2):
            self.start()
            out = subprocess.check_output(["node", "examples/demo.mjs", url], cwd=ROOT, timeout=30)
            self.assertIn(b"inspect accepted", out)
            self.assertIn(b"review accepted", out)
        secret = self.dir / "token"
        secret.write_text("development-only-client-0001")
        out = subprocess.check_output([SERVER.with_name("runtime-bench" + SERVER.suffix),
                                       url, secret, "4", "4", "2"], timeout=30)
        self.assertEqual(out.count(b"accepted"), 4)

    def test_local_http(self):
        calls = []

        class Model(http.server.BaseHTTPRequestHandler):
            def do_POST(self):
                data = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                calls.append(self.headers["X-Request-Id"])
                action = json.loads(data["messages"][1]["content"])["actions"][0]
                response = {"choices": [{"message": {"content": json.dumps({"action": action})},
                                         "finish_reason": "stop"}],
                            "usage": {"prompt_tokens": 8, "completion_tokens": 2}}
                raw = json.dumps(response).encode()
                self.send_response(200)
                self.send_header("Content-Length", str(len(raw)))
                self.end_headers()
                self.wfile.write(raw)

        model = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Model)
        threading.Thread(target=model.serve_forever, daemon=True).start()
        self.addCleanup(model.server_close)
        self.addCleanup(model.shutdown)
        self.cfg["mode"] = "live"
        self.cfg["billing"]["cloud_allowed_hosts"] = ["127.0.0.1"]
        self.cfg["models"]["L1"].update(provider="local",
            endpoint=f"http://127.0.0.1:{model.server_port}/v1/chat/completions")
        self.start()
        result = self.wait(self.task(), "AwaitingCommit")["result"]
        self.assertEqual(result["usage"], {"input": 8, "output": 2})
        self.assertEqual(calls, ["probe-1", "1-1"])


if __name__ == "__main__":
    unittest.main(verbosity=2)


