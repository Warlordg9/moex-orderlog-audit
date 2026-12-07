"""Check the lifecycle report against the hand-derived teaching fixture."""
import csv
import json
import resource
from pathlib import Path
import subprocess
import sys
import tempfile

olv, lifecycle, fixtures = sys.argv[1:]


def rows(path):
    with path.open(newline="") as stream:
        return list(csv.DictReader(stream))


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    audit, report = root / "audit", root / "report"
    subprocess.run([olv, fixtures + "/sample_orderlog.csv", "--instruments",
                    fixtures + "/sample_instruments.csv", "--out", audit], check=True)
    source = audit / "events.csv"
    command = [lifecycle, source, "--out", report]
    subprocess.run(command, check=True)
    data = rows(report / "order_lifecycles.csv")
    keys = ("seccode", "order_no", "start_no", "end_no", "initial_volume", "filled_volume",
            "cancelled_volume", "remaining_volume", "status", "lifetime_ns", "repaired")
    assert [tuple(row[k] for k in keys) for row in data] == [
        ("SBER", "3", "3", "5", "3", "3", "0", "0", "filled", "0", "0"),
        ("SBER", "1", "1", "6", "10", "10", "0", "0", "filled", "3000000", "1"),
        ("SBER", "2", "2", "9", "5", "3", "2", "0", "partially_filled_then_cancelled",
         "5000000", "0"),
        ("GAZP", "11", "11", "", "4", "0", "0", "4", "open_at_end", "", "0"),
    ]
    assert [(r["line"], r["no"], r["start_no"], r["outcome"])
            for r in rows(report / "lifecycle_diagnostics.csv")] == [
        ("8", "6", "1", "repair"), ("9", "7", "", "quarantine"),
        ("10", "8", "2", "reject"), ("12", "", "", "parse_error"),
    ]
    diagnostics = rows(report / "lifecycle_diagnostics.csv")
    assert [(r["flags"], r["reason"]) for r in diagnostics] == [
        ("overfill", ""), ("unknown_order", ""), ("duplicate_order", ""), ("", "off_grid_price")]
    assert all(int(r["initial_volume"]) == sum(int(r[k]) for k in
               ("filled_volume", "cancelled_volume", "remaining_volume")) for r in data)
    assert subprocess.run(command, capture_output=True).returncode != 0

    records = rows(source)
    replacement = root / "edited.csv"

    def write(records_to_write):
        with replacement.open("w", newline="", encoding="utf-8-sig") as out:
            writer = csv.DictWriter(out, fieldnames=records[0].keys())
            writer.writeheader()
            writer.writerows(records_to_write)

    records[9]["raw"] += '\r\ncomma and "quotes"'
    write(records)
    converted = root / "converted"
    subprocess.run([lifecycle, replacement, "--out", converted], check=True)
    for path in report.iterdir():
        assert path.read_bytes() == (converted / path.name).read_bytes()

    # Reorder columns; quote a diagnostic field that survives into the output.
    edited = records.copy()
    reason = 'detail, "quoted"\r\nsecond physical line'
    edited[9] = dict(records[9], reason=reason)
    with replacement.open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=list(reversed(edited[0])))
        writer.writeheader()
        writer.writerows(edited)
    replacement.write_bytes(replacement.read_bytes()[:-2])
    reordered = root / "reordered"
    subprocess.run([lifecycle, replacement, "--out", reordered], check=True)
    assert rows(reordered / "lifecycle_diagnostics.csv")[-1]["reason"] == reason
    assert rows(reordered / "order_lifecycles.csv") == data

    extra = [
        dict(records[0], line="14", no="12", time_ns="500", price_ticks="0"),
        dict(records[0], line="15", no="13", time_ns="400", price_ticks="0", action="0",
             outcome="repair", volume="1", flags="cancel_residual_mismatch"),
    ]
    write(records + extra)
    reused = root / "reused"
    subprocess.run([lifecycle, replacement, "--out", reused], check=True)
    row = next(r for r in rows(reused / "order_lifecycles.csv") if r["start_no"] == "12")
    assert tuple(row[k] for k in ("status", "time_anomaly", "lifetime_ns", "cancelled_volume",
                                  "remaining_volume")) == ("cancelled", "1", "", "10", "0")

    for index, overrides in [
        (0, {"action": "2"}), (0, {"outcome": "unknown"}), (0, {"action": "7"}),
        (0, {"side": ""}), (1, {"no": "1"}), (7, {"outcome": "pass", "applied_volume": "1"}),
        (5, {"applied_volume": "11"}), (8, {"applied_volume": "1"}),
    ]:
        broken = records.copy()
        broken[index] = dict(records[index], **overrides)
        write(broken)
        failed = root / "failed"
        result = subprocess.run([lifecycle, replacement, "--out", failed], capture_output=True)
        assert result.returncode and not failed.exists(), result
        assert ("line " + records[index]["line"] + ":").encode() in result.stderr, result.stderr
        assert not list(root.glob(".olv-lifecycle.partial.*"))

    shared = root / "shared"
    competitors = [subprocess.Popen([lifecycle, source, "--out", shared],
                                    stderr=subprocess.DEVNULL) for _ in range(2)]
    statuses = [proc.wait(timeout=10) for proc in competitors]
    assert sorted(statuses) == [0, 1]
    assert (shared / "order_lifecycles.csv").read_bytes() == (report / "order_lifecycles.csv").read_bytes()
    assert not list(root.glob(".olv-lifecycle.partial.*"))

    # An empty day still publishes both headers. Existing destinations survive intact.
    write([])
    empty = root / "empty"
    subprocess.run([lifecycle, replacement, "--out", empty], check=True)
    for path in report.iterdir():
        assert (empty / path.name).read_bytes() == path.read_bytes().splitlines(True)[0]
    occupied = root / "occupied"
    occupied.mkdir()
    assert subprocess.run([lifecycle, source, "--out", occupied], capture_output=True).returncode
    assert not list(occupied.iterdir())

    limited = root / "limited"
    failure = subprocess.run([lifecycle, source, "--out", limited], capture_output=True,
                             preexec_fn=lambda: resource.setrlimit(resource.RLIMIT_FSIZE, (64, 64)))
    assert failure.returncode > 0 and failure.stderr and not limited.exists()
    assert not list(root.glob(".olv-lifecycle.partial.*"))

    # Two simultaneous orders with the same ID in different instruments.
    market = dict(records[0], price_ticks="0", order_no="9007199254740993")
    second = dict(market, no="2", line="4", seccode="GAZP", side="S")
    write([market, second,
           dict(market, line="5", no="3", action="2", applied_volume="2"),
           dict(market, line="6", no="4", action="2", applied_volume="3"),
           dict(market, line="7", no="5", action="0", outcome="repair", applied_volume="5",
                volume="15", flags="volume_clamped")])
    separate = root / "separate"
    subprocess.run([lifecycle, replacement, "--out", separate], check=True)
    first, second = rows(separate / "order_lifecycles.csv")
    assert (first["filled_volume"], first["cancelled_volume"], first["repaired"]) == ("5", "5", "1")
    assert (second["remaining_volume"], second["price_ticks"], second["side"]) == ("10", "0", "S")
    assert first["order_no"] == second["order_no"] == market["order_no"]

    for field, value, index in [("time_ns", "86400000000000", 0), ("order_no", "0", 0),
                                ("applied_volume", "0", 0), ("applied_volume", "1", 6),
                                ("reason", "", 9), ("no", "9223372036854775808", 0),
                                ("line", "", 0)]:
        write([dict(rec, **{field: value}) if i == index else rec for i, rec in enumerate(records)])
        failure = subprocess.run([lifecycle, replacement, "--out", limited], capture_output=True)
        assert failure.returncode and not limited.exists()
        assert b"line" in failure.stderr

    for malformed in (b'line,"unclosed', b'line,no,no\n',
                      source.read_bytes().splitlines(True)[0] + b'13,"unclosed',
                      source.read_bytes().splitlines(True)[0] + b'13,5\n'):
        replacement.write_bytes(malformed)
        failure = subprocess.run([lifecycle, replacement, "--out", limited], capture_output=True)
        assert failure.returncode and b"line" in failure.stderr and not limited.exists()

    # Build an independent raw-stream replay and deliberately falsify per-order volumes.
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
    from verify_reference_day import LifecycleOracle, ReferenceBook, check_diagnostics

    quality = json.loads((audit / "quality_report.json").read_text())
    assert check_diagnostics(report / "lifecycle_diagnostics.csv", quality) == 4
    raw = root / "day.csv"
    raw.write_text("NO,SECCODE,BUYSELL,TIME,ORDERNO,ACTION,PRICE,VOLUME,TRADENO,TRADEPRICE\n"
                   "1,SBER,B,100000000,31,1,1.00,9,,\n"
                   "2,SBER,B,100000001,32,1,1.00,9,,\n"
                   "3,SBER,B,100000002,31,2,1.00,2,101,1.00\n"
                   "4,SBER,B,100000003,32,2,1.00,5,102,1.00\n")
    model_report, life_report = root / "model", root / "life"
    subprocess.run([olv, raw, "--step", "0.01", "--out", model_report], check=True)
    subprocess.run([lifecycle, model_report / "events.csv", "--out", life_report], check=True)
    reference = rows(raw)
    histories = rows(life_report / "order_lifecycles.csv")
    last = rows(model_report / "best_quotes.csv")[-1]
    quote = tuple(last[k] for k in ("bid_ticks", "bid_volume", "ask_ticks", "ask_volume"))

    def verify_histories():
        oracle, model = LifecycleOracle(iter(histories)), ReferenceBook()
        for line, event in enumerate(reference, start=2):
            oracle.apply(event, *model.apply(event), line)
        return oracle.finish(model, "SBER", quote)

    assert verify_histories()["filled_by_side"] == {"B": 7}
    for history, delta in zip(histories, (1, -1)):
        history["filled_volume"] = str(int(history["filled_volume"]) + delta)
        history["remaining_volume"] = str(int(history["remaining_volume"]) - delta)
    try:
        verify_histories()
    except ValueError as error:
        assert "filled_volume" in str(error) and "31" in str(error)
    else:
        raise AssertionError("offsetting per-order errors escaped detection")
