"""
How DAV servers differ in what discovery and sync see. `radicale` is the baseline, held to the real
Radicale by conformance/test_dav_conformance.py; every other personality is that baseline with the
named difference, and says who behaves that way.
"""
from dataclasses import dataclass, replace
from typing import Optional


@dataclass(frozen=True)
class Personality:
    name: str
    # Where https://host/.well-known/{caldav,carddav} redirects ({host} is this server); None answers 404.
    well_known: Optional[str] = "https://{host}/"
    context: str = "/"                         # the DAV root, where current-user-principal is served
    principal: str = "/{user}/"
    calendar_home: str = "/{user}/"
    address_book_home: str = "/{user}/"
    web_ui: Optional[str] = None               # where "/" redirects, on a host whose DAV root is elsewhere
    sync_collection: bool = True               # RFC 6578
    mount: str = ""                            # a proxy serves the DAV root here; hrefs leave it out
    refuse_tls: bool = False                   # every TLS connection is closed unanswered
    # An address book's sync-collection lists the address book too, and a multiget naming it is a 400.
    address_book_lists_itself: bool = False
    # A calendar's sync-collection lists the calendar too, and a multiget naming it is answered this
    # many seconds late, without it.
    calendar_lists_itself: Optional[float] = None
    # At most this many results per sync-collection, the cut marked by a 507 for the collection itself.
    sync_collection_page: Optional[int] = None


RADICALE = Personality("radicale")

PERSONALITIES = {p.name: p for p in [
    RADICALE,
    # Discovery works only by following the https redirect: "/" is the web UI.
    # https://docs.nextcloud.com/server/latest/admin_manual/issues/general_troubleshooting.html#service-discovery
    # NEEDS-RECORDING: paths are from the documentation, not a captured session.
    replace(RADICALE, name="nextcloud", well_known="https://{host}/remote.php/dav/", context="/remote.php/dav/",
            principal="/remote.php/dav/principals/users/{user}/",
            calendar_home="/remote.php/dav/calendars/{user}/",
            address_book_home="/remote.php/dav/addressbooks/users/{user}/", web_ui="/login"),
    # No .well-known at all, as at Mailfence: RFC 6764 section 6 has the client try "/".
    replace(RADICALE, name="no-well-known", well_known=None),
    # A server that doesn't know it is behind a TLS-terminating proxy builds http:// redirects.
    replace(RADICALE, name="well-known-to-http", well_known="http://{host}/"),
    # GMX and Robur have no sync-collection (see DAVWorker::runForCalendarWithSyncToken).
    replace(RADICALE, name="without-sync-collection", sync_collection=False),
    # Open-Xchange behind a proxy that maps /servlet/dav/ to its root, which its hrefs don't mention,
    # and serves the web UI elsewhere (domainFactory, December 2026).
    # NEEDS-RECORDING: the mount, the hrefs and the 405s are measured; the rest is the baseline.
    replace(RADICALE, name="proxy-mount", well_known=None, web_ui="/appsuite/", mount="/servlet/dav",
            principal="/principals/users/{user}", calendar_home="/caldav/", address_book_home="/carddav/"),
    # .well-known names a DAV root that answers 404, as after a server moves its DAV service.
    replace(RADICALE, name="dav-moved", well_known="https://{host}/moved/"),
    # Someone on the network path drops TLS, leaving cleartext as the only answer.
    replace(RADICALE, name="tls-refused", refuse_tls=True),
    # iCloud, on a first contact sync: its address book comes first in the listing, its href without
    # the trailing slash, with an etag.
    # https://community.getmailspring.com/t/icloud-contacts-never-sync-in-2-0-2-400-bad-request-after-sync-collection/14742
    replace(RADICALE, name="address-book-lists-itself", address_book_lists_itself=True),
    # iCloud calendars list themselves too. A multiget naming the calendar gets every event at once, but
    # the response stays open for 30 seconds (three calendars measured, December 2026).
    replace(RADICALE, name="calendar-lists-itself", calendar_lists_itself=30),
    # A server that caps a sync-collection result unasked, marking the cut as RFC 6578 section 3.6 has
    # it. Stalwart caps a first sync at its maximum result count:
    # https://support.stalw.art/t/initial-caldav-carddav-sync-collection-is-truncated-at-the-max-results-limit-but-the-returned-sync-token-says-the-sync-is-complete-so-the-remaining-entries-are-never-synced/1823
    # NEEDS-RECORDING: the 507 response is the RFC's, not a captured session.
    replace(RADICALE, name="sync-collection-in-pages", sync_collection_page=2),
]}


def get_personality(name: str) -> Personality:
    if name not in PERSONALITIES:
        raise ValueError(f"unknown DAV personality {name!r}; one of {sorted(PERSONALITIES)}")
    return PERSONALITIES[name]
