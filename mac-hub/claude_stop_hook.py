#!/usr/bin/env python3
"""
Claude Code `Stop` Hook Script -> Pings your Pocket M5StickS3 over BLE + 1W Speaker!
Reads Claude Code's Stop JSON from stdin, extracts repo + last assistant summary,
and sends a non-blocking alert to the local StickS3 Mac Hub (127.0.0.1:8765).
"""

from __future__ import annotations

import json
import os
import sys
import urllib.request
from pathlib import Path


MAX_BODY = 400  # The stick scrolls long text with a short click on button A.


def read_transcript(transcript_path: str) -> list[str]:
    if not transcript_path or not os.path.exists(transcript_path):
        return []
    try:
        return Path(transcript_path).read_text(encoding="utf-8", errors="replace").splitlines()
    except Exception:
        return []


def clean_markdown(text: str) -> str:
    """Join the lines of a reply into one plain line for the small screen."""
    lines = [ln.strip().lstrip("#>*- ").replace("**", "").replace("`", "") for ln in text.splitlines()]
    return " ".join(ln for ln in lines if ln and not ln.startswith("|") and not ln.startswith("```"))


def extract_last_assistant_text(lines: list[str]) -> str:
    for raw in reversed(lines[-300:]):
        try:
            obj = json.loads(raw)
        except Exception:
            continue
        msg = obj.get("message") or obj
        if msg.get("role") != "assistant":
            continue
        content = msg.get("content")
        if isinstance(content, str) and content.strip():
            return clean_markdown(content)[:MAX_BODY]
        if isinstance(content, list):
            texts = [b.get("text", "") for b in content if isinstance(b, dict) and b.get("type") == "text"]
            joined = clean_markdown("\n".join(texts))
            if joined:
                return joined[:MAX_BODY]
    return "Turn finished. Ready for your next prompt."


def extract_session_title(lines: list[str]) -> str:
    """Return the newest session name (custom-title entry), or an empty string."""
    for raw in reversed(lines):
        if '"custom-title"' not in raw:
            continue
        try:
            title = json.loads(raw).get("customTitle") or ""
        except Exception:
            continue
        if title.strip():
            return title.strip()
    return ""


def main() -> None:
    try:
        hook_in = json.loads(sys.stdin.read() or "{}")
    except Exception:
        hook_in = {}

    if hook_in.get("stop_hook_active"):
        return

    cwd = hook_in.get("cwd") or os.getcwd()
    lines = read_transcript(hook_in.get("transcript_path", ""))
    name = extract_session_title(lines) or os.path.basename(cwd.rstrip("/")) or "Claude"
    event = hook_in.get("hook_event_name") or "Stop"

    if event == "Notification":
        header = f"WAIT: {name}"
        summary = (hook_in.get("message") or hook_in.get("title") or "Waiting for your input").strip()
    else:
        header = f"DONE: {name}"
        summary = extract_last_assistant_text(lines)
    header = header[:30]
    summary = summary[:MAX_BODY]

    data = json.dumps({"repo": header, "summary": summary, "speak": False}).encode("utf-8")
    req = urllib.request.Request(
        "http://127.0.0.1:8765/api/claude-stop",
        data=data,
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    try:
        urllib.request.urlopen(req, timeout=2.0).read()
    except Exception:
        pass  # Silent if Hub isn't running


if __name__ == "__main__":
    main()
