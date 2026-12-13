#!/usr/bin/env python3
"""Reconcile observed committed rows with ordered arrival outcomes, offline."""

import argparse
import csv
import json
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from write_contract import receipt_units  # noqa: E402


def rows(stream, header):
    reader = csv.reader(stream, strict=True)
    if next(reader, None) != list(header):
        raise ValueError(f"expected columns {','.join(header)}")
    last = -1
    for row in reader:
        if len(row) != len(header):
            raise ValueError("unexpected number of fields")
        raw, *rest = row
        if not raw.isascii() or not raw.isdecimal() or len(raw) > 8:
            raise ValueError("invalid key")
        key = int(raw)
        if str(key) != raw or not last < key < 50_000_000:
            raise ValueError("expected unique ascending measured keys")
        last = key
        yield key, rest


def reconcile(planned, observed):
    states = rows(planned, ("id", "outcome"))
    db = rows(observed, ("id", "receipt_units", "audit_units"))
    record = next(db, None)
    counts = dict(verified_arrivals=0, confirmed=0, absent=0, uncertain=0,
                  uncertain_committed=0, uncertain_absent=0)
    for key, (state,) in states:
        if state not in ("confirmed", "absent", "uncertain"):
            raise ValueError(f"unrecognized outcome for {key}")
        if record is not None and record[0] < key:
            raise ValueError(f"unexplained committed key {record[0]}")
        written = record is not None and record[0] == key
        if written:
            expected = str(receipt_units(key))
            if record[1] != [expected, expected]:
                raise ValueError(f"partial or wrong committed rows for {key}")
            record = next(db, None)
        if (state == "confirmed" and not written) or (state == "absent" and written):
            raise ValueError(f"commit state mismatch for {key}: {state}")
        counts["verified_arrivals"] += 1
        counts[state] += 1
        if state == "uncertain":
            counts["uncertain_committed" if written else "uncertain_absent"] += 1
    if record is not None:
        raise ValueError(f"unexplained committed key {record[0]}")
    if not counts["verified_arrivals"]:
        raise ValueError("no arrivals to reconcile")
    return dict(eligible=True, **counts)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--arrivals", required=True, type=Path)
    p.add_argument("--observed", required=True, type=Path)
    p.add_argument("--output", required=True, type=Path)
    args = p.parse_args()
    try:
        with args.arrivals.open(newline="", encoding="utf-8") as planned:
            with args.observed.open(newline="", encoding="utf-8") as observed:
                result = reconcile(planned, observed)
        with args.output.open("x", encoding="utf-8") as output:
            json.dump(result, output, indent=2)
            output.write("\n")
    except (OSError, ValueError, csv.Error) as error:
        print(f"W7 reconciliation failed: {error}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
