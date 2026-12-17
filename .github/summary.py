#!/usr/bin/env python3
"""Turn a test run's output into a short Markdown summary for the job page.

    summary.py TITLE OUTCOME < log >> "$GITHUB_STEP_SUMMARY"

The log is pro2call's own output, or `helm test --logs`, whose pods are
pro2call and the border test. OUTCOME is the test step's outcome (success,
failure, cancelled, skipped): the verdict is the test's exit status, the
rest only says where to look.
"""
import re
import sys

ICON = {"success": "✅", "failure": "❌", "cancelled": "⏹️", "skipped": "⏭️"}

# pro2call's end-of-run report
SUMMARY = re.compile(r"^== Summary: (\d+) / (\d+) subscriber")
IPSEC = re.compile(r"^\s+IPsec\s+(\d+) of (\d+) registration")
REGEVENT = re.compile(r"^== Reg-event — (\d+) confirmed / (\d+) subscribed")
CALLS = re.compile(r"^== Call setup — (\d+) answered / (\d+) attempted")
VARIANT = re.compile(r"^\s{3}\s*(\w+(?: \(\d+\))?)\s+(\d+) of (\d+) as expected")
FAILED = re.compile(r"^\s{3}(failed \d+ .*?)\s{2,}(\d+)$")
MOS = re.compile(r"^\s{3}MOS \(G\.107 estimate\)\s+p50 ([\d.]+)")
LOSS = re.compile(r"^\s{3}(?:down|up)link loss .*max ([\d.]+) %")
# Upper-case labels are pro2call's diagnoses: ONE-WAY AUDIO, SEND FAILURES, ...
ALARM = re.compile(r"^\s{3}([A-Z][A-Z0-9 /'-]*[A-Z])\s{2,}(.*)")
# the border test
BORDER = re.compile(r"^== (\d+) passed, (\d+) failed")
CHECK_FAIL = re.compile(r"^\s+FAIL\s+(.*)")
# helm test
POD = re.compile(r"^POD LOGS: (\S+)")
SUITE = re.compile(r"^TEST SUITE:\s+(\S+)")
PHASE = re.compile(r"^Phase:\s+(\S+)")


def pro2call(lines):
    """One row of the most telling figures, and what went wrong."""
    reg = esp = rev = calls = None
    variants, problems, loss = [], [], []
    mos = None
    for ln in lines:
        if m := SUMMARY.match(ln):
            reg = m.groups()
        elif m := IPSEC.match(ln):
            esp = m.group(1)
        elif m := REGEVENT.match(ln):
            rev = m.groups()
        elif m := CALLS.match(ln):
            calls = m.groups()
        elif m := VARIANT.match(ln):
            variants.append((m.group(1), int(m.group(2)), int(m.group(3))))
        elif m := FAILED.match(ln):
            problems.append(f"{m.group(1)}: {m.group(2)}")
        elif m := MOS.match(ln):
            mos = m.group(1)
        elif m := LOSS.match(ln):
            loss.append(float(m.group(1)))
        elif m := ALARM.match(ln):
            problems.append(f"{m.group(1)}: {m.group(2)}")
    if reg is None:
        return None

    if variants:
        ok, n = sum(v[1] for v in variants), sum(v[2] for v in variants)
        call = f"{ok} / {n} as expected"
        problems[:0] = [f"{v}: {o} of {t} as expected" for v, o, t in variants if o != t]
    elif calls:
        call = f"{calls[0]} / {calls[1]} answered"
    else:
        call = "–"
    out = [
        "| Registered | Reg-event | Calls | MOS | Loss (max) |",
        "|---|---|---|---|---|",
        f"| {reg[0]} / {reg[1]}{f' ({esp} over ESP)' if esp else ''}"
        f" | {f'{rev[0]} / {rev[1]}' if rev else '–'}"
        f" | {call} | {mos or '–'} | {f'{max(loss):.2f} %' if loss else '–'} |",
    ]
    return out, problems


def section(lines):
    """A pod's (or the whole run's) table, border tally and problems."""
    table, problems = pro2call(lines) or ([], [])
    tally = None
    for ln in lines:
        if m := BORDER.match(ln):
            passed, failed = int(m.group(1)), int(m.group(2))
            tally = f"{passed}/{passed + failed}"
        elif m := CHECK_FAIL.match(ln):
            problems.append(f"FAIL {m.group(1)}")
    return table, tally, problems


def main():
    title, outcome = sys.argv[1], sys.argv[2]
    lines = [ln.rstrip("\n") for ln in sys.stdin]
    out = [f"### {ICON.get(outcome, '❔')} {title}: {outcome}", ""]

    # helm test prints the suites' phases, then each pod's log
    pods = {None: []}
    cur = None
    for ln in lines:
        if m := POD.match(ln):
            cur = m.group(1)
            pods[cur] = []
        else:
            pods[cur].append(ln)
    parsed = {name: section(body) for name, body in pods.items()}

    suites, name = [], None
    for ln in pods[None]:
        if m := SUITE.match(ln):
            name = m.group(1)
        elif (m := PHASE.match(ln)) and name:
            tally = parsed.get(name, (None, None, None))[1]
            suites.append(f"{'✅' if m.group(1) == 'Succeeded' else '❌'} {name}"
                          + (f" {tally}" if tally else ""))
            name = None
    if suites:
        out += [" · ".join(suites), ""]

    issues = []
    for name, (table, tally, problems) in parsed.items():
        if table:
            out += table + [""]
        if tally and not suites:
            out += [f"Border checks: {tally} passed", ""]
        issues += [f"- {f'{name}: ' if name else ''}{p}" for p in problems]
    if issues:
        out += issues + [""]

    # Died before its report: the last lines say why
    if not any(t or b for t, b, _ in parsed.values()) and lines:
        out += ["No test report in the output; its last lines:", "", "```"]
        out += lines[-15:] + ["```", ""]
    print("\n".join(out))


if __name__ == "__main__":
    main()
