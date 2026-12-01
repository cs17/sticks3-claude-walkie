#!/usr/bin/env python3
"""
Zero-Dependency stdio MCP Server for Claude Desktop & Claude Code.
Exposes StickS3 Pocket Voice Capsules + Pocket Pager Alerts!
"""

from __future__ import annotations

import json
import sys
import urllib.request
from pathlib import Path

DATA_DIR = Path.home() / ".sticks3-capsule"
NOTES_FILE = DATA_DIR / "notes.json"
HUB_URL = "http://127.0.0.1:8765"


def load_notes() -> list[dict]:
    if not NOTES_FILE.exists():
        return []
    try:
        return json.loads(NOTES_FILE.read_text(encoding="utf-8"))
    except Exception:
        return []


def save_notes(notes: list[dict]) -> None:
    DATA_DIR.mkdir(parents=True, exist_ok=True)
    NOTES_FILE.write_text(json.dumps(notes, indent=2, ensure_ascii=False), encoding="utf-8")


TOOLS = [
    {
        "name": "list_voice_capsules",
        "description": "Read voice memos / coding thoughts recorded on the user's pocket M5StickS3.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "unread_only": {
                    "type": "boolean",
                    "description": "If true (default), only return unprocessed voice capsules.",
                    "default": True,
                }
            },
        },
    },
    {
        "name": "mark_capsules_processed",
        "description": "Mark one or more StickS3 voice capsule IDs as processed after acting on them.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "ids": {"type": "array", "items": {"type": "string"}},
            },
            "required": ["ids"],
        },
    },
    {
        "name": "notify_pocket_stick",
        "description": "Chime the user's pocket M5StickS3 over BLE and optionally speak a 1-sentence update on its 1W speaker.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "title": {"type": "string", "description": "Short header (e.g. repo or task name)"},
                "summary": {"type": "string", "description": "1-sentence spoken/screen summary"},
                "speak": {"type": "boolean", "default": True},
            },
            "required": ["summary"],
        },
    },
]


def handle_call(name: str, args: dict) -> str:
    if name == "list_voice_capsules":
        unread_only = args.get("unread_only", True)
        notes = load_notes()
        filtered = [n for n in notes if (not unread_only or not n.get("processed"))]
        if not filtered:
            return "No unread StickS3 voice capsules."
        return json.dumps(filtered, indent=2, ensure_ascii=False)

    if name == "mark_capsules_processed":
        ids = set(args.get("ids") or [])
        notes = load_notes()
        updated = 0
        for n in notes:
            if n.get("id") in ids:
                n["processed"] = True
                updated += 1
        save_notes(notes)
        return f"Marked {updated} voice capsule(s) as processed."

    if name == "notify_pocket_stick":
        payload = json.dumps(
            {
                "repo": args.get("title") or "Claude",
                "summary": args["summary"],
                "speak": args.get("speak", True),
            }
        ).encode("utf-8")
        req = urllib.request.Request(
            f"{HUB_URL}/api/claude-stop",
            data=payload,
            headers={"Content-Type": "application/json"},
            method="POST",
        )
        try:
            with urllib.request.urlopen(req, timeout=5) as resp:
                return f"Sent to StickS3 Hub ({resp.status})."
        except Exception as e:
            return f"StickS3 Mac Hub is not running ({e}). Start `python3 mac-hub/hub.py` first."

    raise ValueError(f"Unknown tool: {name}")


def send_msg(obj: dict) -> None:
    sys.stdout.write(json.dumps(obj) + "\n")
    sys.stdout.flush()


def main() -> None:
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            msg = json.loads(line)
        except json.JSONDecodeError:
            continue

        method = msg.get("method")
        msg_id = msg.get("id")

        if method == "initialize":
            send_msg(
                {
                    "jsonrpc": "2.0",
                    "id": msg_id,
                    "result": {
                        "protocolVersion": "2024-11-05",
                        "capabilities": {"tools": {}},
                        "serverInfo": {"name": "sticks3-capsule", "version": "1.0.0"},
                    },
                }
            )
        elif method == "tools/list":
            send_msg({"jsonrpc": "2.0", "id": msg_id, "result": {"tools": TOOLS}})
        elif method == "tools/call":
            params = msg.get("params") or {}
            try:
                out = handle_call(params.get("name", ""), params.get("arguments") or {})
                send_msg(
                    {
                        "jsonrpc": "2.0",
                        "id": msg_id,
                        "result": {"content": [{"type": "text", "text": out}]},
                    }
                )
            except Exception as e:
                send_msg(
                    {
                        "jsonrpc": "2.0",
                        "id": msg_id,
                        "result": {"content": [{"type": "text", "text": str(e)}], "isError": True},
                    }
                )
        elif msg_id is not None:
            send_msg({"jsonrpc": "2.0", "id": msg_id, "result": {}})


if __name__ == "__main__":
    main()
