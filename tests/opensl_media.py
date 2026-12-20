"""Generate small synthetic audio fixtures and serve the HTTP probe over loopback."""

import contextlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import shutil
import subprocess
import sys
import threading


def generate(directory):
    directory.mkdir(parents=True, exist_ok=True)
    if not shutil.which("gst-launch-1.0"):
        raise SystemExit("Install GStreamer tools and audio plugins or use --media-dir")
    # Name every encoder explicitly. These tools only produce test input.
    pipelines = {
        "mp3": "lamemp3enc",
        "ogg": "vorbisenc ! oggmux",
        "opus": "opusenc ! oggmux",
        "webm": "opusenc ! webmmux",
        "flac": "flacenc",
        "wav": "wavenc",
    }
    if sys.platform != "darwin":
        pipelines.update(m4a="voaacenc ! aacparse ! mp4mux",
                         aac="voaacenc ! aacparse ! audio/mpeg,stream-format=adts")
    for ext, pipeline in pipelines.items():
        # Encode complete 1024-sample AAC frames, with room for Apple to
        # trim priming when reading the MP4 edit list.
        samples = 1024 if ext in ("aac", "m4a") else 960
        subprocess.run(["gst-launch-1.0", "-q", "audiotestsrc", "wave=sine", "freq=440",
                        "volume=0.1", f"samplesperbuffer={samples}", "num-buffers=24", "!",
                        "audio/x-raw,rate=48000,channels=2", "!", "audioconvert", "!",
                        *pipeline.split(), "!", "filesink", "location=clip." + ext],
                       check=True, cwd=directory)
    if sys.platform == "darwin":
        for fmt, ext in (("m4af", "m4a"), ("adts", "aac")):
            subprocess.run(["afconvert", "-f", fmt, "-d", "aac", "clip.wav", "clip." + ext],
                           check=True, cwd=directory)


@contextlib.contextmanager
def media_sources(directory, data):
    for ext in ("mp3", "m4a", "aac", "ogg", "opus", "flac", "wav", "webm"):
        (data / ("clip ." + ext)).write_bytes((directory / ("clip." + ext)).read_bytes())
    payload = (directory / "clip.m4a").read_bytes()
    (data / "asset.bin").write_bytes(bytes(37) + payload + bytes(53))
    (data / "bad.bin").write_bytes(bytes(1536))

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            if self.path in ("/redirect", "/blocked"):
                self.send_response(302)
                self.send_header("Location", "/music" if self.path == "/redirect" else "file:///unused")
                self.end_headers()
            elif self.path == "/music":
                self.send_response(200)
                self.send_header("Content-Length", str(len(payload)))
                self.send_header("Content-Type", "audio/mp4")
                self.end_headers()
                self.wfile.write(payload)
            else:
                self.send_error(404)

        def log_message(self, *args):
            pass

    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        try:
            (data / "http.txt").write_text(f"http://127.0.0.1:{server.server_port}")
            yield
        finally:
            server.shutdown()
            worker.join()


if __name__ == "__main__":
    generate(Path(sys.argv[1]))
