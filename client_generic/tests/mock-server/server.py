#!/usr/bin/env python3
"""Minimal mock infinidream server for testing the client (client#733).

Serves the client API, the /remote-control Socket.IO namespace and media from one
port. It accepts any credentials. Videos come from a folder of <uuid>.mp4 files,
such as a client's content/mp4 cache, and are only ever read.

Every request and socket message goes to a JSON-lines event log. The test controls the
server over HTTP:
- POST /control/send/<event> sends a remote-control event to the connected client.
- POST /control/emit sends any Socket.IO event on /remote-control, including malformed ones:
  the JSON body is {"args": [name, payload...]}, or {"raw": "<text frame>"} to send a frame
  exactly as given.
- POST /control/media-rate?bytes_per_second=N limits media downloads to N bytes a second in
  total, like one shared link. 0 means no limit.
- POST /control/release answers every API request held by --stall now, and stops holding more.
- POST /control/stall?path=PATH&seconds=N holds requests for PATH from now on, as --stall does,
  in place of any earlier stall.
- POST /control/drop-sockets?seconds=N closes the client's socket and refuses socket
  connections (503) for N seconds, as a server that restarts.

--stall PATH=SECONDS holds every API request for PATH (or whose path starts with PATH, if it
ends in *) for SECONDS before answering it (0: until /control/release), like a server or link that has stopped responding.
Each held request is logged as "stall" when it arrives and "stall_end" when it is answered.

--hostile-dream-uuid TEXT adds a dream whose uuid is TEXT, first in every playlist, with a
record copied from a real dream: for an id that is a path, such as ../../x.

--hostile-link UUID=TEXT answers the download-link request for dream UUID with TEXT in place
of its media URL: a file name, a file: URL, or any link the client must not follow. Each is
logged as "hostile_link".

--malformed PATH answers every API request for PATH with text that isn't JSON and is full of
printf directives (MALFORMED_BODY), as a broken or hostile server might. Each is logged as
"malformed".

--unknown-playlist adds a playlist of dreams the server has no records for, so the client
keeps none of them and its playlist is empty. It is off by default so that the chaos tests,
which pick from every playlist, don't land on it.

--sessions makes the server check logins as the real one does (client#901). The client signs in
with the session mock-session-1 (INFINIDREAM_TEST_SESSION) instead of an API key. A session can
be refreshed once, at /api/v2/auth/refresh, which ends it and returns the next one. An API
request with an ended or unknown session gets a 401 that clears the cookie.
--refresh-delay makes each refresh take that long, so that requests on other threads are
refused meanwhile.
--extra-session NAME also accepts the session NAME, as for a second account.
GET /api/v2/auth/logout is logged as "logout" and answered, without ending the session, so a
request held across a sign-out is answered as before it.
- POST /control/expire-sessions ends every session, as when the access token runs out. They can
  still be refreshed.
- POST /control/rotate-session ends the session of the next API request and sends its
  replacement as a Set-Cookie on that request's own, good, answer.
- POST /control/clear-cookie sends "Set-Cookie: wos-session=;" on the next good API answer,
  which the client must not take for a session.

--quota sets the download quota the client is told it has (default 50 GB); 0 stops its
background downloader, as for a user who has used up their quota.

It serves a few playlists of the same dreams, for play_playlist: the default one with every
dream, the same reversed, one with a single dream, and one without the first dream. A snapshot
fixture set (fixtures.py snapshot) also brings its real dream records and real playlists, cut
to the dreams served. /control/health lists them.
"""
import argparse
import asyncio
import getpass
import hashlib
import json
import os
import re
import subprocess
import sys
import time
from pathlib import Path

from aiohttp import WSMsgType, web

# Where the real alpha and stage clients keep their data on this machine.
if sys.platform == "win32":
    _local = Path(os.environ.get("LOCALAPPDATA", Path.home() / "AppData" / "Local"))
    REAL_INSTALLS = [_local / "Infinidream", _local / "Infinidream-stage"]
elif sys.platform.startswith("linux"):
    REAL_INSTALLS = [Path.home() / ".config" / "infinidream", Path.home() / ".config" / "infinidream-stage"]
