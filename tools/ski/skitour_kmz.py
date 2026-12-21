#!/usr/bin/env python3
"""Build Organic Maps bookmark lists (KMZ) for ski touring: skitour.fr topos and IGN winter traces.

kmz: each summit that has topos becomes a bookmark (Organic Maps "Mountain" icon). Its description lists
the topos: name (link to the skitour page), ski grade, exposure, orientation, ascent, and whether
the GPX track is included. The GPX files are downloaded here, on the computer, and put in the same
KMZ as a second bookmark list of tracks, so they work offline and no browser is involved.

traces: the winter hiking traces (ski, snowshoes) of the Fondation Petzl published by the IGN
Géoplateforme WFS, inside a rectangle or a skitour massif, as one bookmark list of tracks. Each
track is a named trace (start, arrival); its "passage délicat" sections are a separate red track.
No key is needed for this command (unless --massif, which reads the skitour summits).

Usage:
  python3 skitour_kmz.py massifs                  # list the massifs and their ids
  python3 skitour_kmz.py kmz 2                    # build Skitour_<massif>.kmz for massif 2
  python3 skitour_kmz.py kmz 2 5 --max-age-days 0 # refresh massifs 2 and 5 from the API
  python3 skitour_kmz.py kmz 2 --no-gpx           # summits only, no track download
  python3 skitour_kmz.py traces --massif 2        # winter traces inside skitour massif 2
  python3 skitour_kmz.py traces --bbox 5.85,45.05,6.25,45.45 --name Belledonne  # west,south,east,north
  python3 skitour_kmz.py traces --bbox=-0.6,42.7,0.3,43.0 --name Pyrenees        # "=" when west < 0

The personal skitour API key (skitour profile page) is read from the SKITOUR_KEY environment
variable, or from the file ~/.skitour_key. This file lives in a public repository: never write the
key in it.

Only the Python standard library is used (Python 3.9 or newer).
"""

import argparse
import html
import json
import math
import os
import re
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
import zipfile
from pathlib import Path
from xml.etree import ElementTree
from xml.sax.saxutils import escape as xml_escape

API_URL = "https://skitour.fr/api"
SITE_URL = "https://skitour.fr"

# skitour API limits: 60 requests per minute and 1000 per 24 hours, per key.
MIN_REQUEST_INTERVAL_S = 1.05
DEFAULT_MAX_REQUESTS = 900  # per run, a margin under the daily limit
PAGE_SIZE = 100  # list endpoints return at most this many items per page
MAX_PAGES = 20  # safety stop for a summit with an unexpected number of pages
RETRY_DELAYS_S = (5, 15)  # waits before the 2nd and 3rd attempt on a network or server error
DEFAULT_MAX_GPX = 900  # GPX downloads per run (site files, throttled like the API calls)
TRACK_KML_COLOR = "ff2257ff"  # KML aabbggrr: opaque deep orange, distinct from the purple summits
TRACK_WIDTH = 3

# IGN Géoplateforme WFS of the winter hiking traces (Fondation Petzl, Skitourenguru), no key.
WFS_URL = "https://data.geopf.fr/wfs"
WFS_LAYER = "TRACES.RANDO.HIVERNALE:traces_rando_hivernale"
WFS_PAGE_SIZE = 1000  # features per GetFeature request (STARTINDEX paging, 0-based)
WFS_MAX_FEATURES = 60000  # safety stop (the whole layer had 32 921 features in December 2026)
WFS_REQUEST_INTERVAL_S = 0.5
WINTER_TRACE_KML_COLOR = "ffff8800"  # KML aabbggrr: opaque blue #0088ff
DELICATE_KML_COLOR = "ff0000e6"  # KML aabbggrr: opaque red #e60000, sections marked "passage délicat"
WINTER_TRACES_ATTRIBUTION = ("Traces de randonnée hivernale de la Fondation Petzl et de Skitourenguru, "
                             "diffusées par l'IGN (Géoplateforme)")
JOIN_TOLERANCE_DEG = 1e-6  # section ends closer than this (about 0.1 m) are the same point

# Organic Maps bookmark colors that a KML <styleUrl> maps to (see libs/kml/serdes.cpp).
OM_COLORS = ("red", "blue", "purple", "yellow", "pink", "brown", "green", "orange", "deeppurple",
             "lightblue", "cyan", "teal", "lime", "deeporange", "gray", "bluegray")


