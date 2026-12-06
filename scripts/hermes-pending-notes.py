#!/usr/bin/env python3
"""Wake the Hermes organizer only when a shared CardNote transcript needs a note."""

import argparse
import json
import re
import urllib.request
from pathlib import Path


class NoRedirects(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, request, file, code, message, headers, new_url):
        return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--url", required=True, help="CardNote receiver origin")
    parser.add_argument("--token-file", type=Path, required=True)
    parser.add_argument("--notes-dir", type=Path, required=True)
    parser.add_argument("--exclude", action="append", default=[], help="Recording ID to skip")
    args = parser.parse_args()
    if args.token_file.stat().st_mode & 0o077:
        parser.error("Set the notes token file to mode 0600")
    token = args.token_file.read_text(encoding="ascii").strip()
    if not re.fullmatch(r"[A-Za-z0-9]{32,96}", token):
        parser.error("Invalid notes token")
    request = urllib.request.Request(
        args.url.rstrip("/") + "/api/v1/notes?limit=100",
        headers={"Authorization": f"Bearer {token}"},
    )
    opener = urllib.request.build_opener(NoRedirects)
    with opener.open(request, timeout=10) as response:
        notes = json.load(response)
    pending = []
    for note in reversed(notes):
        recording = note["id"]
        if not re.fullmatch(r"[0-9a-f]{32}", recording):
            raise ValueError("Unexpected recording ID from CardNote")
        if recording not in args.exclude and not (args.notes_dir / f"{recording}.md").is_file():
            pending.append(recording)

    print(json.dumps({"wakeAgent": bool(pending), "pending_recording_ids": pending[:5]}))


if __name__ == "__main__":
    main()
