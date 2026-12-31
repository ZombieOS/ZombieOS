#!/usr/bin/env python3
"""Refresh the sibling source snapshots, or check that they match the main tree."""
import argparse
from itertools import groupby
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="report differences without writing files")
    parser.add_argument("--destination", type=Path, default=ROOT.parent,
                        help="parent directory containing the component checkouts")
    parser.add_argument("--component", choices=("ZombieOS-Memory", "ZombieOS-Storage", "NotepadOS"),
                        help="refresh or check only this component")
    args = parser.parse_args()
    destination = args.destination.resolve()
    env = dict(os.environ, ZSHARP_SKIP_UPDATE_CHECK="1", ZSHARP_SKIP_DESKTOP_INTEGRATION="1",
               ZSHARP_SKIP_ASSOCIATION_INSTALL="1")
    compiler = env.get("ZOS_ZSHARP") or env.get("ZSHARP") or "zsharp"
    with tempfile.TemporaryDirectory(prefix="zos-components-") as temporary:
        manifest = Path(temporary) / "manifest.jsonl"
        result = subprocess.run([compiler, "run", ROOT / "tools/Packages/Components.zsharp", "--",
                                 ROOT, destination, args.component or "all", manifest], env=env)
        if result.returncode:
            return result.returncode
        rows = [json.loads(line) for line in manifest.read_text(encoding="utf-8").splitlines()]

    # Hosted FS does not expose executable mode bits or metadata-preserving copies.
    mismatches = 0
    for project, records in groupby(rows, key=lambda row: row[0]):
        count = 0
        for _, src, dst, same_contents in records:
            source = ROOT / src
            target = destination / project / dst
            if target.resolve() != target:
                parser.error(f"unexpected symbolic link in copy destination: {target}")
            if not (same_contents and target.is_file() and
                    target.stat().st_mode & 0o111 == source.stat().st_mode & 0o111):
                if args.check:
                    print(f"missing or different: {target}")
                    mismatches += 1
                else:
                    target.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(source, target)
            count += 1
        print(f"{project}: {count} files")
    return int(bool(mismatches))


if __name__ == "__main__":
    raise SystemExit(main())
