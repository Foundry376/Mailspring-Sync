"""The fake DAV server must answer like Radicale for every request DAVWorker makes. Radicale runs
in-process on a temporary folder, so this needs `pip install radicale` and no Docker.

Each probe sends one request to both servers, from identical state, and compares the responses with
what a server may choose for itself (etags, tokens, the order of responses, properties and
iCalendar lines) normalized away."""
import base64
import io
import re
import xml.etree.ElementTree as ET

import pytest

from fakedav import FakeDavServer, event_ics, vcard
from fakedav.server import Response, tag

radicale_app = pytest.importorskip("radicale.app")
radicale_config = pytest.importorskip("radicale.config")

NS = ('xmlns:d="DAV:" xmlns:c="urn:ietf:params:xml:ns:caldav" xmlns:cs="http://calendarserver.org/ns/" '
      'xmlns:ical="http://apple.com/ns/ical/" xmlns:card="urn:ietf:params:xml:ns:carddav"')
AUTHORIZATION = "Basic " + base64.b64encode(b"test:pass").decode()
PLANNING = event_ics("uid-planning", "Planning", "20261020T090000Z", "20261020T100000Z")
REVIEW = event_ics("uid-review", "Review", "20261021T090000Z", "20261021T100000Z")
WEEKLY = event_ics("uid-weekly", "Weekly", "20260105T090000Z", "20260105T100000Z", ["RRULE:FREQ=WEEKLY"])
PAT = vcard("uid-pat", "Pat", "pat@example.net")


class Radicale:
    def __init__(self, folder):
        config = radicale_config.load()
        config.update({"storage": {"filesystem_folder": str(folder)}, "auth": {"type": "none"},
                       "rights": {"type": "owner_only"}, "logging": {"level": "critical"}}, "conformance")
        self.app = radicale_app.Application(config)

    def respond(self, method: str, path: str, headers: dict, body: str = "") -> Response:
        environ = {"REQUEST_METHOD": method, "PATH_INFO": path, "SCRIPT_NAME": "", "SERVER_NAME": "localhost",
                   "SERVER_PORT": "443", "SERVER_PROTOCOL": "HTTP/1.1", "REMOTE_ADDR": "127.0.0.1",
                   "wsgi.url_scheme": "https", "wsgi.input": io.BytesIO(body.encode()), "wsgi.errors": io.StringIO(),
                   "CONTENT_LENGTH": str(len(body.encode())), "CONTENT_TYPE": headers.get("content-type", "")}
        environ.update({"HTTP_" + name.upper().replace("-", "_"): value for name, value in headers.items()})
        started = {}
        chunks = self.app(environ, lambda status, hdrs, *_: started.update(status=int(status.split()[0]), headers=dict(hdrs)))
        return Response(started["status"], b"".join(chunks).decode(), started["headers"])


class Pair:
    """Both servers, sent the same requests."""

    def __init__(self, folder):
        self.fake, self.radicale = FakeDavServer("radicale"), Radicale(folder)
        self.tokens = {}

    def both(self, method: str, path: str, body: str = "", **headers) -> tuple:
        headers = {"authorization": AUTHORIZATION, "prefer": "return-minimal",
                   **{k.replace("_", "-"): v for k, v in headers.items()}}
        replies = []
        for server in (self.fake, self.radicale):
            sent = {k: v(server) if callable(v) else v for k, v in headers.items()}
            replies.append(server.respond(method, path, sent, body(server) if callable(body) else body))
        return tuple(replies)

    def etag(self, path: str):
        """The server's own etag for a resource, which the engine echoes in If-Match."""
        def read(server):
            reply = server.respond("REPORT", path.rpartition("/")[0] + "/", {"authorization": AUTHORIZATION, "depth": "1"},
                                   multiget([path]))
            return ET.fromstring(reply.body).findtext(f".//{tag('d:getetag')}")
        return read

    def remember_tokens(self, path: str):
        for server, reply in zip((self.fake, self.radicale), self.both("REPORT", path, sync_collection(""), depth="0")):
            self.tokens[server] = ET.fromstring(reply.body).findtext(tag("d:sync-token"))


