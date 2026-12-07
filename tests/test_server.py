# SPDX-License-Identifier: GPL-2.0-only
"""Answers like GitHub's "latest release" API, for test.sh.

  make-release OFFICIAL_ZIP VERSION OUT_FOLDER
      Copies an official kaiHEN zip, marked as one that can be reloaded into,
      with the given version.
  serve FOLDER [PORT]
      Serves the folder's newest kaiHEN-VERSION.zip, and nothing else.
"""
import hashlib
import http.server
import json
import pathlib
import re
import shutil
import sys
import zipfile

SYSTEM = "sdcard/kaihen/system.json"
LATEST = re.compile(r"/repos/[^/]+/[^/]+/releases/latest")


def make_release(official, version, out):
    out = pathlib.Path(out)
    out.mkdir(parents=True, exist_ok=True)
    target = out / f"kaiHEN-{version}.zip"
    with zipfile.ZipFile(official) as source, \
            zipfile.ZipFile(target, "w", zipfile.ZIP_DEFLATED) as result:
        for entry in source.infolist():
            data = source.read(entry)
            if entry.filename == SYSTEM:
                system = json.loads(data)
                system = {"version": version, "hen_reload": 1, "components": system["components"]}
                data = json.dumps(system, indent=2).encode() + b"\n"
            result.writestr(entry, data)
    print(target, target.stat().st_size)


class Handler(http.server.BaseHTTPRequestHandler):
    folder = None

    def newest(self):
        def key(path):
            return [int(part) for part in re.findall(r"\d+", path.stem)]
        zips = sorted(self.folder.glob("kaiHEN-[0-9]*.zip"), key=key)
        return zips[-1] if zips else None

    def do_GET(self):
        path = self.newest()
        if path and LATEST.fullmatch(self.path):
            version = path.stem.removeprefix("kaiHEN-")
            body = json.dumps({"tag_name": version, "assets": [{
                "name": path.name,
                "size": path.stat().st_size,
                "digest": "sha256:" + hashlib.sha256(path.read_bytes()).hexdigest(),
                "browser_download_url": f"http://{self.headers['Host']}/redirect/{path.name}",
            }]}).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif path and self.path == f"/redirect/{path.name}":
            # GitHub redirects its downloads too.
            self.send_response(302)
            self.send_header("Location", f"http://{self.headers['Host']}/{path.name}")
            self.send_header("Content-Length", "0")
            self.end_headers()
        elif path and self.path == f"/{path.name}":
            self.send_response(200)
            self.send_header("Content-Type", "application/zip")
            self.send_header("Content-Length", str(path.stat().st_size))
            self.end_headers()
            with path.open("rb") as file:
                shutil.copyfileobj(file, self.wfile, 0x40000)
        else:
            self.send_error(404)


if len(sys.argv) == 5 and sys.argv[1] == "make-release":
    make_release(*sys.argv[2:])
elif len(sys.argv) in (3, 4) and sys.argv[1] == "serve":
    Handler.folder = pathlib.Path(sys.argv[2])
    port = int(sys.argv[3]) if len(sys.argv) == 4 else 8099
    print(f"Serving {Handler.newest(Handler)} on port {port}", flush=True)
    http.server.ThreadingHTTPServer(("", port), Handler).serve_forever()
else:
    sys.exit(__doc__)
