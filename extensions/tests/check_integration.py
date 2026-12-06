"""Exercise the public CLI, report contracts and failure publication."""
import csv
import hashlib
import json
import subprocess
import sys
import tempfile
from pathlib import Path

EXE, FIXTURES = map(Path, sys.argv[1:])
HEADER = "NO,SECCODE,BUYSELL,TIME,ORDERNO,ACTION,PRICE,VOLUME,TRADENO,TRADEPRICE\n"


def rows(report, filename):
    with (report / filename).open(newline="") as stream:
        return list(csv.DictReader(stream))


def run(source, out, *options, data=None, success=True):
    result = subprocess.run([EXE, source, "--out", out, *options], input=data,
                            capture_output=True)
    assert (result.returncode == 0) == success, (result.stdout, result.stderr)
    if not success:
        assert not list(out.parent.glob(".olv-research.partial.*"))
    return result


with tempfile.TemporaryDirectory() as name:
    root = Path(name)
    fixture = FIXTURES / "sample_orderlog.csv"
    instruments = FIXTURES / "sample_instruments.csv"
    first, second = root / "first", root / "second"
    opts = ("--instruments", instruments, "--source-id", "fixture", "--depth-every", "1")
    run(fixture, first, *opts)
    run("-", second, *opts, data=fixture.read_bytes())
    for path in first.rglob("*"):
        if path.is_file():
            assert path.read_bytes() == (second / path.relative_to(first)).read_bytes()
    features = {int(row["no"]): row for row in rows(first, "features.csv")}
    assert len(features) == 10
    assert features[2]["queue_imbalance"] == "0.333333333"
    assert features[3]["quote_state"] == "crossed"
    assert features[6]["outcome"] == "repair" and features[6]["ofi_bid"] == ""
    assert [r["kind"] for r in rows(first, "stream_diagnostics.csv")] == ["parse_error", "no_gap"]
    events = rows(first / "audit", "events.csv")
    assert len(events) == 11 and any(row["outcome"] == "reject" for row in events)

    selected = root / "selected.csv"
    source = (HEADER + "10,X,B,100000010,1,1,100,10,,\n"
              "11,Y,S,100000010,1,1,102,2,,\n"
              "12,X,S,100000011,2,1,102,20,,\n"
              "14,X,B,100000011,3,1,100,5,,\n"
              "15,Y,B,100000011,2,1,99,5,,\n"
              "16,X,S,100000009,4,1,103,3,,\n"
              "16,X,B,100000012,99,1,97,99,,\n"
              "17,X,B,100000012,5,1,99,8,,\n"
              "18,X,B,100000013,6,1,98,5,,\n")
    selected.write_text(source)
    manifest = root / "input.manifest"
    manifest.write_text(f"sha256={hashlib.sha256(source.encode()).hexdigest()}\ndata_rows=9\n")
    boundaries = root / "ends.csv"
    boundaries.write_text("SECCODE,END_NO\nX,14\nX,18\n")
    plain = root / "plain"
    run(selected, plain)
    output = root / "selected"
    run(selected, output, "--manifest", manifest, "--boundaries", boundaries, "--contiguous-no",
        "--depth-every", "100", "--bucket-ticks", "400", "--buckets", "2", "--sweep-qty", "22")
    regular = {int(row["no"]): row for row in rows(plain, "features.csv")}
    strict = {int(row["no"]): row for row in rows(output, "features.csv")}
    assert regular[14]["ofi_bid"] == "5" and regular[14]["elapsed_ns"] == "0"
    assert strict[14]["ofi_bid"] == "" and strict[14]["input_break"] == "1"
    assert strict[15]["input_break"] == "1"
    assert strict[16]["time_regression"] == "1"
    assert strict[17]["input_break"] == "1" and strict[17]["ofi_bid"] == ""
    assert strict[18]["ofi_bid"] == strict[18]["ofi_ask"] == "0"
    assert [r["no"] for r in strict.values() if r["confirmed_end"] == "1"] == ["14", "18"]
    depth = rows(output, "depth.csv")
    assert depth[0]["volume"] == "15" and depth[0]["near_ticks"] == "10000"
    deep = [r for r in depth if r["no"] == "18" and r["side"] == "B"]
    assert [(r["volume"], r["cumulative_volume"]) for r in deep] == [("15", "15"), ("13", "28")]
    sweeps = rows(output, "sweeps.csv")
    assert [r["no"] for r in sweeps] == ["18", "18"]
    assert sweeps[0]["filled"] == "22" and sweeps[0]["tick_notional"] == "224600"
    assert sweeps[1]["filled"] == "22" and sweeps[1]["tick_notional"] == "219300"
    counts = json.loads((output / "research_report.json").read_text())
    assert counts["gap_rows"] == counts["parse_errors"] == 1
    assert counts["instruments"]["X"]["ofi_rows"] == 1
    assert counts["instruments"]["X"]["depth_samples"] == 2

    prefix = root / "prefix"
    run("-", prefix, "--source-id", "prefix", data="".join(source.splitlines(True)[:6]).encode())
    observed = rows(prefix, "features.csv")
    assert observed == list(regular.values())[:len(observed)]

    rejected = root / "rejected"
    run("-", rejected, "--manifest", manifest, data=b"", success=False)
    assert not rejected.exists()
    run("-", rejected, "--boundaries", boundaries, data=b"", success=False)
    run(fixture, first, success=False)
    run(fixture, rejected, "--depth-every", "0", success=False)
    run(fixture, rejected, "--step", "0.01", "--instruments", instruments, success=False)
    empty = root / "empty"
    run("-", empty, data=b"")
    assert not rows(empty, "features.csv")
    assert json.loads((empty / "research_report.json").read_text())["instruments"] == {}

    # Same destination from two processes: exactly one atomically publishes.
    shared = root / "shared"
    command = [EXE, fixture, "--out", shared, "--audit-only"]
    children = [subprocess.Popen(command, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                for _ in range(2)]
    assert sorted(child.wait(timeout=10) for child in children) == [0, 1]
    assert {path.name for path in shared.iterdir()} == {"audit"}
    assert not list(root.glob(".olv-research.partial.*"))
