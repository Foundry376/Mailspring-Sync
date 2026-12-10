"""
The one place the harness knows the engine's schema. Everything else asserts against the
provider-neutral "placements" view produced here, so when Message.remoteFolderId/remoteUID
become MessageFolder rows only this module changes.

A placement is one physical copy of a message on the server: (folder path, UID) -> the
header Message-ID it carries and its IMAP-visible flags. The same structure is produced from
the server side by harness.servers.base.Server.truth(), which is what makes
`assert local == server` possible without writing expectations by hand.
"""
import json
import sqlite3
from dataclasses import dataclass
from typing import Optional
from urllib.parse import urlparse


@dataclass(frozen=True)
class Placement:
    message_id: str          # engine row id (header hash)
    header_message_id: str   # RFC 5322 Message-ID as stored by the engine
    flags: frozenset         # subset of {"\\Seen", "\\Flagged", "\\Draft", "\\Answered"}
    labels: frozenset = frozenset()   # Gmail X-GM-LABELS the engine recorded, if any


Placements = dict  # folder path -> {uid: Placement}


def _flags_from_message(data: dict) -> frozenset:
    flags = set()
    if not data.get("unread", False):
        flags.add("\\Seen")
    if data.get("starred", False):
        flags.add("\\Flagged")
    if data.get("draft", False):
        flags.add("\\Draft")
    return frozenset(flags)


def has_table(conn: sqlite3.Connection, name: str) -> bool:
    return conn.execute("SELECT 1 FROM sqlite_master WHERE type='table' AND name=?", (name,)).fetchone() is not None


def folder_paths(conn: sqlite3.Connection) -> dict:
    return {r[0]: r[1] for r in conn.execute("SELECT id, path FROM Folder")}


def placements(conn: sqlite3.Connection) -> Placements:
    paths = folder_paths(conn)
    out: Placements = {p: {} for p in paths.values()}
    if has_table(conn, "MessageFolder"):
        return _placements_from_join_table(conn, paths, out)
    # Pre-placements engines park an unlinked message at remoteUID = UINT32_MAX - phase until
    # the end-of-pass delete (MailProcessor.cpp `remoteUID() > UINT32_MAX - 5`); those rows are
    # not placements.
    rows = conn.execute(
        "SELECT id, headerMessageId, remoteUID, remoteFolderId, remoteXGMLabels, data "
        "FROM Message WHERE remoteUID > 0 AND remoteUID <= 4294967290 "
        "AND remoteFolderId IS NOT NULL AND remoteFolderId != ''"
    ).fetchall()
    for r in rows:
        path = paths.get(r["remoteFolderId"])
        if path is None:
            out.setdefault(f"<unknown folder {r['remoteFolderId']}>", {})
            path = f"<unknown folder {r['remoteFolderId']}>"
        data = json.loads(r["data"])
        labels = frozenset(json.loads(r["remoteXGMLabels"]) if r["remoteXGMLabels"] else [])
        out[path][int(r["remoteUID"])] = Placement(r["id"], r["headerMessageId"] or "", _flags_from_message(data), labels)
    return out


def _placements_from_join_table(conn, paths, out):
    # Post-refactor layout (docs/message-placements-plan.md). UID 0 rows are local-only.
    rows = conn.execute(
        "SELECT mf.messageId, mf.folderId, mf.remoteUID, mf.unread, mf.starred, mf.draft, "
        "mf.remoteXGMLabels, m.headerMessageId FROM MessageFolder mf "
        "JOIN Message m ON m.id = mf.messageId "
        "WHERE mf.remoteUID > 0"
    ).fetchall()
    for r in rows:
        path = paths.get(r["folderId"], f"<unknown folder {r['folderId']}>")
        out.setdefault(path, {})
        flags = set()
        if not r["unread"]:
            flags.add("\\Seen")
        if r["starred"]:
            flags.add("\\Flagged")
        if r["draft"]:
            flags.add("\\Draft")
        labels = frozenset(json.loads(r["remoteXGMLabels"]) if r["remoteXGMLabels"] else [])
        out[path][int(r["remoteUID"])] = Placement(r["messageId"], r["headerMessageId"] or "", frozenset(flags), labels)
    return out


def message_count(conn: sqlite3.Connection) -> int:
    return conn.execute("SELECT COUNT(*) FROM Message").fetchone()[0]


def counts_by_folder(conn: sqlite3.Connection) -> dict:
    return {path: len(uids) for path, uids in placements(conn).items()}


def shown_counts_by_folder(conn: sqlite3.Connection) -> dict:
    """Messages per folder path as the client sees them: the keys of each Message's
    `folders` snapshot, where a copy in flight is listed under its pending destination."""
    paths = {r["id"]: r["path"] for r in conn.execute("SELECT id, path FROM Folder")}
    out: dict = {}
    for (data,) in conn.execute("SELECT data FROM Message"):
        for folder_id in (json.loads(data).get("folders") or {}):
            path = paths.get(folder_id, folder_id)
            out[path] = out.get(path, 0) + 1
    return out


