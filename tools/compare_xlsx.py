"""Golden test: compare two .xlsx workbooks cell by cell (string equality).

Usage:
    python tools/compare_xlsx.py <expected.xlsx> <actual.xlsx>
Exit code 0 when identical, 1 when any cell differs.
"""
import sys

import openpyxl


def load(path):
    ws = openpyxl.load_workbook(path).active
    rows = []
    for row in ws.iter_rows(values_only=True):
        rows.append(["" if v is None else str(v) for v in row])
    return rows


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    expected = load(sys.argv[1])
    actual = load(sys.argv[2])
    nr = max(len(expected), len(actual))
    nc = max((len(r) for r in expected + actual), default=0)

    bad = 0
    for r in range(nr):
        for c in range(nc):
            ev = expected[r][c] if r < len(expected) and c < len(expected[r]) else ""
            av = actual[r][c] if r < len(actual) and c < len(actual[r]) else ""
            if ev != av:
                bad += 1
                print(f"[{r + 1},{c + 1}] expected={ev!r} actual={av!r}")
    print(f"{nr} rows x {nc} cols, {bad} mismatched cell(s)")
    return 0 if bad == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