else:
    # The first user's folders, then this user's own if another user had the first (#902).
    REAL_INSTALLS = [Path("/Users/Shared/infinidream.ai"), Path("/Users/Shared/infinidream.ai-stage"),
                     Path(f"/Users/Shared/infinidream.ai-{getpass.getuser()}"),
                     Path(f"/Users/Shared/infinidream.ai-stage-{getpass.getuser()}")]
CLIENT_CACHE = str(REAL_INSTALLS[0] / "content" / "mp4")  # The alpha client's videos.

PLAYLIST_UUID = "00000000-0000-4000-8000-000000000001"  # The default playlist.
TIMESTAMP = 1700000000
QUOTA_BYTES = 50 * 2**30
NAMESPACE = "/remote-control"
SESSION_COOKIE = "wos-session"
FIRST_SESSION = "mock-session-1"  # What a client of --sessions starts with.


def probe(path):
    """Returns (fps, frames) for a video, using ffprobe."""
    output = subprocess.check_output(
        ["ffprobe", "-v", "error", "-select_streams", "v:0", "-count_packets",
         "-show_entries", "stream=nb_read_packets,r_frame_rate", "-of", "json", str(path)])
    stream = json.loads(output)["streams"][0]
    numerator, denominator = stream["r_frame_rate"].split("/")
    return round(int(numerator) / int(denominator)), int(stream["nb_read_packets"])


def snapshot_records(media_dir):
    """A snapshot fixture set's dream records as the real server sent them, or None if
    media_dir isn't a snapshot (see fixtures.py snapshot)."""
    path = Path(media_dir) / "api" / "dreams.json"
    if not path.exists():
        return None
    records = {}
    for record in json.loads(path.read_text())["data"]["dreams"]:
        if (Path(media_dir) / f"{record['uuid']}.mp4").exists():
            # Links to the real site; the client must not fetch anything from it in a test.
            records[record["uuid"]] = {**record, "thumbnail": "", "frontendUrl": ""}
    return records


def playlist_dreams(media_dir, playlist):
    """The dreams a snapshot set took from one of its real playlists."""
    manifest_path = Path(media_dir) / "manifest.json"
    manifest = json.loads(manifest_path.read_text()) if manifest_path.exists() else {}
    for entry in manifest.get("playlists", []):
        if entry["id"] == playlist:
            return set(entry["uuids"])
    raise SystemExit(f"No playlist {playlist} in {media_dir}; it must be a snapshot set's playlist")


def load_dreams(media_dir, count, min_frames, pick="smallest", playlist=None):
    """Builds records for the smallest or largest distinct videos, in the types the client
    expects; count 0 means all of them. A snapshot set's own records are used as they are,
    limited to one of its real playlists if one is given."""
    records = snapshot_records(media_dir)
    if playlist:
        if records is None:
            raise SystemExit("--playlist needs a snapshot fixture set")
        keep = playlist_dreams(media_dir, playlist)
        records = {u: r for u, r in records.items() if u in keep}
    if records is not None:
        chosen = sorted((r for r in records.values() if r["frames"] >= min_frames),
                        key=lambda r: int(r["size"]), reverse=pick == "largest")
        chosen = chosen[:count] if count else chosen
        if not chosen or (count and len(chosen) < count):
            raise SystemExit(f"Need {count or 1} videos of at least {min_frames} frames in {media_dir}")
        return {r["uuid"]: r for r in chosen}
    videos = sorted(Path(media_dir).glob("*.mp4"), key=lambda p: p.stat().st_size,
                    reverse=pick == "largest")
    dreams = {}
    seen_md5 = set()
    for path in videos:
        fps, frames = probe(path)
        if frames < min_frames:
            continue
        md5 = hashlib.md5(path.read_bytes()).hexdigest()
        if md5 in seen_md5:
            continue
        seen_md5.add(md5)
        dreams[path.stem] = {
            "uuid": path.stem, "name": f"mock {path.stem[:8]}", "artist": "mock server",
            # size and fps are strings in the real API.
            "size": str(path.stat().st_size), "fps": str(fps), "frames": frames,
            "status": "processed", "md5": md5, "thumbnail": "", "frontendUrl": "",
            "upvotes": 0, "downvotes": 0, "nsfw": False, "activityLevel": 1.0,
            "video_timestamp": TIMESTAMP, "timestamp": TIMESTAMP,
        }
        if len(dreams) == count:
            return dreams
    if not count and dreams:
        return dreams
    raise SystemExit(f"Need {count} distinct videos of at least {min_frames} frames in {media_dir}")


