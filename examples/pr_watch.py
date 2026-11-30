#!/usr/bin/env python3
"""
GitHub pull request watcher applet for markee.

Shows one pull request on the display and keeps it current:
  - Left: an icon colored by the overall state (merged, failing, running, ...)
  - Top row: "PR123" plus the title; a long title scrolls by once, then rests
    with its start showing and the rest cropped
  - Middle row: review decision and CI summary, e.g. "APPROVED  CI 6/7"
  - Bottom strip: one colored segment per CI check (green pass, red fail,
    amber running, gray skipped), so you can see progress at a glance

When the overall state changes (CI finishes, review lands, PR merges) it
flashes a notification and plays a short sound.

Uses the GitHub CLI (`gh`) for data, so it works with whatever account
`gh auth login` set up, including private repositories. No Python packages.

Usage:
  python3 examples/pr_watch.py                     # PR for the current branch
  python3 examples/pr_watch.py 42                  # PR #42 of the current repo
  python3 examples/pr_watch.py 42 --repo owner/name --interval 20
  python3 examples/pr_watch.py --dry-run --once    # print, don't draw
"""

import argparse
import json
import os
import subprocess
import sys
import time
import urllib.error
import urllib.request
from typing import Any, Dict, List, Optional, Tuple

PR_FIELDS = "number,title,state,isDraft,reviewDecision,mergeable,headRefName,statusCheckRollup"

# Per-check result -> strip color.
CHECK_COLORS = {"pass": "#22ee88", "fail": "#ff4433", "pending": "#ffb000", "skip": "#3a4450"}

# Overall state -> (icon, accent color, background).
STATES = {
    "merged": ("check", "#b07cff", "#0c0614"),
    "closed": ("cross", "#8899aa", "#08090c"),
    "failing": ("cross", "#ff4433", "#1a0404"),
    "changes": ("flame", "#ff8833", "#160a02"),
    "running": ("bolt", "#ffb000", "#161004"),
    "draft": ("bell", "#8899aa", "#080a0e"),
    "ready": ("check", "#22ee88", "#04160c"),
    "waiting": ("bell", "#38c8ff", "#03101a"),
}


def default_url() -> str:
    if os.environ.get("MARKEE_URL"):
        return os.environ["MARKEE_URL"].rstrip("/")
    host = os.environ.get("MARKEE_HOST", "127.0.0.1")
    port = os.environ.get("MARKEE_PORT", "7433")
    return f"http://{host}:{port}"


class MarkeeClient:
    def __init__(self, base_url: str, token: Optional[str]):
        self.base_url = base_url.rstrip("/")
        self.token = token

    def _request(self, path: str, payload: Any = None) -> Any:
        headers = {"Authorization": f"Bearer {self.token}"} if self.token else {}
        data = None
        if payload is not None:
            headers["Content-Type"] = "application/json"
            data = json.dumps(payload).encode("utf-8")
        req = urllib.request.Request(f"{self.base_url}{path}", data=data, headers=headers,
                                     method="POST" if data is not None else "GET")
        with urllib.request.urlopen(req, timeout=5.0) as resp:
            return json.loads(resp.read().decode("utf-8") or "null")

    def display_size(self) -> Tuple[int, int]:
        info = self._request("/info")
        return int(info.get("width", 72)), int(info.get("height", 16))

    def draw(self, ops: List[Dict[str, Any]], transition: Optional[str] = None) -> None:
        self._request(f"/draw?transition={transition}" if transition else "/draw", ops)

    def notify(self, text: str, color: str, sound: Optional[str]) -> None:
        body: Dict[str, Any] = {"text": text, "color": color, "border": color, "ttl": 4.0}
        if sound:
            body["sound"] = sound
        self._request("/notify", body)


