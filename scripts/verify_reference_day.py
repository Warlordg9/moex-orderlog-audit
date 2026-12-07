#!/usr/bin/env python3
"""Check all fills against raw data, then reconcile minute bars with independent ISS data."""
import argparse
import csv
import hashlib
import heapq
import json
import sys
from collections import Counter
from decimal import Decimal
from itertools import zip_longest
from pathlib import Path

from prepare_reference_day import MANIFEST, open_url, verify


def check(ok, message):
    if not ok:
        raise ValueError(message)


def cents(value):
    scaled = Decimal(value) * 100
    check(scaled == scaled.to_integral_value(), f"off-cent price {value}")
    return int(scaled)


def rub(kopecks):
    return format(Decimal(kopecks) / 100, ".2f")


def fetch_table(url, table):
    with open_url(url) as response:
        payload = json.load(response, parse_float=Decimal)[table]
    return [dict(zip(payload["columns"], row)) for row in payload["data"]]


def fingerprint(bars):
    h = hashlib.sha256()
    for minute, bar in sorted(bars.items()):
        h.update((",".join(map(str, [minute, *bar])) + "\n").encode())
    return h.hexdigest()


def read_iss(info):
    minutes = {}
    start = 0
    while True:
        rows = fetch_table(info["candles_url"] + f"&start={start}", "candles")
        if not rows:
            break
        for row in rows:
            minute = row["begin"][11:16].replace(":", "")
            check(minute not in minutes, f"duplicate ISS bar {minute}")
            # ISS presents value as binary float; round its textual representation to a kopeck.
            amount = int((Decimal(row["value"]) * 100).to_integral_value())
            prices = [cents(row[k]) for k in ("open", "high", "low", "close")]
            minutes[minute] = prices + [int(row["volume"]), amount]
        start += len(rows)
    daily = fetch_table(info["daily_url"], "history")
    check(len(daily) == 1, "expected one TQBR daily record")
    row = daily[0]
    check(row["BOARDID"] == "TQBR" and row["SECID"] == "SBER" and
          row["TRADEDATE"] == "2014-09-01", "wrong ISS daily record")
    daily_summary = {k: rub(cents(row[k.upper()])) for k in ("open", "high", "low", "close")}
    daily_summary.update(count=int(row["NUMTRADES"]), volume=int(row["VOLUME"]),
                         value_rub=rub(cents(row["VALUE"])))
    return minutes, daily_summary


class ReferenceBook:
    """Independent Python model of the documented single-instrument replay policy."""

    def __init__(self):
        self.orders = {}
        self.volumes = {"B": {}, "S": {}}
        self.prices = {"B": [], "S": []}

    def apply(self, row):
        side, order, action = row["BUYSELL"], row["ORDERNO"], row["ACTION"]
        volume, price = int(row["VOLUME"]), cents(row["PRICE"])
        if action == "1":
            check(order not in self.orders and volume > 0, f"invalid input add {row['NO']}")
            self.orders[order] = (side, price, volume)
            delta, applied, outcome = volume, volume, "pass"
        else:
            order_side, order_price, remaining = self.orders[order]
            check((side, price) == (order_side, order_price), f"order identity changed {row['NO']}")
            applied = remaining if action == "0" else min(volume, remaining)
            outcome = "pass" if applied == volume else "repair"
            delta = -applied
            if remaining == applied:
                del self.orders[order]
            else:
                self.orders[order] = (side, price, remaining - applied)
        if price:
            levels = self.volumes[side]
            before = levels.get(price, 0)
            after = before + delta
            check(after >= 0, f"negative level after {row['NO']}")
            if before == 0:
                heapq.heappush(self.prices[side], -price if side == "B" else price)
            if after == 0:
                del levels[price]
            else:
                levels[price] = after
        return outcome, applied

    def top(self, side):
        prices, levels = self.prices[side], self.volumes[side]
        while prices:
            price = abs(prices[0])
            if price in levels:
                return str(price), str(levels[price])
            heapq.heappop(prices)
        return "", ""


