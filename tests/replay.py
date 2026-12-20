import csv
import io
import pathlib
import subprocess
import sys

root = pathlib.Path(__file__).resolve().parents[1]
for name in ("runtime.json", "runtime-capacity.json", "simulation.json"):
    cmd = [sys.argv[1], root / "configs" / name, "2", "7"]
    first = subprocess.check_output(cmd)
    assert first == subprocess.check_output(cmd)
    rows = list(csv.DictReader(io.StringIO(first.decode())))
    assert len(rows) == 2 and rows[0]["dispatch_hash"] != rows[1]["dispatch_hash"]
    for row in rows:
        assert int(row["arrivals"]) == sum(int(row[k]) for k in ("completed", "expired", "rejected"))