class QuotaReached(Exception):
    """The per-run request budget or the API daily quota is used up."""


class ApiError(Exception):
    """The API refused the request (bad key, unexpected answer)."""


def read_api_key():
    """Returns the personal API key from SKITOUR_KEY or ~/.skitour_key, or exits with a hint."""
    key = os.environ.get("SKITOUR_KEY", "").strip()
    key_file = Path.home() / ".skitour_key"
    if not key and key_file.is_file():
        key = key_file.read_text(encoding="utf-8").strip()
    if not key:
        sys.exit("No API key: set SKITOUR_KEY or write the key in ~/.skitour_key "
                 "(key shown on your skitour.fr profile edit page).")
    return key


def as_list(data):
    """Normalizes an API answer to a list of items (a list, a dict of items, or one item)."""
    if data is None:
        return []
    if isinstance(data, list):
        return data
    if isinstance(data, dict):
        values = list(data.values())
        if values and all(isinstance(v, dict) for v in values):
            return values  # dict keyed by id
        lists = [v for v in values if isinstance(v, list)]
        if len(lists) == 1:
            return lists[0]  # {"something": [...]}
        return [data]
    return []


class SkitourClient:
    """Throttled, cached GET client for the skitour API."""

    def __init__(self, key, cache_dir, max_age_days, max_requests, base_url=API_URL,
                 max_gpx=DEFAULT_MAX_GPX, site_url=SITE_URL):
        self.key = key
        self.cache_dir = Path(cache_dir)
        self.cache_dir.mkdir(parents=True, exist_ok=True)
        (self.cache_dir / "gpx").mkdir(exist_ok=True)
        self.max_age_s = max_age_days * 86400
        self.max_requests = max_requests
        self.base_url = base_url.rstrip("/")
        self.max_gpx = max_gpx
        self.site_url = site_url.rstrip("/")
        self.requests_done = 0
        self.gpx_done = 0
        self.last_request_time = 0.0

    def _throttle(self):
        # Stay under 60 requests per minute, API calls and GPX downloads together.
        wait = MIN_REQUEST_INTERVAL_S - (time.monotonic() - self.last_request_time)
        if wait > 0:
            time.sleep(wait)
        self.last_request_time = time.monotonic()

    def get_gpx(self, topo_id, url):
        """Returns a topo's GPX file (bytes) from the cache or the site; b"" when the site has none for it.

        Raises QuotaReached when this run's GPX budget is used. A failed download is cached as an
        empty file, so it is not retried before --max-age-days.
        """
        path = self.cache_dir / "gpx" / (re.sub(r"[^A-Za-z0-9_-]", "-", str(topo_id)) + ".gpx")
        if path.is_file() and time.time() - path.stat().st_mtime < self.max_age_s:
            return path.read_bytes()
        if self.gpx_done >= self.max_gpx:
            raise QuotaReached(f"GPX budget of this run used ({self.max_gpx})")
        if url.startswith(SITE_URL):
            url = self.site_url + url[len(SITE_URL):]  # tests point the site elsewhere
        self._throttle()
        self.gpx_done += 1
        data = b""
        try:
            request = urllib.request.Request(url, headers={"User-Agent": "skitour-kmz/1.0 (personal Organic Maps import)"})
            with urllib.request.urlopen(request, timeout=30) as resp:
                data = resp.read()  # bytes: the XML parser honours the file's declared encoding
        except (urllib.error.URLError, TimeoutError):
            pass  # no track for this topo; shown as "GPX non téléchargé"
        path.write_bytes(data)
        return data

    def _cache_path(self, endpoint, params):
        # One file per endpoint + sorted parameters, e.g. topos_p-2_s-15.json.
        suffix = "_".join(f"{k}-{v}" for k, v in sorted(params.items()))
        name = f"{endpoint}_{suffix}" if suffix else endpoint
        return self.cache_dir / (re.sub(r"[^A-Za-z0-9_.-]", "-", name) + ".json")

    def get(self, endpoint, params=None):
        """Returns the endpoint's items, from the cache when it is recent enough, else from the API."""
        params = dict(params or {})
        cache_path = self._cache_path(endpoint, params)
        if cache_path.is_file() and time.time() - cache_path.stat().st_mtime < self.max_age_s:
            return json.loads(cache_path.read_text(encoding="utf-8"))

        items = as_list(self._fetch(endpoint, params))
        cache_path.write_text(json.dumps(items, ensure_ascii=False), encoding="utf-8")
        return items

    def _fetch(self, endpoint, params):
        url = f"{self.base_url}/{endpoint}"
        if params:
            url += "?" + urllib.parse.urlencode(params)
        headers = {"cle": self.key, "User-Agent": "skitour-kmz/1.0 (personal Organic Maps import)"}

        for attempt in range(len(RETRY_DELAYS_S) + 1):
            if self.requests_done >= self.max_requests:
                raise QuotaReached(f"request budget of this run used ({self.max_requests})")
            self._throttle()
            self.requests_done += 1
            try:
                with urllib.request.urlopen(urllib.request.Request(url, headers=headers), timeout=30) as resp:
                    body = resp.read().decode("utf-8")
                    return json.loads(body) if body.strip() else []
            except urllib.error.HTTPError as e:
                if e.code == 404:
                    return []  # nothing for these parameters
                if e.code in (401, 403):
                    raise ApiError(f"key refused by {endpoint} (HTTP {e.code}): check the key") from e
                if e.code == 429:
                    raise QuotaReached("API quota reached (HTTP 429): run again tomorrow") from e
                if e.code < 500 or attempt == len(RETRY_DELAYS_S):
                    raise ApiError(f"{endpoint}: HTTP {e.code}") from e
            except (urllib.error.URLError, TimeoutError) as e:
                if attempt == len(RETRY_DELAYS_S):
                    raise ApiError(f"{endpoint}: network error ({e})") from e
            except json.JSONDecodeError as e:
                raise ApiError(f"{endpoint}: answer is not JSON") from e
            time.sleep(RETRY_DELAYS_S[attempt])
        raise ApiError(f"{endpoint}: no answer")  # not reached


