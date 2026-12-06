import io
import json
import math
import os
import socket
import struct
import tempfile
import threading
import time
import unittest
import uuid
import wave
from contextlib import contextmanager
from http.client import HTTPConnection
from pathlib import Path
from unittest.mock import patch

import uvicorn

from cardnote.server import MAX_CHUNK_BYTES, Recordings, create_app


TOKEN = "testDeviceToken0123456789abcdefgh"


@contextmanager
def serve(app):
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        port = listener.getsockname()[1]
        server = uvicorn.Server(uvicorn.Config(app, log_level="error"))
        thread = threading.Thread(target=server.run, kwargs={"sockets": [listener]}, daemon=True)
        thread.start()
        try:
            deadline = time.monotonic() + 5
            while not server.started and thread.is_alive() and time.monotonic() < deadline:
                time.sleep(0.01)
            if not server.started:
                raise RuntimeError("Test server failed to start")
            yield port
        finally:
            server.should_exit = True
            thread.join(timeout=5)


class LiveRecordingTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        directory = tempfile.TemporaryDirectory()
        cls.addClassCleanup(directory.cleanup)
        cls.path = Path(directory.name)
        with patch.dict(os.environ, {"CARDNOTE_DEVICE_TOKEN": TOKEN, "CARDNOTE_DATA_DIR": directory.name}):
            app = create_app()
        listener = serve(app)
        cls.port = listener.__enter__()
        cls.addClassCleanup(listener.__exit__, None, None, None)

    def setUp(self):
        self.id = uuid.uuid4().hex
        self.client = HTTPConnection("127.0.0.1", self.port, timeout=3)
        self.addCleanup(self.client.close)

    def call(self, method, suffix, body=None, *, authenticated=True, recording_id=None, response_header=None):
        path = f"/api/v1/live/{recording_id or self.id}{suffix}"
        headers = {"Authorization": "Bearer " + TOKEN} if authenticated else {}
        self.client.request(method, path, body=body, headers=headers)
        result = self.client.getresponse()
        value = result.getheader(response_header) if response_header else None
        payload = result.read()
        return result.status, value if response_header else payload

    def start(self):
        status, _ = self.call("POST", "/start?category=meeting&utc_seconds=0")
        self.assertEqual(status, 204)

    def check_audio(self, expected):
        status, audio = self.call("GET", "/audio")
        self.assertEqual(status, 200)
        with wave.open(io.BytesIO(audio)) as track:
            self.assertEqual(track.getparams()[:3], (1, 2, 16000))
            self.assertEqual(track.getnframes(), len(expected) // 2)
            self.assertEqual(track.readframes(track.getnframes()), expected)

    def test_streams_one_second_with_retry_and_bookmark(self):
        self.start()
        pcm = b"".join(
            struct.pack("<h", int(12000 * math.sin(index * math.tau * 440 / 16_000)))
            for index in range(16_000)
        )
        for offset in range(0, len(pcm), 8192):
            payload = pcm[offset:offset + 8192]
            self.assertEqual(self.call("PUT", f"/pcm?offset={offset}", payload)[0], 204)
            self.assertEqual(self.call("PUT", f"/pcm?offset={offset}", payload)[0], 204)
        self.assertEqual(self.call("POST", "/bookmark?sample=8000")[0], 204)
        self.assertEqual(self.call("POST", "/bookmark?sample=8000")[0], 204)
        self.assertEqual(self.call("POST", "/finish?pcm_bytes=32000")[0], 204)
        self.assertEqual(self.call("POST", "/finish?pcm_bytes=32000")[0], 204)
        self.check_audio(pcm)
        status, metadata = self.call("GET", "")
        self.assertEqual(status, 200)
        parsed = json.loads(metadata)
        self.assertEqual(parsed["bookmarks"], [8000])
        self.assertFalse(parsed["interrupted"])
        self.assertIsNone(parsed["device_utc_seconds"])
        self.client.request("GET", "/api/v1/live?limit=1", headers={"Authorization": f"Bearer {TOKEN}"})
        recent = self.client.getresponse()
        self.assertEqual(recent.status, 200)
        self.assertEqual(json.loads(recent.read())[0]["id"], self.id)

    def test_recovers_stale_recording_and_torn_last_sample(self):
        self.start()
        payload = bytes(range(32))
        self.assertEqual(self.call("PUT", "/pcm?offset=0", payload)[0], 204)
        self.assertEqual(self.call("POST", "/bookmark?sample=40")[0], 204)
        partial = self.path / f"{self.id}.part"
        with partial.open("ab") as file:
            file.write(b"\xa1")
        os.utime(partial, (1, 1))
        Recordings(self.path).recover_stale(120)
        self.check_audio(payload)
        self.assertTrue(json.loads(self.call("GET", "")[1])["interrupted"])
        self.assertEqual(json.loads(self.call("GET", "")[1])["bookmarks"], [])

    def test_deferred_upload_survives_stale_recovery_and_retries(self):
        start = "/deferred-start?category=journal&utc_seconds=0"
        finish = "/finish?pcm_bytes=8"
        self.assertEqual(self.call("POST", start, response_header="CardNote-Offset"), (204, "0"))
        self.assertEqual(self.call("PUT", "/pcm?offset=0", b"abcd")[0], 204)
        partial = self.path / f"{self.id}.part"
        with partial.open("ab") as file:
            file.write(b"e")
        os.utime(partial, (1, 1))
        Recordings(self.path).recover_stale(120)
        self.assertEqual(self.call("GET", "/audio")[0], 404)
        self.assertEqual(self.call("POST", finish + "&interrupted=true")[0], 409)
        self.assertEqual(self.call("POST", start, response_header="CardNote-Offset"), (204, "4"))
        self.assertEqual(self.call("PUT", "/pcm?offset=4", b"efgh")[0], 204)
        self.assertEqual(self.call("POST", "/bookmark?sample=2")[0], 204)
        self.assertEqual(self.call("POST", finish)[0], 204)
        self.assertEqual(self.call("POST", start, response_header="CardNote-Offset"), (204, "8"))
        self.assertEqual(self.call("POST", "/bookmark?sample=2")[0], 204)
        self.assertEqual(self.call("POST", finish)[0], 204)
        self.check_audio(b"abcdefgh")
        self.assertEqual(json.loads(self.call("GET", "")[1])["bookmarks"], [2])
        self.assertFalse(partial.exists())

    def test_resumes_after_part_of_chunk_was_written(self):
        self.start()
        partial = self.path / f"{self.id}.part"
        with partial.open("ab") as file:
            file.write(b"abc")
        self.assertEqual(self.call("PUT", "/pcm?offset=0", b"abcdefgh")[0], 204)
        self.assertEqual(self.call("POST", "/finish?pcm_bytes=8")[0], 204)
        self.check_audio(b"abcdefgh")

    def test_enforces_auth_offsets_size_and_finish_length(self):
        self.assertEqual(self.call("POST", "/start?category=meeting&utc_seconds=0", authenticated=False)[0], 401)
        self.assertEqual(self.call("POST", "/start?category=meeting&utc_seconds=0", recording_id="bad")[0], 422)
        self.start()
        self.assertEqual(self.call("PUT", "/pcm?offset=0", b"11")[0], 204)
        self.assertEqual(self.call("PUT", "/pcm?offset=0", b"22")[0], 409)
        self.assertEqual(self.call("PUT", "/pcm?offset=1", b"11")[0], 422)
        self.assertEqual(self.call("PUT", "/pcm?offset=4", b"11")[0], 409)
        self.assertEqual(self.call("PUT", "/pcm?offset=2", b"1" * (MAX_CHUNK_BYTES + 1))[0], 413)
        self.assertEqual(self.call("POST", "/finish?pcm_bytes=4")[0], 409)
        self.assertEqual(self.call("GET", "/audio")[0], 404)
        self.assertEqual(self.call("POST", "/finish?pcm_bytes=2")[0], 204)
        self.assertEqual(self.call("GET", "/audio", authenticated=False)[0], 401)
        self.assertEqual(self.call("PUT", "/pcm?offset=2", b"11")[0], 409)
