#!/usr/bin/env python3
"""ZPKG server: shows a folder of PS4 .pkg files to ZPKG (or FPKGi+) on the PS4.

  zpkg_server.py serve               serve live lists, covers and PKGs to the PS4
  zpkg_server.py export -o DIR       write GAMES.json, DLC.json ... and games.csv
  zpkg_server.py scan                print what was found

Titles, versions and icons are read from inside each PKG, so file names do not
matter. Needs only Python 3.9+. Nothing in the games folder is ever modified.
"""
import argparse
import csv
import html
import io
import json
import os
import re
import socket
import struct
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import quote, unquote, urlsplit

HERE = Path(__file__).resolve().parent
DEFAULT_PORT = 8099
RESCAN_SECONDS = 3      # lists are at most this old
SETTLE_SECONDS = 30     # a file written to this recently is still being copied

ARCHIVES = (".zip", ".rar", ".7z")

# List name -> the key FPKGi+ uses for it in config.json.
CATEGORIES = {
    "GAMES": "games", "UPDATES": "updates", "DLC": "DLC", "APPS": "apps",
    "HOMEBREW": "homebrew", "EMULATORS": "emulators", "THEMES": "themes",
    "DEMOS": "demos", "PS1": "PS1", "PS2": "PS2", "PSP": "PSP",
}
# A folder with one of these names decides the category of everything in it.
FOLDERS = {name.lower(): name for name in CATEGORIES}
FOLDERS.update({"game": "GAMES", "update": "UPDATES", "patches": "UPDATES", "app": "APPS",
                "dlcs": "DLC", "addons": "DLC", "emulator": "EMULATORS", "theme": "THEMES",
                "demo": "DEMOS", "psx": "PS1"})
RETAIL_PREFIXES = {"CUSA", "PCJS", "PCKS", "PCAS", "PLJS", "PLJM", "PLAS"}
REGIONS = {"U": "USA", "E": "EUR", "J": "JAP", "H": "ASIA", "K": "ASIA"}


class BadPackage(Exception):
    pass


# ---------------------------------------------------------------- PKG reading

def read_at(f, offset, size):
    f.seek(offset)
    data = f.read(size)
    if len(data) != size:
        raise BadPackage("file is cut short")
    return data


def parse_sfo(b):
    if b[:4] != b"\0PSF":
        raise BadPackage("param.sfo is not readable")
    keys, values, count = struct.unpack_from("<III", b, 8)
    out = {}
    for i in range(count):
        key_off, fmt, length, _, data_off = struct.unpack_from("<HHIII", b, 20 + i * 16)
        start = keys + key_off
        key = b[start:b.index(b"\0", start)].decode("ascii", "replace")
        raw = b[values + data_off:values + data_off + length]
        if fmt == 0x0404:
            out[key] = struct.unpack("<I", raw)[0]
        else:
            out[key] = raw.split(b"\0")[0].decode("utf-8", "replace")
    return out


def read_pkg(path, size):
    """The header, param.sfo and icon position of one PS4 PKG."""
    with open(path, "rb") as f:
        head = f.read(0x1000)
        if head[:4] != b"\x7fCNT" or len(head) < 0x1000:
            raise BadPackage("not a PS4 PKG (or a later part of a split one)")
        full_size = struct.unpack_from(">Q", head, 0x430)[0]
        if full_size > size:
            raise BadPackage(f"incomplete or split: has {size:,} of {full_size:,} bytes")
        count, = struct.unpack_from(">I", head, 0x10)
        table, = struct.unpack_from(">I", head, 0x18)
        if count > 100000:
            raise BadPackage("damaged header")
        entries = {}
        raw = read_at(f, table, count * 32)
        for i in range(count):
            ident, _, _, _, offset, length = struct.unpack_from(">6I", raw, i * 32)
            entries[ident] = (offset, length)
        if 0x1000 not in entries:
            raise BadPackage("no param.sfo")
        offset, length = entries[0x1000]
        if length > 1 << 20:
            raise BadPackage("damaged param.sfo")
        sfo = parse_sfo(read_at(f, offset, length))
    return {
        "content_id": head[0x40:0x64].split(b"\0")[0].decode("ascii", "replace"),
        "content_type": struct.unpack_from(">I", head, 0x74)[0],
        "sfo": sfo,
        "icon": entries.get(0x1200),
    }