def fetch_summit_topos(client, summit_id):
    """Returns all topos of a summit, following pages while a page is full."""
    topos = {}
    params = {"s": summit_id}
    for page in range(1, MAX_PAGES + 1):
        if page > 1:
            params["p"] = page
        items = client.get("topos", params)
        new = 0
        for item in items:
            topo_id = str(item.get("id", ""))
            if topo_id and topo_id not in topos:
                topos[topo_id] = item
                new += 1
        # A short page, or a page that repeats known topos, is the last one.
        if len(items) < PAGE_SIZE or new == 0:
            break
    return list(topos.values())


def parse_latlon(entry):
    """Returns (lat, lon) floats from an item's "latlon" [lat, lon], or None when missing or invalid."""
    try:
        lat, lon = (float(v) for v in entry.get("latlon", [])[:2])
    except (TypeError, ValueError):
        return None
    if not (-90 <= lat <= 90 and -180 <= lon <= 180) or (lat == 0 and lon == 0):
        return None
    return lat, lon


def gpx_url(topo):
    """Returns the topo's GPX URL, or None when it has no GPX.

    The topo detail gives a URL; the topo list gives a flag ("0" = none). For the flag, the URL is
    built with the pattern of the API example (https://skitour.fr/topos/gpx/<id>.gpx).
    """
    value = str(topo.get("gpx", "") or "").strip()
    if value.startswith("http"):
        return value
    if value in ("", "0", "false", "False", "None"):
        return None
    return f"{SITE_URL}/topos/gpx/{topo.get('id')}.gpx"


def parse_gpx(data):
    """Returns the track segments of a GPX file (bytes): lists of (lat, lon, ele or None), 2 points or more.

    Reads <trkseg>/<trkpt> and <rte>/<rtept>, whatever the GPX namespace. Anything that is not
    GPX (an HTML login page, an empty answer) gives no segment.
    """
    try:
        root = ElementTree.fromstring(data.strip()) if data.strip() else None
    except ElementTree.ParseError:
        return []
    if root is None or not root.tag.endswith("gpx"):
        return []
    local = lambda element: element.tag.rsplit("}", 1)[-1]
    segments = []
    for container in root.iter():
        point_tag = {"trkseg": "trkpt", "rte": "rtept"}.get(local(container))
        if not point_tag:
            continue
        points = []
        for point in container:
            if local(point) != point_tag:
                continue
            try:
                lat, lon = float(point.get("lat")), float(point.get("lon"))
            except (TypeError, ValueError):
                continue
            ele = next((c.text for c in point if local(c) == "ele"), None)
            try:
                ele = float(ele) if ele is not None else None
            except ValueError:
                ele = None
            points.append((lat, lon, ele))
        if len(points) >= 2:
            segments.append(points)
    return segments


