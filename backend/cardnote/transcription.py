import contextlib
import json
import math
import os
import sqlite3
import subprocess
import time
import urllib.error
import urllib.request
import uuid
import wave
from datetime import datetime, timezone
from http.client import HTTPException as HTTPProtocolError
from pathlib import Path


MODEL = "openai/whisper-large-v3-turbo"
ENDPOINT = f"https://api.deepinfra.com/v1/inference/{MODEL}"
CHUNK_SECONDS = 300
MAX_RESPONSE_BYTES = 4 * 1024 * 1024
MAX_ATTEMPTS = 3
LEASE_SECONDS = 240


class ProcessingError(Exception):
    def __init__(self, reason: str, retry: bool = False):
        super().__init__(reason)
        self.retry = retry


class NoRedirects(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, request, file, code, message, headers, new_url):
        return None


class DeepInfra:
    def __init__(self, key: str):
        self.key = key
        self.opener = urllib.request.build_opener(NoRedirects)

    def transcribe(self, audio: bytes, duration: float) -> dict:
        boundary = uuid.uuid4().hex
        header = (
            f"--{boundary}\r\nContent-Disposition: form-data; name=\"task\"\r\n\r\ntranscribe\r\n"
            f"--{boundary}\r\nContent-Disposition: form-data; name=\"audio\"; filename=\"clip.mp3\"\r\n"
            "Content-Type: audio/mpeg\r\n\r\n"
        ).encode("ascii")
        request = urllib.request.Request(
            ENDPOINT, header + audio + f"\r\n--{boundary}--\r\n".encode("ascii"),
            headers={
                "Authorization": f"Bearer {self.key}",
                "Content-Type": f"multipart/form-data; boundary={boundary}",
            },
        )
        try:
            with self.opener.open(request, timeout=90) as response:
                payload = response.read(MAX_RESPONSE_BYTES + 1)
        except urllib.error.HTTPError as error:
            error.close()
            raise ProcessingError(
                f"DeepInfra HTTP {error.code}", error.code in {408, 429} or error.code >= 500,
            ) from None
        except (OSError, HTTPProtocolError) as error:
            raise ProcessingError("DeepInfra connection failed", retry=True) from error
        if len(payload) > MAX_RESPONSE_BYTES:
            raise ProcessingError("DeepInfra response was too large")
        try:
            result = json.loads(payload)
            text = result["text"]
            if not isinstance(text, str):
                raise ValueError("Missing transcript text")
            segments = []
            for segment in result.get("segments") or []:
                start, end = float(segment["start"]), float(segment["end"])
                if not math.isfinite(start) or not math.isfinite(end) or not isinstance(segment["text"], str):
                    raise ValueError("Invalid segment")
                start, end = max(0, start), min(end, duration)
                if start < end:
                    segments.append({"start": start, "end": end, "text": segment["text"]})
            language = result.get("language")
            cost = (result.get("inference_status") or {}).get("cost")
            if not isinstance(cost, (int, float)) or not math.isfinite(cost) or cost < 0:
                cost = None
        except (TypeError, ValueError, KeyError, AttributeError, OverflowError) as error:
            raise ProcessingError("DeepInfra returned invalid transcript data") from error
        return {
            "text": text.strip(), "segments": segments,
            "language": language if isinstance(language, str) else None, "cost_usd": cost,
        }


def encode_chunk(wav: Path, start: int, duration: float) -> bytes:
    try:
        result = subprocess.run([
            "ffmpeg", "-nostdin", "-v", "error", "-ss", str(start), "-i", str(wav),
            "-t", str(duration), "-map", "0:a:0", "-map_metadata", "-1", "-ac", "1",
            "-ar", "16000", "-c:a", "libmp3lame", "-b:a", "32k", "-f", "mp3", "pipe:1",
        ], capture_output=True, timeout=30, check=True)
    except (subprocess.SubprocessError, OSError) as error:
        raise ProcessingError("Could not prepare audio with FFmpeg") from error
    if not result.stdout:
        raise ProcessingError("Empty audio chunk")
    return result.stdout


def utc_month() -> tuple[str, float]:
    now = datetime.now(timezone.utc)
    next_month = datetime(
        now.year + (now.month == 12), now.month % 12 + 1, 1, tzinfo=timezone.utc,
    )
    return now.strftime("%Y-%m"), next_month.timestamp()


