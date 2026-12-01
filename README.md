# StickS3 Claude Voice Capsule & Auto-Mode Walkie-Talkie (100% BLE Edition)

![StickS3 Claude Walkie](assets/hero.png)

Zero Wi-Fi, zero IP addresses—works seamlessly across **home, office, and cafes** over **Bluetooth Low Energy (BLE)** with ultra-low **250 mAh** battery consumption.

## Physical Controls on StickS3

| Button | Action | What happens |
| :--- | :--- | :--- |
| **Hold Front (`A`)** | **Speak (`0 ms` lag)** | Streams `16 kHz` voice compressed 4:1 via IMA-ADPCM (`8 KB/s`) **live over BLE** while you hold `A`. Decodes in `~40 ms` on Mac on release! *(If out of BLE range, saves to internal 8 MB Flash and auto-syncs over BLE when back near your Mac.)* |
| **Tap Side (`B`)** | **Switch Mode** | Toggles **`WALKIE->CODE`** (pastes + hits `Enter` in Ghostty) vs **`VOICE CAPSULE`** (saves quietly to Claude MCP inbox + `~/.sticks3-capsule/VOICE_INBOX.md`). |
| **Double-Tap Side (`B`)** | **Emergency `Ctrl+C`** | Sends `SIGINT` + `Esc` over BLE to stop a runaway Auto-Mode Claude Code session immediately. |
| **Hold Side (`B`, 1.2s)** | **Pocket Power-Off** | Enters `14 µA` `M5PM1` off-state (weeks of pocket standby; click Power button to wake). |

---

## MCP Setup (Claude Code & Claude Desktop)

### 1. Claude Code (Ghostty Terminal)
Run once in Ghostty:
```bash
claude mcp add --scope user sticks3-capsule -- python3 /path/to/sticks3-claude-walkie/mac-hub/mcp_server.py
```

### 2. Claude Desktop App
Edit `~/Library/Application Support/Claude/claude_desktop_config.json` and add `"sticks3-capsule"` under `"mcpServers"`, then restart Claude Desktop:
```json
{
  "mcpServers": {
    "sticks3-capsule": {
      "command": "python3",
      "args": [
        "/path/to/sticks3-claude-walkie/mac-hub/mcp_server.py"
      ]
    }
  }
}
```

---

## Starting the Mac BLE Hub
```bash
python3 /path/to/sticks3-claude-walkie/mac-hub/hub.py
```