def grade_key(topo):
    """Sort key: easiest ski grade first, then name."""
    try:
        grade = float(topo.get("dif_ski"))
    except (TypeError, ValueError):
        grade = 99.0
    return grade, str(topo.get("nom", ""))


def topo_html(topo, with_track_status=True):
    """One topo as simple HTML (only <a>, <b>, <br>: Organic Maps renders it natively, links clickable).

    with_track_status: say whether the track is in the KMZ; else link to the online GPX.
    """
    esc = lambda v: html.escape(str(v), quote=True)
    link = f'<a href="{SITE_URL}/topos/{esc(topo.get("id"))}">{esc(topo.get("nom", "Topo"))}</a>'
    details = []
    if topo.get("dif_ski"):
        details.append(f"ski {esc(topo['dif_ski'])}")
    if str(topo.get("expo", "")).strip() not in ("", "0"):
        details.append(f"E{esc(topo['expo'])}")
    if topo.get("orientation"):
        details.append(esc(topo["orientation"]))
    if topo.get("denivele"):
        details.append(f"D+ {esc(topo['denivele'])} m")
    url = gpx_url(topo)
    if with_track_status:
        if topo.get("_segments"):
            details.append("trace incluse")
        elif url:
            details.append("GPX non téléchargé")
        else:
            details.append("pas de GPX")
    elif url:
        details.append(f'<a href="{esc(url)}">GPX</a>')
    return link + ("<br>" + " · ".join(details) if details else "")


ATTRIBUTION_HTML = f'Données <a href="{SITE_URL}">skitour.fr</a> et ses contributeurs, licence CC BY-SA 4.0'


def summit_description(topos, with_track_status=True):
    """The bookmark description: the topos, then the attribution required by the skitour licence."""
    parts = [topo_html(t, with_track_status) for t in sorted(topos, key=grade_key)]
    parts.append(ATTRIBUTION_HTML)
    return "<br><br>".join(parts)


def cdata(text):
    """Wraps text in CDATA, splitting any "]]>" so the section cannot be closed early."""
    return "<![CDATA[" + text.replace("]]>", "]]]]><![CDATA[>") + "]]>"


def build_kml(massif_name, summits, color, with_track_status=True):
    """Returns the summits KML document: one bookmark per (summit, topos) pair, in the given order."""
    lines = [
        '<?xml version="1.0" encoding="UTF-8"?>',
        '<kml xmlns="http://www.opengis.net/kml/2.2">',
        "<Document>",
        f"  <name>{xml_escape(f'Skitour – {massif_name}')}</name>",
        "  <description>Sommets et topos de skitour.fr ; données CC BY-SA 4.0, skitour.fr et ses contributeurs.</description>",
        "  <visibility>1</visibility>",
    ]
    for summit, topos in summits:
        lat, lon = parse_latlon(summit)
        name = str(summit.get("sommet") or summit.get("nom") or "Sommet")
        if summit.get("altitude"):
            name += f" ({summit['altitude']} m)"
        lines += [
            "  <Placemark>",
            f"    <name>{xml_escape(name)}</name>",
            f"    <description>{cdata(summit_description(topos, with_track_status))}</description>",
            f"    <styleUrl>#placemark-{color}</styleUrl>",
            f"    <Point><coordinates>{lon:.6f},{lat:.6f}</coordinates></Point>",
            '    <ExtendedData xmlns:mwm="https://omaps.app">',
            "      <mwm:icon>Mountain</mwm:icon>",
            "    </ExtendedData>",
            "  </Placemark>",
        ]
    lines += ["</Document>", "</kml>", ""]
    return "\n".join(lines)


def kml_coordinates(segment):
    """"lon,lat[,ele] ..." of a segment; the altitude only when every point has one."""
    with_ele = all(ele is not None for _, _, ele in segment)
    return " ".join(f"{lon:.6f},{lat:.6f},{ele:.1f}" if with_ele else f"{lon:.6f},{lat:.6f}"
                    for lat, lon, ele in segment)