class Jobs:
    def __init__(
        self, directory: Path, provider: DeepInfra | None, monthly_minutes: int, *, auto_share: bool = False,
    ):
        self.directory = directory
        self.database = directory / "transcriptions.sqlite3"
        self.provider = provider
        self.budget_seconds = monthly_minutes * 60
        self.auto_share = auto_share
        with self.connect() as db:
            db.execute("PRAGMA journal_mode=WAL")
            db.executescript("""
                CREATE TABLE IF NOT EXISTS transcription_jobs (
                    recording TEXT PRIMARY KEY,
                    status TEXT NOT NULL DEFAULT 'queued',
                    attempts INTEGER NOT NULL DEFAULT 0,
                    next_at REAL NOT NULL DEFAULT 0,
                    lease TEXT,
                    lease_until REAL NOT NULL DEFAULT 0,
                    error TEXT,
                    result TEXT,
                    approved INTEGER NOT NULL DEFAULT 0
                );
                CREATE TABLE IF NOT EXISTS transcription_chunks (
                    recording TEXT NOT NULL,
                    offset INTEGER NOT NULL,
                    result TEXT NOT NULL,
                    PRIMARY KEY (recording, offset)
                );
                CREATE TABLE IF NOT EXISTS transcription_usage (
                    month TEXT PRIMARY KEY,
                    seconds INTEGER NOT NULL
                );
            """)

    @contextlib.contextmanager
    def connect(self):
        with contextlib.closing(sqlite3.connect(self.database, timeout=15)) as db:
            db.row_factory = sqlite3.Row
            with db:
                yield db

    def enqueue(self, recording: str, retry: bool = False):
        with self.connect() as db:
            db.execute("INSERT OR IGNORE INTO transcription_jobs(recording) VALUES (?)", (recording,))
            if retry:
                db.execute("""
                    UPDATE transcription_jobs SET status='queued', attempts=0, next_at=0, error=NULL
                    WHERE recording=? AND status IN ('failed', 'budget_wait')
                """, (recording,))

    def restore_requests(self):
        for wav in self.directory.glob("*.wav"):
            try:
                metadata = json.loads(wav.with_suffix(".json").read_text(encoding="utf-8"))
            except (OSError, ValueError):
                continue
            if isinstance(metadata, dict) and metadata.get("transcription_requested"):
                self.enqueue(wav.stem)

    def claim(self) -> sqlite3.Row | None:
        now = time.time()
        with self.connect() as db:
            db.execute("BEGIN IMMEDIATE")
            db.execute("""
                UPDATE transcription_jobs SET status='failed', lease=NULL, error='Worker stopped repeatedly'
                WHERE status='running' AND lease_until <= ? AND attempts >= ?
            """, (now, MAX_ATTEMPTS))
            row = db.execute("""
                SELECT * FROM transcription_jobs
                WHERE (status IN ('queued', 'budget_wait') AND next_at <= ?)
                   OR (status='running' AND lease_until <= ?)
                ORDER BY next_at, rowid LIMIT 1
            """, (now, now)).fetchone()
            if row is None:
                return None
            db.execute("""
                UPDATE transcription_jobs
                SET status='running', attempts=attempts+1, lease=?, lease_until=?, error=NULL
                WHERE recording=?
            """, (uuid.uuid4().hex, now + LEASE_SECONDS, row["recording"]))
            return db.execute(
                "SELECT * FROM transcription_jobs WHERE recording=?", (row["recording"],),
            ).fetchone()

    def reserve(self, job, seconds: int) -> bool:
        month, next_month = utc_month()
        with self.connect() as db:
            db.execute("BEGIN IMMEDIATE")
            lease = db.execute("""
                UPDATE transcription_jobs SET lease_until=? WHERE recording=? AND lease=?
            """, (time.time() + LEASE_SECONDS, job["recording"], job["lease"]))
            if lease.rowcount != 1:
                return False
            usage = db.execute("SELECT seconds FROM transcription_usage WHERE month=?", (month,)).fetchone()
            used = usage["seconds"] if usage else 0
            if seconds + used > self.budget_seconds:
                db.execute("""
                    UPDATE transcription_jobs
                    SET status='budget_wait', next_at=?, attempts=attempts-1, lease=NULL,
                        error='Monthly transcription limit reached'
                    WHERE recording=? AND lease=?
                """, (next_month, job["recording"], job["lease"]))
                return False
            db.execute("""
                INSERT INTO transcription_usage VALUES (?, ?)
                ON CONFLICT(month) DO UPDATE SET seconds=seconds+excluded.seconds
            """, (month, seconds))
            return True

    def save_chunk(self, job, offset: int, result: dict) -> bool:
        with self.connect() as db:
            row = db.execute("""
                INSERT INTO transcription_chunks
                SELECT recording, ?, ? FROM transcription_jobs WHERE recording=? AND lease=?
                ON CONFLICT(recording, offset) DO NOTHING
            """, (offset, json.dumps(result, ensure_ascii=False), job["recording"], job["lease"]))
            return row.rowcount == 1

    def work_once(self) -> bool:
        if self.provider is None:
            return False
        job = self.claim()
        if job is None:
            return False
        recording = job["recording"]
        try:
            wav = self.directory / f"{recording}.wav"
            try:
                with wave.open(str(wav)) as handle:
                    duration = handle.getnframes() / handle.getframerate()
            except (wave.Error, EOFError, OSError) as error:
                raise ProcessingError("Recording WAV is unavailable or invalid") from error
            if duration <= 0:
                raise ProcessingError("Recording contains no audio")
            with self.connect() as db:
                completed = {
                    row["offset"]: json.loads(row["result"])
                    for row in db.execute("SELECT * FROM transcription_chunks WHERE recording=?", (recording,))
                }
            for offset in range(0, math.ceil(duration), CHUNK_SECONDS):
                if offset in completed:
                    continue
                length = min(CHUNK_SECONDS, duration - offset)
                audio = encode_chunk(wav, offset, length)
                if not self.reserve(job, math.ceil(length)):
                    return True
                chunk = self.provider.transcribe(audio, length)
                if not self.save_chunk(job, offset, chunk):
                    return True
                completed[offset] = chunk

            chunks = [(offset, completed[offset]) for offset in sorted(completed)]
            costs = [chunk["cost_usd"] for _, chunk in chunks]
            result = {
                "recording": recording, "model": MODEL, "duration_seconds": duration,
                "text": "\n".join(chunk["text"] for _, chunk in chunks if chunk["text"]),
                "languages": list(dict.fromkeys(chunk["language"] for _, chunk in chunks if chunk["language"])),
                "segments": [
                    {"start": offset + item["start"], "end": offset + item["end"], "text": item["text"]}
                    for offset, chunk in chunks for item in chunk["segments"]
                ],
                "provider_cost_usd": sum(costs) if all(cost is not None for cost in costs) else None,
            }
            with self.connect() as db:
                db.execute("""
                    UPDATE transcription_jobs SET status='completed', result=?, lease=NULL, approved=?
                    WHERE recording=? AND lease=?
                """, (json.dumps(result, ensure_ascii=False), self.auto_share, recording, job["lease"]))
        except ProcessingError as error:
            retry = error.retry and job["attempts"] < MAX_ATTEMPTS
            with self.connect() as db:
                db.execute("""
                    UPDATE transcription_jobs SET status=?, next_at=?, error=?, lease=NULL
                    WHERE recording=? AND lease=?
                """, ("queued" if retry else "failed", time.time() + 20 * job["attempts"], str(error),
                      recording, job["lease"]))
        return True

    def get(self, recording: str) -> dict | None:
        with self.connect() as db:
            row = db.execute("""
                SELECT status, error, result, approved FROM transcription_jobs WHERE recording=?
            """, (recording,)).fetchone()
        if row is None:
            return None
        return {
            "status": row["status"], "error": row["error"], "approved": bool(row["approved"]),
            "transcript": json.loads(row["result"]) if row["result"] else None,
        }

    def set_approval(self, recording: str, approved: bool) -> bool:
        with self.connect() as db:
            row = db.execute("""
                UPDATE transcription_jobs SET approved=? WHERE recording=? AND status='completed'
            """, (approved, recording))
            return row.rowcount == 1

    def approved(self, limit: int) -> list[dict]:
        with self.connect() as db:
            rows = db.execute("""
                SELECT recording, result FROM transcription_jobs
                WHERE approved=1 AND status='completed' ORDER BY rowid DESC LIMIT ?
            """, (limit,)).fetchall()
        return [{"id": row["recording"], "languages": json.loads(row["result"])["languages"]} for row in rows]
