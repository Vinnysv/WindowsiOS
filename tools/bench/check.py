"""Exercise the x64 build on a PC with an in-memory stand-in for Windows iOS."""
import csv
import io
from pathlib import Path
from http.server import BaseHTTPRequestHandler, HTTPServer
import subprocess
import sys
import threading

work = Path(__file__).resolve().parents[2] / "build" / "bench"
items = {}

class Shared(BaseHTTPRequestHandler):
    def reply(self, code, data=b""):
        self.send_response(code)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        if self.command == "GET":
            self.wfile.write(data)

    def do_PUT(self):
        n = int(self.headers.get("Content-Length", 0))
        if not 0 < n <= 16 * 1024**2 or self.path in items or self.headers.get("If-None-Match") != "*":
            return self.reply(412)
        items[self.path] = self.rfile.read(n)
        self.reply(201)

    def do_GET(self):
        self.reply(200 if self.path in items else 404, items.get(self.path, b""))

    do_HEAD = do_GET

    def do_DELETE(self):
        self.reply(204 if items.pop(self.path, None) else 404)

    def log_message(self, fmt, *args):
        pass

with HTTPServer(("127.0.0.1", 18767), Shared) as server:
    threading.Thread(target=server.serve_forever, daemon=True).start()
    args = [str(work / "HostTest.exe"), "--host", "--unattended", *sys.argv[1:]]
    if "--touch" in args:
        args = [str(work / "HostTouch.exe"), "--smoke"]
    task = subprocess.run(args, cwd=work, timeout=150)
    server.shutdown()
    assert len(items) == 1
    name, data = next(iter(items.items()))
    assert name.startswith("/PC-") and name.endswith(".csv")
    assert (work / "BenchResults" / name[1:]).read_bytes() == data
    rows = list(csv.DictReader(io.StringIO(data.decode())))
    for sample in (["0"] if "--internet" in args else ["1","2","3","-1"] if "--deep" in args else ["1"]):
        scores = {r["metric"]:r["value"] for r in rows if r["sample"] == sample}
        expected = ["HTTPS_download_with_setup"] if "--internet" in args else [
            "cpu_single", "cpu_parallel", "ram_copy", "ram_dependent_read", "portable_install", "winver_first_window",
            "first_start_load_assets", "repeat_start_load_assets", "disk_seq_write_flush", "disk_seq_read",
            "disk_4k_write_p95", "disk_4k_read_p95", "GL_320x180", "shared_to_guest", "guest_to_shared", "shared_HEAD_median"]
        if "--only" in args:
            key = sys.argv[sys.argv.index("--only")+1]
            expected=[{"cpu":"cpu_single","ram":"ram_copy","disk":"disk_seq_read","graphics":"GL_320x180",
                       "network":"guest_to_shared","install":"winver_first_window"}[key]]
        if "--touch" in sys.argv:
            expected=["cpu_single","cpu_parallel"]
        assert all(float(scores[k]) > 0 for k in expected), scores
    assert task.returncode == 0
    print("All requested PC functional checks passed. These are not phone results.")