def classic_platform(title_id):
    """PS1/PS2/PSP from an original disc ID, or None. PS1 and PS2 share
    prefixes and differ by number range."""
    prefix, digits = title_id[:4], title_id[4:]
    if prefix[:2] in ("UL", "UC") or prefix in ("NPUH", "NPEH", "NPJH", "NPUG", "NPEG", "NPJG"):
        return "PSP"
    if not digits.isdigit():
        return None
    n = int(digits)
    if prefix in ("SLUS", "SCUS"):
        return "PS2" if n >= 20000 and not 94000 <= n < 95000 else "PS1"
    if prefix in ("SLES", "SCES"):
        return "PS2" if n >= 50000 else "PS1"
    if prefix == "SLPS":
        return "PS2" if 20000 <= n < 30000 else "PS1"
    if prefix == "SLPM":
        return "PS2" if 55000 <= n < 80000 else "PS1"
    return None


def category_of(rel, title_id, name, meta):
    for folder in reversed(Path(rel).parts[:-1]):
        if folder.lower() in FOLDERS:
            return FOLDERS[folder.lower()]
    kind = str(meta["sfo"].get("CATEGORY", "")).lower()
    if kind.startswith("gp") or meta["content_type"] == 0x1E:
        return "UPDATES"
    if kind == "ac" or meta["content_type"] in (0x1B, 0x1C):
        return "THEMES" if re.search(r"\btheme\b", name, re.I) else "DLC"
    classic = classic_platform(title_id)
    if classic:
        return classic
    if title_id[:4] not in RETAIL_PREFIXES:
        return "HOMEBREW"
    return "GAMES" if kind in ("gd", "gc", "") else "APPS"


def describe(rel, size, meta):
    sfo = meta["sfo"]
    content_id = meta["content_id"]
    title_id = str(sfo.get("TITLE_ID") or content_id[7:16]).strip()
    name = " ".join(str(sfo.get("TITLE") or Path(rel).stem).split())
    if not title_id or not name:
        raise BadPackage("no title ID or name")
    category = category_of(rel, title_id, name, meta)
    version = str(sfo.get("APP_VER") or sfo.get("VERSION") or "")
    if category == "UPDATES":
        name += f" (Update {version})"
    firmware = sfo.get("SYSTEM_VER")
    firmware = firmware if isinstance(firmware, int) else 0
    made = re.search(r"c_date=(\d{4})(\d\d)(\d\d)", str(sfo.get("PUBTOOLINFO", "")))
    return {
        "path": rel, "category": category, "title_id": title_id, "name": name,
        "size": size, "version": version, "content_id": content_id,
        "region": "ALL" if category == "HOMEBREW" else REGIONS.get(content_id[:1], "ALL"),
        "min_fw": f"{firmware >> 24:x}.{firmware >> 16 & 0xFF:02x}" if firmware else "",
        "release": "-".join(made.groups()) if made else "",
        "icon": meta["icon"],
    }


# ------------------------------------------------------------------- Library

