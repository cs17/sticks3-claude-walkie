#!/usr/bin/env python3
"""
StickS3 Claude Capsule — Mac Hub Daemon (FastAPI + BLE Pager + Local STT/TTS)

Bridges your pocket M5StickS3 with:
1. Claude Code (Auto Mode) in Ghostty:
   - Receives Walkie-Talkie voice -> transcribes locally -> types/submits into Ghostty
   - Receives Claude `Stop` hook -> pushes low-power BLE summary + 16kHz spoken audio
   - Receives StickS3 2xB Panic Button -> sends SIGINT (Ctrl+C) to running `claude` CLI
2. Claude Desktop & Claude Code MCP:
   - Stores offline & online Voice Capsules in ~/.sticks3-capsule/notes.json
"""

from __future__ import annotations

import datetime as dt
import glob
import json
import os
import shutil
import signal
import subprocess
import tempfile
import time
import uuid
import wave
from pathlib import Path
from typing import Any, Optional

import numpy as np
import sherpa_onnx
import uvicorn
from fastapi import FastAPI, Query, Request, Response
from fastapi.responses import PlainTextResponse

BASE_DIR = Path(__file__).resolve().parent
BIN_DIR = BASE_DIR / "bin"
DATA_DIR = Path.home() / ".sticks3-capsule"
AUDIO_DIR = DATA_DIR / "audio"
NOTES_FILE = DATA_DIR / "notes.json"
INBOX_MD = DATA_DIR / "VOICE_INBOX.md"
LATEST_TTS_PCM = DATA_DIR / "latest_summary_16k.pcm"

DATA_DIR.mkdir(parents=True, exist_ok=True)
AUDIO_DIR.mkdir(parents=True, exist_ok=True)

app = FastAPI(title="StickS3 Claude Capsule Hub")

ble_proc: Optional[subprocess.Popen] = None
mdns_proc: Optional[subprocess.Popen] = None
parakeet_asr: Optional[Any] = None

PARAKEET_DIR = Path.home() / "Library/Application Support/Granola/local-asr/sherpa-onnx-nemo-parakeet_tdt_transducer_110m-en-36000-int8"


def init_parakeet_asr() -> None:
    global parakeet_asr
    if parakeet_asr is not None or not (PARAKEET_DIR / "encoder.int8.onnx").exists():
        return
    parakeet_asr = sherpa_onnx.OfflineRecognizer.from_transducer(
        encoder=str(PARAKEET_DIR / "encoder.int8.onnx"),
        decoder=str(PARAKEET_DIR / "decoder.int8.onnx"),
        joiner=str(PARAKEET_DIR / "joiner.int8.onnx"),
        tokens=str(PARAKEET_DIR / "tokens.txt"),
        num_threads=4,
        model_type="nemo_transducer",
    )
    print("[STT] Loaded local Parakeet-TDT 110M int8 transducer in RAM (<80ms latency)")


def load_notes() -> list[dict]:
    if not NOTES_FILE.exists():
        return []
    try:
        return json.loads(NOTES_FILE.read_text(encoding="utf-8"))
    except Exception:
        return []


def save_notes(notes: list[dict]) -> None:
    NOTES_FILE.write_text(json.dumps(notes, indent=2, ensure_ascii=False), encoding="utf-8")


# ============================================================================
# Local Transcription Pipeline (VoiceInk Whisper -> macOS Neural Engine -> Cloud)
# ============================================================================
def find_voiceink_whisper_model() -> Optional[Path]:
    candidates = sorted(
        glob.glob(
            os.path.expanduser(
                "~/Library/Application Support/com.prakashjoshipax.VoiceInk/WhisperModels/*.bin"
            )
        ),
        key=lambda p: os.path.getsize(p),
        reverse=True,
    )
    return Path(candidates[0]) if candidates else None


