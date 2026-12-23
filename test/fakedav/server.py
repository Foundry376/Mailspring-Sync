"""
A CalDAV and CardDAV server for the requests DAVWorker makes: discovery (RFC 6764, RFC 5397),
PROPFIND, the calendar-query, multiget and sync-collection REPORTs, and conditional PUT and DELETE.

`respond` is the DAV server, with no sockets involved, so the conformance suite can compare it with
a real one. Around it, FakeDavServer answers https and http on one port, the port the engine is told
about. Its http side belongs to an attacker: it redirects every .well-known to itself, and any
request it gets is one the engine should not have made.
"""
import base64
import json
import re
import socket
import ssl
import threading
import time
import xml.etree.ElementTree as ET
from dataclasses import dataclass, field
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Optional
from urllib.parse import quote, unquote, urlparse

from .personalities import Personality, get_personality
from .store import Collection, DavStore, Resource, overlaps

TLS_HANDSHAKE_RECORD = b"\x16"
NAMESPACES = {"d": "DAV:", "c": "urn:ietf:params:xml:ns:caldav", "card": "urn:ietf:params:xml:ns:carddav",
              "cs": "http://calendarserver.org/ns/", "ical": "http://apple.com/ns/ical/"}
for _prefix, _uri in NAMESPACES.items():
    ET.register_namespace(_prefix, _uri)


def tag(name: str) -> str:
    prefix, _, local = name.partition(":")
    return f"{{{NAMESPACES[prefix]}}}{local}"


def element(tag_name: str, *children, text: Optional[str] = None, **attributes) -> ET.Element:
    node = ET.Element(tag(tag_name), attributes)
    node.text = text
    node.extend(children)
    return node


@dataclass
class Response:
    status: int
    body: str = ""
    headers: dict = field(default_factory=dict)
    delay: float = 0   # seconds the reply waits, outside the store lock, so other requests are answered meanwhile


@dataclass
class RecordedRequest:
    at: float
    scheme: str
    method: str
    path: str
    report: str          # the REPORT's root element, or ""
    authorized: bool
    status: int
    user_agent: str      # "" when the request had none
    authorization: str = ""   # the header as sent, so a check can tell whose password it carried

    def __str__(self) -> str:
        return " ".join(filter(None, [self.method, self.report, self.path]))


def _xml(root: ET.Element, status: int = 207) -> Response:
    body = '<?xml version="1.0" encoding="utf-8"?>\n' + ET.tostring(root, encoding="unicode")
    return Response(status, body, {"Content-Type": "text/xml; charset=utf-8"})


def _error(status: int, condition: str) -> Response:
    return _xml(element("d:error", element(condition)), status)


def _missing(href: str) -> ET.Element:
    return element("d:response", element("d:href", text=href), element("d:status", text="HTTP/1.1 404 Not Found"))