def messages(conn: sqlite3.Connection) -> list:
    rows = conn.execute("SELECT id, headerMessageId, subject, unread, starred, draft, threadId, data FROM Message").fetchall()
    out = []
    for r in rows:
        d = dict(r)
        d["data"] = json.loads(d["data"])
        out.append(d)
    return out


def folder_status(conn: sqlite3.Connection) -> dict:
    out = {}
    for r in conn.execute("SELECT path, role, data FROM Folder"):
        out[r["path"]] = {"role": r["role"], **json.loads(r["data"]).get("localStatus", {})}
    return out


def tasks(conn: sqlite3.Connection) -> list:
    return [dict(id=r["id"], status=r["status"], data=json.loads(r["data"])) for r in conn.execute("SELECT id, status, data FROM Task")]


def contact(conn: sqlite3.Connection, source: str, *, email: Optional[str] = None, id: Optional[str] = None) -> Optional[dict]:
    """One Contact row of `source` ('mail', 'carddav', ...) by email or id, with its `refs`
    score, `hidden` flag and the content of its ContactSearch row (`search`, None if it has
    none)."""
    where, value = ("email", email.lower()) if email is not None else ("id", id)
    row = conn.execute(f"SELECT id, email, json_extract(data, '$.name') AS name, refs, hidden FROM Contact "
                       f"WHERE source = ? AND {where} = ?", (source, value)).fetchone()
    if not row:
        return None
    search = conn.execute("SELECT content FROM ContactSearch WHERE content_id = ?", (row["id"],)).fetchone()
    return {"id": row["id"], "email": row["email"], "name": row["name"], "refs": row["refs"],
            "hidden": bool(row["hidden"]), "search": search[0] if search else None}


def graph_contact(conn: sqlite3.Connection, graph_id: str) -> Optional[dict]:
    """The Contact row holding Graph contact `graph_id`, shaped like contact(), with the row's
    JSON (`json`) as the engine streams it."""
    row = conn.execute("SELECT id, email, json_extract(data, '$.name') AS name, refs, hidden, data FROM Contact "
                       "WHERE source = 'graph' AND json_extract(data, '$.info.id') = ?", (graph_id,)).fetchone()
    if not row:
        return None
    search = conn.execute("SELECT content FROM ContactSearch WHERE content_id = ?", (row["id"],)).fetchone()
    return {"id": row["id"], "email": row["email"], "name": row["name"], "refs": row["refs"],
            "hidden": bool(row["hidden"]), "search": search[0] if search else None, "json": json.loads(row["data"])}


def dav_events(conn: sqlite3.Connection) -> dict:
    """{calendar path: {event href: etag}} of the CalDAV rows. An event's rows (a series and its
    exceptions) share one href."""
    out = {r["id"]: (r["path"], {}) for r in conn.execute("SELECT id, json_extract(data, '$.path') AS path FROM Calendar")}
    for r in conn.execute("SELECT calendarId, json_extract(data, '$.href') AS href, etag FROM Event"):
        out.setdefault(r["calendarId"], (f"unlisted calendar {r['calendarId']}", {}))[1][r["href"]] = r["etag"]
    return dict(out.values())


def dav_contacts(conn: sqlite3.Connection) -> dict:
    """{address book path: {card href: etag}} of the CardDAV rows."""
    def path_of(url: str) -> str:   # a book found through the guessed root has no scheme
        return urlparse(url if "://" in url else f"https://{url}").path

    out = {r["id"]: (path_of(r["url"]), {}) for r in conn.execute(
        "SELECT id, json_extract(data, '$.url') AS url FROM ContactBook WHERE json_extract(data, '$.source') = 'carddav'")}
    for r in conn.execute("SELECT bookId, json_extract(data, '$.info.href') AS href, etag FROM Contact WHERE source = 'carddav'"):
        out.setdefault(r["bookId"], (f"unlisted book {r['bookId']}", {}))[1][r["href"]] = r["etag"]
    return dict(out.values())


def compare_dav(server: dict, local: dict, missing: list) -> list:
    """Differences between two {collection path: {href: etag}} maps."""
    out = [f"{path} is {'on the server only' if path in server else 'stored locally only'}" for path in sorted(set(server) ^ set(local))]
    for path in sorted(set(server) & set(local)):
        want = {href: etag for href, etag in server[path].items() if href not in missing}
        for href in sorted(set(want) | set(local[path]), key=str):
            if want.get(href) != local[path].get(href):
                out.append(f"{href}: stored etag {local[path].get(href)}, the server's is {want.get(href)}")
    return out


def thread_counts(conn: sqlite3.Connection) -> dict:
    return {r[0]: (r[1], r[2]) for r in conn.execute("SELECT categoryId, unread, total FROM ThreadCounts")}