@pytest.fixture
def servers(tmp_path) -> Pair:
    pair = Pair(tmp_path)
    pair.fake.store.add("calendar", "work", {"name": "Work", "color": "#ff0000ff"})
    pair.fake.store.add("address_book", "people", {"name": "People"})
    auth = {"authorization": AUTHORIZATION}
    made = pair.radicale.respond("MKCALENDAR", "/test/work/", auth, (
        f'<c:mkcalendar {NS}><d:set><d:prop><d:displayname>Work</d:displayname><ical:calendar-color>#ff0000ff'
        '</ical:calendar-color><c:supported-calendar-component-set><c:comp name="VEVENT"/>'
        '</c:supported-calendar-component-set></d:prop></d:set></c:mkcalendar>'))
    assert made.status == 201
    made = pair.radicale.respond("MKCOL", "/test/people/", auth, (
        f'<d:mkcol {NS}><d:set><d:prop><d:resourcetype><d:collection/><card:addressbook/></d:resourcetype>'
        '<d:displayname>People</d:displayname></d:prop></d:set></d:mkcol>'))
    assert made.status == 201
    for path, data, content_type in (("/test/work/planning.ics", PLANNING, "text/calendar"),
                                     ("/test/work/weekly.ics", WEEKLY, "text/calendar"),
                                     ("/test/people/pat.vcf", PAT, "text/vcard")):
        assert [r.status for r in pair.both("PUT", path, data, content_type=content_type)] == [201, 201]
    return pair


# -- the engine's requests

def propfind(*names: str) -> str:
    return f'<d:propfind {NS}><d:prop>{"".join(f"<{n}/>" for n in names)}</d:prop></d:propfind>'


def sync_collection(token: str, data: str = "") -> str:
    return (f'<d:sync-collection {NS}><d:sync-token>{token}</d:sync-token><d:sync-level>1</d:sync-level>'
            f'<d:prop><d:getetag/>{data}</d:prop></d:sync-collection>')


def multiget(hrefs: list, kind: str = "c:calendar-multiget", data: str = "<c:calendar-data/>") -> str:
    return (f'<{kind} {NS}><d:prop><d:getetag/>{data}</d:prop>'
            f'{"".join(f"<d:href>{h}</d:href>" for h in hrefs)}</{kind}>')


def calendar_query(start: str, end: str) -> str:
    return (f'<c:calendar-query {NS}><d:prop><d:getetag/></d:prop><c:filter><c:comp-filter name="VCALENDAR">'
            f'<c:comp-filter name="VEVENT"><c:time-range start="{start}" end="{end}"/></c:comp-filter>'
            '</c:comp-filter></c:filter></c:calendar-query>')


# -- comparison

def _normal(node: ET.Element):
    text = (node.text or "").strip()
    if node.tag in (tag("d:getetag"), tag("d:sync-token"), tag("cs:getctag")):
        text = "<chosen by the server>" if text else ""
    elif node.tag in (tag("c:calendar-data"), tag("card:address-data")):
        text = tuple(sorted(text.split()))
    return node.tag, tuple(sorted(node.attrib.items())), text, tuple(sorted((_normal(c) for c in node), key=repr))


def normal(response: Response, host: str) -> dict:
    location = response.headers.get("Location")
    return {"status": response.status, "location": re.sub(rf"^https://{re.escape(host)}", "", location) if location else None,
            "etag": "ETag" in response.headers,
            "body": _normal(ET.fromstring(response.body)) if response.body.startswith("<?xml") else None}


def assert_alike(servers: Pair, replies: tuple, status: int):
    fake, radicale = replies
    assert radicale.status == status, f"the probe no longer exercises what it names: {radicale.body[:500]}"
    assert normal(fake, servers.fake.host) == normal(radicale, servers.fake.host)


@pytest.mark.parametrize("service", ["caldav", "carddav"])
def test_well_known(servers, service):
    assert_alike(servers, servers.both("GET", f"/.well-known/{service}"), 301)