def fetch_pr(pr: Optional[str], repo: Optional[str]) -> Dict[str, Any]:
    cmd = ["gh", "pr", "view"] + ([pr] if pr else []) + ["--json", PR_FIELDS]
    if repo:
        cmd += ["--repo", repo]
    res = subprocess.run(cmd, capture_output=True, text=True, timeout=30.0, check=False)
    if res.returncode != 0:
        raise RuntimeError(res.stderr.strip() or f"gh exited with {res.returncode}")
    return json.loads(res.stdout)


def check_result(check: Dict[str, Any]) -> str:
    """Map a statusCheckRollup entry (CheckRun or commit StatusContext) to pass/fail/pending/skip."""
    if check.get("__typename") == "StatusContext":
        state = str(check.get("state", "")).upper()
        return {"SUCCESS": "pass", "FAILURE": "fail", "ERROR": "fail"}.get(state, "pending")
    if str(check.get("status", "")).upper() != "COMPLETED":
        return "pending"
    conclusion = str(check.get("conclusion", "")).upper()
    if conclusion == "SUCCESS":
        return "pass"
    if conclusion in ("NEUTRAL", "SKIPPED", "STALE"):
        return "skip"
    return "fail"  # FAILURE, CANCELLED, TIMED_OUT, ACTION_REQUIRED, STARTUP_FAILURE


def summarize(pr: Dict[str, Any]) -> Dict[str, Any]:
    """Reduce gh's PR JSON to what the display shows."""
    checks = [check_result(c) for c in pr.get("statusCheckRollup") or []]
    passed, failed, pending = checks.count("pass"), checks.count("fail"), checks.count("pending")
    counted = len(checks) - checks.count("skip")
    # Short labels: the status row holds ~14 characters of the 3x5 font at 72 px wide.
    review = {"APPROVED": "LGTM", "CHANGES_REQUESTED": "CHGS",
              "REVIEW_REQUIRED": "REVW"}.get(pr.get("reviewDecision") or "", "")

    state = str(pr.get("state", "")).upper()
    if state == "MERGED":
        overall = "merged"
    elif state == "CLOSED":
        overall = "closed"
    elif failed:
        overall = "failing"
    elif review == "CHGS":
        overall = "changes"
    elif pending:
        overall = "running"
    elif pr.get("isDraft"):
        overall = "draft"
    elif review in ("LGTM", "") and pr.get("mergeable") != "CONFLICTING":
        overall = "ready"
    else:
        overall = "waiting"

    if not checks:
        ci = "NO CI"
    elif failed:
        ci = f"CI {failed}X"
    elif pending:
        ci = f"CI {passed}/{counted}"
    else:
        ci = "CI OK"
    label = {"merged": "MERGED", "closed": "CLOSED", "draft": "DRAFT"}.get(overall, review)
    if pr.get("mergeable") == "CONFLICTING" and overall not in ("merged", "closed"):
        label = "CONFL"
    return {
        "number": pr.get("number"),
        "title": str(pr.get("title", "")),
        "overall": overall,
        "status": f"{label} {ci}".strip() if overall not in ("merged", "closed") else label,
        "checks": checks,
    }


