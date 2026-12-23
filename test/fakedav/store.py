"""
The collections a fake DAV server holds. Scenarios change it directly, as another client would;
the server changes it for the engine's PUT and DELETE. Both leave the same trail: a new ctag, and
a change that sync-collection reports (RFC 6578).
"""
import hashlib
import re
import threading
from dataclasses import dataclass, field
from datetime import datetime, timedelta
from typing import Optional


@dataclass
class Resource:
    data: str

    @property
    def etag(self) -> str:
        return '"' + hashlib.sha256(self.data.encode()).hexdigest()[:16] + '"'

    @property
    def uid(self) -> Optional[str]:
        m = re.search(r"^UID[^:\r\n]*:(.*?)\r?$", self.data, re.M)
        return m.group(1) if m else None


@dataclass
class Collection:
    slug: str                       # its path segment
    kind: str                       # calendar | address_book
    name: str
    color: Optional[str] = None
    description: Optional[str] = None
    order: Optional[int] = None
    read_only: bool = False
    components: tuple = ("VEVENT",)
    resources: dict = field(default_factory=dict)   # resource name -> Resource
    changes: list = field(default_factory=list)     # the name each revision changed
    oldest_token: int = 0                           # tokens before this revision have expired
    report_delay: float = 0                         # seconds every REPORT on it answers late

    @property
    def sync_token(self) -> str:
        return self.token_at(len(self.changes))

    def token_at(self, revision: int) -> str:
        return f"http://fakedav.test/sync/{self.slug}/{revision}"

    def put(self, name: str, data: str):
        if name not in self.resources or self.resources[name].data != data:
            self.resources[name] = Resource(data)
            self.changes.append(name)

    def delete(self, name: str):
        del self.resources[name]
        self.changes.append(name)

    def changed_since(self, token: str) -> Optional[list]:
        """Names changed since `token`, the deleted ones included; None if it isn't a valid token."""
        if not token:
            return sorted(self.resources)
        prefix, _, revision = token.rpartition("/")
        if prefix != self.sync_token.rpartition("/")[0] or not revision.isdigit():
            return None
        if not self.oldest_token <= int(revision) <= len(self.changes):
            return None
        return sorted(set(self.changes[int(revision):]))

    def page_since(self, token: str, size: int) -> Optional[tuple]:
        """changed_since cut after `size` names, as a server that truncates its result does: (names,
        the token for the rest, whether any is left). None if `token` isn't valid."""
        if token and self.changed_since(token) is None:
            return None
        names, end = [], int(token.rpartition("/")[2]) if token else 0
        while end < len(self.changes):
            name = self.changes[end]
            if name and name not in names:
                if len(names) == size:
                    break
                names.append(name)
            end += 1
        if not token:
            names = [n for n in names if n in self.resources]
        return sorted(names), self.token_at(end), end < len(self.changes)

    def expire_tokens(self):
        """Makes every token handed out so far invalid, as a server that prunes its history does."""
        self.changes.append("")
        self.oldest_token = len(self.changes)


class DavStore:
    def __init__(self):
        self.lock = threading.RLock()
        self.collections: dict = {}   # slug -> Collection

    def add(self, kind: str, slug: str, spec: dict) -> Collection:
        """`spec` is a scenario's calendar or address book: Collection fields, with `events` or
        `cards` as {resource name: text, or the arguments of event_ics / vcard}."""
        spec = dict(spec)
        build = event_ics if kind == "calendar" else vcard
        contents = spec.pop("events" if kind == "calendar" else "cards", None) or {}
        with self.lock:
            collection = Collection(slug, kind, spec.pop("name", slug), **spec)
            self.collections[slug] = collection
            for name, value in contents.items():
                collection.put(name, value if isinstance(value, str) else build(**value))
        return collection

    def remove(self, slug: str):
        with self.lock:
            del self.collections[slug]

    def of_kind(self, kind: str) -> list:
        return [c for c in self.collections.values() if c.kind == kind]


def _crlf(lines: list) -> str:
    return "\r\n".join(lines) + "\r\n"


def event_ics(uid: str, summary: str, start: str, end: str, extra: Optional[list] = None) -> str:
    """One VEVENT, times as iCalendar writes them (`20261020T090000Z`); `extra` adds property lines."""
    return _crlf(["BEGIN:VCALENDAR", "VERSION:2.0", "PRODID:-//Mailspring//harness//EN", "BEGIN:VEVENT",
                  f"UID:{uid}", "DTSTAMP:20261001T000000Z", f"DTSTART:{start}", f"DTEND:{end}",
                  f"SUMMARY:{summary}", *(extra or []), "END:VEVENT", "END:VCALENDAR"])


def vcard(uid: str, name: str, email: str) -> str:
    return _crlf(["BEGIN:VCARD", "VERSION:3.0", f"UID:{uid}", f"FN:{name}", f"N:{name};;;;",
                  f"EMAIL:{email}", "END:VCARD"])


def overlaps(data: str, start: str, end: str) -> bool:
    """Whether an event falls in a CALDAV:time-range. TZID is read as UTC, and a recurring event
    matches whenever it begins before the range ends, so fixtures should keep a day's distance
    from the edges and not rely on a series having ended."""
    def when(value: str) -> datetime:
        return datetime.strptime(value.rstrip("Z"), "%Y%m%dT%H%M%S" if "T" in value else "%Y%m%d")

    def prop(name: str) -> Optional[str]:
        m = re.search(rf"^{name}[^:\r\n]*:(\S+)", data, re.M)
        return m.group(1) if m else None

    if prop("DTSTART") is None:
        return False
    begins = when(prop("DTSTART"))
    ends = when(prop("DTEND")) if prop("DTEND") else begins + timedelta(days=0 if "T" in prop("DTSTART") else 1)
    return begins < when(end) and (prop("RRULE") is not None or ends > when(start))
