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
    # Where https://host/.well-known/{caldav,carddav} redirects ({host} is this server, {service} the
    # one asked for); None answers 404.
    well_known: Optional[str] = "https://{host}/"
    context: str = "/"                         # the DAV root, where current-user-principal is served
    principal: str = "/{user}/"
    calendar_home: str = "/{user}/"
    address_book_home: str = "/{user}/"
    # Contacts have a DAV root and principal of their own, and each principal names only its own home.
    address_book_context: Optional[str] = None
    address_book_principal: str = ""
    split_hosts: bool = False                  # each root on a host of its own, caldav.* and carddav.*
    lookup_refused: bool = False               # the identity server refuses a Mailspring ID, as one no longer valid
    principal_origin: str = ""                 # put before the principal's href; {host} is this server, {name} without its port
    home_origin: str = ""                      # and before the home sets'
    web_ui: Optional[str] = None               # where "/" redirects, on a host whose DAV root is elsewhere
    redirects_to_slash: bool = False           # the DAV root's address without its last slash is a redirect to it
    root_status: Optional[int] = None          # "/" is a website's, answering this whatever the login
    web_page: Optional[str] = None             # below this path every request gets a 200 with a web page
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
    # Below a path, with no .well-known until the admin adds redirects.
    # https://sabre.io/baikal/troubleshooting
    # NEEDS-RECORDING: the paths below dav.php are sabre/dav's, not a captured session.
    replace(RADICALE, name="baikal", well_known=None, context="/dav.php/", principal="/dav.php/principals/{user}/",
            calendar_home="/dav.php/calendars/{user}/", address_book_home="/dav.php/addressbooks/{user}/"),
    # The same, below a folder of the web server's, which redirects its address without the last slash.
    replace(RADICALE, name="dav-folder", well_known=None, context="/dav/", principal="/dav/{user}/",
            calendar_home="/dav/{user}/", address_book_home="/dav/{user}/", redirects_to_slash=True),
    # Calendars and contacts are two packages, at /caldav/<user> and /carddav/<user>/.
    # https://www.davx5.com/tested-with/synology
    # NEEDS-RECORDING: the .well-known redirects and that neither names the other's home are assumed.
    replace(RADICALE, name="synology", well_known="https://{host}/{service}/", context="/caldav/",
            principal="/caldav/{user}/", calendar_home="/caldav/{user}/", address_book_context="/carddav/",
            address_book_principal="/carddav/{user}/", address_book_home="/carddav/{user}/"),
    # Calendars and contacts on two hosts, each a 404 for the other's .well-known and paths. Only the
    # identity server names the pair, from DNS SRV records. Fastmail and iCloud do this.
    # NEEDS-RECORDING: Fastmail's 404s were measured without a login; the paths are the baseline.
    replace(RADICALE, name="split-hosts", split_hosts=True, well_known="https://{host}/{service}/", context="/caldav/",
            principal="/caldav/{user}/", calendar_home="/caldav/{user}/", address_book_context="/carddav/",
            address_book_principal="/carddav/{user}/", address_book_home="/carddav/{user}/"),
    replace(RADICALE, name="split-hosts-lookup-refused", split_hosts=True, lookup_refused=True,
            well_known="https://{host}/{service}/", context="/caldav/", principal="/caldav/{user}/",
            calendar_home="/caldav/{user}/", address_book_context="/carddav/",
            address_book_principal="/carddav/{user}/", address_book_home="/carddav/{user}/"),
    # A server that doesn't know it is behind a TLS-terminating proxy builds http:// redirects.
    replace(RADICALE, name="well-known-to-http", well_known="http://{host}/"),
    # The same server, building whole http:// hrefs. A URL's scheme can be in any case (RFC 3986 section 3.1).
    replace(RADICALE, name="http-hrefs", principal_origin="http://{host}", home_origin="HTTP://{host}"),
    replace(RADICALE, name="http-hrefs-port-80", principal_origin="http://{name}:80", home_origin="HTTP://{name}:80"),
    # GMX and Robur have no sync-collection (see DAVWorker::runForCalendarWithSyncToken).
    replace(RADICALE, name="without-sync-collection", sync_collection=False),
    # Open-Xchange behind a proxy that maps /servlet/dav/ to its root, which its hrefs don't mention,
    # and serves the web UI elsewhere (domainFactory, December 2026).
    # NEEDS-RECORDING: the mount, the hrefs and the 405s are measured; the rest is the baseline.
    replace(RADICALE, name="proxy-mount", well_known=None, web_ui="/appsuite/", mount="/servlet/dav",
            principal="/principals/users/{user}", calendar_home="/caldav/", address_book_home="/carddav/"),
    # .well-known names a DAV root that answers 404, as after a server moves its DAV service.
    replace(RADICALE, name="dav-moved", well_known="https://{host}/moved/"),
    # Websites with no DAV service. The first refuses a PROPFIND of its front page, the second doesn't
    # know the method, as Zoho's calendar host, and the third answers it as a visit.
    replace(RADICALE, name="forbidden-root", well_known=None, root_status=403),
    replace(RADICALE, name="unknown-method-root", well_known=None, root_status=501),
    replace(RADICALE, name="website", well_known=None, web_page="/"),
    # Nextcloud, whose calendar app has an address of its own for the browser.
    replace(RADICALE, name="nextcloud-app-page", well_known="https://{host}/remote.php/dav/", context="/remote.php/dav/",
            principal="/remote.php/dav/principals/users/{user}/",
            calendar_home="/remote.php/dav/calendars/{user}/",
            address_book_home="/remote.php/dav/addressbooks/users/{user}/", web_page="/apps/"),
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
