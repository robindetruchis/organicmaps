"""Offline test of skitour_kmz.py against a local fake of the skitour API (shapes from the API examples)."""

import json
import os
import re
import sys
import tempfile
import threading
import zipfile
from html.parser import HTMLParser
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse
from xml.etree import ElementTree

sys.path.insert(0, str(Path(__file__).parent))
import skitour_kmz  # noqa: E402

KEY = "test-key"
# Summits of massif 2, as /api/sommets returns them (strings, latlon = [lat, lon]).
SUMMITS = [
    {"id": "2", "sommet": "Chamechaude", "massif": {"id": "2", "nom": "Chartreuse"}, "altitude": "2082",
     "latlon": ["45.2875", "5.78816"]},
    {"id": "3", "sommet": "Sans topo", "massif": {"id": "2", "nom": "Chartreuse"}, "altitude": "1500",
     "latlon": ["45.3", "5.8"]},
    {"id": "4", "sommet": "Gros massif", "massif": {"id": "2", "nom": "Chartreuse"}, "altitude": "2000",
     "latlon": ["45.31", "5.81"]},
    {"id": "5", "sommet": "Sans coordonnées", "massif": {"id": "2", "nom": "Chartreuse"}, "altitude": "1800",
     "latlon": ["", ""]},
    {"id": "6", "sommet": "Pointe <d'Arcalod> & Co", "massif": {"id": "2", "nom": "Chartreuse"},
     "altitude": "2217", "latlon": [45.69, 6.20]},
]


def topo(topo_id, name, gpx="0", grade="2.3"):
    """A /api/topos list item (shape of the API example)."""
    return {"id": str(topo_id), "nom": name, "orientation": "E", "denivele": "780", "dif_ski": grade,
            "expo": "1", "difficulte": "R", "gpx": gpx, "massif": {"id": "2", "nom": "Chartreuse"},
            "depart": {"id": "3", "nom": "Les Cottaves", "altitude": "1090", "latlon": ["45.3119", "5.77266"]}}


BIG = [topo(1000 + i, f"Variante {i}") for i in range(105)]  # 2 pages of the summit "Gros massif"
TOPOS = {
    "2": [topo(2, "Charmant Som, depuis les Cottaves", gpx="1", grade="3.1"),
          topo(7, "Face N ]]> test", gpx="https://skitour.fr/topos/gpx/7.gpx", grade="2.1")],
    "4": BIG,
    "6": [topo(9, "Couloir <Nord> & \"Est\"", grade="4.2"), topo(11, "Versant W", gpx="1", grade="1.2")],
}

# GPX files served by the fake site: 2 = track in 2 segments with altitude, 7 = route without
# altitude, 11 = an HTML page (as a login page would be).
GPX = {
    "/topos/gpx/2.gpx": """<?xml version="1.0"?><gpx xmlns="http://www.topografix.com/GPX/1/1" version="1.1">
<trk><name>T2</name><trkseg><trkpt lat="45.30" lon="5.77"><ele>1090</ele></trkpt>
<trkpt lat="45.29" lon="5.78"><ele>1500</ele></trkpt></trkseg>
<trkseg><trkpt lat="45.29" lon="5.78"><ele>1500</ele></trkpt><trkpt lat="45.2875" lon="5.78816"><ele>2082</ele></trkpt>
<trkpt lat="45.2870" lon="5.7890"><ele>2000</ele></trkpt></trkseg></trk></gpx>""",
    "/topos/gpx/7.gpx": """<gpx version="1.0"><rte><rtept lat="45.31" lon="5.79"/><rtept lat="45.2875" lon="5.78816"/></rte></gpx>""",
    "/topos/gpx/11.gpx": "<html><head><title>Connexion</title></head><body>Login</body></html>",
}


def wfs_feature(fid, name, coords, delicate=False, kind="LineString"):
    """A feature of the Géoplateforme winter traces WFS (shape of its GeoJSON answer)."""
    return {"type": "Feature", "id": f"traces_rando_hivernale.{fid}",
            "geometry": {"type": kind, "coordinates": coords},
            "properties": {"cleabs": f"TRONRAND{fid:016d}", "toponyme_d_arrivee": f"Sommet {name}",
                           "toponyme_de_depart": f"Village {name}", "nom_de_la_trace": name,
                           "passage_delicat": delicate}}


