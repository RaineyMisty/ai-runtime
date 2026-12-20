"""Summarize retained raw simulator runs. Never mixes these with HTTP samples."""
import csv
import math
from pathlib import Path
from statistics import mean

base = Path(__file__).parent / "results"
rows = {}
for path in sorted(base.glob("*.csv")):
    with path.open(encoding="utf-8-sig") as handle:
        data = list(csv.DictReader(handle))
    rows[path.stem] = data
    assert [int(r["seed"]) for r in data] == list(range(42, 72))
    for r in data:
        assert int(r["arrivals"]) == sum(int(r[k]) for k in ("completed", "expired", "rejected"))
    print(path.stem, *(f"{k}={mean(float(r[k]) for r in data):.6f}"
          for k in ("arrivals", "expired", "rejected", "p99_wait_s", "L1_util")))

for key in ("slots8", "slots12", "fixed40", "independent40"):
    for group, count, interval in zip("SABCDE", (12, 68, 320, 1100, 2500, 6000),
                                      (60, 600, 3600, 21600, 86400, 259200)):
        if key == "independent40":
            count += {"S": 28, "E": -28}.get(group, 0)
        expected = 30 * 7 * 86400 * count / interval
        observed = sum(int(r[group]) for r in rows[key])
        assert abs(observed - expected) < 5 * math.sqrt(expected), (key, group)
for key in ("slots12", "fixed40"):
    assert [r["arrivals"] for r in rows["slots8"]] == [r["arrivals"] for r in rows[key]]
