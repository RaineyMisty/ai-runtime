"""v2 process-level acceptance. Uses the same process fixture as the v1 regression."""
import concurrent.futures
import contextlib
import http.client
import http.server
import json
import shutil
import sqlite3
import subprocess
import threading
import time
import unittest
import protocol as old

ROOT = old.ROOT
TEXT = {"instruction": "Echo", "input": "任意文本", "output": {"mode": "text"}}
SCHEMA = {"type": "object", "properties": {
    "records": {"type": "array", "minItems": 2, "items": {
        "type": "object", "properties": {"score": {"type": "integer", "minimum": 4, "maximum": 9}},
        "required": ["score"]}},
    "label": {"type": "string", "enum": ["valid", "other"]},
    "optional": {"type": "boolean"}
}, "required": ["records", "label"]}
SKILL = {"id": "shared", "version": "1.0.0",
         "input": {"schema": {"type": "object", "properties": {"x": {"type": "string"}}, "required": ["x"]}},
         "instruction": {"template": "{{x}}"}, "output": {"mode": "text"},
         "compute": {"maximum_tier": "L2"}, "privacy": {"allow_cloud": False}}
GROUP = {"group_id": "g", "mode": "shuffle_epoch", "density": 3, "mean_ticks": 2,
         "seed": 701, "members": [{"agent_id": x, "period_ticks": 4} for x in "abc"]}