def transcribe_wav(wav_path: Path) -> str:
    # 0. Ultra-fast in-memory Parakeet-TDT 110M (~60ms, zero macOS TCC prompt!)
    init_parakeet_asr()
    if parakeet_asr is not None:
        try:
            t0 = time.perf_counter()
            with wave.open(str(wav_path), "rb") as wf:
                sr = wf.getframerate()
                pcm = np.frombuffer(wf.readframes(wf.getnframes()), dtype=np.int16).astype(np.float32) / 32768.0
            stream = parakeet_asr.create_stream()
            stream.accept_waveform(sr, pcm)
            parakeet_asr.decode_stream(stream)
            txt = stream.result.text.strip()
            dt_ms = (time.perf_counter() - t0) * 1000.0
            print(f"[STT] Parakeet decoded in {dt_ms:.0f}ms: {txt!r}")
            if txt:
                return txt
        except Exception as e:
            print(f"[STT] Parakeet error: {e}")

    # 1. If whisper-cli is installed, pair it with VoiceInk's already-downloaded ggml-*.bin!
    whisper_cli = shutil.which("whisper-cli") or shutil.which("whisper-cpp")
    vink_model = find_voiceink_whisper_model()
    if whisper_cli and vink_model:
        res = subprocess.run(
            [whisper_cli, "-m", str(vink_model), "-f", str(wav_path), "-nt", "-np", "-l", "auto"],
            capture_output=True,
            text=True,
            timeout=20,
        )
        if res.returncode == 0 and res.stdout.strip():
            return " ".join(res.stdout.strip().split())

    # 2. Native Apple Silicon on-device SFSpeechRecognizer binary (mac_stt)
    mac_stt = BIN_DIR / "mac_stt"
    locale = os.environ.get("STICKS3_LOCALE", "en-US")
    if mac_stt.exists():
        res = subprocess.run(
            [str(mac_stt), str(wav_path), locale],
            capture_output=True,
            text=True,
            timeout=22,
        )
        if res.returncode == 0 and res.stdout.strip():
            return res.stdout.strip()

    # 3. Optional OpenAI / Gemini fallback if keys exist in environment
    openai_key = os.environ.get("OPENAI_API_KEY")
    if openai_key:
        try:
            from openai import OpenAI
            client = OpenAI(api_key=openai_key)
            with wav_path.open("rb") as f:
                tr = client.audio.transcriptions.create(model="whisper-1", file=f)
            if tr.text.strip():
                return tr.text.strip()
        except Exception as e:
            print(f"[STT] OpenAI fallback error: {e}")

    return ""


# ============================================================================
# Ghostty Injection & Emergency Auto-Mode SIGINT Brake
# ============================================================================
def send_prompt_to_ghostty(prompt_text: str) -> bool:
    """Pastes transcribed prompt into Ghostty and submits it cleanly."""
    auto_enter = os.environ.get("STICKS3_AUTO_SUBMIT", "1") == "1"
    subprocess.run(["pbcopy"], input=prompt_text.encode("utf-8"), check=False)

    enter_line = 'key code 36' if auto_enter else ''
    apple_script = f'''
    tell application "Ghostty" to activate
    delay 0.15
    tell application "System Events"
        keystroke "v" using {{command down}}
        delay 0.08
        {enter_line}
    end tell
    '''
    res = subprocess.run(["osascript", "-e", apple_script], capture_output=True, text=True)
    return res.returncode == 0


def halt_claude_auto_mode() -> int:
    """Sends SIGINT (Ctrl+C) to active `claude` CLI processes + Escape in Ghostty."""
    res = subprocess.run(["pgrep", "-f", "claude-code/cli.js"], capture_output=True, text=True)
    pids = [int(x) for x in res.stdout.split() if x.strip().isdigit()]
    for pid in pids:
        try:
            os.kill(pid, signal.SIGINT)
        except ProcessLookupError:
            pass
    # Also send Escape to Ghostty if frontmost
    subprocess.run(
        [
            "osascript",
            "-e",
            'if application "Ghostty" is running then\n'
            '  tell application "Ghostty" to activate\n'
            '  delay 0.08\n'
            '  tell application "System Events" to key code 53\n'
            'end if',
        ],
        capture_output=True,
    )
    return len(pids)


# ============================================================================
# TTS Generation (macOS `say` + `ffmpeg` -> 16kHz 16-bit Mono PCM for StickS3)
# ============================================================================
def synthesize_16k_pcm(text: str) -> bool:
    ffmpeg_bin = shutil.which("ffmpeg") or "/opt/homebrew/bin/ffmpeg"
    if not os.path.exists(ffmpeg_bin):
        return False
    clean = " ".join(text.split())[:220]
    with tempfile.NamedTemporaryFile(suffix=".aiff", delete=False) as tmp:
        aiff_path = tmp.name
    try:
        subprocess.run(["/usr/bin/say", "-r", "195", "-o", aiff_path, clean], check=True, timeout=10)
        subprocess.run(
            [
                ffmpeg_bin, "-y", "-loglevel", "error",
                "-i", aiff_path,
                "-ar", "16000", "-ac", "1", "-f", "s16le",
                str(LATEST_TTS_PCM),
            ],
            check=True,
            timeout=10,
        )
        return True
    except Exception as e:
        print(f"[TTS] Error: {e}")
        return False
    finally:
        if os.path.exists(aiff_path):
            os.unlink(aiff_path)


