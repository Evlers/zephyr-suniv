#!/usr/bin/env python3
# Copyright (c) 2026 Evlers
# SPDX-License-Identifier: Apache-2.0

"""Apply or revert the ARM9 patch series on Zephyr v4.5.0."""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def run_git(zephyr_dir, *args, **kwargs):
    return subprocess.run(["git", "-C", str(zephyr_dir), *args], **kwargs)


def applied_count(zephyr_dir, patches):
    """Find the applied prefix and check the series in a disposable index."""
    index = run_git(
        zephyr_dir, "rev-parse", "--path-format=absolute", "--git-path", "index",
        check=True, stdout=subprocess.PIPE,
    ).stdout.rstrip(b"\r\n")
    with tempfile.TemporaryDirectory(prefix="suniv-arm9-") as temp_dir:
        temp_index = Path(temp_dir) / "index"
        shutil.copyfile(os.fsdecode(index), temp_index)
        env = dict(os.environ, GIT_INDEX_FILE=str(temp_index))

        count = 0
        for number in range(len(patches), 0, -1):
            name, contents = patches[number - 1]
            result = run_git(
                zephyr_dir, "apply", "--cached", "--reverse", "-",
                env=env, input=contents, capture_output=True,
            )
            if result.returncode == 0:
                if not count:
                    count = number
            elif count:
                raise RuntimeError(f"Patch series was applied out of order or edited: {name}")

        for name, contents in patches:
            result = run_git(
                zephyr_dir, "apply", "--cached", "-", env=env,
                input=contents, stderr=subprocess.PIPE,
            )
            if result.returncode:
                detail = result.stderr.decode(errors="replace").strip()
                raise RuntimeError(f"Patch does not match the Zephyr index: {name}\n{detail}")
        return count


def main():
    here = Path(__file__).resolve().parent
    default_dir = os.environ.get("ZEPHYR_BASE") or here.parents[2] / "zephyr"
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("zephyr_dir", nargs="?", type=Path, default=default_dir)
    parser.add_argument("action", nargs="?", choices=("apply", "revert"), default="apply")
    args = parser.parse_args()
    zephyr_dir = args.zephyr_dir.resolve()

    try:
        root = run_git(zephyr_dir, "rev-parse", "--show-toplevel", capture_output=True)
        if root.returncode or Path(os.fsdecode(root.stdout.rstrip(b"\r\n"))).resolve() != zephyr_dir:
            raise RuntimeError(f"Expected the root of a Zephyr Git checkout: {zephyr_dir}")

        # Existing Windows checkouts may still have CRLF patch files even
        # after .gitattributes is added. Git applies them against LF blobs.
        patches = [
            (path.name, path.read_bytes().replace(b"\r\n", b"\n"))
            for path in sorted(here.glob("[0-9]*.patch"))
        ]
        if not patches:
            raise RuntimeError(f"No patch files found in {here}")

        count = applied_count(zephyr_dir, patches)
        if 0 < count < len(patches):
            print(f"ARM9 patch series is partially applied ({count}/{len(patches)}).", flush=True)

        if args.action == "apply":
            pending = patches[count:]
            options = []
            status = "applied"
        else:
            pending = list(reversed(patches[:count]))
            options = ["--reverse"]
            status = "reverted"

        if not pending:
            print(f"ARM9 patch series is already {status} in the Git index.")
        for name, contents in pending:
            result = run_git(zephyr_dir, "apply", "--3way", *options, "-", input=contents)
            if result.returncode:
                raise RuntimeError(f"Could not {args.action} {name}. Inspect git status before retrying.")
            print(f"{status} {name}", flush=True)
    except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
