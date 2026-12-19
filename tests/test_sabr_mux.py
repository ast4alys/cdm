"""Run the offline SABR assembler and native remuxer in a private directory."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

# Authored fixtures contain four black MPEG-4 Part 2 frames, silent AAC and
# Opus, and a single red PNG pixel. The fragmented MP4 files preserve the
# initialization/media boundary used by the synthetic UMP response.
fixtures = Path(__file__).resolve().parent / "fixtures" / "sabr"
with tempfile.TemporaryDirectory(prefix="cdm-sabr-mux-") as directory:
    for name in ("video.mp4", "audio.m4a", "audio.webm", "cover.png"):
        shutil.copyfile(fixtures / name, Path(directory) / name)
    (Path(directory) / "captions.vtt").write_bytes(
        b"WEBVTT\n\n00:00:00.020 --> 00:00:00.120\nFixture caption\n")
    subprocess.run([Path(sys.argv[1]).resolve()], cwd=directory, check=True)
