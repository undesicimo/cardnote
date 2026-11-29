import asyncio
import contextlib
import fcntl
import hmac
import json
import logging
import os
import struct
import tempfile
import time
from datetime import datetime, timezone
from pathlib import Path

from fastapi import Depends, FastAPI, Header, HTTPException, Path as Parameter, Query, Request, Response
from fastapi.responses import FileResponse
from starlette.concurrency import run_in_threadpool


SAMPLE_RATE = 16_000
FRAME_BYTES = 2
WAV_HEADER_BYTES = 44
MAX_CHUNK_BYTES = 16_384
MAX_PCM_BYTES = 4 * 60 * 60 * SAMPLE_RATE * FRAME_BYTES
CATEGORIES = {"general", "business", "meeting", "reminder", "journal"}
LIVE_PATH = "/api/v1/live"
LOG = logging.getLogger("cardnote")


def wav_header(pcm_bytes: int) -> bytes:
    return struct.pack(
        "<4sI4s4sIHHIIHH4sI",
        b"RIFF", 36 + pcm_bytes, b"WAVE", b"fmt ", 16, 1, 1, SAMPLE_RATE,
        SAMPLE_RATE * FRAME_BYTES, FRAME_BYTES, 16, b"data", pcm_bytes,
    )


def _sync_directory(path: Path) -> None:
    fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