# Trace A in 3 sections given out of order, one of them reversed, plus a delicate section;
# trace B as a MultiLineString of 2 disjoint parts; a Point feature to ignore.
WFS_FEATURES = [
    wfs_feature(1, "A", [[5.80, 45.30], [5.81, 45.31]]),
    wfs_feature(2, "A", [[5.83, 45.33], [5.82, 45.32]]),  # reversed: 5.83 -> 5.82
    wfs_feature(3, "A", [[5.81, 45.31], [5.82, 45.32]]),
    wfs_feature(4, "A", [[5.83, 45.33], [5.84, 45.34]], delicate=True),
    wfs_feature(5, "B", [[[5.90, 45.40], [5.91, 45.41]], [[5.95, 45.45], [5.96, 45.46]]], kind="MultiLineString"),
    wfs_feature(6, "C", [5.70, 45.20], kind="Point"),
]


class FakeApi(BaseHTTPRequestHandler):
    calls = []
    fail_once = {"/api/sommets"}  # first call answers 500 to exercise the retry

    def log_message(self, *args):
        pass

    def _send(self, code, payload=None):
        body = json.dumps(payload).encode() if payload is not None else b""
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        url = urlparse(self.path)
        query = {k: v[0] for k, v in parse_qs(url.query).items()}
        FakeApi.calls.append((url.path, query))
        if url.path == "/wfs":
            ok = (query.get("TYPENAMES") == "TRACES.RANDO.HIVERNALE:traces_rando_hivernale"
                  and query.get("SRSNAME") == "EPSG:4326" and query.get("BBOX", "").endswith(",EPSG:4326"))
            if not ok:
                return self._send(400, {"error": "bad request"})
            start, count = int(query["STARTINDEX"]), int(query["COUNT"])
            page = WFS_FEATURES[start:start + count]
            return self._send(200, {"type": "FeatureCollection", "numberMatched": len(WFS_FEATURES),
                                    "numberReturned": len(page), "features": page})
        if url.path in GPX:
            body = GPX[url.path].encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/xml")
            self.end_headers()
            self.wfile.write(body)
            return
        if url.path.startswith("/topos/gpx/"):
            return self._send(404)
        if self.headers.get("cle") != KEY:
            return self._send(403, {"error": "bad key"})
        if url.path in FakeApi.fail_once:
            FakeApi.fail_once.discard(url.path)
            return self._send(500, {"error": "boom"})
        if url.path == "/api/massifs":
            return self._send(200, [{"id": "2", "nom": "Chartreuse"}, {"id": "1", "nom": "Vercors"}])
        if url.path == "/api/sommets" and query.get("m") == "2":
            return self._send(200, SUMMITS)
        if url.path == "/api/topos" and "s" in query:
            items = TOPOS.get(query["s"])
            if not items:
                return self._send(404)
            page = int(query.get("p", 1))
            return self._send(200, items[(page - 1) * 100: page * 100])
        return self._send(404)


def is_html_om(text):
    """Organic Maps strings::IsHTML: '<' + letter or '!' followed later by '>'."""
    m = re.search(r"<[A-Za-z!]", text)
    return bool(m) and ">" in text[m.start() + 2:]


def is_simple_html_om(text):
    """Organic Maps ExpandableNotesView.isSimpleHtml (native rendering with clickable links)."""
    complex_tags = r"<(table|tr|td|th|img|iframe|video|audio|svg|canvas|style|object|embed|ul|ol|li|dl|dt|dd)\b"
    return not re.search(complex_tags, text, re.I) and not re.search(r"\bstyle\s*=", text, re.I)


class LinkCollector(HTMLParser):
    def __init__(self):
        super().__init__()
        self.links, self.text = [], []

    def handle_starttag(self, tag, attrs):
        if tag == "a":
            self.links.append(dict(attrs)["href"])

    def handle_data(self, data):
        self.text.append(data)


