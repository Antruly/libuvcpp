#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Enforce the libuvcpp release-version policy.

The policy is deliberately stricter than "the version number changed":

  patch  fixes, performance, documentation, CI, refactors.  No new public
         capability.  This is the normal release for work that belongs to the
         current minor line.
  minor  a new feature/module, a milestone, or a deliberately larger behaviour
         change.  A `feat:` commit must be present in the release range.
  major  a breaking API/ABI or package-layout change.  A `feat!:` or a
         `BREAKING CHANGE:` body must be present.

A patch bump is rejected when the range contains a `feat:`; a minor bump is
rejected when it contains no feature evidence.  The gate runs at publish time,
where the tag and the previous tag are both available.  It is not run on every
push, because an ordinary branch has no release range yet.

Usage:
  python3 tests/tools/check_version_bump.py --self-test
  python3 tests/tools/check_version_bump.py --tag v1.15.1
  python3 tests/tools/check_version_bump.py --tag v1.15.1 --base-tag v1.15.0

Exit 0 = policy satisfied; 1 = policy violation; 3 = prerequisite missing
(no tag, unreadable header, not a git checkout), which means "not judged".
"""

from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
VERSION_HEADER = os.path.join(ROOT, "src", "uvcpp", "uvcpp_version.h")

TAG_RE = re.compile(r"^v?(\d+)\.(\d+)\.(\d+)$")
VERSION_RE = re.compile(r"^(\d+)\.(\d+)\.(\d+)$")
FEATURE_RE = re.compile(r"(?m)^(?:feat(?:\([^)\n]*\))?!?:|Version-Bump:\s*(?:minor|major)\b)")
BREAKING_RE = re.compile(r"(?m)^(?:(?:feat|fix)(?:\([^)\n]*\))?!:|BREAKING CHANGE:|Version-Bump:\s*major\b)")


def parse_version(text: str):
    match = VERSION_RE.match(text.strip())
    if match is None:
        return None
    return tuple(int(part) for part in match.groups())


def parse_tag(tag: str):
    match = TAG_RE.match(tag.strip())
    if match is None:
        return None
    return tuple(int(part) for part in match.groups())


def read_header_version(root: str = ROOT):
    path = os.path.join(root, "src", "uvcpp", "uvcpp_version.h")
    try:
        with open(path, encoding="utf-8") as stream:
            text = stream.read()
    except OSError as error:
        return None, f"cannot read {path}: {error}"
    values = {}
    for name in ("UVCPP_VERSION_MAJOR", "UVCPP_VERSION_MINOR", "UVCPP_VERSION_PATCH"):
        match = re.search(r"^#define\s+%s\s+(\d+)\s*$" % name, text, re.M)
        if match is None:
            return None, f"cannot read {name} from {path}"
        values[name] = int(match.group(1))
    return (values["UVCPP_VERSION_MAJOR"], values["UVCPP_VERSION_MINOR"],
            values["UVCPP_VERSION_PATCH"]), None


def classify_commits(log_text: str):
    return {
        "feature": FEATURE_RE.search(log_text) is not None,
        "breaking": BREAKING_RE.search(log_text) is not None,
    }


def evaluate_bump(base, current, log_text):
    """Return (bump, failures) without touching git or the filesystem."""
    failures = []
    if base == current:
        return "none", ["the version did not change since the previous tag"]
    if current < base:
        return "none", [f"version moves backwards: {base} -> {current}"]

    if current[0] != base[0]:
        bump = "major"
    elif current[1] != base[1]:
        bump = "minor"
    elif current[2] != base[2]:
        bump = "patch"
    else:
        return "none", [f"unrecognised version relation: {base} -> {current}"]

    evidence = classify_commits(log_text)
    if bump == "patch":
        if evidence["feature"]:
            failures.append(
                "patch bump contains a `feat:` commit; a new capability is a minor release"
            )
        if evidence["breaking"]:
            failures.append(
                "patch bump contains a breaking change marker; that requires a major release"
            )
    elif bump == "minor":
        if not evidence["feature"]:
            failures.append(
                "minor bump has no `feat:` or breaking-change evidence; fixes, docs, "
                "performance and refactors belong in a patch release"
            )
        if evidence["breaking"]:
            failures.append(
                "minor bump contains a breaking change marker; that requires a major release"
            )
    elif bump == "major":
        if not evidence["breaking"]:
            failures.append(
                "major bump has no `feat!:` or `BREAKING CHANGE:` evidence"
            )
    return bump, failures


def run_git(root, *args):
    return subprocess.run(
        ["git", "-C", root, *args],
        text=True,
        capture_output=True,
        check=False,
    )


def resolve_base_tag(root, tag):
    result = run_git(root, "describe", "--tags", "--abbrev=0", "--match", "v[0-9]*", f"{tag}^")
    if result.returncode != 0:
        return None, result.stderr.strip() or "no previous v* tag reachable from the release"
    return result.stdout.strip(), None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tag", help="release tag, e.g. v1.15.1")
    parser.add_argument("--base-tag", help="previous release tag; default: nearest reachable v* tag")
    parser.add_argument("--root", default=ROOT, help="repository root (default: this checkout)")
    parser.add_argument("--self-test", action="store_true", help="run the policy self-check")
    args = parser.parse_args()

    if args.self_test:
        cases = [
            ("patch fix", (1, 15, 0), (1, 15, 1), "fix(win7): pin libuv", "patch", 0),
            ("patch docs", (1, 15, 0), (1, 15, 1), "docs: update guide", "patch", 0),
            ("patch performance", (1, 15, 0), (1, 15, 1), "perf: reduce copies", "patch", 0),
            ("patch containing feature", (1, 15, 0), (1, 15, 1), "feat(web): add route", "patch", 1),
            ("patch containing breaking", (1, 15, 0), (1, 15, 1), "feat!: remove old API", "patch", 2),
            ("minor with feature", (1, 15, 0), (1, 16, 0), "feat: add module", "minor", 0),
            ("minor without feature", (1, 15, 0), (1, 16, 0), "fix: avoid a crash", "minor", 1),
            ("minor with explicit milestone", (1, 15, 0), (1, 16, 0), "fix: stabilization\n\nVersion-Bump: minor", "minor", 0),
            ("major with breaking", (1, 15, 0), (2, 0, 0), "feat!: new ABI", "major", 0),
            ("major with feature only", (1, 15, 0), (2, 0, 0), "feat: new module", "major", 1),
            ("no change", (1, 15, 0), (1, 15, 0), "fix: no release", "none", 1),
        ]
        failures = []
        for name, base, current, log, expected_bump, expected_failures in cases:
            bump, found = evaluate_bump(base, current, log)
            if bump != expected_bump or len(found) != expected_failures:
                failures.append(
                    f"{name}: expected {expected_bump}/{expected_failures}, "
                    f"got {bump}/{len(found)}: {found}"
                )
        if failures:
            for failure in failures:
                print(f"FAIL: {failure}")
            return 1
        print(f"version policy: {len(cases)} self-check cases passed")
        return 0

    if not args.tag:
        print("version policy: --tag is required (or use --self-test)", file=sys.stderr)
        return 3

    current, error = read_header_version(args.root)
    if error:
        print(f"version policy: {error}", file=sys.stderr)
        return 3
    tag_version = parse_tag(args.tag)
    if tag_version is None:
        print(f"version policy: tag {args.tag!r} is not vX.Y.Z", file=sys.stderr)
        return 3
    if tag_version != current:
        print(
            f"version policy: tag {args.tag} says {tag_version}, "
            f"but the version header says {current}",
            file=sys.stderr,
        )
        return 1

    base_tag = args.base_tag
    if base_tag is None:
        base_tag, error = resolve_base_tag(args.root, args.tag)
        if error:
            print(f"version policy: no base tag; not judged ({error})", file=sys.stderr)
            return 3
    base = parse_tag(base_tag)
    if base is None:
        print(f"version policy: base tag {base_tag!r} is not vX.Y.Z", file=sys.stderr)
        return 3

    if run_git(args.root, "rev-parse", "--verify", args.tag).returncode != 0:
        print(f"version policy: tag {args.tag} does not exist", file=sys.stderr)
        return 3
    log = run_git(args.root, "log", "--no-merges", "--format=%s%n%b%x00", f"{base_tag}..{args.tag}")
    if log.returncode != 0:
        print(f"version policy: cannot read commits: {log.stderr.strip()}", file=sys.stderr)
        return 3

    bump, failures = evaluate_bump(base, current, log.stdout)
    if failures:
        print(f"version policy: {base_tag} -> {args.tag} is a {bump} bump:", file=sys.stderr)
        for failure in failures:
            print(f"  - {failure}", file=sys.stderr)
        return 1
    print(f"version policy: {base_tag} -> {args.tag} is a {bump} bump with the required evidence")
    return 0


if __name__ == "__main__":
    sys.exit(main())