class Recordings:
    def __init__(self, directory: Path):
        self.directory = directory
        directory.mkdir(parents=True, exist_ok=True, mode=0o700)

    def _path(self, recording: str, extension: str) -> Path:
        return self.directory / f"{recording}.{extension}"

    @contextlib.contextmanager
    def _locked(self):
        with (self.directory / ".lock").open("ab") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            yield

    def _write_metadata(self, recording: str, metadata: dict) -> None:
        fd, temporary = tempfile.mkstemp(prefix=".metadata-", dir=self.directory)
        temporary = Path(temporary)
        try:
            with os.fdopen(fd, "w") as file:
                json.dump(metadata, file, ensure_ascii=False, indent=2)
                file.write("\n")
                file.flush()
                os.fsync(file.fileno())
            os.replace(temporary, self._path(recording, "json"))
            _sync_directory(self.directory)
        finally:
            temporary.unlink(missing_ok=True)

    def metadata(self, recording: str) -> dict:
        try:
            return json.loads(self._path(recording, "json").read_text(encoding="utf-8"))
        except FileNotFoundError as error:
            raise HTTPException(404, "Recording not found") from error

    def start(self, recording: str, category: str, utc_seconds: int) -> None:
        with self._locked():
            partial = self._path(recording, "part")
            metadata_path = self._path(recording, "json")
            if metadata_path.exists():
                metadata = self.metadata(recording)
                if (metadata["category"], metadata["device_utc_seconds"]) != (category, utc_seconds or None):
                    raise HTTPException(409, "Recording ID is already in use")
                if self._path(recording, "wav").exists():
                    return
            else:
                self._write_metadata(recording, {
                    "id": recording,
                    "category": category,
                    "device_utc_seconds": utc_seconds or None,
                    "received_at": datetime.now(timezone.utc).isoformat(),
                    "sample_rate": SAMPLE_RATE,
                    "bookmarks": [],
                })
            if not partial.exists() or partial.stat().st_size < WAV_HEADER_BYTES:
                with partial.open("wb") as file:
                    file.write(wav_header(0))
                    file.flush()
                    os.fsync(file.fileno())
                _sync_directory(self.directory)

    def append(self, recording: str, offset: int, payload: bytes) -> None:
        with self._locked():
            final = self._path(recording, "wav")
            partial = self._path(recording, "part")
            is_final = final.exists()
            current = final if is_final else partial
            try:
                file = current.open("rb" if is_final else "r+b", buffering=0)
            except FileNotFoundError as error:
                raise HTTPException(404, "Recording not found") from error
            with file:
                data_size = file.seek(0, os.SEEK_END) - WAV_HEADER_BYTES
                if offset > data_size or (is_final and offset + len(payload) > data_size):
                    raise HTTPException(409, "Unexpected PCM offset")
                overlap = min(len(payload), data_size - offset)
                file.seek(WAV_HEADER_BYTES + offset)
                if overlap and file.read(overlap) != payload[:overlap]:
                    raise HTTPException(409, "PCM differs from stored data")
                if overlap < len(payload):
                    remaining = memoryview(payload)[overlap:]
                    while remaining:
                        written = file.write(remaining)
                        if not written:
                            raise OSError("Failed to make progress writing audio")
                        remaining = remaining[written:]
                if not is_final:
                    os.fsync(file.fileno())

    def bookmark(self, recording: str, sample_offset: int) -> None:
        with self._locked():
            metadata = self.metadata(recording)
            bookmarks = metadata["bookmarks"]
            if sample_offset in bookmarks:
                return
            if self._path(recording, "wav").exists() or not self._path(recording, "part").exists():
                raise HTTPException(409, "Recording is closed")
            if len(bookmarks) >= 1024:
                raise HTTPException(409, "Bookmark limit reached")
            metadata["bookmarks"] = sorted([*bookmarks, sample_offset])
            self._write_metadata(recording, metadata)

    def _finish_locked(self, recording: str, expected: int, interrupted: bool) -> None:
        final = self._path(recording, "wav")
        if final.exists():
            if not interrupted and final.stat().st_size != WAV_HEADER_BYTES + expected:
                raise HTTPException(409, "Recording has a different length")
            return
        partial = self._path(recording, "part")
        metadata = self.metadata(recording)
        try:
            with partial.open("r+b") as file:
                pcm_bytes = file.seek(0, os.SEEK_END) - WAV_HEADER_BYTES
                if not interrupted and pcm_bytes != expected:
                    raise HTTPException(409, "Recording is missing audio")
                pcm_bytes -= pcm_bytes % FRAME_BYTES
                if pcm_bytes <= 0:
                    raise HTTPException(409, "No complete samples were received")
                if pcm_bytes > MAX_PCM_BYTES:
                    raise HTTPException(409, "Recording exceeds maximum length")
                file.truncate(WAV_HEADER_BYTES + pcm_bytes)
                file.seek(0)
                file.write(wav_header(pcm_bytes))
                file.flush()
                os.fsync(file.fileno())
        except FileNotFoundError as error:
            raise HTTPException(404, "Recording not found") from error
        metadata["interrupted"] = interrupted
        metadata["pcm_bytes"] = pcm_bytes
        metadata["bookmarks"] = [
            sample for sample in metadata["bookmarks"] if sample <= pcm_bytes // FRAME_BYTES
        ]
        self._write_metadata(recording, metadata)
        os.replace(partial, final)
        _sync_directory(self.directory)

    def finish(self, recording: str, expected: int, interrupted: bool) -> None:
        with self._locked():
            self._finish_locked(recording, expected, interrupted)

    def recover_stale(self, idle_seconds: float) -> None:
        cutoff = time.time() - idle_seconds
        with self._locked():
            for partial in self.directory.glob("*.part"):
                info = partial.stat()
                if info.st_mtime >= cutoff:
                    continue
                if info.st_size < WAV_HEADER_BYTES + FRAME_BYTES:
                    partial.unlink()
                    self._path(partial.stem, "json").unlink(missing_ok=True)
                    _sync_directory(self.directory)
                    continue
                try:
                    self._finish_locked(partial.stem, 0, interrupted=True)
                except (HTTPException, OSError):
                    LOG.exception("Could not recover recording %s", partial.stem)

    def audio(self, recording: str) -> Path:
        path = self._path(recording, "wav")
        if not path.is_file():
            raise HTTPException(404, "Finished recording not found")
        return path


