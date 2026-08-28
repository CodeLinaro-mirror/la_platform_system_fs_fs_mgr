#!/usr/bin/env python3
#
# Copyright (C) 2026 The Android Open Source Project
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#
"""Pre-upload hook script to validate backport priority metadata in commit messages."""

import argparse
import os
import re
import subprocess
import sys

ALLOWED_PRIORITIES = {
    "critical": "Critical",
    "recommended": "Recommended",
    "optional": "Optional",
    "n/a": "N/A",
    "na": "N/A",
    "none": "N/A",
}

FIXES_REGEX = re.compile(r"^[0-9a-f]{12,40}\s+\(\".+\"\)$")

HELP_BANNER = """
================================================================================
[ERROR] Missing or invalid 'Backport-Priority:' trailer in commit message.

system/fs/fs_mgr requires every commit to declare a backport priority
to help downstream partners triage and integrate patches across model branches.

Please amend your commit message (git commit --amend) to include one of:

  Backport-Priority: Critical
    -> For data loss, bootloops, kernel panics, security vulnerabilities, or severe regressions.
       (Must also include 'Impact:' trailer)

  Backport-Priority: Recommended
    -> For bug fixes, race conditions, edge-case fixes, or noticeable power/perf improvements.

  Backport-Priority: Optional
    -> For refactoring, cleanups, debug logging, or test-only additions.

  Backport-Priority: N/A
    -> For documentation, build scripts, local tools, or non-device runtime changes.

Optional Supporting Trailers:
  Fixes: <12+ char SHA> ("Commit subject")
  Impact: <Brief description of what breaks if omitted from a branched release>
  Test-Scope: <Key tests to run, e.g. VtsKernelCheckpointTest, OTA rollback tests>
================================================================================
"""


def parse_trailers(commit_msg: str) -> dict[str, str]:
    """Extract trailers from the commit message."""
    trailers = {}
    for line in commit_msg.splitlines():
        line = line.strip()
        if ":" in line and not line.startswith("#"):
            key, _, val = line.partition(":")
            trailers[key.strip().lower()] = val.strip()
    return trailers


def validate_commit_msg(commit_msg: str, commit_id: str = "") -> int:
    """Validate backport metadata in the commit message."""
    trailers = parse_trailers(commit_msg)

    # Check for Backport-Priority (or Backport) trailer
    raw_priority = trailers.get("backport-priority") or trailers.get("backport")

    if not raw_priority:
        commit_info = f" for commit {commit_id}" if commit_id else ""
        print(f"{HELP_BANNER}\n(Checked commit{commit_info})", file=sys.stderr)
        return 1

    normalized_priority = ALLOWED_PRIORITIES.get(raw_priority.lower())
    if not normalized_priority:
        print(
            f"[ERROR] Invalid Backport-Priority value: '{raw_priority}'.\n"
            f"Allowed options are: Critical, Recommended, Optional, N/A\n"
            + HELP_BANNER,
            file=sys.stderr,
        )
        return 1

    if normalized_priority == "Critical":
        impact = trailers.get("impact")
        if not impact:
            print(
                "[ERROR] Commits marked 'Backport-Priority: Critical' MUST include an 'Impact:' trailer\n"
                "explaining what fails or what risk occurs if omitted from a branched release.\n"
                "Example:\n"
                "  Impact: Device bootloop during OTA rollback on dynamic partitions.",
                file=sys.stderr,
            )
            return 1

    fixes = trailers.get("fixes")
    if fixes and not FIXES_REGEX.match(fixes):
        print(
            f"[ERROR] Malformed 'Fixes:' trailer: '{fixes}'\n"
            'Expected format: Fixes: 123456789abc ("commit title")',
            file=sys.stderr,
        )
        return 1

    return 0


def check_commit(commit_id: str, commit_msg: str | None = None) -> int:
    """Fetch commit message and validate."""
    if not commit_msg:
        commit_msg = os.environ.get("PREUPLOAD_COMMIT_MESSAGE")

    if not commit_msg and commit_id:
        try:
            commit_msg = subprocess.check_output(
                ["git", "log", "-1", "--format=%B", commit_id],
                text=True,
                stderr=subprocess.PIPE,
            )
        except subprocess.CalledProcessError as e:
            print(f"[ERROR] Failed to read git commit {commit_id}: {e}", file=sys.stderr)
            return 1

    if not commit_msg:
        print("[ERROR] Could not obtain commit message.", file=sys.stderr)
        return 1

    return validate_commit_msg(commit_msg, commit_id)


def main() -> int:
    parser = argparse.ArgumentParser(description="Validate backport metadata in commit messages.")
    parser.add_argument("--commit", required=False, default="", help="Commit SHA to validate.")
    parser.add_argument("--commit-msg", required=False, default="", help="Commit message to validate.")
    args = parser.parse_args()

    commit_id = args.commit or os.environ.get("PREUPLOAD_COMMIT", "")
    commit_msg = args.commit_msg or os.environ.get("PREUPLOAD_COMMIT_MESSAGE", "")

    return check_commit(commit_id, commit_msg)


if __name__ == "__main__":
    sys.exit(main())