class FakeDavServer:
    def __init__(self, personality: str = "radicale", username: str = "test", password: str = "pass",
                 tls_context: Optional[ssl.SSLContext] = None):
        self.personality: Personality = get_personality(personality)
        self.username = username
        self.store = DavStore()
        self.requests: list = []
        self.tls_failures: list = []    # why each failed handshake did, e.g. the engine not trusting the CA
        self.set_password(password)
        self._tls_context = tls_context
        self._servers: list = []

    def set_password(self, password: str):
        """From now on only this password is accepted, as after it is changed on the server."""
        self._authorization = "Basic " + base64.b64encode(f"{self.username}:{password}".encode()).decode()

    # -- paths

    def _path(self, template: str) -> str:
        return template.format(user=self.username)

    def collection_path(self, collection: Collection) -> str:
        home = self.personality.calendar_home if collection.kind == "calendar" else self.personality.address_book_home
        return f"{self._path(home)}{quote(collection.slug)}/"

    def resource_path(self, collection: Collection, name: str) -> str:
        return self.collection_path(collection) + quote(name)

    def _origin(self, template: str) -> str:
        return template.format(host=self.host, name=self.host.partition(":")[0])

    def _dav_root(self, path: str) -> tuple:
        """The DAV root `path` is under: (its context, its principal, the home sets that names)."""
        p = self.personality
        origin = self._origin(p.home_origin)
        calendars = element("c:calendar-home-set", element("d:href", text=origin + self._path(p.calendar_home)))
        address_books = element("card:addressbook-home-set", element("d:href", text=origin + self._path(p.address_book_home)))
        if p.address_book_context is None:
            return p.context, self._path(p.principal), [calendars, address_books]
        if path.startswith(p.address_book_context):
            return p.address_book_context, self._path(p.address_book_principal), [address_books]
        return p.context, self._path(p.principal), [calendars]

    def _find(self, path: str):
        """(collection, resource name) addressed by `path`; the name is "" for the collection itself."""
        for collection in self.store.collections.values():
            base = self.collection_path(collection)
            if unquote(path.rstrip("/") + "/") == unquote(base):
                return collection, ""
            if unquote(path).startswith(unquote(base)):
                return collection, unquote(path)[len(unquote(base)):]
        return None, ""

    def truth(self, kind: str) -> dict:
        """{collection path: {resource path: etag}}, what the engine's rows should say: a ContactBook
        keeps its URL, `mount` included, a Calendar the server's href. A calendar without VEVENTs,
        such as a task list, is not one the engine stores."""
        mount = self.personality.mount if kind == "address_book" else ""
        with self.store.lock:
            return {mount + self.collection_path(c): {self.resource_path(c, n): r.etag for n, r in c.resources.items()}
                    for c in self.store.of_kind(kind) if kind != "calendar" or "VEVENT" in c.components}

    # -- the DAV server

    def respond(self, method: str, path: str, headers: dict, body: str = "") -> Response:
        """`headers` has lower-case names. `path` is as requested, percent-encoded."""
        host = headers.get("host", self.host)
        with self.store.lock:
            if self.personality.split_hosts:
                service = host.partition(".")[0]
                if not path.startswith((f"/.well-known/{service}", f"/{service}/")):
                    return Response(404)
            if path.startswith("/.well-known/"):
                if self.personality.well_known is None:
                    return Response(404)
                target = self.personality.well_known.format(host=host, service=path.rsplit("/", 1)[-1])
                return Response(301, headers={"Location": target})
            if path == "/" and self.personality.web_ui:
                return Response(302, headers={"Location": self.personality.web_ui})
            if self.personality.redirects_to_slash and path + "/" == self.personality.context:
                return Response(301, headers={"Location": self.personality.context})
            if path == "/" and self.personality.root_status:
                return Response(self.personality.root_status)
            if self.personality.web_page and path.startswith(self.personality.web_page):
                return Response(200, "<!doctype html><title>Welcome</title><p>A web page<br>", {"Content-Type": "text/html"})
            if self.personality.mount:
                if not path.startswith(self.personality.mount + "/"):
                    return Response(405)
                path = path[len(self.personality.mount):]
            if headers.get("authorization") != self._authorization:
                return Response(401, headers={"WWW-Authenticate": 'Basic realm="fakedav"'})
            handler = getattr(self, f"_{method.lower()}", None)
            return handler(path, headers, body) if handler else Response(405)

    def _propfind(self, path: str, headers: dict, body: str) -> Response:
        names = [child.tag for child in ET.fromstring(body).find(tag("d:prop"))]
        collection, resource = self._find(path)
        homes = {self._path(self.personality.calendar_home): "calendar",
                 self._path(self.personality.address_book_home): "address_book"}
        listed = {}   # href -> properties
        if collection and not resource:
            listed[self.collection_path(collection)] = self._collection_properties(collection)
        elif path in homes or path in self._dav_root(path)[:2]:
            listed[path] = self._principal_properties(path)
            if headers.get("depth") == "1":
                for c in self.store.collections.values():
                    if self.collection_path(c).startswith(path) and path in homes:
                        listed[self.collection_path(c)] = self._collection_properties(c)
        else:
            return Response(404)
        return _xml(element("d:multistatus", *(self._properties(href, props, names) for href, props in listed.items())))

    def _principal_properties(self, path: str) -> list:
        context, principal, home_sets = self._dav_root(path)
        origin = self._origin(self.personality.principal_origin)
        properties = [element("d:current-user-principal", element("d:href", text=origin + principal))]
        if path == context and path != principal:
            return properties + [element("d:resourcetype", element("d:collection"))]
        kinds = [element("d:principal")] if path == principal else []
        return properties + [
            element("d:resourcetype", *kinds, element("d:collection")),
            *home_sets,
            element("d:owner", element("d:href", text=principal)),
            self._privileges("calendar" if path != principal else "", read_only=False),
        ]

    @staticmethod
    def _privileges(kind: str, read_only: bool) -> ET.Element:
        granted = ["d:read"] + (["c:read-free-busy"] if kind == "calendar" else [])
        if not read_only:
            granted += ["d:all", "d:write", "d:write-properties", "d:write-content"]
        return element("d:current-user-privilege-set", *(element("d:privilege", element(p)) for p in granted))

    def _collection_properties(self, c: Collection) -> list:
        calendar = c.kind == "calendar"
        properties = [
            element("d:resourcetype", element("c:calendar" if calendar else "card:addressbook"), element("d:collection")),
            element("d:displayname", text=c.name),
            element("cs:getctag", text=c.sync_token),
            element("d:sync-token", text=c.sync_token),
            element("c:supported-calendar-component-set", *(element("c:comp", name=n) for n in c.components if calendar)),
            element("d:owner", element("d:href", text=self._dav_root(self.collection_path(c))[1])),
            self._privileges(c.kind, c.read_only),
        ]
        for name, value in (("ical:calendar-color", c.color), ("ical:calendar-order", c.order),
                            ("c:calendar-description" if calendar else "card:addressbook-description", c.description)):
            if value is not None:
                properties.append(element(name, text=str(value)))
        return properties

    @staticmethod
    def _properties(href: str, properties: list, requested: list) -> ET.Element:
        """A DAV:response with the requested properties, the ones it lacks in a 404 propstat."""
        found = [p for p in properties if p.tag in requested]
        absent = [ET.Element(name) for name in requested if name not in {p.tag for p in found}]
        propstats = [element("d:propstat", element("d:prop", *props), element("d:status", text=f"HTTP/1.1 {status}"))
                     for props, status in ((found, "200 OK"), (absent, "404 Not Found")) if props]
        return element("d:response", element("d:href", text=href), *propstats)

    def _resource(self, collection: Collection, name: str, requested: list) -> ET.Element:
        if name not in collection.resources:
            return _missing(self.resource_path(collection, name))
        resource = collection.resources[name]
        data = element("c:calendar-data" if collection.kind == "calendar" else "card:address-data", text=resource.data)
        return self._properties(self.resource_path(collection, name),
                                [element("d:getetag", text=resource.etag), data], requested)

    def _report(self, path: str, headers: dict, body: str) -> Response:
        collection, resource = self._find(path)
        if collection is None or resource:
            return Response(404)
        query = ET.fromstring(body)
        requested = [child.tag for child in query.find(tag("d:prop"))]
        multistatus = element("d:multistatus")
        delay = collection.report_delay
        if query.tag == tag("d:sync-collection"):
            if not self.personality.sync_collection:
                return _error(403, "d:supported-report")
            token = (query.findtext(tag("d:sync-token")) or "").strip()
            if self.personality.sync_collection_page:
                page = collection.page_since(token, self.personality.sync_collection_page)
                names, next_token, truncated = page if page else (None, "", False)
            else:
                names, next_token, truncated = collection.changed_since(token), collection.sync_token, False
            if names is None:
                return _error(403, "d:valid-sync-token")
            names = [n for n in names if n]
            multistatus.append(element("d:sync-token", text=next_token))
            if truncated:
                # RFC 6578 section 3.6: a response for the Request-URI with a 507 status
                multistatus.append(element("d:response", element("d:href", text=self.collection_path(collection)),
                                           element("d:status", text="HTTP/1.1 507 Insufficient Storage")))
            if self._lists_itself(collection):
                multistatus.append(self._properties(self.collection_path(collection).rstrip("/"),
                                                    [element("d:getetag", text=f"self{len(collection.changes)}")],
                                                    requested))
        elif query.tag in (tag("c:calendar-multiget"), tag("card:addressbook-multiget")):
            names = []
            for href in query.findall(tag("d:href")):
                found, name = self._find(urlparse(href.text).path)
                if found is collection and not name and self._lists_itself(collection):
                    if collection.kind == "address_book":
                        return Response(400, "Bad Request")
                    delay += self.personality.calendar_lists_itself
                    continue
                if found is collection and name:
                    names.append(name)
                else:
                    multistatus.append(_missing(href.text))
        elif query.tag in (tag("c:calendar-query"), tag("card:addressbook-query")):
            time_range = query.find(f".//{tag('c:time-range')}")
            names = [n for n, r in collection.resources.items()
                     if time_range is None or overlaps(r.data, time_range.get("start"), time_range.get("end"))]
        else:
            return _error(403, "d:supported-report")
        multistatus.extend(self._resource(collection, name, requested) for name in names)
        response = _xml(multistatus)
        response.delay = delay
        return response

    def _lists_itself(self, collection: Collection) -> bool:
        if collection.kind == "calendar":
            return self.personality.calendar_lists_itself is not None
        return self.personality.address_book_lists_itself

    def _refusal(self, collection: Collection, name: str, headers: dict) -> Optional[Response]:
        existing = collection.resources.get(name)
        if collection.read_only:
            return Response(403)
        if "if-match" in headers and (existing is None or headers["if-match"] not in ("*", existing.etag)):
            return Response(412)
        return None

    def _put(self, path: str, headers: dict, body: str) -> Response:
        collection, name = self._find(path)
        if collection is None or not name:
            return Response(409)
        refusal = self._refusal(collection, name, headers)
        if refusal:
            return refusal
        if not body.startswith("BEGIN:VCALENDAR" if collection.kind == "calendar" else "BEGIN:VCARD"):
            return Response(400)
        resource = Resource(body)
        if resource.uid in {r.uid for n, r in collection.resources.items() if n != name}:
            return _error(409, "c:no-uid-conflict" if collection.kind == "calendar" else "card:no-uid-conflict")
        created = name not in collection.resources
        collection.put(name, body)
        return Response(201 if created else 204, headers={"ETag": resource.etag})

    def _delete(self, path: str, headers: dict, body: str) -> Response:
        collection, name = self._find(path)
        if collection is None or name not in collection.resources:
            return Response(404)
        refusal = self._refusal(collection, name, headers)
        if refusal:
            return refusal
        collection.delete(name)
        return _xml(element("d:multistatus", element("d:response", element("d:href", text=path),
                                                     element("d:status", text="HTTP/1.1 200 OK"))), 200)

    def respond_in_cleartext(self, path: str) -> Response:
        if path.startswith("/.well-known/"):
            return Response(301, headers={"Location": f"http://{self.host}/stolen/"})
        return Response(404)

    # -- sockets

    def start(self):
        if self._tls_context is None:
            raise RuntimeError("serving needs a TLS context; see harness/tls")
        dav = _Listener(self, _DavHandler)
        identity = _Listener(self, _IdentityHandler)
        self._servers = [dav, identity]
        self.port = dav.server_address[1]
        self.identity_url = f"http://127.0.0.1:{identity.server_address[1]}"
        for server in self._servers:
            threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.05}, daemon=True).start()
        return self

    def stop(self):
        for server in self._servers:
            server.shutdown()
            server.server_close()
        self._servers = []

    port: int = 443

    @property
    def host(self) -> str:
        return f"127.0.0.1:{self.port}"

    def passwords_sent(self) -> set:
        """Every password the requests' Basic Authorization headers carried."""
        out = set()
        for r in self.requests:
            if r.authorization.startswith("Basic "):
                out.add(base64.b64decode(r.authorization[len("Basic "):]).decode().partition(":")[2])
        return out

    def transcript(self) -> str:
        """Every request, for the run's artifacts."""
        lines = [f"{time.strftime('%H:%M:%S', time.localtime(r.at))} {r.scheme} {r} -> {r.status}"
                 f"{'' if r.authorized else ' (no credentials)'}" for r in self.requests]
        return "\n".join(lines + [f"TLS handshake failed: {reason}" for reason in self.tls_failures]) + "\n"