def build_tracks_kml(massif_name, topos):
    """Returns the tracks KML document: one track per topo that has GPX segments."""
    lines = [
        '<?xml version="1.0" encoding="UTF-8"?>',
        '<kml xmlns="http://www.opengis.net/kml/2.2">',
        "<Document>",
        f"  <name>{xml_escape(f'Skitour – {massif_name} – traces')}</name>",
        "  <description>Traces GPX des topos de skitour.fr ; données CC BY-SA 4.0, skitour.fr et ses contributeurs.</description>",
        "  <visibility>1</visibility>",
    ]
    for topo in sorted(topos, key=grade_key):
        segments = topo.get("_segments")
        if not segments:
            continue
        lines += [
            "  <Placemark>",
            f"    <name>{xml_escape(str(topo.get('nom', 'Topo')))}</name>",
            f"    <description>{cdata(topo_html(topo) + '<br><br>' + ATTRIBUTION_HTML)}</description>",
            f"    <Style><LineStyle><color>{TRACK_KML_COLOR}</color><width>{TRACK_WIDTH}</width></LineStyle></Style>",
        ]
        if len(segments) > 1:
            lines.append("    <MultiGeometry>")
        for segment in segments:
            lines.append(f"    <LineString><coordinates>{kml_coordinates(segment)}</coordinates></LineString>")
        if len(segments) > 1:
            lines.append("    </MultiGeometry>")
        lines.append("  </Placemark>")
    lines += ["</Document>", "</kml>", ""]
    return "\n".join(lines)


def safe_file_name(text):
    """A file name with letters, digits, '-' and '_' only."""
    return re.sub(r"[^\w-]+", "_", text, flags=re.UNICODE).strip("_") or "massif"


def write_kmz(path, kml_files):
    """Writes a KMZ; Organic Maps imports each KML file inside it as its own bookmark list."""
    with zipfile.ZipFile(path, "w", compression=zipfile.ZIP_DEFLATED) as kmz:
        for name, kml_text in kml_files.items():
            kmz.writestr(name, kml_text)


def http_get_json(url, retries=RETRY_DELAYS_S):
    """GET a JSON document, retrying network and server errors after the given waits."""
    request = urllib.request.Request(url, headers={"User-Agent": "skitour-kmz/1.0 (personal Organic Maps import)"})
    for attempt in range(len(retries) + 1):
        try:
            with urllib.request.urlopen(request, timeout=60) as resp:
                return json.loads(resp.read().decode("utf-8"))
        except urllib.error.HTTPError as e:
            if e.code < 500 or attempt == len(retries):
                raise ApiError(f"WFS: HTTP {e.code}") from e
        except (urllib.error.URLError, TimeoutError) as e:
            if attempt == len(retries):
                raise ApiError(f"WFS: network error ({e})") from e
        except json.JSONDecodeError as e:
            raise ApiError("WFS: answer is not JSON (the service may have changed)") from e
        time.sleep(retries[attempt])
    raise ApiError("WFS: no answer")  # not reached


def fetch_winter_traces(bbox, cache_dir, max_age_s, wfs_url=WFS_URL):
    """Returns the WFS features (GeoJSON dicts) of the winter traces crossing bbox, every page.

    bbox: (west, south, east, north) in WGS84 degrees. Each page is cached in cache_dir/wfs/.
    """
    west, south, east, north = bbox
    cache = Path(cache_dir) / "wfs"
    cache.mkdir(parents=True, exist_ok=True)
    bbox_text = f"{west:.5f},{south:.5f},{east:.5f},{north:.5f}"
    features, seen, start, last_request = [], set(), 0, 0.0
    while start < WFS_MAX_FEATURES:
        path = cache / (re.sub(r"[^0-9.-]", "_", bbox_text) + f"_{start}.json")
        if path.is_file() and time.time() - path.stat().st_mtime < max_age_s:
            page = json.loads(path.read_text(encoding="utf-8"))
        else:
            params = {
                "SERVICE": "WFS", "VERSION": "2.0.0", "REQUEST": "GetFeature", "TYPENAMES": WFS_LAYER,
                "OUTPUTFORMAT": "application/json",
                # With the short "EPSG:4326", both the BBOX and the answer are in lon,lat order.
                "SRSNAME": "EPSG:4326", "BBOX": bbox_text + ",EPSG:4326",
                "COUNT": WFS_PAGE_SIZE, "STARTINDEX": start,
            }
            wait = WFS_REQUEST_INTERVAL_S - (time.monotonic() - last_request)
            if wait > 0:
                time.sleep(wait)
            last_request = time.monotonic()
            page = http_get_json(f"{wfs_url}?{urllib.parse.urlencode(params)}")
            path.write_text(json.dumps(page, ensure_ascii=False), encoding="utf-8")
        items = page.get("features") or []
        for feature in items:
            key = feature.get("id") or json.dumps(feature.get("properties"), sort_keys=True)
            if key not in seen:
                seen.add(key)
                features.append(feature)
        matched = page.get("numberMatched")
        start += len(items)
        print(f"\rWinter traces: {len(features)} sections"
              + (f" of {matched}" if isinstance(matched, int) else ""), end="")
        if len(items) < WFS_PAGE_SIZE or (isinstance(matched, int) and start >= matched):
            break
    print()
    return features