def check(condition, message):
    print(("PASS " if condition else "FAIL ") + message)
    if not condition:
        check.failed = True


check.failed = False


def main():
    # Fast settings for the test: no throttling, no retry wait.
    skitour_kmz.MIN_REQUEST_INTERVAL_S = 0
    skitour_kmz.RETRY_DELAYS_S = (0, 0)
    server = ThreadingHTTPServer(("127.0.0.1", 0), FakeApi)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    site = f"http://127.0.0.1:{server.server_address[1]}"
    base = f"{site}/api"
    work = Path(tempfile.mkdtemp())
    common = ["--cache-dir", str(work / "cache"), "--base-url", base, "--site-url", site]

    # Wrong key: refused with a clear error, exit code 1.
    os.environ["SKITOUR_KEY"] = "wrong"
    check(skitour_kmz.main(common + ["massifs"]) == 1, "wrong key -> exit code 1")
    os.environ["SKITOUR_KEY"] = KEY

    check(skitour_kmz.main(common + ["massifs"]) == 0, "massifs listed")

    # Budget too small: partial KMZ, exit code 2, then a second run completes from the cache.
    FakeApi.calls.clear()
    code = skitour_kmz.main(common + ["--max-requests", "4", "kmz", "2", "--out-dir", str(work)])
    check(code == 2, f"small budget -> incomplete (exit {code})")
    first_run_calls = len(FakeApi.calls)
    code = skitour_kmz.main(common + ["kmz", "2", "--out-dir", str(work)])
    check(code == 0, f"second run completes (exit {code})")
    second_run_paths = [c for c in FakeApi.calls[first_run_calls:]]
    check(not any(p == "/api/sommets" for p, _ in second_run_paths), "second run reuses cached summits")
    check(("/api/topos", {"s": "4", "p": "2"}) in FakeApi.calls, "page 2 requested for a full first page")

    kmz_path = work / "Skitour_Chartreuse.kmz"
    check(kmz_path.is_file(), f"KMZ written: {kmz_path.name}")
    with zipfile.ZipFile(kmz_path) as kmz:
        check(kmz.namelist() == ["doc.kml", "traces.kml"], f"KMZ holds the summits and the tracks: {kmz.namelist()}")
        kml_text = kmz.read("doc.kml").decode("utf-8")
        tracks_text = kmz.read("traces.kml").decode("utf-8")
    print(f"     KMZ size {kmz_path.stat().st_size} bytes, KML {len(kml_text.encode())} bytes")

    ns = {"k": "http://www.opengis.net/kml/2.2", "mwm": "https://omaps.app"}
    root = ElementTree.fromstring(kml_text)  # raises on malformed XML
    doc = root.find("k:Document", ns)
    check(doc.findtext("k:name", namespaces=ns) == "Skitour – Chartreuse", "list name")
    marks = doc.findall("k:Placemark", ns)
    names = [m.findtext("k:name", namespaces=ns) for m in marks]
    check(names == ["Chamechaude (2082 m)", "Gros massif (2000 m)", "Pointe <d'Arcalod> & Co (2217 m)"],
          f"summits with topos only, invalid coordinates skipped: {names}")

    first = marks[0]
    check(first.findtext("k:Point/k:coordinates", namespaces=ns) == "5.788160,45.287500", "lon,lat order")
    check(first.findtext("k:styleUrl", namespaces=ns) == "#placemark-purple", "Organic Maps color preset")
    check(first.findtext("k:ExtendedData/mwm:icon", namespaces=ns) == "Mountain", "Organic Maps Mountain icon")

    for mark in marks:
        desc = mark.findtext("k:description", namespaces=ns)
        parser = LinkCollector()
        parser.feed(desc)
        ok = is_html_om(desc) and is_simple_html_om(desc) and desc.startswith("<a ")
        check(ok, f"{mark.findtext('k:name', namespaces=ns)}: HTML rendered natively, {len(parser.links)} links")

    desc0 = first.findtext("k:description", namespaces=ns)
    links0 = LinkCollector()
    links0.feed(desc0)
    check(links0.links == ["https://skitour.fr/topos/7", "https://skitour.fr/topos/2", "https://skitour.fr"],
          f"links sorted by grade, no browser GPX link: {links0.links}")
    check("".join(links0.text).count("trace incluse") == 2, "both tracks of the summit marked as included")
    check("Face N ]]> test" in "".join(links0.text), "']]>' in a name survives the CDATA")
    check("ski 2.1 · E1 · E · D+ 780 m · trace incluse" in "".join(links0.text), "topo details line")

    desc_big = marks[1].findtext("k:description", namespaces=ns)
    check(desc_big.count("skitour.fr/topos/1") == 105, "all 105 topos of a 2-page summit, no duplicate")
    desc_esc = marks[2].findtext("k:description", namespaces=ns)
    esc_parser = LinkCollector()
    esc_parser.feed(desc_esc)
    check('Couloir <Nord> & "Est"' in "".join(esc_parser.text), "special characters escaped in HTML")
    check("<script" not in desc_esc and "<Nord>" not in desc_esc, "no raw markup from API text")
    check("GPX non téléchargé" in "".join(esc_parser.text) and "pas de GPX" in "".join(esc_parser.text),
          "HTML instead of GPX -> 'GPX non téléchargé'; no GPX -> 'pas de GPX'")

    # Tracks list.
    troot = ElementTree.fromstring(tracks_text)
    tdoc = troot.find("k:Document", ns)
    check(tdoc.findtext("k:name", namespaces=ns) == "Skitour – Chartreuse – traces", "tracks list name")
    tmarks = tdoc.findall("k:Placemark", ns)
    check([m.findtext("k:name", namespaces=ns) for m in tmarks] == ["Face N ]]> test", "Charmant Som, depuis les Cottaves"],
          "one track per topo with a GPX, sorted by grade")
    check(tmarks[0].findtext("k:Style/k:LineStyle/k:color", namespaces=ns) == "ff2257ff", "track color")
    route = tmarks[0].findtext("k:LineString/k:coordinates", namespaces=ns)
    check(route == "5.790000,45.310000 5.788160,45.287500", f"GPX route without altitude: {route}")
    segs = tmarks[1].findall("k:MultiGeometry/k:LineString/k:coordinates", ns)
    check(len(segs) == 2 and segs[1].text.split()[1] == "5.788160,45.287500,2082.0",
          "2 track segments in a MultiGeometry, altitude kept")
    tdesc = tmarks[1].findtext("k:description", namespaces=ns)
    check(is_simple_html_om(tdesc) and tdesc.startswith("<a ") and "licence CC BY-SA 4.0" in tdesc,
          "track description: link, details, attribution")

    # Third run: everything from the cache, no request at all.
    FakeApi.calls.clear()
    check(skitour_kmz.main(common + ["kmz", "2", "--out-dir", str(work)]) == 0 and not FakeApi.calls,
          "third run served entirely from the cache (API and GPX)")

    # --no-gpx: summits only, with links to the online GPX.
    out2 = work / "nogpx"
    check(skitour_kmz.main(common + ["kmz", "2", "--no-gpx", "--out-dir", str(out2)]) == 0, "--no-gpx run")
    with zipfile.ZipFile(out2 / "Skitour_Chartreuse.kmz") as kmz:
        check(kmz.namelist() == ["doc.kml"], "--no-gpx: summits list only")
        check("https://skitour.fr/topos/gpx/2.gpx" in kmz.read("doc.kml").decode(), "--no-gpx: online GPX link")

    # GPX budget too small, fresh cache: incomplete, then complete.
    common2 = ["--cache-dir", str(work / "cache2"), "--base-url", base, "--site-url", site]
    out3 = work / "budget"
    check(skitour_kmz.main(common2 + ["--max-gpx", "1", "kmz", "2", "--out-dir", str(out3)]) == 2,
          "GPX budget reached -> incomplete (exit 2)")
    check(skitour_kmz.main(common2 + ["kmz", "2", "--out-dir", str(out3)]) == 0, "next run completes the tracks")

    # Winter traces (WFS), paging forced to 2 features per page.
    skitour_kmz.WFS_PAGE_SIZE = 2
    skitour_kmz.WFS_REQUEST_INTERVAL_S = 0
    wfs = ["--wfs-url", f"{site}/wfs"]
    out4 = work / "traces"
    key_backup = os.environ.pop("SKITOUR_KEY")
    FakeApi.calls.clear()
    code = skitour_kmz.main(["--cache-dir", str(work / "cache3"), "traces", "--bbox=5.5,45.0,6.0,45.5",
                             "--name", "Test", "--out-dir", str(out4)] + wfs)
    check(code == 0, "traces --bbox works without the skitour key")
    wfs_calls = [q for p, q in FakeApi.calls if p == "/wfs"]
    check([q["STARTINDEX"] for q in wfs_calls] == ["0", "2", "4"], f"WFS paging: {[q['STARTINDEX'] for q in wfs_calls]}")
    check(wfs_calls[0]["BBOX"] == "5.50000,45.00000,6.00000,45.50000,EPSG:4326", f"BBOX lon,lat order: {wfs_calls[0]['BBOX']}")
    with zipfile.ZipFile(out4 / "Traces_hivernales_Test.kmz") as kmz:
        wroot = ElementTree.fromstring(kmz.read("doc.kml").decode("utf-8"))
    wdoc = wroot.find("k:Document", ns)
    check(wdoc.findtext("k:name", namespaces=ns) == "Traces hivernales – Test", "winter traces list name")
    wmarks = wdoc.findall("k:Placemark", ns)
    wnames = [m.findtext("k:name", namespaces=ns) for m in wmarks]
    check(wnames == ["A", "B", "A – passage délicat"], f"one track per trace, delicate sections last: {wnames}")
    a_coords = wmarks[0].findtext("k:LineString/k:coordinates", namespaces=ns).split()
    check(a_coords == ["5.800000,45.300000", "5.810000,45.310000", "5.820000,45.320000", "5.830000,45.330000"],
          f"3 sections of A chained in order, reversed one flipped: {a_coords}")
    check(len(wmarks[1].findall("k:MultiGeometry/k:LineString", ns)) == 2, "disjoint parts of B kept apart")
    check(wmarks[0].findtext("k:Style/k:LineStyle/k:color", namespaces=ns) == "ffff8800"
          and wmarks[2].findtext("k:Style/k:LineStyle/k:color", namespaces=ns) == "ff0000e6",
          "blue traces, red delicate sections")
    wdesc = wmarks[2].findtext("k:description", namespaces=ns)
    check("Départ : Village A" in wdesc and "Arrivée : Sommet A" in wdesc and "Passage délicat" in wdesc
          and "Fondation Petzl" in wdesc and is_simple_html_om(wdesc) and is_html_om(wdesc),
          "trace description: start, arrival, delicate flag, attribution, native HTML")
    FakeApi.calls.clear()
    skitour_kmz.main(["--cache-dir", str(work / "cache3"), "traces", "--bbox=5.5,45.0,6.0,45.5",
                      "--name", "Test", "--out-dir", str(out4)] + wfs)
    check(not FakeApi.calls, "second traces run served from the cache")
    os.environ["SKITOUR_KEY"] = key_backup

    # --massif: rectangle around the skitour summits of the massif, plus the margin.
    FakeApi.calls.clear()
    code = skitour_kmz.main(common + ["traces", "--massif", "2", "--margin-km", "0", "--out-dir", str(out4)] + wfs)
    wfs_calls = [q for p, q in FakeApi.calls if p == "/wfs"]
    check(code == 0 and (out4 / "Traces_hivernales_Chartreuse.kmz").is_file(), "traces --massif named after the massif")
    check(wfs_calls[0]["BBOX"] == "5.78816,45.28750,6.20000,45.69000,EPSG:4326",
          f"massif rectangle from its summits: {wfs_calls[0]['BBOX']}")
    try:
        skitour_kmz.main(["traces", "--bbox", "6,45,5,46"])
        bad_bbox = False
    except SystemExit:
        bad_bbox = True
    check(bad_bbox, "west > east refused")

    print("ALL PASSED" if not check.failed else "SOME FAILED")
    server.shutdown()
    return 1 if check.failed else 0


if __name__ == "__main__":
    sys.exit(main())