def create_app() -> FastAPI:
    token = os.environ.get("CARDNOTE_DEVICE_TOKEN", "")
    if not 32 <= len(token) <= 96 or not token.isascii() or not token.isalnum():
        raise RuntimeError("CARDNOTE_DEVICE_TOKEN must contain 32–96 ASCII letters or digits")
    recordings = Recordings(Path(os.environ.get("CARDNOTE_DATA_DIR", "data/live")))
    idle_seconds = float(os.environ.get("CARDNOTE_STALE_SECONDS", "120"))
    if not 5 <= idle_seconds <= 3600:
        raise RuntimeError("CARDNOTE_STALE_SECONDS must be between 5 and 3600")

    @contextlib.asynccontextmanager
    async def lifespan(app):
        async def recover():
            while True:
                try:
                    await run_in_threadpool(recordings.recover_stale, idle_seconds)
                except OSError:
                    LOG.exception("Could not scan for interrupted recordings")
                await asyncio.sleep(min(15, idle_seconds))

        task = asyncio.create_task(recover())
        try:
            yield
        finally:
            task.cancel()
            with contextlib.suppress(asyncio.CancelledError):
                await task

    app = FastAPI(lifespan=lifespan)

    def authorize(authorization: str = Header(default="")) -> None:
        received = authorization.encode("utf-8")
        if not hmac.compare_digest(received, f"Bearer {token}".encode("ascii")):
            raise HTTPException(401, "Invalid device credentials", headers={"WWW-Authenticate": "Bearer"})

    @app.get("/health")
    def health():
        return {"status": "ok"}

    recording_id = Parameter(pattern=r"^[0-9a-f]{32}$")
    authenticated = [Depends(authorize)]

    @app.post(LIVE_PATH + "/{recording}/start", status_code=204, dependencies=authenticated)
    def start(category: str, utc_seconds: int = Query(ge=0), recording: str = recording_id):
        if category not in CATEGORIES:
            raise HTTPException(422, "Unsupported recording category")
        recordings.start(recording, category, utc_seconds)
        return Response(status_code=204)

    @app.put(LIVE_PATH + "/{recording}/pcm", status_code=204, dependencies=authenticated)
    async def append(request: Request, offset: int = Query(ge=0), recording: str = recording_id):
        if offset % FRAME_BYTES:
            raise HTTPException(422, "PCM offset is not sample aligned")
        payload = bytearray()
        async for chunk in request.stream():
            if len(payload) + len(chunk) > MAX_CHUNK_BYTES:
                raise HTTPException(413, "PCM chunk is too large")
            payload.extend(chunk)
        if not payload or len(payload) % FRAME_BYTES:
            raise HTTPException(422, "PCM payload is empty or not sample aligned")
        if offset + len(payload) > MAX_PCM_BYTES:
            raise HTTPException(413, "Recording is too large")
        await run_in_threadpool(recordings.append, recording, offset, bytes(payload))
        return Response(status_code=204)

    @app.post(LIVE_PATH + "/{recording}/bookmark", status_code=204, dependencies=authenticated)
    def bookmark(sample: int = Query(ge=0, le=MAX_PCM_BYTES // FRAME_BYTES), recording: str = recording_id):
        recordings.bookmark(recording, sample)
        return Response(status_code=204)

    @app.post(LIVE_PATH + "/{recording}/finish", status_code=204, dependencies=authenticated)
    def finish(
        pcm_bytes: int = Query(ge=0, le=MAX_PCM_BYTES),
        interrupted: bool = False,
        recording: str = recording_id,
    ):
        if pcm_bytes % FRAME_BYTES:
            raise HTTPException(422, "PCM length is not sample aligned")
        recordings.finish(recording, pcm_bytes, interrupted)
        return Response(status_code=204)

    @app.get(LIVE_PATH + "/{recording}", dependencies=authenticated)
    def metadata(recording: str = recording_id):
        return recordings.metadata(recording)

    @app.get(LIVE_PATH + "/{recording}/audio", dependencies=authenticated)
    def audio(recording: str = recording_id):
        return FileResponse(recordings.audio(recording), media_type="audio/wav", filename=f"{recording}.wav")

    return app