def feature_lines(feature):
    """The (lon, lat) lines of a LineString or MultiLineString GeoJSON feature, 2 points or more."""
    geometry = feature.get("geometry") or {}
    kind, coords = geometry.get("type"), geometry.get("coordinates") or []
    parts = [coords] if kind == "LineString" else coords if kind == "MultiLineString" else []
    lines = []
    for part in parts:
        line = [(float(p[0]), float(p[1])) for p in part if len(p) >= 2]
        if len(line) >= 2:
            lines.append(line)
    return lines


def same_point(a, b):
    return abs(a[0] - b[0]) <= JOIN_TOLERANCE_DEG and abs(a[1] - b[1]) <= JOIN_TOLERANCE_DEG


def chain_lines(lines):
    """Joins sections that continue each other (end of one = start of the next, either way round).

    The WFS cuts a trace into many sections; joined lines draw and measure as one track.
    """
    pending = [list(line) for line in lines]
    chains = []
    while pending:
        chain = pending.pop(0)
        grown = True
        while grown:
            grown = False
            for i, line in enumerate(pending):
                if same_point(chain[-1], line[0]):
                    chain += line[1:]
                elif same_point(chain[-1], line[-1]):
                    chain += line[-2::-1]
                elif same_point(chain[0], line[-1]):
                    chain = line[:-1] + chain
                elif same_point(chain[0], line[0]):
                    chain = line[:0:-1] + chain
                else:
                    continue
                pending.pop(i)
                grown = True
                break
        chains.append(chain)
    return chains


def group_winter_traces(features):
    """Groups sections by (trace name, delicate): {key: {"lines": [...], "depart": ..., "arrivee": ...}}."""
    groups = {}
    for feature in features:
        props = feature.get("properties") or {}
        name = str(props.get("nom_de_la_trace") or "Trace hivernale").strip()
        delicate = props.get("passage_delicat") in (True, "true", "True", 1, "1")
        group = groups.setdefault((name, delicate), {"lines": [], "depart": props.get("toponyme_de_depart"),
                                                     "arrivee": props.get("toponyme_d_arrivee")})
        group["lines"] += feature_lines(feature)
    for group in groups.values():
        group["lines"] = chain_lines(group["lines"])
    return {key: group for key, group in groups.items() if group["lines"]}


def build_winter_traces_kml(label, groups):
    """Returns the KML document: one track per trace, plus one red track per trace's delicate sections."""
    esc = lambda v: html.escape(str(v), quote=True)
    lines = [
        '<?xml version="1.0" encoding="UTF-8"?>',
        '<kml xmlns="http://www.opengis.net/kml/2.2">',
        "<Document>",
        f"  <name>{xml_escape(f'Traces hivernales – {label}')}</name>",
        f"  <description>{xml_escape(WINTER_TRACES_ATTRIBUTION)}.</description>",
        "  <visibility>1</visibility>",
    ]
    # Normal sections first, so the red delicate sections are drawn over them.
    for (name, delicate), group in sorted(groups.items(), key=lambda item: (item[0][1], item[0][0])):
        details = []
        if group.get("depart"):
            details.append(f"Départ : {esc(group['depart'])}")
        if group.get("arrivee"):
            details.append(f"Arrivée : {esc(group['arrivee'])}")
        if delicate:
            details.append("<b>Passage délicat</b>")
        description = "<br>".join(details + ["", esc(WINTER_TRACES_ATTRIBUTION)])
        color = DELICATE_KML_COLOR if delicate else WINTER_TRACE_KML_COLOR
        lines += [
            "  <Placemark>",
            f"    <name>{xml_escape(name + (' – passage délicat' if delicate else ''))}</name>",
            f"    <description>{cdata(description)}</description>",
            f"    <Style><LineStyle><color>{color}</color><width>{TRACK_WIDTH}</width></LineStyle></Style>",
        ]
        multi = len(group["lines"]) > 1
        if multi:
            lines.append("    <MultiGeometry>")
        for line in group["lines"]:
            coords = " ".join(f"{lon:.6f},{lat:.6f}" for lon, lat in line)
            lines.append(f"    <LineString><coordinates>{coords}</coordinates></LineString>")
        if multi:
            lines.append("    </MultiGeometry>")
        lines.append("  </Placemark>")
    lines += ["</Document>", "</kml>", ""]
    return "\n".join(lines)