def time_ns(value):
    """Convert the exchange clock in the pinned source to integer nanoseconds."""
    precision = 3 if len(value) in (8, 9) else 6
    clock, fraction = value[:-precision].zfill(6), value[-precision:]
    hours, minutes, seconds = (int(clock[i:i + 2]) for i in (0, 2, 4))
    return (hours * 3600 + minutes * 60 + seconds) * 10**9 + int(fraction) * 10**(9 - precision)


class LifecycleOracle:
    """Compare histories in closure order using only raw rows and model decisions."""

    def __init__(self, rows):
        self.rows = rows
        self.active = {}
        self.histories = 0
        self.expected_fills = Counter()
        self.actual_fills = Counter()

    def compare(self, history, line, end_no="", end_time=""):
        remaining = history["initial_volume"] - history["filled_volume"] - history["cancelled_volume"]
        status = "open_at_end"
        if end_no:
            if history["cancelled_volume"]:
                status = "partially_filled_then_cancelled" if history["filled_volume"] else "cancelled"
            else:
                status = "filled"
        elapsed = int(end_time) - history["start_time_ns"] if end_no else None
        expected = dict(history, end_no=end_no, end_time_ns=end_time, remaining_volume=remaining,
                        status=status, lifetime_ns="" if elapsed is None or elapsed < 0 else elapsed,
                        time_anomaly=int(elapsed is not None and elapsed < 0))
        actual = next(self.rows, None)
        key = tuple(history[k] for k in ("seccode", "order_no", "start_no"))
        check(actual is not None, f"line {line}: missing lifecycle {key}")
        for field, value in expected.items():
            check(actual.get(field) == str(value),
                  f"line {line}: lifecycle {key}, {field}: expected {value}, got {actual.get(field)}")
        self.histories += 1
        self.expected_fills[history["side"]] += history["filled_volume"]
        self.actual_fills[actual["side"]] += int(actual["filled_volume"])
        return actual

    def apply(self, raw, outcome, applied, line):
        key = raw["SECCODE"], raw["ORDERNO"]
        action = raw["ACTION"]
        if action == "1":
            self.active[key] = (line, dict(seccode=key[0], order_no=key[1], start_no=raw["NO"],
                                         start_time_ns=time_ns(raw["TIME"]), side=raw["BUYSELL"],
                                         price_ticks=cents(raw["PRICE"]), initial_volume=applied,
                                         filled_volume=0, cancelled_volume=0, repaired=int(outcome == "repair")))
            return
        _, history = self.active[key]
        field = "filled_volume" if action == "2" else "cancelled_volume"
        history[field] += applied
        history["repaired"] |= int(outcome == "repair")
        if history["initial_volume"] == history["filled_volume"] + history["cancelled_volume"]:
            self.compare(history, line, raw["NO"], str(time_ns(raw["TIME"])))
            del self.active[key]

    def finish(self, model, seccode, last_quote):
        check(set(self.active) == {(seccode, order) for order in model.orders},
              "final live order keys differ from reference book")
        levels = {"B": Counter(), "S": Counter()}
        for key, (line, history) in sorted(self.active.items(), key=lambda item: int(item[1][1]["start_no"])):
            side, price, remaining = model.orders[key[1]]
            actual = self.compare(history, line)
            check((history["side"], history["price_ticks"],
                   history["initial_volume"] - history["filled_volume"]) == (side, price, remaining),
                  f"line {line}: final order differs from reference book")
            if int(actual["price_ticks"]):
                levels[actual["side"]][int(actual["price_ticks"])] += int(actual["remaining_volume"])
        observed_top = ()
        for side, best in (("B", max), ("S", min)):
            book = levels[side]
            price = best(book) if book else None
            quote = (str(price), str(book[price])) if price is not None else ("", "")
            observed_top += quote
            check(quote == model.top(side), f"final {side} differs from reference top of book")
        check(observed_top == last_quote, "open lifecycle levels differ from last exported quote")
        check(next(self.rows, None) is None, "unexpected extra lifecycle row")
        check(self.expected_fills == self.actual_fills, "aggregate filled volumes differ by side")
        return {"histories_checked": self.histories, "open_orders_checked": len(self.active),
                "filled_by_side": dict(self.actual_fills)}