class Library:
    def __init__(self, root):
        self.root = Path(root).resolve()
        self.lock = threading.Lock()
        self.cache = {}         # (path, size, mtime) -> metadata or error text
        self.items = []
        self.skipped = []       # (path, reason)
        self.by_path = {}
        self.scanned = None

    def refresh(self, max_age=0):
        with self.lock:
            if self.scanned is None or time.monotonic() - self.scanned >= max_age:
                self._scan()
            return self.items

    def _files(self):
        def fail(error):
            if Path(error.filename or self.root) == self.root:
                raise error
            print(f"cannot read {error.filename}: {error.strerror}", file=sys.stderr)
        for folder, dirs, files in os.walk(self.root, onerror=fail):
            dirs[:] = sorted(d for d in dirs if not d.startswith(".") and Path(folder, d) != HERE)
            for name in sorted(files):
                if name.lower().endswith((".pkg",) + ARCHIVES) and not name.startswith("."):
                    yield Path(folder, name)

    def _scan(self):
        items, skipped, cache = [], [], {}
        try:
            paths = list(self._files())
        except OSError as e:    # the share is away: keep the last good list
            print(f"cannot read {self.root}: {e}", file=sys.stderr)
            if self.scanned is None:
                raise
            return
        for path in paths:
            rel = path.relative_to(self.root).as_posix()
            try:
                rel.encode("utf-8")
                if rel.lower().endswith(ARCHIVES):
                    raise BadPackage("archive: extract the PKG files from it first")
                stat = path.stat()
                if 0 <= time.time() - stat.st_mtime < SETTLE_SECONDS:
                    raise BadPackage("still being written")
                key = (rel, stat.st_size, stat.st_mtime_ns)
                meta = self.cache.get(key)
                if meta is None:
                    try:
                        meta = read_pkg(path, stat.st_size)
                    except (BadPackage, struct.error, ValueError) as e:
                        meta = str(e) or "damaged"
                cache[key] = meta
                if isinstance(meta, str):
                    raise BadPackage(meta)
                items.append(describe(rel, stat.st_size, meta))
            except UnicodeEncodeError:
                skipped.append((ascii(rel), "file name is not valid UTF-8"))
            except (BadPackage, OSError) as e:
                skipped.append((rel, str(e)))
        self._make_names_unique(items)
        items.sort(key=lambda i: (list(CATEGORIES).index(i["category"]), i["name"].lower()))
        if skipped != self.skipped:
            for rel, why in skipped:
                print(f"skipped {rel}: {why}", file=sys.stderr)
        self.cache, self.items, self.skipped = cache, items, skipped
        self.by_path = {i["path"]: i for i in items}
        self.scanned = time.monotonic()

    @staticmethod
    def _make_names_unique(items):
        """FPKGi+ saves "[TITLE_ID] name.pkg": two entries that share both
        would overwrite each other on the console."""
        def identity(item):
            return item["title_id"], item["name"].lower()
        for label in (lambda i: "v" + i["version"], lambda i: i["content_id"][20:],
                      lambda i: Path(i["path"]).stem, lambda i: i["path"].replace("/", " - ")):
            seen = {}
            for item in items:
                seen.setdefault(identity(item), []).append(item)
            for group in seen.values():
                if len(group) > 1 and len({label(i) for i in group}) > 1:
                    for item in group:
                        item["name"] += f" [{label(item)}]"


# -------------------------------------------------------------------- Output

def pkg_url(base, item):
    return f"{base}/pkg/{quote(item['path'])}"


def cover_url(base, item):
    return f"{base}/cover/{quote(item['path'])}.png" if item["icon"] else ""


def content_list(items, category, base):
    return {"DATA": {
        pkg_url(base, i): {
            "title_id": i["title_id"], "region": i["region"], "name": i["name"],
            "version": i["version"], "release": i["release"], "size": i["size"],
            "min_fw": i["min_fw"], "cover_url": cover_url(base, i),
        } for i in items if i["category"] == category}}


def make_csv(items, base):
    fields = ["category", "title_id", "name", "version", "region", "size", "min_fw",
              "release", "content_id", "path"]
    out = io.StringIO()
    writer = csv.DictWriter(out, fields + ["url"], extrasaction="ignore", lineterminator="\n")
    writer.writeheader()
    for item in items:
        writer.writerow({**item, "url": pkg_url(base, item)})
    return out.getvalue()


def make_config(items, base):
    """A config.json for ZPKG or FPKGi+. HOMEBREW is only pointed here when there is
    some, because a homebrew URL replaces the app's built-in list."""
    urls = {key: f"{base}/{name}.json" for name, key in CATEGORIES.items()
            if name != "HOMEBREW" or any(i["category"] == name for i in items)}
    return {"PREFERENCES": {"APPLICATION": {"populateViaWeb": True}, "CONTENT_URLS": urls}}


def human(size):
    for unit in ("B", "KB", "MB"):
        if size < 1024:
            return f"{size:.0f} {unit}"
        size /= 1024
    return f"{size:.2f} GB"