def parse_bbox(text):
    """"west,south,east,north" in WGS84 degrees -> tuple, or argparse error."""
    try:
        west, south, east, north = (float(v) for v in text.split(","))
    except ValueError:
        raise argparse.ArgumentTypeError("expected west,south,east,north, e.g. 5.85,45.05,6.25,45.45")
    if not (-180 <= west < east <= 180 and -90 <= south < north <= 90):
        raise argparse.ArgumentTypeError("expected west < east and south < north, in degrees")
    return west, south, east, north


def massif_bbox(client, massif_id, margin_km):
    """(bbox, massif name) around the skitour summits of a massif, widened by margin_km."""
    summits = [s for s in client.get("sommets", {"m": massif_id}) if parse_latlon(s)]
    if not summits:
        raise ApiError(f"massif {massif_id}: no summit with coordinates")
    points = [parse_latlon(s) for s in summits]
    name = (summits[0].get("massif") or {}).get("nom") or f"massif {massif_id}"
    lats, lons = [p[0] for p in points], [p[1] for p in points]
    dlat = margin_km / 111.0
    dlon = margin_km / (111.0 * max(0.2, math.cos(math.radians(sum(lats) / len(lats)))))
    return (min(lons) - dlon, min(lats) - dlat, max(lons) + dlon, max(lats) + dlat), name


def cmd_traces(args, make_client):
    """Builds the winter traces KMZ of a rectangle or of a skitour massif."""
    if args.massif:
        bbox, label = massif_bbox(make_client(), args.massif, args.margin_km)
    else:
        bbox, label = args.bbox, "zone"
    label = args.name or label
    groups = group_winter_traces(fetch_winter_traces(bbox, args.cache_dir, args.max_age_days * 86400, args.wfs_url))
    out_path = Path(args.out_dir) / f"Traces_hivernales_{safe_file_name(label)}.kmz"
    out_path.parent.mkdir(parents=True, exist_ok=True)
    write_kmz(out_path, {"doc.kml": build_winter_traces_kml(label, groups)})
    traces = len({name for name, _ in groups})
    delicate = sum(1 for _, is_delicate in groups if is_delicate)
    print(f"{out_path}: {traces} traces, {delicate} with delicate sections "
          f"(bbox {', '.join(f'{v:.4f}' for v in bbox)}).")
    return 0


def cmd_massifs(client):
    for massif in sorted(client.get("massifs"), key=lambda m: int(m.get("id", 0) or 0)):
        print(f"{massif.get('id'):>4}  {massif.get('nom', massif)}")