class V2(unittest.TestCase):
    start = old.Protocol.start
    kill = old.Protocol.kill
    req = old.Protocol.req
    admin_call = old.Protocol.admin_call

    def setUp(self):
        old.Protocol.setUp(self)
        cfg = json.loads((ROOT / "configs/v2.json").read_text())
        cfg["interface"].update(self.cfg["interface"])
        cfg["storage"] = self.cfg["storage"]
        cfg["mock"]["mean_service_ms"] = 15
        self.cfg = cfg

    def get(self, path, **kw):
        return self.req("/v2/" + path, method="GET", **kw)

    def post(self, path, body=None, **kw):
        return self.req("/v2/" + path, body, **kw)

    def metrics(self):
        c = http.client.HTTPConnection("127.0.0.1", self.app, timeout=5)
        try:
            c.request("GET", "/metrics")
            return dict(line.split() for line in c.getresponse().read().decode().splitlines())
        finally:
            c.close()

    def test_A01_A02_A05_A14(self):
        self.start()
        self.post("skills", SKILL)
        start = time.monotonic()
        for offset in range(0, 10000, 250):
            items = [{"id": f"a{i}", "skills": [{"skill": "shared", "version": "1.0.0"}]}
                     for i in range(offset, offset+250)]
            self.assertEqual(self.post("agents:batch", {"items": items})["registered"], 250)
        print(f"10000 registrations with bindings: {time.monotonic()-start:.3f}s", flush=True)
        versions = self.get("skills/shared")["versions"]
        self.assertEqual((len(versions), versions[0]["bindings"]), (1, 10000))
        def invoke(i):
            return self.post(f"agents/a{i}/invoke", {"skill": "shared", "input": {"x": f"context-{i}"}})["output"]
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
            self.assertEqual(list(pool.map(invoke, range(32))), [f"context-{i}" for i in range(32)])
        self.get("skills/shared", auth=old.B, status=404)
        self.start()
        self.assertEqual(invoke(9999), "context-9999")

    def advance(self, group, key, restart=False):
        events = []
        body = {"group_id": group, "request_id": key, "delta_ticks": 30, "page_size": 5}
        while True:
            result = self.post("activation/advance", body)
            if restart:
                self.start()
                restart = False
            again = self.post("activation/advance", body)
            for field in ("activations", "next_revision", "tick"):
                self.assertEqual(result[field], again[field])
            events.extend(result["activations"])
            if not result["has_more"]:
                break
            body["cursor"] = result["next_cursor"]
        self.assertEqual(self.get(f"activation/groups/{group}")["tick"], 30)
        return events

    def test_A03_A12_A13_A17(self):
        self.start()
        self.post("activation/groups", GROUP)
        self.post("activation/groups", dict(GROUP, group_id="g2"))
        x = self.advance("g", "advance", True)
        self.assertEqual(x, self.advance("g2", "same"))
        self.post("activation/groups", dict(GROUP, group_id="g3"))
        y = self.post("activation/advance", {"group_id": "g3", "delta_ticks": 30, "page_size": 1024})
        self.assertEqual(x, y["activations"])
        self.assertEqual(sum(e["kind"] == "periodic" for e in x), 21)
        self.assertGreater(len(x), 23)
        self.post("activation/advance", {"group_id": "g", "delta_ticks": 1}, key="advance", status=409)
        self.assertEqual(self.metrics()["runtime_inference_total"], "0")
        for name in "ab":
            self.post("activation/groups/g/members/" + name, method="DELETE")
        self.assertEqual(self.post("activation/sample", {"group_id": "g"})["activations"][0]["agent_id"], "c")
        self.post("activation/groups/g/members/c", {"weight": 3}, method="PUT")
        self.assertEqual(self.post("activation/signals", {"group_id": "g", "agent_id": "c", "value": 1})["activations"][0]["kind"], "threshold")
        self.assertEqual(self.metrics()["runtime_inference_total"], "0")

    def test_realtime(self):
        self.cfg["storage"]["driver"] = "memory"
        self.start()
        self.post("activation/groups", dict(GROUP, clock="realtime", period_ticks=1, stochastic=False,
                                          members=[{"agent_id": "solo"}]))
        time.sleep(1.6)
        self.assertTrue(self.post("activation/drain", {"group_id": "g"})["activations"])
        self.assertEqual(self.metrics()["runtime_inference_total"], "0")

    def test_A04_A06_A07_A09(self):
        self.start()
        res = self.post("infer", TEXT)
        self.assertEqual((res["state"], res["output"]), ("Completed", TEXT["input"]))
        out = self.post("infer", dict(TEXT, output={"mode": "structured", "schema": SCHEMA, "schema_version": "1.4"}))
        self.assertEqual(out["output"], {"records": [{"score": 4}]*2, "label": "valid"})
        self.assertEqual(out["schema_version_output"], "1.4")
        self.assertEqual(self.post("infer", dict(TEXT, output={"mode": "choice", "choices": ["pass"]}))["output"], "pass")
        proposal = self.post("infer", dict(TEXT, output={"mode": "tool_call", "tools": [{"name": "foo", "parameters": SCHEMA}]}))
        self.assertEqual(proposal["output"]["name"], "foo")
        self.post("infer", dict(TEXT, output={"mode": "structured", "schema": {"type": "object", "$ref": "http://invalid"}}), status=422)
        self.assertEqual(self.admin_call("diagnose")["inflight"], 0)

    def test_A08(self):
        self.cfg["models"]["L1"].update(max_input=350, tokenizer={"type": "approximate", "tokens_per_char": 1, "safety_factor": 1, "overhead": 10})
        self.start()
        b = dict(TEXT, input="测"*150, compute={"max_output_tokens": 40})
        p = self.post("inference/estimate", b)
        self.assertLess(p["estimated_input_tokens"], 350)
        self.assertEqual(p["recommended_tier"], "L1")
        self.assertEqual(self.metrics()["runtime_inference_total"], "0")
        self.assertEqual(self.post("infer", b)["tier"], "L1")
        self.assertEqual(self.post("infer", dict(b, input="测"*500))["tier"], "L2")
        self.post("infer", dict(b, input="测"*500, compute={"maximum_tier":"L1"}), status=422)

    def test_A10(self):
        self.start()
        self.post("skills:validate", SKILL)
        self.post("skills:validate", dict(SKILL, instruction={"template": "{{broken"}), status=422)
        self.post("skills", SKILL)
        self.post("skills", dict(SKILL, output={"mode":"choice","choices":["x"]}), status=409)
        self.post("agents/a", {"revision": 1}, method="PUT")
        self.post("agents/a/skills/shared", {"version": "1.0.0"}, method="PUT")
        self.post("agents/a/invoke", {"skill": "shared", "input": {"x": 42}}, status=422)
        data = {"skill": "shared", "input": {"x": "only-a"}, "read_set":{"opaque": [0]}}
        first = self.post("agents/a/invoke", data, key="r")
        self.post("agents/a", {"revision": 2}, method="PUT")
        self.post("skills/shared/versions", dict(SKILL, version="2.0.0", instruction={"template":"v2 {{x}}"}))
        self.post("skills/shared/versions/1.0.0:deprecate")
        self.assertEqual(self.post("agents/a/invoke", data)["output"], "only-a")
        self.post("agents/a/skills/shared", {"version": "2.0.0"}, method="PUT")
        self.assertEqual(self.post("agents/a/invoke", data)["output"], "v2 only-a")
        self.post("agents/a/skills/shared", method="DELETE")
        self.post("skills/shared/versions/1.0.0", method="DELETE")
        self.assertEqual(self.get("requests/r")["read_set"], data["read_set"])
        self.assertEqual(self.post("agents/a/invoke", data, key="r")["output"], first["output"])

    def test_membership_revision_and_cost_cap(self):
        self.cfg["mock"]["fault"] = "once"
        self.cfg["billing"]["daily_micro_usd"]["task"] = 100
        self.cfg["models"]["L1"]["flat_micro_usd"] = 5
        self.start()
        self.post("skills", SKILL)
        self.post("agents/a", {"revision": 1}, method="PUT")
        self.post("activation/groups", GROUP)
        self.post("agents/a", {"revision": 2, "metadata_ref": "new"}, method="PUT")
        self.assertEqual(self.get("agents/a")["groups"], ["g"])
        self.post("agents/a", {"revision": 2, "metadata_ref": "new",
                                "skills": [{"skill":"shared","version":"1.0.0"}]}, method="PUT", status=409)
        req = dict(TEXT, compute={"maximum_tier":"L1", "max_cost_micro_usd":5},
                   execution={"max_attempts":2})
        denied = self.post("infer", req)
        self.assertEqual((denied["state"], denied["error"], denied["attempt"]), ("Failed", "request_budget", 1))
        req["compute"]["max_cost_micro_usd"] = 10
        self.assertEqual(self.post("infer", req)["state"], "Completed")
        self.assertEqual(self.metrics()["runtime_retry_total"], "1")

    def test_model_tokenizer(self):
        vocab = self.dir / "vocabulary.json"
        vocab.write_text(json.dumps(["中文"]))
        self.cfg["models"]["L1"]["tokenizer"] = {"type":"model","overhead":5,"vocabulary_file":str(vocab)}
        self.start()
        def estimate(text):
            return self.post("inference/estimate",dict(TEXT,input=text,compute={"maximum_tier":"L1"}))
        p = estimate("中文"*125)
        self.assertEqual(p["estimated_input_tokens"] - estimate("")["estimated_input_tokens"],125)
        self.assertEqual(p["estimation_method"], "model")
        self.assertEqual(self.metrics()["runtime_inference_total"], "0")

    def test_A11_A16(self):
        self.cfg["retention"].update(inference_input=0, inference_output=1)
        self.cfg["models"]["L1"]["flat_micro_usd"] = 5
        self.cfg["billing"]["daily_micro_usd"]["task"] = 5
        self.start()
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
            results = list(pool.map(lambda _: self.post("infer", TEXT, key="once"), range(8)))
        self.assertTrue(all(r["request_id"] == "once" and r["output"] == TEXT["input"] for r in results))
        self.assertEqual(self.metrics()["runtime_inference_total"], "1")
        self.post("infer", dict(TEXT, input="other"), key="once", status=409)
        self.get("requests/once", auth=old.B, status=404)
        time.sleep(1.4)
        self.assertTrue(self.post("infer", TEXT, key="once")["output_expired"])
        self.admin_call("checkpoint")
        with contextlib.closing(sqlite3.connect(next(self.dir.glob("*.backup.*")))) as db:
            self.assertEqual(db.execute("SELECT ctx,result,summary FROM tasks").fetchone(), (None,None,None))
            self.assertEqual(db.execute("SELECT count(*) FROM receipts").fetchone()[0],0)
            self.assertEqual(db.execute("SELECT sum(amount) FROM ledger").fetchone()[0],5)
            self.assertNotIn(TEXT["input"], "\n".join(db.iterdump()))
        self.kill()
        with contextlib.closing(sqlite3.connect(self.cfg["storage"]["path"])) as db:
            self.assertEqual(db.execute("SELECT ctx,result,summary FROM tasks").fetchone(), (None,None,None))

    def test_v2_http_tokenizer_and_schema(self):
        calls = []

        class Provider(http.server.BaseHTTPRequestHandler):
            def do_HEAD(self):
                self.send_response(200)
                self.end_headers()

            def do_POST(self):
                payload = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                calls.append((self.path, payload))
                if self.path == "/count":
                    answer = {"tokens": 120}
                else:
                    content = {"records": [{"score": 5}, {"score": 9}], "label": "other",
                               "extra": {"custom": [1, 2]}}
                    if len(calls) > 3:
                        content["records"][1]["score"] = 20
                    answer = {"choices": [{"message": {"content": json.dumps(content)},
                                           "finish_reason": "stop"}],
                              "usage": {"prompt_tokens": 120, "completion_tokens": 25}}
                data = json.dumps(answer).encode()
                self.send_response(200)
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Provider)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        self.addCleanup(server.server_close)
        self.addCleanup(server.shutdown)
        base = f"http://127.0.0.1:{server.server_port}"
        self.cfg["mode"] = "live"
        self.cfg["billing"]["cloud_allowed_hosts"] = ["127.0.0.1"]
        model = self.cfg["models"]["L1"]
        model["capabilities"]["native_schema"] = True
        model.update(provider="gpu", endpoint=base+"/chat",
                     tokenizer={"type": "external", "endpoint": base+"/count", "overhead": 0})
        self.start()
        req = dict(TEXT, input="中文"*700, output={"mode":"structured","schema":SCHEMA},
                   compute={"maximum_tier":"L1"}, read_set={"private":"secret"})
        self.assertEqual(self.post("inference/estimate", req)["estimated_input_tokens"], 120)
        self.assertEqual([p for p,_ in calls], ["/count"])
        out = self.post("infer", req)
        self.assertEqual(out["output"]["extra"], {"custom":[1,2]})
        self.assertEqual(calls[1][1], calls[2][1])
        self.assertNotIn("secret", json.dumps(calls))
        self.assertEqual(calls[2][1]["response_format"]["json_schema"]["schema"], SCHEMA)
        self.assertEqual(self.post("infer", req)["state"], "Failed")

    def test_zero_retention_and_unknown(self):
        self.cfg["retention"]["inference_output"] = 0
        self.start()
        self.assertEqual(self.post("infer", TEXT, key="temp")["output"], TEXT["input"])
        self.assertTrue(self.get("requests/temp")["output_expired"])
        self.assertTrue(self.post("infer", TEXT, key="temp")["output_expired"])
        self.cfg["mock"]["fault"] = "timeout"
        self.cfg["billing"]["daily_micro_usd"]["task"] = 100
        self.cfg["models"]["L1"]["flat_micro_usd"] = 5
        self.start()
        response = self.post("infer", dict(TEXT, execution={"max_attempts":2}))
        self.assertEqual((response["state"],response["attempt"]),("Unknown",1))

    @unittest.skipUnless(shutil.which("node"), "Node required")
    def test_A18_A19(self):
        secret = ROOT / "examples/demo.secret.json"
        self.cfg["interface"]["credential_file"] = str(secret)
        url = f"http://127.0.0.1:{self.app}"
        for _ in range(2):
            self.start()
            data = subprocess.check_output(["node","examples/demo.mjs",url], cwd=ROOT,timeout=20)
            self.assertIn(b"equipment-demo inspect", data)
            self.assertIn(b"abstract-demo Review Cellular automata", data)
        token = self.dir / "client-token"
        token.write_text(json.loads(secret.read_text())["clients"]["demo"])
        bench = old.SERVER.with_name("runtime-bench"+old.SERVER.suffix)
        data = subprocess.check_output([bench,url,token,"5","5","2","v2"], timeout=20)
        self.assertEqual(data.count(b"Completed"),5)

    def test_A15(self):
        self.cfg["scheduler"]["namespace_queue_limit"] = 1
        self.cfg["mock"]["mean_service_ms"] = 500
        self.start()
        with concurrent.futures.ThreadPoolExecutor(1) as pool:
            first = pool.submit(self.post, "infer", TEXT, key="one")
            for _ in range(50):
                if self.metrics()["runtime_inference_total"] != "0":
                    break
                time.sleep(.01)
            self.post("infer", TEXT, key="two", status=429)
            self.assertEqual(first.result()["state"], "Completed")
        self.assertEqual(self.post("infer", TEXT, key="two")["state"], "Completed")

    def test_batch_cancel_restart(self):
        self.cfg["mock"]["mean_service_ms"] = 1000
        self.start()
        c = http.client.HTTPConnection("127.0.0.1", self.app, timeout=4)
        self.addCleanup(c.close)
        batch = [{"request_id": f"job-{i}", "request": TEXT} for i in range(2)]
        c.request("POST", "/v2/infer:batch", json.dumps({"items": batch}), {"Authorization":"Bearer "+old.A, "Prefer":"respond-async"})
        self.assertEqual(len(json.loads(c.getresponse().read())["items"]),2)
        time.sleep(.1)
        self.assertEqual(self.post("requests/job-0:cancel")["state"], "Cancelled")
        self.start()
        self.assertEqual(self.get("requests/job-1")["state"], "Unknown")
        self.assertEqual(self.post("infer", TEXT, key="job-1")["state"], "Unknown")

if __name__ == "__main__":
    unittest.main(verbosity=2)
