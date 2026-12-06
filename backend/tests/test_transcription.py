import json
import os
import struct
import tempfile
import time
import unittest
import wave
from http.client import HTTPConnection
from pathlib import Path
from unittest.mock import patch

from cardnote.server import Recordings, create_app
from cardnote.transcription import DeepInfra, Jobs, ProcessingError
from test_live import serve


RECORDING = "1" * 32


class Response:
    def __init__(self, result):
        self.result = result

    def __enter__(self):
        return self

    def __exit__(self, *args):
        return False

    def read(self, size):
        return json.dumps(self.result).encode()[:size]


class FakeProvider:
    def __init__(self, outcomes):
        self.outcomes = iter(outcomes)
        self.calls = []

    def transcribe(self, audio, duration):
        self.calls.append((audio, duration))
        outcome = next(self.outcomes)
        if isinstance(outcome, Exception):
            raise outcome
        return {
            "text": outcome, "language": "ja", "cost_usd": 0.001,
            "segments": [{"start": 0.0, "end": duration, "text": outcome}],
        }


class TranscriptionTests(unittest.TestCase):
    def setUp(self):
        space = tempfile.TemporaryDirectory()
        self.addCleanup(space.cleanup)
        self.directory = Path(space.name)

    def put_wav(self, seconds, recording=RECORDING):
        with wave.open(str(self.directory / f"{recording}.wav"), "wb") as handle:
            handle.setparams((1, 2, 16000, 0, "NONE", "not compressed"))
            handle.writeframes(struct.pack("<h", 2000) * int(16000 * seconds))

    def test_deepinfra_request_and_response(self):
        provider = DeepInfra("synthetic-key")
        reply = Response({
            "text": "こんにちは", "language": "ja", "segments": [
                {"start": 0.1, "end": 12, "text": "こんにちは"},
            ], "inference_status": {"cost": 0.0001},
        })
        with patch.object(provider.opener, "open", return_value=reply) as request:
            result = provider.transcribe(b"synthetic mp3", 1.5)
        outgoing = request.call_args.args[0]
        self.assertEqual(outgoing.full_url, "https://api.deepinfra.com/v1/inference/openai/whisper-large-v3-turbo")
        self.assertEqual(outgoing.get_header("Authorization"), "Bearer synthetic-key")
        self.assertIn(b'name="task"\r\n\r\ntranscribe\r\n', outgoing.data)
        self.assertIn(b'name="audio"; filename="clip.mp3"', outgoing.data)
        self.assertIn(b"synthetic mp3", outgoing.data)
        self.assertEqual(result["segments"][0]["end"], 1.5)
        self.assertEqual(result["text"], "こんにちは")
        self.assertEqual(result["cost_usd"], 0.0001)

    def test_persistent_queue_resumes_chunks_with_global_offsets(self):
        self.put_wav(1.5)
        provider = FakeProvider(["最初", ProcessingError("Rate limited", retry=True)])
        jobs = Jobs(self.directory, provider, monthly_minutes=10)
        jobs.enqueue(RECORDING)
        jobs.enqueue(RECORDING)
        with patch("cardnote.transcription.CHUNK_SECONDS", 1):
            self.assertTrue(jobs.work_once())
            self.assertEqual(jobs.get(RECORDING)["status"], "queued")
            self.assertEqual(len(provider.calls), 2)
            self.assertGreater(len(provider.calls[0][0]), 100)
            with jobs.connect() as db:
                db.execute("UPDATE transcription_jobs SET next_at=0")
            resumed_provider = FakeProvider(["次"])
            resumed = Jobs(self.directory, resumed_provider, monthly_minutes=10)
            self.assertTrue(resumed.work_once())
            self.assertEqual(len(resumed_provider.calls), 1)
            note = resumed.get(RECORDING)
            self.assertEqual(note["status"], "completed")
            self.assertEqual(note["transcript"]["text"], "最初\n次")
            self.assertEqual(note["transcript"]["segments"][1]["start"], 1.0)
            self.assertEqual(note["transcript"]["languages"], ["ja"])
            self.assertFalse(resumed.work_once())

    def test_budget_and_expired_lease(self):
        self.put_wav(0.5)
        provider = FakeProvider(["話"])
        jobs = Jobs(self.directory, provider, monthly_minutes=0)
        jobs.enqueue(RECORDING)
        first = jobs.claim()
        self.assertIsNotNone(first)
        self.assertIsNone(jobs.claim())
        with jobs.connect() as db:
            db.execute("UPDATE transcription_jobs SET lease_until=?", (time.time() - 1,))
        self.assertTrue(jobs.work_once())
        self.assertFalse(provider.calls)
        self.assertEqual(jobs.get(RECORDING)["status"], "budget_wait")
        self.assertFalse(jobs.save_chunk(first, 0, {"text": "stale worker"}))

    def test_auto_queue_only_marks_eligible_new_recordings(self):
        choices = [("general", False, True), ("journal", False, True), ("meeting", True, False)]
        recordings = Recordings(self.directory, auto_transcribe=True)
        for index, (category, interrupted, expected) in enumerate(choices):
            key = str(index) * 32
            recordings.start(key, category, 0)
            recordings.append(key, 0, bytes(320))
            recordings.finish(key, 320, interrupted)
            self.assertEqual(bool(recordings.metadata(key).get("transcription_requested")), expected)
        jobs = Jobs(self.directory, None, monthly_minutes=0)
        jobs.restore_requests()
        self.assertEqual(jobs.get("0" * 32)["status"], "queued")
        self.assertEqual(jobs.get("1" * 32)["status"], "queued")
        self.assertIsNone(jobs.get("2" * 32))

    def test_auto_share_publishes_only_completed_transcripts_and_respects_revocation(self):
        self.put_wav(0.5)
        jobs = Jobs(self.directory, FakeProvider(["test note"]), monthly_minutes=10, auto_share=True)
        jobs.enqueue(RECORDING)
        self.assertFalse(jobs.get(RECORDING)["approved"])
        self.assertEqual(jobs.approved(10), [])

        self.assertTrue(jobs.work_once())
        self.assertTrue(jobs.get(RECORDING)["approved"])
        self.assertEqual(jobs.approved(10), [{"id": RECORDING, "languages": ["ja"]}])

        self.assertTrue(jobs.set_approval(RECORDING, False))
        jobs.enqueue(RECORDING, retry=True)
        self.assertFalse(jobs.work_once())
        self.assertEqual(jobs.approved(10), [])

    def test_notes_token_requires_explicit_approval(self):
        device = "device" + "d" * 32
        hermes = "hermes" + "h" * 32
        self.put_wav(0.5)
        with patch.dict(os.environ, {
            "CARDNOTE_DATA_DIR": str(self.directory), "CARDNOTE_DEVICE_TOKEN": device,
            "CARDNOTE_HERMES_TOKEN": hermes, "DEEPINFRA_API_KEY": "",
        }):
            app = create_app()
        Recordings(self.directory)._write_metadata(RECORDING, {
            "category": "general", "received_at": "2026-11-29T00:00:00+00:00", "bookmarks": [],
        })
        jobs = Jobs(self.directory, FakeProvider(["test note"]), monthly_minutes=10)
        jobs.enqueue(RECORDING)
        jobs.work_once()
        note_path = f"/api/v1/notes/{RECORDING}"
        main_path = f"/api/v1/live/{RECORDING}"
        with serve(app) as port:
            client = HTTPConnection("127.0.0.1", port, timeout=3)
            try:
                def call(method, path, token):
                    client.request(method, path, headers={"Authorization": f"Bearer {token}"})
                    response = client.getresponse()
                    return response.status, json.loads(response.read())

                self.assertEqual(call("GET", note_path, device)[0], 401)
                self.assertEqual(call("GET", note_path, hermes)[0], 404)
                self.assertEqual(call("GET", main_path + "/audio", hermes)[0], 401)
                self.assertEqual(call("PUT", main_path + "/transcription/approval?approved=true", device)[0], 200)
                self.assertEqual(call("GET", note_path, hermes)[1]["transcript"]["text"], "test note")
                self.assertEqual(call("GET", "/api/v1/notes", hermes)[1][0]["id"], RECORDING)
                self.assertEqual(call("PUT", main_path + "/transcription/approval?approved=false", device)[0], 200)
                self.assertEqual(call("GET", note_path, hermes)[0], 404)
            finally:
                client.close()