def cmd_kmz(client, massif_id, args):
    """Builds the KMZ of one massif. Returns True when every summit could be fetched."""
    summits = [s for s in client.get("sommets", {"m": massif_id}) if parse_latlon(s)]
    if not summits:
        print(f"Massif {massif_id}: no summit with coordinates.")
        return True
    massif_name = (summits[0].get("massif") or {}).get("nom") or f"massif {massif_id}"

    with_topos, missing, gpx_stopped = [], 0, False
    for index, summit in enumerate(summits, 1):
        try:
            topos = fetch_summit_topos(client, summit.get("id"))
        except QuotaReached as e:
            missing = len(summits) - index + 1
            print(f"\nStopped: {e}. {missing} summits not fetched yet; run the same command again later.")
            break
        for topo in topos if args.gpx else []:
            url = gpx_url(topo)
            if not url or gpx_stopped:
                continue
            try:
                topo["_segments"] = parse_gpx(client.get_gpx(topo.get("id"), url))
            except QuotaReached as e:
                gpx_stopped = True
                print(f"\nGPX downloads stopped: {e}. Run the same command again later for the rest.")
        if topos or args.all_summits:
            with_topos.append((summit, topos))
        print(f"\r{massif_name}: {index}/{len(summits)} summits, {client.requests_done} requests, "
              f"{client.gpx_done} GPX", end="")
    print()

    out_path = Path(args.out_dir) / f"Skitour_{safe_file_name(massif_name)}.kmz"
    out_path.parent.mkdir(parents=True, exist_ok=True)
    kml_files = {"doc.kml": build_kml(massif_name, with_topos, args.color, with_track_status=args.gpx)}
    all_topos = [topo for _, topos in with_topos for topo in topos]
    track_count = sum(1 for topo in all_topos if topo.get("_segments"))
    if track_count:
        kml_files["traces.kml"] = build_tracks_kml(massif_name, all_topos)
    write_kmz(out_path, kml_files)
    status = "INCOMPLETE" if missing or gpx_stopped else "complete"
    print(f"{out_path}: {len(with_topos)} summits, {len(all_topos)} topos, {track_count} tracks ({status}).")
    return not (missing or gpx_stopped)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--cache-dir", default="skitour_cache", help="local copy of the API answers")
    parser.add_argument("--max-age-days", type=float, default=30,
                        help="re-download cached answers older than this (0 = refresh everything)")
    parser.add_argument("--max-requests", type=int, default=DEFAULT_MAX_REQUESTS,
                        help="request budget of this run (API limit: 1000 per 24 h)")
    parser.add_argument("--max-gpx", type=int, default=DEFAULT_MAX_GPX, help="GPX downloads of this run")
    parser.add_argument("--base-url", default=API_URL, help=argparse.SUPPRESS)  # tests only
    parser.add_argument("--site-url", default=SITE_URL, help=argparse.SUPPRESS)  # tests only
    sub = parser.add_subparsers(dest="command", required=True)
    sub.add_parser("massifs", help="list the massifs and their ids")
    kmz = sub.add_parser("kmz", help="build one KMZ per massif")
    kmz.add_argument("massif_ids", nargs="+", help="massif ids (see the massifs command)")
    kmz.add_argument("--out-dir", default=".", help="where the KMZ files are written")
    kmz.add_argument("--color", default="purple", choices=OM_COLORS, help="bookmark color in Organic Maps")
    kmz.add_argument("--all-summits", action="store_true", help="also add summits without topos")
    kmz.add_argument("--no-gpx", dest="gpx", action="store_false",
                     help="do not download the tracks (the summits then link to the online GPX)")
    traces = sub.add_parser("traces", help="build the KMZ of the IGN / Fondation Petzl winter traces")
    where = traces.add_mutually_exclusive_group(required=True)
    where.add_argument("--bbox", type=parse_bbox,
                       help="west,south,east,north in degrees (WGS84); write --bbox=-1.5,... when west < 0")
    where.add_argument("--massif", help="skitour massif id: the rectangle around its summits (needs the key)")
    traces.add_argument("--margin-km", type=float, default=2.0, help="margin around the massif's summits")
    traces.add_argument("--name", help="name of the list in Organic Maps (default: the massif name)")
    traces.add_argument("--out-dir", default=".", help="where the KMZ file is written")
    traces.add_argument("--wfs-url", default=WFS_URL, help=argparse.SUPPRESS)  # tests only
    args = parser.parse_args(argv)

    # The skitour client (and its key) only for the commands that read skitour.
    make_client = lambda: SkitourClient(read_api_key(), args.cache_dir, args.max_age_days, args.max_requests,
                                        args.base_url, args.max_gpx, args.site_url)
    try:
        if args.command == "traces":
            return cmd_traces(args, make_client)
        client = make_client()
        if args.command == "massifs":
            cmd_massifs(client)
            return 0
        complete = True
        for massif_id in args.massif_ids:
            complete = cmd_kmz(client, massif_id, args) and complete
            if client.requests_done >= client.max_requests:
                break
        return 0 if complete else 2
    except (ApiError, QuotaReached) as e:
        print(f"Error: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