def playlist_uuid(number):
    return f"00000000-0000-4000-8000-{number:012d}"


def entries(uuids):
    return [{"uuid": uuid, "timestamp": TIMESTAMP} for uuid in uuids]


def snapshot_playlists(media_dir, served):
    """A snapshot set's real playlists, cut to the dreams it took and the server serves, with
    their own order, timestamps and keyframes: uuid -> (name, contents)."""
    manifest_path = Path(media_dir) / "manifest.json"
    if not manifest_path.exists():
        return {}
    playlists = {}
    for playlist in json.loads(manifest_path.read_text()).get("playlists", []):
        path = Path(media_dir) / "api" / f"playlist_{playlist['id']}.json"
        if not path.exists():
            continue
        taken = set(playlist["uuids"])
        contents = [item for item in json.loads(path.read_text())["data"]["playlist"]["contents"]
                    if item["uuid"] in taken and item["uuid"] in served]
        if contents:
            playlists[playlist["id"]] = (playlist.get("name") or playlist["id"], contents)
    return playlists


UNKNOWN_PLAYLIST = playlist_uuid(5)  # Only with --unknown-playlist.
# Dreams no request for records will return.
UNKNOWN_DREAMS = [f"ffffffff-0000-4000-8000-{number:012d}" for number in (1, 2)]


def build_playlists(uuids, real=None, unknown=False):
    """Playlist uuid -> (name, contents). The first is the default playlist. A snapshot set's
    real playlists come after the made-up ones."""
    return {
        playlist_uuid(1): ("mock playlist", entries(uuids)),
        playlist_uuid(2): ("mock reversed", entries(reversed(uuids))),
        playlist_uuid(3): ("mock single", entries(uuids[-1:])),
        playlist_uuid(4): ("mock without first", entries(uuids[1:] or uuids)),
        **({UNKNOWN_PLAYLIST: ("mock unknown dreams", entries(UNKNOWN_DREAMS))} if unknown else {}),
        **(real or {}),
    }


def parse_range(header, size):
    """Returns (start, end) inclusive for a Range header, or None if it can't be satisfied."""
    if not header:
        return 0, size - 1
    match = re.fullmatch(r"bytes=(\d*)-(\d*)", header.strip())
    if not match or not (match[1] or match[2]):
        return None
    if match[1]:
        start, end = int(match[1]), int(match[2]) if match[2] else size - 1
    else:
        start, end = max(0, size - int(match[2])), size - 1
    end = min(end, size - 1)
    return (start, end) if start <= end else None


# Not JSON, so the client logs it as a reply it couldn't parse. As a printf format it would
# read arguments that aren't there, and %n would write through one.
MALFORMED_BODY = '{"success": true, "data": %n%s%s%s%s%s%s%s%s%s%s%s%s}'


def ok(data):
    return web.json_response({"success": True, "data": data})