def check_diagnostics(path, quality):
    expected = Counter()
    for ticker, counts in quality["instruments"].items():
        for outcome in ("repair", "quarantine", "reject"):
            if counts[outcome]:
                expected[ticker, outcome] = counts[outcome]
    if quality["parse_errors"]:
        expected["", "parse_error"] = quality["parse_errors"]
    observed = Counter()
    with path.open(newline="") as stream:
        for row in csv.DictReader(stream):
            outcome = row["outcome"]
            key = ("" if outcome == "parse_error" else row["seccode"], outcome)
            observed[key] += 1
            check(observed[key] <= expected[key], f"line {row['line']}: excess diagnostic {key}")
    check(observed == expected, f"missing diagnostics: {expected - observed}")
    return sum(observed.values())


def audit(raw_path, report_dir, manifest, refresh_iss, lifecycle=None):
    session, iss = manifest["session"], manifest["iss"]
    verify(raw_path, session["csv_sha256"])
    trades, bars = {}, {}
    actions, outcomes = Counter(), Counter()
    quality = json.loads((report_dir / "quality_report.json").read_text())
    model = ReferenceBook()
    if lifecycle:
        required_manifest = {"sha256": session["csv_sha256"], "data_rows": session["records"]}
        check(quality["input_manifest"] == required_manifest, "invalid audit input manifest")
        expected_meta = {"date": session["date"], "board": session["board"],
                         "price_step": session["price_step_rub"], "volume_unit": session["volume_unit"]}
        check(quality["metadata"] == {session["seccode"]: expected_meta}, "invalid audit metadata")
    with raw_path.open(newline="") as raw_file, (report_dir / "events.csv").open(newline="") as out, \
            (report_dir / "best_quotes.csv").open(newline="") as quote_file:
        source, events, quotes = map(csv.DictReader, (raw_file, out, quote_file))
        for line, (raw, event, quote) in enumerate(zip_longest(source, events, quotes), start=2):
            check(raw is not None and event is not None and quote is not None,
                  f"row count mismatch at {line}")
            check(str(line) == event["line"] and raw["NO"] == event["no"] and
                  raw["ACTION"] == event["action"] and raw["SECCODE"] == event["seccode"],
                  f"event identity mismatch at {line}")
            outcome, applied = model.apply(raw)
            check(outcome == event["outcome"] and applied == int(event["applied_volume"]),
                  f"line {line}, NO {raw['NO']}: expected {outcome}/{applied}, "
                  f"got {event['outcome']}/{event['applied_volume']}")
            if lifecycle:
                lifecycle.apply(raw, outcome, applied, line)
            actual_quote = tuple(quote[k] for k in ("bid_ticks", "bid_volume", "ask_ticks", "ask_volume"))
            check(quote["line"] == event["line"] and quote["no"] == raw["NO"] and
                  quote["seccode"] == raw["SECCODE"] and
                  actual_quote == model.top("B") + model.top("S"), f"quote differs at {line}")
            actions[raw["ACTION"]] += 1
            outcomes[event["outcome"]] += 1
            if raw["ACTION"] != "2":
                continue
            px, volume = cents(raw["TRADEPRICE"]), int(raw["VOLUME"])
            side, key, minute = raw["BUYSELL"], raw["TRADENO"], raw["TIME"].zfill(9)[:4]
            check(event["trade_no"] == key and int(event["trade_price_ticks"]) == px and
                  int(event["volume"]) == volume and event["order_no"] == raw["ORDERNO"] and
                  event["side"] == side, f"trade leg mismatch for raw record {raw['NO']}")
            if key in trades:
                first_price, first_volume, first_minute, first_side = trades[key]
                check(first_side in ("B","S") and first_side != side and
                      (first_price, first_volume, first_minute) == (px, volume, minute),
                      f"conflicting or extra trade leg for {key}")
                trades[key] = (px, volume, minute, "both")
                continue
            trades[key] = (px, volume, minute, side)
            bar = bars.setdefault(minute, [px, px, px, px, 0, 0])  # OHLC, shares, kopecks
            bar[1], bar[2], bar[3] = max(bar[1], px), min(bar[2], px), px
            bar[4] += volume
            bar[5] += px * volume
    check(all(leg[-1] == "both" for leg in trades.values()), "trade leg missing")
    check(actions == {"0":session["cancels"], "1":session["adds"], "2":session["fills"]},
          "unexpected action counts")
    check(quality["parsed"] == session["records"] == sum(actions.values()) and
          quality["parse_errors"] == 0, "source coverage mismatch")
    stats = quality["instruments"][session["seccode"]]
    check(all(outcomes[k] == stats[k] for k in ("pass","repair","reject","quarantine")),
          "report outcome counts differ from the exported event stream")
    if refresh_iss:
        remote, daily = read_iss(iss)
        check(remote == bars, "MOEX ISS minute candles differ from raw trade reconstruction")
        check(daily == iss["daily"], "daily ISS record has changed; audit its scope")
    digest = fingerprint(bars)
    check(len(bars) == iss["minute_bar_count"] and digest == iss["minute_bar_sha256"],
          "minute candles do not match the pinned independent ISS reference")
    keys = sorted(bars)
    book = validate_opening_quotes(report_dir / "best_quotes.csv")
    volume = sum(b[4] for b in bars.values())
    amount = sum(b[5] for b in bars.values())
    result = {"raw_events":sum(actions.values()), "fill_legs":actions["2"],
            "unique_trades":len(trades), "volume_shares":volume, "value_rub":rub(amount),
            "open":rub(bars[keys[0]][0]), "high":rub(max(b[1] for b in bars.values())),
            "low":rub(min(b[2] for b in bars.values())), "close":rub(bars[keys[-1]][3]),
            "iss_minutes_matched":len(bars), "minute_bar_sha256":digest,
            "daily_iss_minus_orderlog":{"unique_trades":iss["daily"]["count"] - len(trades),
                                        "shares":iss["daily"]["volume"] - volume,
                                        "value_rub":rub(cents(iss["daily"]["value_rub"]) - amount)},
            "opening_quotes_checked_by_hand":book, "quotes_checked":sum(actions.values()),
            "outcomes":dict(outcomes)}
    if lifecycle:
        check(outcomes == {"pass": 2_510_527, "repair": 690}, "unexpected pinned-day outcomes")
        result["lifecycle"] = lifecycle.finish(model, session["seccode"], actual_quote)
        result["source_sha256"] = session["csv_sha256"]
    return result