def push_ble_alert(repo: str, summary: str, has_tts: bool) -> None:
    global ble_proc
    # ble_bridge splits long lines into BLE-sized chunks; the stick scrolls the body.
    safe_repo = repo.replace("|", "/")[:30]
    safe_sum = " ".join(summary.replace("|", "/").split())[:400]
    packet = f"ALERT|{safe_repo}|{'1' if has_tts else '0'}|{safe_sum}\n"
    if ble_proc and ble_proc.poll() is None and ble_proc.stdin:
        try:
            ble_proc.stdin.write(packet)
            ble_proc.stdin.flush()
        except Exception as e:
            print(f"[BLE] Write error: {e}")


# ============================================================================
# HTTP Endpoints
# ============================================================================
def ensure_native_helpers() -> None:
    BIN_DIR.mkdir(parents=True, exist_ok=True)
    sdk = "/Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk"
    sdk_args = ["-isysroot", sdk] if os.path.exists(sdk) else []
    targets = [
        (BASE_DIR / "mac_stt.m", BIN_DIR / "mac_stt", ["Foundation", "Speech"]),
        (BASE_DIR / "ble_bridge.m", BIN_DIR / "ble_bridge", ["Foundation", "CoreBluetooth"]),
    ]
    for src, out, frameworks in targets:
        if src.exists() and not out.exists():
            fw_args = [arg for fw in frameworks for arg in ("-framework", fw)]
            subprocess.run(
                ["/usr/bin/clang", "-O2", "-fobjc-arc", *sdk_args, *fw_args, str(src), "-o", str(out)],
                check=False,
            )


@app.on_event("startup")
def on_startup() -> None:
    global ble_proc
    init_parakeet_asr()
    ensure_native_helpers()
    ble_bin = BIN_DIR / "ble_bridge"
    if ble_bin.exists():
        ble_proc = subprocess.Popen(
            [str(ble_bin)],
            stdin=subprocess.PIPE,
            text=True,
            bufsize=1,
        )
    print("[Hub] StickS3 100% BLE Hub listening on 127.0.0.1:8765 (Zero Wi-Fi / Zero LAN exposure)")


@app.on_event("shutdown")
def on_shutdown() -> None:
    for p in (ble_proc, mdns_proc):
        if p and p.poll() is None:
            p.terminate()


@app.get("/health")
def health() -> dict:
    return {"ok": True, "notes_count": len(load_notes())}


@app.post("/api/voice", response_class=PlainTextResponse)
async def receive_voice(
    request: Request,
    mode: str = Query("walkie"),
    offline: int = Query(0),
    bat: int = Query(-1),
    wifi_ms: int = Query(0),
) -> str:
    raw = await request.body()
    if len(raw) <= 44:
        return ""

    stamp = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    note_id = f"{stamp}-{uuid.uuid4().hex[:6]}"
    wav_path = AUDIO_DIR / f"{note_id}.wav"
    wav_path.write_bytes(raw)

    text = transcribe_wav(wav_path)
    print(f"[Voice] mode={mode} offline={offline} wifi={wifi_ms}ms bat={bat}% -> {text!r}")

    if not text:
        return "(No speech recognized)"

    # Always record in capsule history; if walkie & live, also fire straight into Ghostty!
    notes = load_notes()
    notes.append(
        {
            "id": note_id,
            "created_at": dt.datetime.now().isoformat(timespec="seconds"),
            "mode": mode,
            "offline_synced": bool(offline),
            "text": text,
            "wav_path": str(wav_path),
            "processed": (mode == "walkie" and not offline),
        }
    )
    save_notes(notes)

    with INBOX_MD.open("a", encoding="utf-8") as md:
        tag = "[WALKIE]" if (mode == "walkie" and not offline) else "[CAPSULE]"
        md.write(f"- `{dt.datetime.now().strftime('%Y-%m-%d %H:%M')}` {tag} {text}\n")

    if mode == "walkie" and not offline:
        send_prompt_to_ghostty(text)

    return text


@app.post("/api/claude-stop")
async def claude_stop_hook(request: Request) -> dict:
    payload = await request.json()
    repo = payload.get("repo") or "Claude"
    summary = payload.get("summary") or "Auto-Mode turn complete."
    speak = bool(payload.get("speak", True))

    has_tts = synthesize_16k_pcm(f"{repo}: {summary}") if speak else False
    push_ble_alert(repo, summary, has_tts)
    return {"ok": True, "tts_ready": has_tts}


@app.get("/api/tts-latest")
def get_latest_tts() -> Response:
    if not LATEST_TTS_PCM.exists():
        return Response(content=b"", status_code=204)
    return Response(content=LATEST_TTS_PCM.read_bytes(), media_type="application/octet-stream")


@app.post("/api/panic")
def panic_ctrl_c() -> dict:
    signaled = halt_claude_auto_mode()
    print(f"[PANIC] Sent SIGINT/Esc to {signaled} Claude Code process(es)!")
    return {"ok": True, "signaled_processes": signaled}


if __name__ == "__main__":
    uvicorn.run(app, host="127.0.0.1", port=8765, log_level="info")