@pytest.mark.parametrize("path, depth, names", [
    ("/", "0", ("d:current-user-principal", "d:principal-URL", "d:resourcetype")),
    ("/test/", "0", ("c:calendar-home-set",)),
    ("/test/", "0", ("d:displayname", "d:resourcetype", "card:addressbook-home-set", "card:directory-gateway")),
    ("/test/", "1", ("d:resourcetype", "d:displayname", "cs:getctag", "c:supported-calendar-component-set",
                     "ical:calendar-color", "c:calendar-description", "d:current-user-privilege-set", "d:owner",
                     "ical:calendar-order")),
    ("/test/", "1", ("d:resourcetype", "d:displayname", "cs:getctag", "d:current-user-privilege-set",
                     "card:default-addressbook-URL")),
    ("/test/people/", "0", ("cs:getctag",)),
])
def test_propfind(servers, path, depth, names):
    assert_alike(servers, servers.both("PROPFIND", path, propfind(*names), depth=depth), 207)


def test_propfind_missing_collection(servers):
    assert_alike(servers, servers.both("PROPFIND", "/test/nowhere/", propfind("cs:getctag"), depth="0"), 404)


@pytest.mark.parametrize("start, end", [("20261001T000000Z", "20261101T000000Z"), ("20250101T000000Z", "20250201T000000Z"),
                                        ("20270101T000000Z", "20270201T000000Z")])
def test_calendar_query(servers, start, end):
    assert_alike(servers, servers.both("REPORT", "/test/work/", calendar_query(start, end), depth="1"), 207)


def test_calendar_multiget(servers):
    body = multiget(["/test/work/planning.ics", "/test/work/gone.ics"])
    assert_alike(servers, servers.both("REPORT", "/test/work/", body, depth="1"), 207)


def test_address_book_reports(servers):
    query = f"<card:addressbook-query {NS}><d:prop><d:getetag/></d:prop></card:addressbook-query>"
    assert_alike(servers, servers.both("REPORT", "/test/people/", query, depth="1"), 207)
    body = multiget(["/test/people/pat.vcf"], "card:addressbook-multiget", "<card:address-data/>")
    assert_alike(servers, servers.both("REPORT", "/test/people/", body, depth="1"), 207)


def test_sync_collection(servers):
    assert_alike(servers, servers.both("REPORT", "/test/work/", sync_collection(""), depth="0"), 207)
    servers.remember_tokens("/test/work/")
    changes = sync_collection("{token}", "<c:calendar-data/>")

    def since_token(server):
        return changes.replace("{token}", servers.tokens[server])
    assert_alike(servers, servers.both("REPORT", "/test/work/", since_token, depth="0"), 207)
    servers.both("PUT", "/test/work/review.ics", REVIEW, content_type="text/calendar")
    servers.both("DELETE", "/test/work/planning.ics")
    assert_alike(servers, servers.both("REPORT", "/test/work/", since_token, depth="0"), 207)


def test_sync_collection_with_an_invalid_token(servers):
    assert_alike(servers, servers.both("REPORT", "/test/work/", sync_collection("bogus"), depth="0"), 403)


def test_put_over_the_current_copy(servers):
    path = "/test/work/planning.ics"
    edited = PLANNING.replace("SUMMARY:Planning", "SUMMARY:Planning review")
    replies = servers.both("PUT", path, edited, content_type="text/calendar", if_match=servers.etag(path))
    assert_alike(servers, replies, 204)


@pytest.mark.parametrize("method", ["PUT", "DELETE"])
def test_write_over_another_copy(servers, method):
    body = PLANNING if method == "PUT" else ""
    replies = servers.both(method, "/test/work/planning.ics", body, content_type="text/calendar", if_match='"stale"')
    assert_alike(servers, replies, 412)


def test_put_with_a_uid_the_calendar_holds(servers):
    assert_alike(servers, servers.both("PUT", "/test/work/copy.ics", PLANNING, content_type="text/calendar"), 409)


def test_put_of_something_else(servers):
    assert_alike(servers, servers.both("PUT", "/test/work/new.ics", "not a calendar", content_type="text/calendar"), 400)


def test_delete(servers):
    path = "/test/work/planning.ics"
    assert_alike(servers, servers.both("DELETE", path, if_match=servers.etag(path)), 200)
    assert_alike(servers, servers.both("DELETE", path), 404)