def build_ops(s: Dict[str, Any], size: Tuple[int, int]) -> List[Dict[str, Any]]:
    icon, accent, bg = STATES[s["overall"]]
    w, h = size
    text_x = 12
    text_w = max(1, w - text_x - 1)
    title = f"PR{s['number']} {s['title']}".upper()[:200]  # 3x5 font: uppercase, no '#'
    ops: List[Dict[str, Any]] = [
        {"op": "clear", "color": bg},
        {"op": "icon", "name": icon, "x": 2, "y": max(0, (h - 8) // 2 - 1), "color": accent},
        {"op": "text", "x": text_x, "y": 7, "text": s["status"], "color": accent, "font": "3x5",
         "clip": [text_x, 7, text_w, 6]},
    ]
    # The title scrolls only when it does not fit.
    # Bottom strip: one segment per check, 1 px gap between segments when they are wide enough.
    checks = sorted(s["checks"], key=["fail", "pending", "pass", "skip"].index)
    if checks and h >= 15:
        strip_w = w - text_x - 1
        n = len(checks)
        for i, result in enumerate(checks):
            x0 = text_x + i * strip_w // n
            x1 = text_x + (i + 1) * strip_w // n
            seg = max(1, x1 - x0 - (1 if strip_w // n >= 3 else 0))
            ops.append({"op": "rect", "x": x0, "y": h - 2, "w": seg, "h": 2,
                        "fill": CHECK_COLORS[result]})

    # Title last: a scrolling text op keeps the ops before it as its background.
    # A long title scrolls once, then rests left-aligned with the end cropped.
    fits = len(title) * 4 - 1 <= text_w
    ops.append({"op": "text", "x": text_x if fits else w, "y": 1, "text": title, "color": "warmwhite",
                "font": "3x5", "scroll": 0 if fits else 1, "speed": 18, "clip": [text_x, 1, text_w, 5]})
    return ops


def change_alert(old: str, new: str) -> Optional[Tuple[str, str, str]]:
    """(text, color, sound) for state changes worth interrupting for."""
    alerts = {
        "merged": ("MERGED!", "#b07cff", "chime"),
        "failing": ("CI FAILED", "red", "bell"),
        "changes": ("CHANGES REQUESTED", "orange", "bell"),
        "ready": ("READY TO MERGE", "green", "chime"),
        "closed": ("PR CLOSED", "gray", "ding"),
    }
    return alerts.get(new) if new != old else None


def main() -> int:
    parser = argparse.ArgumentParser(description="Show a GitHub pull request and its CI status on markee")
    parser.add_argument("pr", nargs="?", help="PR number, URL, or branch (default: PR for the current branch)")
    parser.add_argument("--repo", help="owner/name (default: the repository in the current directory)")
    parser.add_argument("--url", default=default_url(), help="markee base URL")
    parser.add_argument("--token", default=os.environ.get("MARKEE_TOKEN"), help="Optional markee Bearer token")
    parser.add_argument("--interval", type=float, default=30.0, help="Poll interval in seconds (default: 30)")
    parser.add_argument("--mute", action="store_true", help="No sounds on state changes")
    parser.add_argument("--once", action="store_true", help="Show the PR once and exit")
    parser.add_argument("--dry-run", action="store_true", help="Print status without contacting markee")
    args = parser.parse_args()

    client = MarkeeClient(args.url, args.token)
    size = (72, 16)
    if not args.dry_run:
        try:
            size = client.display_size()
        except (urllib.error.URLError, OSError, ValueError) as exc:
            print(f"Error: cannot read display size from {args.url}/info ({exc})", file=sys.stderr)
            return 1

    last: Optional[Dict[str, Any]] = None
    try:
        while True:
            try:
                s = summarize(fetch_pr(args.pr, args.repo))
            except (RuntimeError, subprocess.TimeoutExpired, ValueError) as exc:
                print(f"gh pr view failed: {exc}", file=sys.stderr)
                if args.once:
                    return 1
                time.sleep(max(5.0, args.interval))
                continue

            if s != last:
                print(f"#{s['number']} {s['overall']}: {s['status']} {s['checks']}")
                if not args.dry_run:
                    try:
                        client.draw(build_ops(s, size), transition="fade" if last else None)
                        alert = change_alert(last["overall"], s["overall"]) if last else None
                        if alert:
                            text, color, sound = alert
                            client.notify(text, color, None if args.mute else sound)
                    except (urllib.error.URLError, OSError) as exc:
                        print(f"markee request failed: {exc}", file=sys.stderr)
                last = s

            if args.once or (last and last["overall"] in ("merged", "closed")):
                return 0
            time.sleep(max(5.0, args.interval))
    except KeyboardInterrupt:
        print("\nStopped.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
