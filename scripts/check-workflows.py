#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""check-workflows.py -- offline sanity check of the GitHub Actions workflows.

For every .github/workflows/*.y*ml:
  1. the file must be valid YAML;
  2. every `run:` block must pass `bash -n` (GitHub expressions `${{ ... }}`
     are replaced by a placeholder first, because they are not shell syntax).

Needs PyYAML. Exit status is 1 if anything fails.
"""
import glob
import os
import re
import subprocess
import sys
import tempfile

try:
    import yaml
except ImportError:
    sys.exit("check-workflows: PyYAML is required (pip install pyyaml)")

EXPR = re.compile(r"\$\{\{.*?\}\}", re.S)


def check_run(code):
    """Return the `bash -n` error text for a run block, or '' if it parses."""
    code = EXPR.sub("X", code)
    with tempfile.NamedTemporaryFile("w", suffix=".sh", delete=False, encoding="utf-8") as fh:
        fh.write(code)
        tmp = fh.name
    try:
        res = subprocess.run(["bash", "-n", tmp], capture_output=True, text=True)
    finally:
        os.unlink(tmp)
    return res.stderr.strip() if res.returncode else ""


def main():
    files = sorted(glob.glob(".github/workflows/*.y*ml"))
    if not files:
        sys.exit("check-workflows: no workflow files found (run from the repo root)")
    bad = 0
    for path in files:
        try:
            with open(path, encoding="utf-8") as fh:
                doc = yaml.safe_load(fh)
        except yaml.YAMLError as exc:
            print("::error file=%s::invalid YAML: %s" % (path, str(exc).splitlines()[0]))
            bad += 1
            continue
        blocks = 0
        errors_before = bad
        for job_name, job in ((doc or {}).get("jobs") or {}).items():
            for step in (job or {}).get("steps") or []:
                run = step.get("run")
                if not run:
                    continue
                blocks += 1
                err = check_run(run)
                if err:
                    label = step.get("name") or step.get("id") or "?"
                    print("::error file=%s::bash -n failed in %s / %s: %s"
                          % (path, job_name, label, err.replace("\n", " ")[:300]))
                    bad += 1
        if bad == errors_before:
            print("ok   %s (%d run blocks)" % (path, blocks))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
