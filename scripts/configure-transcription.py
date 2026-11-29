#!/usr/bin/env python3
"""Store the DeepInfra key in the receiver's private .env file."""

import argparse
import getpass
import os
import re
import tempfile
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--auto", action="store_true", help="Transcribe new completed non-journal recordings")
    args = parser.parse_args()
    if not os.isatty(0):
        parser.error("Run this in an interactive terminal")
    target = Path(".env")
    if not target.is_file():
        parser.error("Run this from the deployed CardNote directory after creating .env")
    key = getpass.getpass("DeepInfra API key (hidden): ").strip()
    if not re.fullmatch(r"[A-Za-z0-9_.+\-/=]{16,256}", key):
        parser.error("The API key has an unexpected format")
    settings = {
        "DEEPINFRA_API_KEY": key,
        "CARDNOTE_AUTO_TRANSCRIBE": "1" if args.auto else "0",
    }
    lines = [
        line for line in target.read_text(encoding="utf-8").splitlines()
        if line.partition("=")[0].strip() not in settings
    ]
    lines.extend(f"{name}={value}" for name, value in settings.items())
    fd, temp = tempfile.mkstemp(prefix=".transcription-", dir=target.parent)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as file:
            file.write("\n".join(lines) + "\n")
            file.flush()
            os.fsync(file.fileno())
        os.replace(temp, target)
    finally:
        Path(temp).unlink(missing_ok=True)
    print("Saved to the private server .env. Restart the CardNote Compose service to load the key.")


if __name__ == "__main__":
    main()