def make_page(library, items, base):
    e = html.escape
    cards = "".join(
        f'<li><img loading="lazy" alt="" src="{e(cover_url(base, i))}"><b>{e(i["name"])}</b>'
        f'<span>{e(i["category"])} · {e(i["title_id"])} · {e(i["region"])}<br>'
        f'v{e(i["version"])} · {human(i["size"])}</span></li>' for i in items)
    lists = "".join(f'<li><a href="/{n}.json">{e(base)}/{n}.json</a> '
                    f'({sum(i["category"] == n for i in items)})</li>' for n in CATEGORIES)
    skipped = "".join(f"<li>{e(p)}: {e(why)}</li>" for p, why in library.skipped)
    return f"""<!DOCTYPE html><html lang="en"><meta charset="utf-8">
<meta name="viewport" content="width=device-width"><title>PS4 library</title><style>
body{{font:16px system-ui,sans-serif;margin:2rem auto;max-width:1100px;padding:0 1rem;background:#12161d;color:#e6e9ee}}
a{{color:#7db8ff}} span{{color:#a5afbd;font-size:.85rem}} li{{overflow-wrap:anywhere}}
.g{{list-style:none;padding:0;display:grid;grid-template-columns:repeat(auto-fill,minmax(170px,1fr));gap:1.2rem}}
.g li{{display:flex;flex-direction:column;gap:.3rem}} img{{width:100%;aspect-ratio:1;background:#222a35;border-radius:6px}}
</style><h1>PS4 library</h1><p>{len(items)} packages, {human(sum(i["size"] for i in items))}.
<a href="/games.csv">CSV</a> · <a href="/config.json">config.json</a></p>
<ul class="g">{cards}</ul>{"" if items else "<p>No PKG files yet. Add some to the folder and reload.</p>"}
{f"<h2>Skipped</h2><ul>{skipped}</ul>" if skipped else ""}
<h2>Content list addresses</h2><ul>{lists}</ul></html>"""


# -------------------------------------------------------------------- Server

def parse_range(header, size):
    """(start, end) inclusive, None for the whole file, or False for a 416."""
    m = re.fullmatch(r"bytes=(\d*)-(\d*)", (header or "").strip())
    if not m or m.groups() == ("", ""):
        return None
    first, last = m.groups()
    if not first:
        length = min(int(last), size)
        return (size - length, size - 1) if length else False
    start, end = int(first), min(int(last), size - 1) if last else size - 1
    if last and int(last) < start:
        return None
    return (start, end) if start < size else False


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    timeout = 120
    library = None

    def do_GET(self):
        try:
            self.route()
        except (ConnectionError, TimeoutError):
            self.close_connection = True

    do_HEAD = do_GET

    def base(self):
        # The address the client used, so the lists work from any interface.
        host = self.headers.get("Host", "")
        if not re.fullmatch(r"[A-Za-z0-9.\-]+(:\d+)?|\[[0-9A-Fa-f:]+\](:\d+)?", host):
            host = "%s:%d" % self.connection.getsockname()[:2]
        return f"http://{host}"

    def route(self):
        path = unquote(urlsplit(self.path).path)
        if path.startswith("/pkg/"):
            return self.send_pkg(path[5:])
        if path.startswith("/cover/") and path.endswith(".png"):
            return self.send_cover(path[7:-4])
        items, base = self.library.refresh(RESCAN_SECONDS), self.base()
        name = path[1:-5].upper()
        if path == "/":
            self.send_body(make_page(self.library, items, base), "text/html; charset=utf-8")
        elif path == "/games.csv":
            self.send_body(make_csv(items, base), "text/csv; charset=utf-8")
        elif path == "/config.json":
            self.send_json(make_config(items, base))
        elif path.endswith(".json") and name in CATEGORIES:
            self.send_json(content_list(items, name, base))
        else:
            self.send_body("Not found\n", "text/plain", 404)

    def send_json(self, value):
        self.send_body(json.dumps(value, ensure_ascii=False, indent=2), "application/json")

    def send_body(self, body, content_type, status=200):
        body = body.encode("utf-8") if isinstance(body, str) else body
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def find(self, rel):
        # Only files the scan listed are served, so a path cannot escape the folder.
        if rel not in self.library.by_path:
            self.library.refresh(RESCAN_SECONDS)
        return self.library.by_path.get(rel)

    def send_cover(self, rel):
        item = self.find(rel)
        if not item or not item["icon"]:
            return self.send_body("Not found\n", "text/plain", 404)
        offset, length = item["icon"]
        try:
            with open(self.library.root / rel, "rb") as f:
                data = read_at(f, offset, min(length, 16 << 20))
        except (OSError, BadPackage):
            return self.send_body("Not found\n", "text/plain", 404)
        self.send_body(data, "image/png")

    def send_pkg(self, rel):
        try:
            f = open(self.library.root / rel, "rb") if self.find(rel) else None
        except OSError:
            f = None
        if f is None:
            return self.send_body("Not found\n", "text/plain", 404)
        with f:
            stat = os.fstat(f.fileno())
            size = stat.st_size
            etag = f'"{size:x}-{stat.st_mtime_ns:x}"'
            modified = self.date_time_string(int(stat.st_mtime))
            wanted = parse_range(self.headers.get("Range"), size)
            if self.headers.get("If-Range", etag) not in (etag, modified):
                wanted = None       # the file changed: send all of it
            start, end = wanted or (0, size - 1)
            length = 0 if wanted is False else end - start + 1
            self.send_response(416 if wanted is False else 206 if wanted else 200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(length))
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("ETag", etag)
            self.send_header("Last-Modified", modified)
            if wanted is False:
                self.send_header("Content-Range", f"bytes */{size}")
            elif wanted:
                self.send_header("Content-Range", f"bytes {start}-{end}/{size}")
            self.end_headers()
            if self.command != "HEAD" and length:
                self.wfile.flush()
                if self.connection.sendfile(f, start, length) != length:
                    self.close_connection = True