class MockServer:
    def __init__(self, media_dir, dreams, event_log, port, media_rate=0, default_playlist=PLAYLIST_UUID,
                 transition_time=2, quota=QUOTA_BYTES, stalls=None, unknown_playlist=False,
                 sessions=False, refresh_delay=0.0, malformed=(), hostile_links=None,
                 refresh_unavailable=0, legacy_hello=False, account_nsfw=False):
        # Without the POST Hello, as a backend from before e-dream-ai/backend#550 (#1083).
        self.legacy_hello = legacy_hello
        # The account Hello describes; POST /control/account changes it during a run.
        self.account_nsfw = account_nsfw
        self.account_dislikes = []
        self.dislikes_updated_at = None  # ISO time of the last change, None if never.
        self.hostile_links = dict(hostile_links or {})  # Dream uuid -> what to send as its link.
        self.malformed = set(malformed)  # API paths answered with MALFORMED_BODY.
        # Session name -> whether it has ended, and whether it has been refreshed (once only).
        self.sessions = {FIRST_SESSION: {"ended": False, "refreshed": False}} if sessions else None
        self.refresh_delay = refresh_delay
        # How many more session refreshes to answer 503, as a server that's down.
        self.refresh_unavailable = refresh_unavailable
        self.rotate_next = False
        self.clear_cookie_next = False
        self.stalls = dict(stalls or {})  # API path (a prefix if it ends in *) -> seconds to hold; 0 until released.
        self.released = asyncio.Event()
        self.quota_bytes = quota  # What the hello and quota calls report, in bytes.
        self.media_dir = Path(media_dir)
        self.transition_time = transition_time  # Every playlist's end-of-dream fade, in seconds.
        self.dreams = dreams
        self.playlists = build_playlists(list(dreams), snapshot_playlists(media_dir, dreams),
                                         unknown_playlist)
        if default_playlist not in self.playlists:
            raise SystemExit(f"No playlist {default_playlist} in this set; have {', '.join(self.playlists)}")
        self.start_playlist = default_playlist
        self.event_log = event_log
        self.port = port
        self.sockets = set()
        self.refuse_sockets_until = 0.0  # Socket connections are refused until then (/control/drop-sockets).
        self.media_rate = media_rate  # Bytes a second across all downloads; 0 means no limit.
        self.next_send = 0.0

    def log(self, kind, **fields):
        self.event_log.write(json.dumps({"t": time.time(), "kind": kind, **fields}) + "\n")

    async def log_response(self, request, response):
        # Runs as the response is sent, once a FileResponse has settled on 200, 206 or 416.
        self.log("http", method=request.method, path=request.path_qs, status=response.status,
                 range=request.headers.get("Range"),
                 api_key=request.headers.get("Api-Key"),
                 authorization=request.headers.get("Authorization"),
                 cookie=request.headers.get("Cookie"),
                 client_id=request.headers.get("Edream-Client-Id"),
                 client_mode=request.headers.get("Edream-Client-Mode"))

    @web.middleware
    async def stall(self, request, handler):
        """Holds API requests that --stall names, as a server that has stopped answering."""
        seconds = next((s for path, s in self.stalls.items()
                        if request.path == path
                        or (path.endswith("*") and request.path.startswith(path[:-1]))), None)
        if seconds is not None and not self.released.is_set():
            self.log("stall", method=request.method, path=request.path_qs, seconds=seconds)
            began = time.time()
            try:
                await asyncio.wait_for(self.released.wait(), seconds or None)
            except asyncio.TimeoutError:
                pass
            self.log("stall_end", method=request.method, path=request.path_qs,
                     seconds=round(time.time() - began, 3))
        if request.path in self.malformed:
            self.log("malformed", method=request.method, path=request.path_qs)
            return web.Response(text=MALFORMED_BODY, content_type="application/json")
        return await handler(request)

    def new_session(self):
        name = f"mock-session-{len(self.sessions) + 1}"
        self.sessions[name] = {"ended": False, "refreshed": False}
        return name

    @web.middleware
    async def check_session(self, request, handler):
        """With --sessions, refuses API requests whose session has ended, as the real server does."""
        if self.sessions is None or not request.path.startswith("/api/") \
                or request.path.startswith("/api/v2/auth/"):
            return await handler(request)
        session = request.cookies.get(SESSION_COOKIE)
        state = self.sessions.get(session)
        if state is None or state["ended"]:
            self.log("session_refused", path=request.path_qs, session=session,
                     reason="unknown" if state is None else "ended")
            response = web.json_response({"success": False, "message": "Unauthorized"}, status=401)
            response.headers["Set-Cookie"] = f"{SESSION_COOKIE}=; Path=/; Expires=Thu, 01 Jan 1970 00:00:00 GMT"
            return response
        rotate, self.rotate_next = self.rotate_next, False
        clear, self.clear_cookie_next = self.clear_cookie_next, False
        if rotate:
            # Ended before the answer, as the real server's rotation is.
            state["ended"] = True
            replacement = self.new_session()
        response = await handler(request)
        if rotate:
            response.headers["Set-Cookie"] = f"{SESSION_COOKIE}={replacement}; Path=/; HttpOnly"
            self.log("session_rotated", path=request.path_qs, old=session, new=replacement)
        elif clear:
            response.headers["Set-Cookie"] = f"{SESSION_COOKIE}=; Path=/"
            self.log("cookie_cleared", path=request.path_qs, session=session)
        return response

    async def refresh(self, request):
        if self.sessions is None:
            return await self.unhandled(request)
        session = request.cookies.get(SESSION_COOKIE)
        if self.refresh_unavailable > 0:
            self.refresh_unavailable -= 1
            self.log("refresh_unavailable", session=session)
            return web.json_response({"success": False, "message": "Service unavailable"}, status=503)
        state = self.sessions.get(session)
        if state is None or state["refreshed"]:
            # A refresh token works once: a second refresh of the same session is refused.
            self.log("refresh_refused", session=session,
                     reason="unknown" if state is None else "already refreshed")
            return web.json_response({"success": False, "message": "Invalid session"}, status=400)
        state["refreshed"] = state["ended"] = True
        replacement = self.new_session()
        self.log("refresh", old=session, new=replacement)
        await asyncio.sleep(self.refresh_delay)
        return ok({"sealedSession": replacement})

    async def logout(self, request):
        """GET /api/v2/auth/logout, as the client sends it. The real server ends the session; this one only logs it,
        so that a request it held across the sign-out (--stall) is still answered as it would
        have been before: the reply the client must not apply (hello_test.py signout)."""
        self.log("logout", session=request.cookies.get(SESSION_COOKIE))
        return ok({})

    async def control_expire_sessions(self, request):
        for state in self.sessions.values():
            state["ended"] = True
        self.log("sessions_expired")
        return web.json_response({})

    async def control_rotate_session(self, request):
        self.rotate_next = True
        return web.json_response({})

    async def control_clear_cookie(self, request):
        self.clear_cookie_next = True
        return web.json_response({})

    async def control_stall(self, request):
        self.stalls = {request.query["path"]: float(request.query.get("seconds", 0))}
        self.released.clear()
        self.log("stall_set", path=request.query["path"], seconds=self.stalls[request.query["path"]])
        return web.json_response({})

    async def control_release(self, request):
        self.released.set()
        self.log("release")
        return web.json_response({})

    async def hello(self, request):
        self.log("hello", method="GET", reason=None)
        return ok({"quota": self.quota_bytes, "dislikesCount": len(self.account_dislikes),
                   "currentPlaylistUUID": self.start_playlist})

    async def hello_post(self, request):
        """POST /client/hello (e-dream-ai/backend#550): a reason in, nsfw and the time the
        dislikes last changed out, in place of their count."""
        if self.legacy_hello:
            self.log("hello", method="POST", reason=None, missing=True)
            return web.json_response({"success": False}, status=404)
        try:
            reason = (await request.json()).get("reason")
        except ValueError:
            reason = None
        self.log("hello", method="POST", reason=reason)
        return ok({"quota": self.quota_bytes, "currentPlaylistUUID": self.start_playlist,
                   "nsfw": self.account_nsfw, "dislikesUpdatedAt": self.dislikes_updated_at})

    async def control_account(self, request):
        """Changes the account as the website would: JSON {"nsfw": bool, "dislikes": [uuid]},
        either or both. New dislikes move dislikesUpdatedAt forward."""
        body = await request.json()
        if "nsfw" in body:
            self.account_nsfw = bool(body["nsfw"])
        if "dislikes" in body:
            self.account_dislikes = list(body["dislikes"])
            self.dislikes_updated_at = time.strftime("%Y-%m-%dT%H:%M:%S", time.gmtime()) + \
                f".{int(time.time() * 1000) % 1000:03d}Z"
        self.log("account", nsfw=self.account_nsfw, dislikes=self.account_dislikes,
                 dislikes_updated_at=self.dislikes_updated_at)
        return web.json_response({"nsfw": self.account_nsfw, "dislikes": self.account_dislikes,
                                  "dislikesUpdatedAt": self.dislikes_updated_at})

    def contents(self, playlist=None):
        return self.playlists[playlist or self.start_playlist][1]

    async def playlist(self, request):
        uuid = request.match_info["id"]
        if uuid not in self.playlists:
            return await self.unhandled(request)
        return ok({"playlist": {"name": self.playlists[uuid][0], "artist": "mock server",
                                "nsfw": False, "timestamp": TIMESTAMP, "loops": 0,
                                "transitionTime": self.transition_time, "contents": self.contents(uuid)}})

    async def default_playlist(self, request):
        return ok({"playlist": self.contents()})

    async def dream(self, request):
        if request.method == "POST":
            uuids = (await request.json()).get("uuids", [])
        else:
            uuids = request.query.get("uuids", "").split(",")
        return ok({"dreams": [self.dreams[u] for u in uuids if u in self.dreams]})

    async def dream_url(self, request):
        hostile = self.hostile_links.get(request.match_info["uuid"])
        if hostile is not None:
            self.log("hostile_link", uuid=request.match_info["uuid"], url=hostile)
            return ok({"url": hostile})
        return ok({"url": f"http://127.0.0.1:{self.port}/media/{request.match_info['uuid']}"})

    async def media(self, request):
        uuid = request.match_info["uuid"]
        if uuid not in self.dreams:
            raise web.HTTPNotFound()
        path = self.media_dir / f"{uuid}.mp4"
        size = path.stat().st_size
        byte_range = parse_range(request.headers.get("Range"), size)
        if byte_range is None:
            raise web.HTTPRequestRangeNotSatisfiable(headers={"Content-Range": f"bytes */{size}"})
        start, end = byte_range
        response = web.StreamResponse(status=206 if request.headers.get("Range") else 200)
        response.headers["Content-Type"] = "video/mp4"
        response.headers["Accept-Ranges"] = "bytes"
        response.headers["Content-Length"] = str(end - start + 1)
        if request.headers.get("Range"):
            response.headers["Content-Range"] = f"bytes {start}-{end}/{size}"
        await response.prepare(request)

        began = time.time()
        sent = 0
        try:
            with open(path, "rb") as file:
                file.seek(start)
                while sent < end - start + 1:
                    wanted = min(self.chunk_size(), end - start + 1 - sent)
                    chunk = file.read(wanted)
                    if not chunk:
                        break
                    await self.wait_for_link(len(chunk))
                    await response.write(chunk)
                    sent += len(chunk)
            await response.write_eof()
        except ConnectionError:
            # The client hung up, as it does on a skip or a seek.
            pass
        finally:
            self.log("media_end", uuid=uuid, range=request.headers.get("Range"), sent=sent,
                     wanted=end - start + 1, seconds=round(time.time() - began, 3))
        return response

    def chunk_size(self):
        # About 50 ms worth of data, so that a rate change takes effect quickly.
        return 256 * 1024 if not self.media_rate else max(4096, min(65536, self.media_rate // 20))

    async def wait_for_link(self, length):
        """Holds a chunk until the shared link has room for it."""
        if not self.media_rate:
            return
        now = asyncio.get_running_loop().time()
        start = max(self.next_send, now)
        self.next_send = start + length / self.media_rate
        if start > now:
            await asyncio.sleep(start - now)

    async def quota(self, request):
        return ok({"quota": self.quota_bytes})

    async def dislikes(self, request):
        return ok({"dislikes": self.account_dislikes})

    async def telemetry(self, request):
        self.log("telemetry", body=await request.text())
        return ok({})

    async def socket_io(self, request):
        """Engine.IO v4 over WebSocket, with just the packets the client uses."""
        if time.time() < self.refuse_sockets_until:
            self.log("ws_refused")
            return web.Response(status=503, text="down")
        ws = web.WebSocketResponse()
        await ws.prepare(request)
        self.log("ws_open", query=request.query_string,
                 api_key=request.headers.get("Api-Key"), cookie=request.headers.get("Cookie"),
                 client_id=request.headers.get("Edream-Client-Id"),
                 client_mode=request.headers.get("Edream-Client-Mode"),
                 query_client_id=request.query.get("Edream-Client-Id"),
                 query_client_mode=request.query.get("Edream-Client-Mode"))
        await ws.send_str("0" + json.dumps({"sid": "mock-engine", "upgrades": [],
                                            "pingInterval": 25000, "pingTimeout": 60000,
                                            "maxPayload": 1000000}))

        async def send_pings():
            while True:
                await asyncio.sleep(25)
                await ws.send_str("2")

        pings = asyncio.create_task(send_pings())
        try:
            async for message in ws:
                if message.type != WSMsgType.TEXT:
                    continue
                self.log("ws_recv", data=message.data)
                if message.data.startswith(f"40{NAMESPACE}"):
                    await ws.send_str(f'40{NAMESPACE},{{"sid":"mock-socket"}}')
                    self.sockets.add(ws)
        finally:
            pings.cancel()
            self.sockets.discard(ws)
            self.log("ws_close")
        return ws

    async def control_health(self, request):
        return web.json_response({"dreams": list(self.dreams), "sockets": len(self.sockets),
                                  "fps": {u: float(d["fps"]) for u, d in self.dreams.items()},
                                  "frames": {u: d["frames"] for u, d in self.dreams.items()},
                                  "nsfw": [u for u, d in self.dreams.items() if d.get("nsfw")],
                                  "playlists": {u: [item["uuid"] for item in contents]
                                                for u, (_, contents) in self.playlists.items()}})

    async def control_send(self, request):
        event = request.match_info["event"]
        frame = f"42{NAMESPACE}," + json.dumps(["new_remote_control_event", {"event": event}])
        for ws in self.sockets:
            await ws.send_str(frame)
        self.log("control_send", event=event, sockets=len(self.sockets))
        return web.json_response({"sockets": len(self.sockets)})

    async def control_emit(self, request):
        body = await request.json()
        frame = body["raw"] if "raw" in body else f"42{NAMESPACE}," + json.dumps(body["args"])
        for ws in self.sockets:
            await ws.send_str(frame)
        self.log("control_emit", frame=frame, sockets=len(self.sockets))
        return web.json_response({"sockets": len(self.sockets)})

    async def control_drop_sockets(self, request):
        """Closes every socket and refuses new ones for ?seconds=, as a server restarting."""
        seconds = float(request.query["seconds"])
        self.refuse_sockets_until = time.time() + seconds
        dropped = len(self.sockets)
        for ws in list(self.sockets):
            await ws.close()
        self.log("drop_sockets", seconds=seconds, sockets=dropped)
        return web.json_response({"sockets": dropped})

    async def control_media_rate(self, request):
        self.media_rate = int(request.query["bytes_per_second"])
        self.next_send = 0.0
        self.log("media_rate", bytes_per_second=self.media_rate)
        return web.json_response({"bytes_per_second": self.media_rate})

    async def unhandled(self, request):
        self.log("unhandled", method=request.method, path=request.path_qs)
        return web.json_response({"success": False}, status=404)

    def app(self):
        app = web.Application(middlewares=[self.stall, self.check_session])
        app.on_response_prepare.append(self.log_response)
        api = "/api/v1/client"
        app.add_routes([
            web.get(f"{api}/hello", self.hello),
            web.post(f"{api}/hello", self.hello_post),
            web.get(f"{api}/playlist/default", self.default_playlist),
            web.get(f"{api}/playlist/{{id}}", self.playlist),
            web.get(f"{api}/dream", self.dream),
            web.post(f"{api}/dream", self.dream),
            web.get(f"{api}/dream/{{uuid}}/url", self.dream_url),
            web.get(f"{api}/quota", self.quota),
            web.get(f"{api}/user/dislikes", self.dislikes),
            web.post(f"{api}/telemetry", self.telemetry),
            web.get("/media/{uuid}", self.media),
            web.get("/socket.io/", self.socket_io),
            web.get("/control/health", self.control_health),
            web.post("/control/send/{event}", self.control_send),
            web.post("/control/emit", self.control_emit),
            web.post("/control/media-rate", self.control_media_rate),
            web.post("/control/drop-sockets", self.control_drop_sockets),
            web.post("/control/release", self.control_release),
            web.post("/control/stall", self.control_stall),
            web.post("/control/account", self.control_account),
            web.post("/api/v2/auth/refresh", self.refresh),
            web.get("/api/v2/auth/logout", self.logout),
            web.post("/control/expire-sessions", self.control_expire_sessions),
            web.post("/control/rotate-session", self.control_rotate_session),
            web.post("/control/clear-cookie", self.control_clear_cookie),
            web.route("*", "/{tail:.*}", self.unhandled),
        ])
        return app


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--media-dir", required=True, help="folder of <uuid>.mp4 files")
    parser.add_argument("--port", type=int, default=8765)
    parser.add_argument("--dreams", type=int, default=3, help="how many videos to serve; 0 for all")
    # Long enough that a dream doesn't end by itself during a test, which would look like
    # a command working.
    parser.add_argument("--min-frames", type=int, default=900, help="skip shorter videos")
    parser.add_argument("--pick", choices=["smallest", "largest"], default="smallest",
                        help="which videos to serve; largest needs the most bandwidth")
    parser.add_argument("--media-rate", type=int, default=0,
                        help="limit media to this many bytes a second in total; 0 means no limit")
    parser.add_argument("--playlist", help="serve only this real playlist of a snapshot set, "
                        "and start the client on it")
    parser.add_argument("--default-playlist",
                        help="the playlist the client starts on, e.g. a snapshot set's real one; "
                        "wins over --playlist's (default: --playlist, else the mock playlist)")
    parser.add_argument("--transition-time", type=float, default=2,
                        help="every playlist's end-of-dream fade, in seconds")
    parser.add_argument("--quota", type=int, default=QUOTA_BYTES,
                        help="download quota to report, in bytes; 0 stops background downloads")
    parser.add_argument("--stall", action="append", default=[], metavar="PATH=SECONDS",
                        help="hold API requests for PATH (a prefix if it ends in *) for SECONDS "
                        "before answering (0: until POST /control/release); repeatable")
    parser.add_argument("--hostile-dream-uuid", default="", metavar="TEXT",
                        help="add a dream with this text as its uuid, first in every playlist")
    parser.add_argument("--hostile-link", action="append", default=[], metavar="UUID=TEXT",
                        help="send TEXT as dream UUID's download link; repeatable")
    parser.add_argument("--malformed", action="append", default=[], metavar="PATH",
                        help="answer API requests for PATH with text that isn't JSON and is "
                        "full of printf directives; repeatable")
    parser.add_argument("--unknown-playlist", action="store_true",
                        help=f"also serve {UNKNOWN_PLAYLIST}, whose dreams have no records")
    parser.add_argument("--extra-session", action="append", default=[], metavar="NAME",
                        help="with --sessions, also accept the session NAME, as for a second "
                             "account to sign in with (INFINIDREAM_TEST_SIGN_IN_AFTER_SIGN_OUT)")
    parser.add_argument("--sessions", action="store_true",
                        help=f"check logins: the client starts with the session {FIRST_SESSION}")
    parser.add_argument("--refresh-unavailable", type=int, default=0, metavar="N",
                        help="with --sessions, answer the first N session refreshes with 503, "
                        "so the client starts offline and retries")
    parser.add_argument("--refresh-delay", type=float, default=0,
                        help="with --sessions, how long each session refresh takes, in seconds")
    parser.add_argument("--frontend-url", default="",
                        help="every dream's frontendUrl, the page the web command opens "
                        "(default: none, so it opens nothing)")
    parser.add_argument("--legacy-hello", action="store_true",
                        help="answer POST /client/hello with 404, as a backend from before it")
    parser.add_argument("--account-nsfw", action="store_true",
                        help="Hello says the account allows NSFW (POST /control/account changes it)")
    parser.add_argument("--nsfw-dream", action="append", default=[], metavar="UUID",
                        help="mark this dream NSFW; repeatable")
    parser.add_argument("--event-log", default="events.jsonl")
    args = parser.parse_args()
    stalls = {}
    for stall in args.stall:
        path, _, seconds = stall.rpartition("=")
        if not path.startswith("/"):
            parser.error(f"--stall wants PATH=SECONDS with an absolute path, not {stall}")
        stalls[path] = float(seconds)

    dreams = load_dreams(args.media_dir, args.dreams, args.min_frames, args.pick, args.playlist)
    for record in dreams.values():
        record["frontendUrl"] = args.frontend_url
    for uuid in args.nsfw_dream:
        if uuid not in dreams:
            parser.error(f"--nsfw-dream {uuid}: no such dream served")
        dreams[uuid]["nsfw"] = True
    if args.hostile_dream_uuid:
        copied = {**next(iter(dreams.values())), "uuid": args.hostile_dream_uuid}
        dreams = {args.hostile_dream_uuid: copied, **dreams}
    with open(args.event_log, "w", buffering=1) as event_log:
        server = MockServer(args.media_dir, dreams, event_log, args.port, args.media_rate,
                            args.default_playlist or args.playlist or PLAYLIST_UUID,
                            args.transition_time, args.quota, stalls, args.unknown_playlist,
                            args.sessions, args.refresh_delay, args.malformed,
                            dict(link.split("=", 1) for link in args.hostile_link),
                            args.refresh_unavailable, args.legacy_hello, args.account_nsfw)
        if server.sessions is not None:
            for name in args.extra_session:
                server.sessions[name] = {"ended": False, "refreshed": False}
        web.run_app(server.app(), host="127.0.0.1", port=args.port, print=None)


if __name__ == "__main__":
    main()