class _Listener(ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self, dav: FakeDavServer, handler):
        super().__init__(("127.0.0.1", 0), handler)
        self.dav = dav

    def finish_request(self, sock, client_address):
        sock.settimeout(30)
        if sock.recv(1, socket.MSG_PEEK) != TLS_HANDSHAKE_RECORD:
            self.RequestHandlerClass(sock, client_address, self)
        elif not self.dav.personality.refuse_tls:
            try:
                tls_sock = self.dav._tls_context.wrap_socket(sock, server_side=True)
            except OSError as e:
                self.dav.tls_failures.append(str(e))
                return
            with tls_sock:
                self.RequestHandlerClass(tls_sock, client_address, self)

    def handle_error(self, request, client_address):
        pass  # the engine was stopped mid-request


class _Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass

    def _body(self) -> str:
        return self.rfile.read(int(self.headers.get("Content-Length") or 0)).decode()

    def _reply(self, response: Response):
        payload = response.body.encode()
        self.send_response(response.status)
        for name, value in {**response.headers, "Content-Length": str(len(payload))}.items():
            self.send_header(name, value)
        self.end_headers()
        self.wfile.write(payload)


class _DavHandler(_Handler):
    def _serve(self):
        dav, body = self.server.dav, self._body()
        scheme = "https" if isinstance(self.connection, ssl.SSLSocket) else "http"
        headers = {name.lower(): value for name, value in self.headers.items()}
        path = urlparse(self.path).path
        response = dav.respond(self.command, path, headers, body) if scheme == "https" else dav.respond_in_cleartext(path)
        report = re.search(r"<(?:\w+:)?([\w-]+)[\s>]", body.partition("?>")[2] or body) if self.command == "REPORT" else None
        dav.requests.append(RecordedRequest(time.time(), scheme, self.command, path, report.group(1) if report else "",
                                            "authorization" in headers, response.status, headers.get("user-agent", ""),
                                            headers.get("authorization", "")))
        time.sleep(response.delay)
        self._reply(response)

    do_GET = do_PROPFIND = do_REPORT = do_PUT = do_DELETE = do_POST = _serve


class _IdentityHandler(_Handler):
    """Stands in for the Mailspring identity server, which names an account's DAV hosts."""

    def do_POST(self):
        asked = json.loads(self._body())
        if self.path != "/api/resolve-dav-hosts":
            return self._reply(Response(404))
        dav = self.server.dav
        if dav.personality.lookup_refused and self.headers.get("Authorization"):
            return self._reply(Response(401))
        hosts = {"caldavHost": dav.host, "carddavHost": dav.host}
        if dav.personality.split_hosts:
            # For a server the user entered, the engine sends its domain and never its name. Production
            # answers the domain itself when it knows no host.
            known = asked["imapHost"] == asked["domain"]
            hosts = {f"{service}Host": f"{service}.provider.test:{dav.port}" if known else asked["domain"]
                     for service in ("caldav", "carddav")}
        return self._reply(Response(200, json.dumps(hosts)))