class Server(ThreadingHTTPServer):
    daemon_threads = True

    def handle_error(self, request, client_address):
        if not isinstance(sys.exc_info()[1], (ConnectionError, TimeoutError)):
            super().handle_error(request, client_address)


def lan_ip():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        try:
            s.connect(("192.0.2.1", 9))     # picks the route; sends nothing
            return s.getsockname()[0]
        except OSError:
            return "127.0.0.1"


# ----------------------------------------------------------------------- CLI

def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("command", choices=["serve", "export", "scan"])
    parser.add_argument("-d", "--dir", default=".", help="games folder (default: this one)")
    parser.add_argument("-p", "--port", type=int, default=DEFAULT_PORT)
    parser.add_argument("-b", "--bind", default="0.0.0.0", help="serve: address to listen on")
    parser.add_argument("-o", "--out", default="lists", help="export: output folder (default: ./lists)")
    parser.add_argument("-u", "--base-url", help="export: address of the server the PS4 downloads from")
    args = parser.parse_args()
    if not Path(args.dir).is_dir():
        parser.error(f"{args.dir} is not a folder")
    base = (args.base_url or f"http://{lan_ip()}:{args.port}").rstrip("/")
    library = Library(args.dir)
    items = library.refresh()

    if args.command == "scan":
        for i in items:
            print(f"{i['category']:<10}{i['title_id']:<11}{human(i['size']):>10}  {i['name']}  v{i['version']}")
        print(f"{len(items)} packages in {library.root}, {len(library.skipped)} skipped")
    elif args.command == "export":
        out = Path(args.out)
        out.mkdir(parents=True, exist_ok=True)
        for name in CATEGORIES:
            data = content_list(items, name, base)
            target = out / f"{name}.json"
            if data["DATA"] or (name != "HOMEBREW" and target.exists()):
                target.write_text(json.dumps(data, ensure_ascii=False, indent=2), encoding="utf-8")
        (out / "games.csv").write_text(make_csv(items, base), encoding="utf-8")
        print(f"{len(items)} packages written to {out.resolve()}")
        print(f"The PKG links point to {base}, so `serve` must be running there to download.")
    else:
        Handler.library = library
        with Server((args.bind, args.port), Handler) as server:
            print(f"{len(items)} packages in {library.root}\nOpen {base}/ for the list and addresses", flush=True)
            try:
                server.serve_forever()
            except KeyboardInterrupt:
                pass


if __name__ == "__main__":
    main()