def validate_opening_quotes(path):
    # Hand-derived from the first eight SBER records. All are new limit orders.
    expected = [(2,"","",7418,1500), (3,"","",7418,1500),
                (33,7316,500,7418,1500), (57,7316,500,7418,1500),
                (83,7316,500,7418,1500), (84,7316,500,7418,1500),
                (85,7316,500,7400,50), (86,7316,500,7360,40)]
    keys = ("no","bid_ticks","bid_volume","ask_ticks","ask_volume")
    with path.open(newline="") as stream:
        rows = csv.DictReader(stream)
        for want in expected:
            row = next(rows, None)
            check(row is not None and [row[k] for k in keys] == [str(v) for v in want],
                  f"unexpected opening quote after record {want[0]}")
    return len(expected)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("raw", type=Path)
    parser.add_argument("report", type=Path)
    parser.add_argument("--refresh-iss", action="store_true", help="compare all minute bars to the live ISS archive")
    parser.add_argument("--lifecycles", type=Path, help="compare order_lifecycles.csv")
    args = parser.parse_args()
    manifest = json.loads(MANIFEST.read_text())
    if args.lifecycles:
        quality = json.loads((args.report / "quality_report.json").read_text())
        count = check_diagnostics(args.lifecycles.with_name("lifecycle_diagnostics.csv"), quality)
        with args.lifecycles.open(newline="") as stream:
            result = audit(args.raw, args.report, manifest, args.refresh_iss,
                           LifecycleOracle(csv.DictReader(stream)))
        result["lifecycle"]["diagnostics_checked"] = count
    else:
        result = audit(args.raw, args.report, manifest, args.refresh_iss)
    print(json.dumps(result, indent=2, sort_keys=True))


if __name__ == "__main__":
    try:
        main()
    except (ValueError, KeyError, OSError, csv.Error) as exc:
        sys.exit(str(exc))
