//
//  MetadataWorker.cpp
//  MailSync
//
//  Created by Ben Gotow on 7/31/17.
//  Copyright © 2017 Foundry 376. All rights reserved.
//
//  Use of this file is subject to the terms and conditions defined
//  in 'LICENSE.md', which is part of the Mailspring-Sync package.
//

#include "DAVWorker.hpp"
#include "DAVUtils.hpp"
#include "ContactGroup.hpp"
#include "MailStore.hpp"
#include "MailStoreTransaction.hpp"
#include "MailUtils.hpp"
#include "Message.hpp"
#include "Thread.hpp"
#include "Contact.hpp"
#include "SyncException.hpp"
#include "Event.hpp"
#include "Calendar.hpp"
#include "NetworkRequestUtils.hpp"
#include "icalendar.h"
#include "GraphICS.hpp"

#include <string>
#include <set>
#include <curl/curl.h>


struct EventResult {
    std::string icsHref;
    ETAG etag;
};

// Structs for two-phase transaction pattern: parse data outside the transaction,
// then perform DB operations inside a short transaction.
struct ParsedContact {
    string id;
    string etag;
    string href;
    string vcardString;
    string email;
    string name;
    bool isGroup;
};

struct ParsedCalResource {
    string etag;
    string href;
    string icsData;
    shared_ptr<ICalendar> cal;
};

// The rows of each UID in a calendar: icsUID -> RECURRENCE-ID -> etag.
typedef map<string, map<string, string>> CalendarRowEtags;

static string firstPropVal(json attrs, string key, string fallback = "") {
    if (!attrs.count(key)) return fallback;
    if (!attrs[key].size()) return fallback;
    return attrs[key][0].get<string>();
}

static string replacePath(string url, string path) {
    unsigned long hostStart = url.find("://");
    unsigned long hostEnd = 0;
    if (hostStart == string::npos) {
        hostEnd = url.find("/");
    } else {
        hostEnd = url.substr(hostStart + 3).find("/");
        if (hostEnd != string::npos) {
            hostEnd += hostStart + 3;
        }
    }
    if (path.find("/") != 0) {
        path = "/" + path;
    }
    return url.substr(0, hostEnd) + path;
}

// URL decode a percent-encoded string (e.g., "%20" -> " ", "%2F" -> "/")
static string urlDecode(const string & encoded) {
    string result;
    result.reserve(encoded.length());

    for (size_t i = 0; i < encoded.length(); i++) {
        if (encoded[i] == '%' && i + 2 < encoded.length()) {
            // Check if next two chars are valid hex digits
            char h1 = encoded[i + 1];
            char h2 = encoded[i + 2];
            if (isxdigit(h1) && isxdigit(h2)) {
                // Convert hex to char
                int val = 0;
                if (h1 >= '0' && h1 <= '9') val = (h1 - '0') << 4;
                else if (h1 >= 'a' && h1 <= 'f') val = (h1 - 'a' + 10) << 4;
                else if (h1 >= 'A' && h1 <= 'F') val = (h1 - 'A' + 10) << 4;

                if (h2 >= '0' && h2 <= '9') val |= (h2 - '0');
                else if (h2 >= 'a' && h2 <= 'f') val |= (h2 - 'a' + 10);
                else if (h2 >= 'A' && h2 <= 'F') val |= (h2 - 'A' + 10);

                result += static_cast<char>(val);
                i += 2;
                continue;
            }
        }
        // Handle '+' as space (common in query strings, though rare in DAV)
        if (encoded[i] == '+') {
            result += ' ';
        } else {
            result += encoded[i];
        }
    }
    return result;
}

/*
 * Normalize href for comparison - extracts path portion and handles encoding differences.
 *
 * This implements URL canonicalization following the pattern used by the python-caldav library
 * (https://github.com/python-caldav/caldav) to handle inconsistent URL encoding across CalDAV/
 * CardDAV servers:
 *
 * Provider quirks handled:
 * - Encoding inconsistency: Some servers return percent-encoded URLs ("%40" for "@"), others
 *   return unencoded. We decode to canonical form for comparison.
 * - Double-encoding (Confluence, others): Some servers encode special characters twice, e.g.,
 *   "%2540" instead of "%40". We repeatedly decode until stable to handle this.
 * - URL format variation: WebDAV spec allows absolute URLs, absolute paths, or relative paths.
 *   We extract just the path component from absolute URLs.
 * - Trailing slash inconsistency: Collections may be returned with or without trailing slashes.
 *   We strip trailing slashes for consistent comparison.
 *
 * The fundamental insight from python-caldav: normalize everything to a fully decoded form
 * first, then comparisons work regardless of how the server originally encoded the URL.
 *
 * Note: When constructing requests (like multiget), we use the original href from the server
 * response unchanged - this function is only for comparison/matching purposes.
 */
static string normalizeHref(const string & href) {
    string result = href;

    // Strip scheme and host if present (e.g., "https://server.com/path" -> "/path")
    // Servers may return full URLs, absolute paths, or relative paths per WebDAV spec
    size_t schemeEnd = result.find("://");
    if (schemeEnd != string::npos) {
        size_t pathStart = result.find("/", schemeEnd + 3);
        if (pathStart != string::npos) {
            result = result.substr(pathStart);
        }
    }

    // URL decode the path repeatedly until stable to handle double-encoding.
    // Some servers like Confluence encode URLs twice (e.g., "@" -> "%40" -> "%2540").
    // A single decode of "%2540" yields "%40" which is still encoded.
    // The python-caldav library uses quote(unquote(path)) pattern; we achieve the same
    // by decoding until the result stops changing.
    string prev;
    int maxIterations = 5; // Safety limit to prevent infinite loops on malformed URLs
    int iteration = 0;
    do {
        prev = result;
        result = urlDecode(result);
        iteration++;
    } while (result != prev && iteration < maxIterations);

    // Remove trailing slashes for consistency.
    // Different servers return collection hrefs with or without trailing slashes,
    // causing path comparison failures if not normalized.
    while (result.length() > 1 && result.back() == '/') {
        result.pop_back();
    }

    return result;
}

static string lowercased(string value) {
    transform(value.begin(), value.end(), value.begin(),
              [](unsigned char c) { return (char)tolower(c); });
    return value;
}

static CalendarRowEtags etagsByUID(const vector<shared_ptr<Event>> & rows) {
    CalendarRowEtags etags {};
    for (auto & row : rows) {
        etags[row->icsUID()][row->recurrenceId()] = row->etag();
    }
    return etags;
}

// The calendar resources in a calendar-multiget response. Responses without a body are skipped.
static vector<ParsedCalResource> resourcesIn(shared_ptr<DavXML> doc, shared_ptr<spdlog::logger> logger) {
    vector<ParsedCalResource> resources {};
    doc->evaluateXPath("//D:response", ([&](xmlNodePtr node) {
        auto etag = doc->nodeContentAtXPath(".//D:getetag/text()", node);
        auto icsData = doc->nodeContentAtXPath(".//caldav:calendar-data/text()", node);

        // Skip empty responses (Google sometimes returns empty data)
        if (etag == "" || icsData == "") {
            if (etag != "") {
                logger->info("Received calendar event {} with an empty body", etag);
            }
            return;
        }

        auto cal = make_shared<ICalendar>(icsData);
        if (cal->Events.empty()) return;

        auto href = doc->nodeContentAtXPath(".//D:href/text()", node);
        for (auto icsEvent : cal->Events) {
            if (icsEvent->DtStart.IsEmpty()) {
                logger->info("Received calendar event with no start time: {} ({} bytes)", href, icsData.size());
            }
        }
        resources.push_back({etag, href, icsData, cal});
    }));
    return resources;
}

/*
 Stores a served copy of a calendar resource in the rows of its UID: a row per VEVENT, keyed by
 RECURRENCE-ID, and the rows of occurrences the copy no longer holds removed, such as an exception
 the organizer dropped so its occurrence rejoined the series. A UID names one resource in a calendar
 (RFC 4791 section 4.1), so every row of the UID belongs to that copy. A VEVENT without a row gets
 one only if it overlaps `newRowsWithin`, when given. Runs inside the caller's transaction.

 `listed` holds the rows as they stood before the server listed its changes. A UID whose rows differ
 from those is left alone: a task stored them since, from its own write, and the listing's copy can
 predate that write (a multiget of a few events on iCloud can take 30 seconds).

 Returns false when it left a UID alone.
*/
static bool storeResource(MailStore * store, shared_ptr<spdlog::logger> logger, const string & accountId,
                          const string & calendarId, const ParsedCalResource & resource,
                          const CalendarSyncRange * newRowsWithin, const CalendarRowEtags * listed) {
    map<string, vector<ICalendarEvent *>> veventsByUID {};
    for (auto vevent : resource.cal->Events) {
        if (!vevent->DtStart.IsEmpty()) {
            veventsByUID[vevent->UID].push_back(vevent);
        }
    }
    bool storedAll = true;
    for (auto & [uid, vevents] : veventsByUID) {
        auto rows = store->findAll<Event>(Query().equal("calendarId", calendarId).equal("icsuid", uid));
        if (listed) {
            auto before = listed->count(uid) ? listed->at(uid) : map<string, string>{};
            if (etagsByUID(rows)[uid] != before) {
                logger->info("- Kept {}: written since the server listed its changes", uid);
                storedAll = false;
                continue;
            }
        }
        map<string, shared_ptr<Event>> rowsByRecurrenceId {};
        for (auto & row : rows) {
            rowsByRecurrenceId[row->recurrenceId()] = row;
        }
        set<string> served {};
        for (auto vevent : vevents) {
            served.insert(vevent->RecurrenceId);
            auto existing = rowsByRecurrenceId.find(vevent->RecurrenceId);
            if (existing != rowsByRecurrenceId.end()) {
                existing->second->applyICSEventData(resource.etag, resource.href, resource.icsData, vevent);
                store->save(existing->second.get());
            } else if (!newRowsWithin || eventOverlapsRange(vevent->DtStart.toUnix(), endOf(vevent), *newRowsWithin)) {
                auto event = make_shared<Event>(resource.etag, accountId, calendarId, resource.icsData, vevent);
                event->setHref(resource.href);
                store->save(event.get());
                // A resource can repeat a RECURRENCE-ID (two masters, two overrides of one occurrence);
                // the repeat updates this row rather than inserting its id again.
                rowsByRecurrenceId[vevent->RecurrenceId] = event;
            }
        }
        for (auto & row : rows) {
            if (!served.count(row->recurrenceId())) {
                logger->info("Removed occurrence {} of {}: no longer in its resource", row->recurrenceId(), uid);
                store->remove(row.get());
            }
        }
    }
    return storedAll;
}

// Generate the CalDAV resource href for a new event that has no stored href yet.
//
// Exceptions are embedded inline in the master's VCALENDAR (RFC 4791 section 4.1), so all
// events use "{uid}.ics".
//
// The UID reaches us from an ICS the user did not write - an invitation attached to any
// message can be stored on a calendar - and it lands in a request path and in the body of a
// calendar-multiget. A UID carrying dot segments or a slash would address a different
// resource once libcurl normalises the path, so anything outside the unreserved set earns a
// generated name instead. The UID inside the ICS is untouched; only the resource name here
// is constrained, which RFC 4791 section 5.3.2 leaves to the client.
static string hrefForNewEvent(const string & calendarPath, shared_ptr<Event> event) {
    string uid = event->icsUID();
    bool safe = !uid.empty() && uid.size() <= 200;
    for (char c : uid) {
        // Spelled out rather than isalnum(), whose answer depends on the C locale.
        bool unreserved = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                          (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '@';
        if (!unreserved) {
            safe = false;
            break;
        }
    }
    // The character check still admits "..", a traversal segment.
    if (safe && uid.find("..") != string::npos) {
        safe = false;
    }
    // Stable per event: writeAndResyncEvent and deleteEvent both rebuild an unstored href here, and
    // two names for one UID are a no-uid-conflict (RFC 4791 section 5.3.2). The row id is base58.
    return calendarPath + (safe ? uid : event->id()) + ".ics";
}

// Escape text destined for an XML text node, so an href taken from a server response cannot
// close its element and introduce siblings. Hrefs are echoed straight back into the body of a
// multiget, and they arrive from the server rather than from us.
static string xmlEscape(const string & text) {
    string out;
    out.reserve(text.size());
    for (char c : text) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&apos;"; break;
            default: out += c;
        }
    }
    return out;
}

static bool answeredWithRedirect(const SyncException & e) {
    return e.key.rfind("Invalid Response Code: 3", 0) == 0;
}

// Whether the server has no DAV service at the URL: 404 Not Found, 405 Method Not Allowed or 406 Not Acceptable.
static bool answeredNotThere(const SyncException & e) {
    return e.key.find("404") != string::npos || e.key.find("405") != string::npos || e.key.find("406") != string::npos;
}

// Whether something other than a DAV service answered: a web page, or a 501, as Zoho's calendar host
// gives. It can be passing, as during maintenance, so on its own it is retried.
static bool answeredWithoutDAV(const SyncException & e) {
    return e.key == "Unable to parse CalDav XML" || e.key.find("501") != string::npos;
}

static bool answeredWithRefusal(const SyncException & e) {
    return e.key.find("401") != string::npos || e.key.find("403") != string::npos;
}

// Whether the server answered the https .well-known probe in a way a retry would repeat: any
// status but 408, 429 and 5xx. PerformExpectedRedirect reports a timeout or a refused connection
// as "", the same as a 404, so after one of those the guessed root says nothing about the host:
// a Nextcloud or SOGo host redirects its root to the web UI, and skipping for the session would
// stop its contacts and calendars until mailsync restarts.
static bool wellKnownAnswered(long httpStatus) {
    return httpStatus >= 200 && httpStatus < 500 && httpStatus != 408 && httpStatus != 429;
}

static string withScheme(const string & url) {
    return url.find("://") == string::npos ? "https://" + url : url;
}

// The server the user entered as an https URL, a bare host given the scheme; "" for any other
// scheme, since the password would follow (see wellKnownContextURL).
static string enteredHTTPSURL(const string & entered) {
    const string url = withScheme(entered);
    return url.rfind("https://", 0) == 0 ? url : "";
}

static string hostOfHTTPSURL(const string & url) {
    size_t pathStart = url.find("/", strlen("https://"));
    return url.substr(strlen("https://"), pathStart == string::npos ? string::npos : pathStart - strlen("https://"));
}

static string hostWithoutPort(const string & hostAndPort) {
    return lowercased(hostAndPort.substr(0, hostAndPort.find(':')));
}

// The domain a host is in: example.com for caldav.example.com, and for example.com itself. "" for
// an IP address or a bare name, which are in none.
static string domainOfHost(const string & hostAndPort) {
    const string host = hostWithoutPort(hostAndPort);
    size_t firstDot = host.find('.');
    if (firstDot == string::npos || host.find_first_not_of("0123456789.") == string::npos) {
        return "";
    }
    return host.find('.', firstDot + 1) == string::npos ? host : host.substr(firstDot + 1);
}

static bool isHostInDomain(const string & hostAndPort, const string & domain) {
    const string host = hostWithoutPort(hostAndPort);
    const string suffix = "." + domain;
    return host.size() > suffix.size() && host.compare(host.size() - suffix.size(), string::npos, suffix) == 0;
}

// Where https://host/.well-known/<service> redirects, or "". Never over cleartext (RFC 6764 section 6:
// "clients MUST first attempt an HTTP connection with TLS"): the next request carries the account's
// password, and a cleartext answer, or an http:// target, would let anyone on the path choose where.
static string wellKnownContextURL(shared_ptr<spdlog::logger> logger, const string & host, const string & service, long * httpStatus) {
    string target = PerformExpectedRedirect("https://" + host + "/.well-known/" + service, httpStatus);
    if (target != "" && target.rfind("https://", 0) != 0) {
        logger->info("Ignoring the .well-known/{} redirect to {}, which is not https", service, target);
        return "";
    }
    return target;
}

// The current-user-principal PROPFIND that starts discovery at `root` (RFC 6764 section 6).
// nullptr when `root` is the "/" that section offers as a guess, after .well-known answered, and it
// answers with a redirect: nothing named a DAV service there, and a website redirects its root. A
// redirect from a root that .well-known did name, or one reached because the .well-known probe
// failed, is thrown like any other failure, because mailsync does not follow it.
static shared_ptr<DavXML> principalAtDiscoveryRoot(DAVWorker * worker, DAVService service, const string & root, bool rootIsGuess) {
    try {
        return worker->performXMLRequest(service, root, "PROPFIND",
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<A:propfind xmlns:A=\"DAV:\"><A:prop>"
            "<A:current-user-principal/><A:principal-URL/><A:resourcetype/>"
            "</A:prop></A:propfind>",
            "0");
    } catch (SyncException & e) {
        if (rootIsGuess && answeredWithRedirect(e)) {
            return nullptr;
        }
        throw;
    }
}

/*
 The path prefix a server leaves out of its hrefs, or "". Open-Xchange behind a proxy that maps
 /servlet/dav/ to its DAV root (domainFactory, December 2026) answers a PROPFIND of /servlet/dav/ with
 an href of "/" and a principal of /principals/users/<id>, which the host only serves at
 /servlet/dav/principals/users/<id>. The answer to a Depth 0 PROPFIND is about the requested resource, so
 whatever the requested path has in front of the answered one is missing from every other href too.
*/
static string unreportedPathPrefix(const string & requestedURL, const string & answeredHref) {
    if (answeredHref.empty() || answeredHref[0] != '/') return "";
    size_t hostStart = requestedURL.find("://");
    size_t pathStart = requestedURL.find("/", hostStart == string::npos ? 0 : hostStart + 3);
    if (pathStart == string::npos) return "";

    string requested = requestedURL.substr(pathStart);
    string answered = answeredHref;
    while (!requested.empty() && requested.back() == '/') requested.pop_back();
    while (!answered.empty() && answered.back() == '/') answered.pop_back();
    if (requested.size() <= answered.size()) return "";
    size_t prefixLength = requested.size() - answered.size();
    return requested.compare(prefixLength, string::npos, answered) == 0 ? requested.substr(0, prefixLength) : "";
}

// The URL for an absolute path a server gave in an href, `prefix` being what its hrefs leave out.
static string urlForHref(const string & prefix, const string & baseURL, const string & path) {
    if (prefix == "") return replacePath(baseURL, path);
    return replacePath(baseURL, prefix + (path.find("/") == 0 ? path : "/" + path));
}

// The URL for a card's href. A contact task's worker hasn't run discovery, so the prefix comes from
// the address book's saved URL, which has it, and the card's folder, which doesn't.
static string urlForCard(const string & bookURL, const string & href) {
    const string folder = href.substr(0, href.find_last_of('/') + 1);
    return urlForHref(unreportedPathPrefix(bookURL, folder), bookURL, href);
}

// What discovery calls each service's parts, and how its log lines name them.
struct DiscoveryTerms {
    const char * protocol;
    const char * wellKnown;       // .well-known/<this> (RFC 6764); the identity server's <this>Host
    const char * homeSet;
    const char * homeSetXPath;
    const char * homeSetQuery;
    const char * skipping;
};

static const DiscoveryTerms CalendarDiscovery = {
    "CalDAV", "caldav", "calendar-home-set", "//caldav:calendar-home-set/D:href/text()",
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
    "<d:propfind xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\">"
    "<d:prop><c:calendar-home-set/></d:prop></d:propfind>",
    "skipping calendar discovery",
};

static const DiscoveryTerms ContactsDiscovery = {
    "CardDAV", "carddav", "addressbook-home-set", "//carddav:addressbook-home-set/D:href/text()",
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?><A:propfind xmlns:A=\"DAV:\"><A:prop><A:displayname/><A:resourcetype/>"
    "<B:addressbook-home-set xmlns:B=\"urn:ietf:params:xml:ns:carddav\"/>"
    "<B:directory-gateway xmlns:B=\"urn:ietf:params:xml:ns:carddav\"/></A:prop></A:propfind>",
    "skipping contact sync",
};

// The host the identity server names for the service, from its provider table or DNS SRV records, or
// `domain` itself when it knows none. SRV goes through a server API so that this C++ does no DNS
// lookups: on Windows they're a pain, and on Linux they bind the binary to one glibc version.
// Sent without the Mailspring ID, which it doesn't need: a 401 for one that is no longer valid would
// read as the DAV server refusing the login.
static string davHostForDomain(const DiscoveryTerms & terms, const string & domain, const string & imapHost) {
    const string url = MailUtils::getEnvUTF8("IDENTITY_SERVER") + "/api/resolve-dav-hosts";
    const string payload = json{{"domain", domain}, {"imapHost", imapHost}}.dump();
    json result = PerformJSONRequest(CreateJSONRequest(url, "POST", "", payload.c_str()));
    string key = string(terms.wellKnown) + "Host";
    return result.count(key) ? result[key].get<string>() : "";
}

// Rate limiting constants (RFC 6585/7231 compliance)
static const int MAX_BACKOFF_MS = 60000;  // 1 minute max backoff
static const int MIN_BACKOFF_MS = 100;    // 100ms minimum when backing off

// Thread-local storage for capturing response headers during curl requests
// Used to extract Retry-After header for rate limiting
thread_local string capturedHeaders;

size_t headerCallback(char* buffer, size_t size, size_t nitems, void* userdata) {
    size_t totalSize = size * nitems;
    capturedHeaders.append(buffer, totalSize);
    return totalSize;
}

void DAVWorker::applyRateLimitDelay() {
    time_t now = time(nullptr);

    // If we're blocked by Retry-After, wait until that time
    if (rateLimitedUntil > now) {
        int waitSeconds = static_cast<int>(rateLimitedUntil - now);
        logger->info("Rate limited: waiting {} seconds (Retry-After)", waitSeconds);
        this_thread::sleep_for(chrono::seconds(waitSeconds));
    }

    // Apply exponential backoff delay if any
    if (backoffMs > 0) {
        logger->info("Rate limit backoff: waiting {}ms", backoffMs);
        this_thread::sleep_for(chrono::milliseconds(backoffMs));
    }
}

void DAVWorker::recordRequestSuccess() {
    consecutiveSuccesses++;

    // After 3 consecutive successes, reduce backoff by half
    if (consecutiveSuccesses >= 3 && backoffMs > 0) {
        backoffMs = backoffMs / 2;
        consecutiveSuccesses = 0;

        if (backoffMs < MIN_BACKOFF_MS) {
            backoffMs = 0;
            logger->info("Rate limit backoff cleared");
        }
    }
}

void DAVWorker::recordRateLimitResponse(int httpCode, const string& retryAfter) {
    consecutiveSuccesses = 0;

    // Parse Retry-After header if present
    int retrySeconds = ParseRetryAfter(retryAfter);

    if (retrySeconds > 0) {
        // Server specified a wait time
        rateLimitedUntil = time(nullptr) + retrySeconds;
        logger->warn("Rate limited ({}): server requested {} second wait", httpCode, retrySeconds);
    } else {
        // No Retry-After header, use exponential backoff
        if (backoffMs == 0) {
            backoffMs = MIN_BACKOFF_MS;
        } else {
            backoffMs = min(backoffMs * 2, MAX_BACKOFF_MS);
        }
        logger->warn("Rate limited ({}): using exponential backoff ({}ms)", httpCode, backoffMs);
    }
}

DAVWorker::DAVWorker(shared_ptr<Account> account) :
    store(new MailStore()),
    account(account),
    logger(spdlog::get("logger"))
{
    // calHost is only set for Gmail; all other accounts use resolveHomeSetURL().
    // calPrincipal is only meaningful when calHost != "" (Gmail path).
    calHost = "";
    calPrincipal = "";

    if (account->provider() == "gmail") {
        calHost = "apidata.googleusercontent.com";
        calPrincipal = "/caldav/v2/" + account->emailAddress();
    }

    // Initialize libxml
    xmlInitParser();
}

void DAVWorker::runContacts() {
    if (account->provider() == "gmail") {
        // Gmail sync uses a separate GoogleContactsWorker
        return;
    }
    if (account->isMicrosoft()) {
        // Microsoft serves no CardDAV. Discovery ends at Outlook on the web, whose 401 would read
        // as a failed sign-in and stop calendar sync along with it.
        return;
    }

    // Discovery already completed but no address book found - nothing to sync
    if (contactsDiscoveryComplete && cachedAddressBook == nullptr) {
        return;
    }

    // First sync or after cache invalidation: perform full discovery
    if (!contactsDiscoveryComplete) {
        forgetDataOfAnotherServer(DAVService::Contacts);
        try {
            logger->info("Performing full CardDAV address book discovery");
            cachedAddressBook = resolveAddressBook();
            contactsDiscoveryComplete = true;
            contactsValidationFailures = 0;
        } catch (SyncException & e) {
            // Handle servers that don't support CardDAV. Log the error and skip contact sync rather than crashing.
            if (answeredNotThere(e)) {
                logger->info("CardDAV not supported by server ({}), skipping contact sync", e.key);
                contactsDiscoveryComplete = true;
                cachedAddressBook = nullptr;
                return;
            }
            // DNS failure, connection refused, etc. Discovery stays incomplete so it runs again
            // next cycle; a transient outage must not suppress CardDAV for the whole session.
            if (e.isOffline()) {
                logger->info("CardDAV server unreachable during discovery ({}), will retry next cycle", e.key);
                cachedAddressBook = nullptr;
                return;
            }
            throw;
        }

        if (cachedAddressBook == nullptr) {
            return;
        }
    }

    // Subsequent syncs: validate cached URL with lightweight request
    if (!validateCachedAddressBook()) {
        // Cache invalid, clear and re-discover next cycle
        logger->info("Cached address book URL invalid, will rediscover on next sync");
        cachedAddressBook = nullptr;
        contactsDiscoveryComplete = false;
        return;
    }

    // Get the old ctag from the database for comparison
    shared_ptr<ContactBook> existingAb = store->find<ContactBook>(Query().equal("accountId", account->id()));
    string oldCtag = existingAb ? existingAb->ctag() : "";
    string newCtag = cachedAddressBook->ctag();

    // Compare old ctag with new ctag from server
    if (oldCtag == newCtag && newCtag != "") {
        logger->info("Address book unchanged (ctag: {}), skipping sync", newCtag);
        return;
    }

    if (newCtag != "") {
        logger->info("Syncing address book (ctag: {} -> {})", oldCtag, newCtag);
    } else {
        logger->info("Syncing address book (server doesn't provide ctag)");
    }

    // Try sync-token first (RFC 6578), fall back to legacy ETag-based sync.
    // This fallback handles servers that don't support sync-collection (Robur, GMX),
    // return errors instead of graceful decline (Zimbra, Posteo), or have unreliable
    // implementations (Synology, DAViCal, Bedework). See function comments for details.
    bool usedSyncToken = runForAddressBookWithSyncToken(cachedAddressBook);
    if (!usedSyncToken) {
        runForAddressBook(cachedAddressBook);
    }

    // Persist ctag after successful sync (mirrors calendar behavior).
    // On the first sync the DB record has no ctag yet, so we save it now.
    if (newCtag != "") {
        cachedAddressBook->setCtag(newCtag);
        store->save(cachedAddressBook.get());
    }
}

/*
 Validates that the cached address book URL is still accessible.
 Uses a lightweight PROPFIND with Depth: 0 to check URL validity and fetch current ctag.
 Returns true if URL is valid, false if cache should be invalidated.
 Throws on transient errors (network issues) to retry next cycle.
*/
bool DAVWorker::validateCachedAddressBook() {
    if (cachedAddressBook == nullptr) {
        return false;
    }

    try {
        // Lightweight PROPFIND for ctag only (depth 0 = single resource)
        // This validates the URL is still accessible without fetching all contacts
        auto doc = performXMLRequest(DAVService::Contacts,
            cachedAddressBook->url(),
            "PROPFIND",
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<d:propfind xmlns:d=\"DAV:\" xmlns:cs=\"http://calendarserver.org/ns/\">"
            "<d:prop><cs:getctag/></d:prop>"
            "</d:propfind>",
            "0"
        );

        // Extract and update ctag from validation response
        string ctag = doc->nodeContentAtXPath("//cs:getctag/text()");
        if (ctag != "") {
            cachedAddressBook->setCtag(ctag);
        }

        // Success - reset failure counter
        contactsValidationFailures = 0;
        return true;

    } catch (const SyncException& e) {
        contactsValidationFailures++;

        // URL definitively invalid (deleted, moved, not acceptable, etc.)
        if (e.key.find("404") != string::npos ||
            e.key.find("406") != string::npos ||
            e.key.find("410") != string::npos) {
            logger->info("Address book URL returned {}, invalidating cache", e.key);
            return false;
        }

        // Auth failures - retry a few times before giving up
        if (answeredWithRefusal(e)) {
            if (contactsValidationFailures >= 3) {
                logger->warn("Multiple auth failures ({}), invalidating discovery cache",
                    contactsValidationFailures);
                return false;
            }
            // Propagate error to retry next cycle, keep cache for now
            throw;
        }

        // Network errors - propagate, don't invalidate cache
        throw;
    }
}

// An address book in the addressbook home's listing, with what preferredAddressBook reads.
struct AddressBookListing {
    string url;
    string displayName;
    string ctag;
    string skipReason; // why this is not the user's own writable book, or ""
    bool markedDefault = false;
};

/*
 Whether contacts created in Mailspring could be stored in this address book. Mirrors
 calendarIsWritable: an absent DAV:current-user-privilege-set (optional, RFC 3744 section 5.4)
 counts as writable, and the lookup is scoped to the propstat carrying a 200 status. Creating a
 card needs DAV:bind on the collection, which DAV:write and DAV:all contain; DAV:write-content
 alone only allows editing existing cards.
*/
static bool addressBookAcceptsNewCards(shared_ptr<DavXML> doc, xmlNodePtr responseNode) {
    const string found =
        "./D:propstat[contains(./D:status, '200')]/D:prop/D:current-user-privilege-set";

    bool advertised = false;
    doc->evaluateXPath(found, ([&](xmlNodePtr) { advertised = true; }), responseNode);
    if (!advertised) {
        return true;
    }
    bool writable = false;
    doc->evaluateXPath(found + "//D:write|" + found + "//D:bind|" + found + "//D:all",
                       ([&](xmlNodePtr) { writable = true; }), responseNode);
    return writable;
}

/*
 Picks the one address book contacts sync with. CardDAV defines no primary book (an address
 book home may hold any number, RFC 6352 section 6), and servers list several:

 - A book with a skipReason is passed over: Nextcloud's generated books
   (`z-app-generated--contactsinteraction--recent`, "Recently contacted", and the
   `z-server-generated--system` directory of every user, both listed after the user's own), a
   directory gateway / GAL (draft-daboo-carddav-directory-gateway: the CARDDAV:directory resource
   type, as on SOGo's LDAP sources, or named by the principal's CARDDAV:directory-gateway), and a
   book the user cannot add cards to (another user's read-only share).
 - Of the rest, the first the server marks as default wins: the home's
   CARDDAV:default-addressbook-URL (Apple Calendar Server), or a final path segment "default"
   (Google `lists/default`, Fastmail `Default`).
 - Otherwise the first listed, which is the user's own book on Nextcloud, SOGo and iCloud.

 Display names are never compared: users and servers name and localise books freely. When every
 book is passed over, the same preference runs over all of them, so a server whose only book
 looks read-only still has its contacts synced.
*/
static size_t preferredAddressBook(const vector<AddressBookListing> & books) {
    for (bool requireEligible : {true, false}) {
        for (bool requireDefault : {true, false}) {
            for (size_t i = 0; i < books.size(); i++) {
                if (requireEligible && books[i].skipReason != "") continue;
                if (requireDefault && !books[i].markedDefault) continue;
                return i;
            }
        }
    }
    return 0;
}

/*
 Picks the address book contacts sync with from the address book home set (resolveHomeSetURL).
 Discovery runs again even with a book saved here, since the user has no other way to update its URL.
*/
shared_ptr<ContactBook> DAVWorker::resolveAddressBook() {
    shared_ptr<ContactBook> existing = store->find<ContactBook>(Query().equal("accountId", account->id()));
    if (existing && existing->source() != CARDDAV_SYNC_SOURCE) {
        return nullptr;
    }

    shared_ptr<DavXML> principalAnswer = nullptr;
    string abSetURL = resolveHomeSetURL(DAVService::Contacts, &principalAnswer);
    if (abSetURL == "") {
        return nullptr;
    }
    set<string> directoryPaths {};
    principalAnswer->evaluateXPath("//carddav:directory-gateway/D:href", ([&](xmlNodePtr node) {
        directoryPaths.insert(normalizeHref(principalAnswer->nodeContentAtXPath("./text()", node)));
    }));

    // Hit the home address book set to retrieve the individual address books (including ctag)
    auto abSetContentsDoc = performXMLRequest(DAVService::Contacts, abSetURL, "PROPFIND",
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<d:propfind xmlns:d=\"DAV:\" xmlns:cs=\"http://calendarserver.org/ns/\" xmlns:card=\"urn:ietf:params:xml:ns:carddav\">"
        "<d:prop><d:resourcetype /><d:displayname /><cs:getctag /><d:current-user-privilege-set />"
        "<card:default-addressbook-URL /></d:prop></d:propfind>");
    string defaultPath = abSetContentsDoc->nodeContentAtXPath("//carddav:default-addressbook-URL/D:href/text()");
    if (defaultPath != "") {
        defaultPath = normalizeHref(defaultPath);
    }

    vector<AddressBookListing> books {};
    abSetContentsDoc->evaluateXPath("//D:response[.//carddav:addressbook]", ([&](xmlNodePtr node) {
        string abHREF = abSetContentsDoc->nodeContentAtXPath(".//D:href/text()", node);
        string path = normalizeHref(abHREF);
        string lastSegment = path.substr(path.find_last_of('/') + 1);
        bool hasDirectoryType = false;
        abSetContentsDoc->evaluateXPath(".//D:resourcetype/carddav:directory", ([&](xmlNodePtr) { hasDirectoryType = true; }), node);

        AddressBookListing book;
        book.url = (abHREF.find("://") == string::npos) ? urlForHref(cardPathPrefix, abSetURL, abHREF) : abHREF;
        book.displayName = abSetContentsDoc->nodeContentAtXPath(".//D:displayname/text()", node);
        book.ctag = abSetContentsDoc->nodeContentAtXPath(".//cs:getctag/text()", node);
        book.markedDefault = (path == defaultPath) || (lowercased(lastSegment) == "default");
        if (lastSegment.find("z-app-generated--") == 0 || lastSegment.find("z-server-generated--") == 0) {
            book.skipReason = "generated by Nextcloud";
        } else if (hasDirectoryType || directoryPaths.count(path)) {
            book.skipReason = "directory";
        } else if (!addressBookAcceptsNewCards(abSetContentsDoc, node)) {
            book.skipReason = "read-only";
        }
        books.push_back(book);
    }));

    if (books.empty()) {
        return existing;
    }

    // The book already synced is kept while it is still listed and not passed over, so an account
    // whose server lists several books doesn't switch (and refetch every card) when the listing
    // order or the preference changes. One passed over, like Nextcloud's "Recently contacted"
    // synced before the preference existed, is replaced.
    size_t chosenIndex = preferredAddressBook(books);
    // Versions through 2.0.2 saved a book found through the "/" guess without the scheme.
    const string heldURL = existing && existing->url() != "" ? withScheme(existing->url()) : "";
    if (heldURL != "") {
        for (size_t i = 0; i < books.size(); i++) {
            if (books[i].skipReason == "" && normalizeHref(books[i].url) == normalizeHref(heldURL)) {
                chosenIndex = i;
                break;
            }
        }
    }
    const AddressBookListing & chosen = books[chosenIndex];
    for (auto & book : books) {
        string role = &book == &chosen ? "selected" : book.skipReason != "" ? "skipped, " + book.skipReason : "not selected";
        logger->info("- Address book '{}' {}{}: {}", book.displayName, book.url, book.markedDefault ? " (default)" : "", role);
    }

    if (!existing) {
        existing = make_shared<ContactBook>(account->id() + "-default", account->id());
    } else if (heldURL != "" && heldURL != chosen.url) {
        logger->info("- Selected address book changed from {}, syncing it in full", heldURL);
        removeContactsInBook(existing);
        existing->setCtag("");
        existing->setSyncToken("");
    }
    existing->setSource(CARDDAV_SYNC_SOURCE);
    existing->setURL(chosen.url);
    // Saved without the listed ctag, which is persisted only after a successful sync: the first
    // sync of this URL would otherwise see oldCtag == newCtag and skip.
    store->save(existing.get());
    existing->setCtag(chosen.ctag);
    return existing;
}

/*
 Removes every contact and group synced from this book. Called when a different address book is
 selected, or the account's settings change: an initial sync-collection only reports the members of
 the new book (RFC 6578 section 3.4), so the previous book's cards would otherwise stay in the
 contact list.
*/
void DAVWorker::removeContactsInBook(shared_ptr<ContactBook> ab) {
    auto contacts = store->findAll<Contact>(Query().equal("bookId", ab->id()));
    size_t contactCount = contacts.size(); // chunksOfVector empties it
    for (auto & chunk : MailUtils::chunksOfVector(contacts, 100)) {
        MailStoreTransaction transaction{store, "removeContactsInBook"};
        for (auto & contact : chunk) {
            store->remove(contact.get());
        }
        transaction.commit();
    }
    auto groups = store->findAll<ContactGroup>(Query().equal("bookId", ab->id()));
    MailStoreTransaction transaction{store, "removeContactsInBook:groups"};
    for (auto & group : groups) {
        store->remove(group.get());
    }
    transaction.commit();
    logger->info("- Removed {} contacts and {} groups of the previous address book", contactCount, groups.size());
}

/*
 Discovers a service's home set (RFC 4791 section 6.2.1, RFC 6352 section 7.1.1) on the server the
 user entered, or else on the host the identity server names for the account.
 Returns its URL, or "" when the service isn't there. Throws SyncException on transient errors;
 the caller handles. `principalAnswer` gets the principal's PROPFIND answer, which names more than
 the home set: contacts read their directory gateways from it.
*/
string DAVWorker::resolveHomeSetURL(DAVService service, shared_ptr<DavXML> * principalAnswer) {
    const bool calendars = service == DAVService::Calendar;
    const DiscoveryTerms & terms = calendars ? CalendarDiscovery : ContactsDiscovery;
    string configured = (calendars ? account->DAVCalendar() : account->DAVContacts()) ? account->DAVURL() : "";
    string missing = "";
    string homeSetURL = "";

    if (configured != "") {
        string url = enteredHTTPSURL(configured);
        if (url == "") {
            logger->warn("{}: the configured server {} is not https, {}", terms.protocol, configured, terms.skipping);
            return "";
        }
        homeSetURL = homeSetURLOnEnteredServer(service, url, missing, principalAnswer);
    } else {
        string domain = account->emailAddress().substr(account->emailAddress().find("@") + 1);
        string host = davHostForDomain(terms, domain, account->IMAPHost());
        if (host == "") {
            return "";
        }
        homeSetURL = homeSetURLOnHost(service, host, false, missing, principalAnswer);
    }
    if (homeSetURL == "") {
        logger->info("{}: {}, {}", terms.protocol, missing, terms.skipping);
    }
    return homeSetURL;
}

/*
 The home set at the address the user entered, elsewhere on its host, or on the host the identity
 server names in the same domain. "" with what was `missing` when none has it. A refused login ends
 the search, so the user hears about it.
*/
string DAVWorker::homeSetURLOnEnteredServer(DAVService service, const string & url, string & missing, shared_ptr<DavXML> * principalAnswer) {
    const DiscoveryTerms & terms = service == DAVService::Calendar ? CalendarDiscovery : ContactsDiscovery;
    const string host = hostOfHTTPSURL(url);
    string homeSetURL = "";
    std::exception_ptr withoutDAV = nullptr;   // thrown when nothing turns up elsewhere, so sync retries

    size_t pathStart = url.find("/", strlen("https://"));
    const bool hasPath = pathStart != string::npos && pathStart + 1 < url.size();
    if (hasPath) {
        // The address may be the other service's, on a host that serves the two apart (Synology's
        // /caldav/ and /carddav/).
        try {
            homeSetURL = homeSetURLFromRoot(service, url, false, missing, principalAnswer);
            if (homeSetURL != "") {
                return homeSetURL;
            }
        } catch (SyncException & e) {
            if (answeredWithoutDAV(e)) {
                withoutDAV = std::current_exception();
            } else if (!answeredNotThere(e) && !answeredWithRedirect(e)) {
                throw;
            }
            missing = e.key;
        }
        logger->info("{}: nothing at {} ({}), trying .well-known/{}", terms.protocol, url, missing, terms.wellKnown);
    }

    try {
        homeSetURL = homeSetURLOnHost(service, host, hasPath, missing, principalAnswer);
        if (homeSetURL != "") {
            return homeSetURL;
        }
    } catch (SyncException & e) {
        if (answeredWithoutDAV(e)) {
            withoutDAV = std::current_exception();
        } else if (!answeredNotThere(e)) {
            throw;
        }
        missing = e.key;
    }

    // iCloud and Fastmail serve calendars and contacts on two hosts that don't mention each other.
    // The login goes to the host named, so only one in the domain of the host entered will do.
    const string domain = domainOfHost(host);
    const string named = domain == "" ? "" : davHostForDomain(terms, domain, domain);
    if (isHostInDomain(named, domain) && hostWithoutPort(named) != hostWithoutPort(host)) {
        logger->info("{}: nothing at {} ({}), trying {}", terms.protocol, host, missing, named);
        homeSetURL = homeSetURLOnHost(service, named, false, missing, principalAnswer);
    }
    if (homeSetURL == "" && withoutDAV) {
        std::rethrow_exception(withoutDAV);
    }
    return homeSetURL;
}

/*
 The home set `host` names through .well-known or, failing that, the "/" guess (RFC 6764 section 6);
 "" with what was `missing` when it names none. `nothingAtEnteredAddress`: the user entered another
 address on this host, and nothing was there.
*/
string DAVWorker::homeSetURLOnHost(DAVService service, const string & host, bool nothingAtEnteredAddress, string & missing, shared_ptr<DavXML> * principalAnswer) {
    const DiscoveryTerms & terms = service == DAVService::Calendar ? CalendarDiscovery : ContactsDiscovery;
    long wellKnownStatus = 0;
    bool rootIsGuess = false;
    string root = wellKnownContextURL(logger, host, terms.wellKnown, &wellKnownStatus);
    if (root == "" || root.find("/.well-known") != string::npos) {
        // With the scheme, so replacePath() resolves the principal's href against a full URL.
        root = "https://" + host + "/";
        rootIsGuess = true;
    }

    try {
        return homeSetURLFromRoot(service, root, rootIsGuess && wellKnownAnswered(wellKnownStatus), missing, principalAnswer);
    } catch (SyncException & e) {
        // With nothing at the entered address, "/" is a website's, and its 401 or 403 says nothing
        // about the DAV login.
        if (!nothingAtEnteredAddress || !rootIsGuess || !answeredWithRefusal(e)) {
            throw;
        }
        missing = root + " refuses the request and nothing names a service there";
        return "";
    }
}

/*
 The home set named by the current-user-principal (RFC 5397) at `root`, or "" with what was
 `missing`. `rootIsGuess` is principalAtDiscoveryRoot's.
*/
string DAVWorker::homeSetURLFromRoot(DAVService service, const string & root, bool rootIsGuess, string & missing, shared_ptr<DavXML> * principalAnswer) {
    const bool calendars = service == DAVService::Calendar;
    const DiscoveryTerms & terms = calendars ? CalendarDiscovery : ContactsDiscovery;

    auto principalDoc = principalAtDiscoveryRoot(this, service, root, rootIsGuess);
    if (principalDoc == nullptr) {
        missing = root + " redirects and nothing names a service there";
        return "";
    }
    string principalURL = principalDoc->nodeContentAtXPath("//D:current-user-principal/D:href/text()");
    if (principalURL.empty()) {
        missing = "server returned no current-user-principal";
        return "";
    }
    if (calendars) {
        cachedCalPrincipalPath = normalizeHref(principalURL);
    }
    string & prefix = calendars ? calPathPrefix : cardPathPrefix;
    prefix = unreportedPathPrefix(root, principalDoc->nodeContentAtXPath("//D:response/D:href/text()"));
    if (prefix != "") {
        logger->info("{}: the server's hrefs leave out {}, adding it to requests", terms.protocol, prefix);
    }
    if (principalURL.find("://") == string::npos) {
        principalURL = urlForHref(prefix, root, principalURL);
    }

    // Depth 0: at Depth 1 Nextcloud also answers for the principal's calendar-proxy-read/-write
    // children, and the last home set wins.
    auto homeSetDoc = performXMLRequest(service, principalURL, "PROPFIND", terms.homeSetQuery, "0");
    string homeSetURL = homeSetDoc->nodeContentAtXPath(terms.homeSetXPath);
    if (homeSetURL.empty()) {
        missing = string("server returned no ") + terms.homeSet;
        return "";
    }
    if (homeSetURL.find("://") == string::npos) {
        homeSetURL = urlForHref(prefix, root, homeSetURL);
    }
    if (principalAnswer) {
        *principalAnswer = homeSetDoc;
    }
    return homeSetURL;
}

/*
 The account's calendars and contacts come from the server and login in its settings, or from
 discovery when it has none. Once those settings change, the ones held belong to another server or
 account, and sync can't tell: pruning in runCalendars() trusts only a listing that names a calendar
 held here, and resolveAddressBook() keeps its book when it finds no other. So the settings are
 remembered, and a change removes what the service holds. Discovery's answers never remove anything:
 a 404 or a missing home set can be a server's bad day.
 Returns whether anything was removed.
*/
bool DAVWorker::forgetDataOfAnotherServer(DAVService service) {
    const bool calendars = service == DAVService::Calendar;
    const string key = string(calendars ? "caldav" : "carddav") + "-settings-" + account->id();
    const bool entered = calendars ? account->DAVCalendar() : account->DAVContacts();
    const string current = json{{"url", entered ? account->DAVURL() : ""}, {"username", entered ? account->DAVUsername() : ""}}.dump();
    string previous = store->getKeyValue(key);
    if (previous == "") {
        // Accounts synced before these settings existed used discovery.
        previous = json{{"url", ""}, {"username", ""}}.dump();
    }
    if (previous == current) {
        return false;
    }
    const bool removed = calendars ? removeCalendarsHeld() : removeAddressBookHeld();
    store->saveKeyValue(key, current);
    return removed;
}

bool DAVWorker::removeCalendarsHeld() {
    auto calendars = store->findAll<Calendar>(Query().equal("accountId", account->id()));
    for (auto & calendar : calendars) {
        size_t removed = store->removeCalendarAndEvents(calendar.get());
        logger->info("Removed calendar '{}' and its {} events; the account's calendar settings changed",
                     calendar->name(), removed);
    }
    return !calendars.empty();
}

bool DAVWorker::removeAddressBookHeld() {
    auto book = store->find<ContactBook>(Query().equal("accountId", account->id()));
    if (book == nullptr || book->source() != CARDDAV_SYNC_SOURCE) {
        return false;
    }
    removeContactsInBook(book);
    store->remove(book.get());
    logger->info("Removed the address book at {}; the account's contacts settings changed", book->url());
    return true;
}

string DAVWorker::calendarURLForPath(const string & baseURL, const string & path) {
    return urlForHref(calPathPrefix, baseURL, path);
}

string DAVWorker::resolvedCalendarURL(const string & calPath) {
    // Gmail uses calHost set in the constructor.
    if (calHost != "") {
        return calHost + calPath;
    }
    // All other accounts: resolve against the discovered calendar home-set URL.
    // If the server returned the calendar path as an absolute URL, use it directly.
    if (calPath.find("://") != string::npos) {
        return calPath;
    }
    // Lazily perform CalDAV discovery if this is a fresh DAVWorker instance
    // (e.g., created by TaskProcessor for a single syncback task without a prior
    // runCalendars() call having populated the cache).
    if (!calendarsDiscoveryComplete) {
        // The calendar of the event being written may belong to the previous server.
        if (forgetDataOfAnotherServer(DAVService::Calendar)) {
            throw SyncException("calendar-server-changed", "The account's calendar server has changed", false);
        }
        cachedCalendarHomeURL = resolveHomeSetURL(DAVService::Calendar);
        calendarsDiscoveryComplete = true;
    }
    if (cachedCalendarHomeURL.empty()) {
        throw SyncException("no-caldav", "CalDAV is not available for this account", false);
    }
    return calendarURLForPath(cachedCalendarHomeURL, calPath);
}

// The address book a contact task writes to, or nullptr when the account has none.
shared_ptr<ContactBook> DAVWorker::addressBookForWrite() {
    // The contact being written may belong to the previous server.
    if (forgetDataOfAnotherServer(DAVService::Contacts)) {
        throw SyncException("contacts-server-changed", "The account's contacts server has changed", false);
    }
    auto ab = store->find<ContactBook>(Query().equal("accountId", account->id()));
    if (ab == nullptr) {
        logger->warn("No address book found.");
    }
    return ab;
}

void DAVWorker::writeAndResyncContact(shared_ptr<Contact> contact) {
    shared_ptr<ContactBook> ab = addressBookForWrite();
    if (ab == nullptr) {
        return;
    }

    string vcf = contact->info()["vcf"].get<string>();
    string href = contact->info().count("href") ? contact->info()["href"].get<string>() : "";
    
    // write the card
    if (href == "") {
        string result = performVCardRequest(ab->url(), "POST", vcf);
        auto postDoc = make_shared<DavXML>(result, ab->url());
        href = postDoc->nodeContentAtXPath("//D:href/text()");

    } else {
        try {
        performVCardRequest(urlForCard(ab->url(), href), "PUT", vcf, contact->etag());
        } catch (SyncException & e) {
            if (e.key.find("403") != string::npos) {
                // silently continue so our "Bad" vcard is immediately reverted below.
            } else {
                throw;
            }
        }
    }
    
    if (href != "") {
        // read the card back to ingest server-side changes and the new etag
        // IMPORTANT: We receive a new copy of this contact with possibly new data.
        // DO NOT SAVE the one in the outer scope!
        auto abDoc = performXMLRequest(DAVService::Contacts, ab->url(), "REPORT", "<c:addressbook-multiget xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:carddav\"><d:prop><d:getetag /><c:address-data /></d:prop><d:href>" + xmlEscape(href) + "</d:href></c:addressbook-multiget>");
        abDoc->evaluateXPath("//D:response", ([&](xmlNodePtr node) {
            bool isGroup = false;
            auto serverside = ingestAddressDataNode(abDoc, node, isGroup);
            if (!serverside) {
                logger->warn("Not able to inflate contact from REPORT response after sending.");
                return;
            }
            serverside->setBookId(ab->id());
            if (isGroup) {
                rebuildContactGroup(serverside);
            }
            logger->info("Contact ETAG is now {}", serverside->etag());
            store->save(serverside.get());
            
            // If the server re-assigned the contact a new ID / UID (FastMail),
            // blow away our old contact model because the save above didn't update it.
            if (contact->id() != serverside->id()) {
                store->remove(contact.get());
            }
        }));
    } else {
        // sync probably failed
        logger->warn("Not able to retrieve contact after sending, no href");

    }
}

void DAVWorker::deleteContact(shared_ptr<Contact> contact) {
    if (contact->source() != CARDDAV_SYNC_SOURCE) {
        logger->info("Deleted contact not synced via CardDAV");
        return;
    }

    shared_ptr<ContactBook> ab = addressBookForWrite();
    if (ab == nullptr) {
        return;
    }

    if (contact->info().count("href") == 0) {
        logger->warn("No href in info.");
        return;
    }

    string href = contact->info()["href"].get<string>();
    if (href == "") {
       logger->warn("Blank href in info.");
       return;
    }
    
    performVCardRequest(urlForCard(ab->url(), href), "DELETE", "", contact->etag());
    store->remove(contact.get());
}

void DAVWorker::runForAddressBook(shared_ptr<ContactBook> ab) {
    map<ETAG, string> remote {};

    {
        auto etagsDoc = performXMLRequest(DAVService::Contacts, ab->url(), "REPORT", "<c:addressbook-query xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:carddav\"><d:prop><d:getetag /></d:prop></c:addressbook-query>");

        etagsDoc->evaluateXPath("//D:response", ([&](xmlNodePtr node) {
            auto etag = etagsDoc->nodeContentAtXPath(".//D:getetag/text()", node);
            auto href = etagsDoc->nodeContentAtXPath(".//D:href/text()", node);
            remote[string(etag.c_str())] = string(href.c_str());
        }));
    }
    

    // Because etags change when the event content changes, we only need to ADD new events
    // and DELETE missing events. To do this we query just the index for IDs and go from there.
    map<ETAG, bool> local {};
    {
        SQLite::Statement findEtags(store->db(), "SELECT etag FROM Contact WHERE bookId = ?");
        findEtags.bind(1, ab->id());
        while (findEtags.executeStep()) {
            local[findEtags.getColumn("etag")] = true;
        }
    }

    // identify new and deleted events
    vector<ETAG> deleted {};
    vector<ETAG> needed {};
    for (auto & pair : remote) {
        if (local.count(pair.first)) continue;
        needed.push_back(pair.second);
    }
    for (auto & pair : local) {
        if (remote.count(pair.first)) continue;
        deleted.push_back(pair.first);
    }
    
    // request the last (newest) events first. Technically this should be unordered
    // by now, but it appears to work for me.
    std::reverse(needed.begin(), needed.end());
    if (deleted.size() || needed.size()) {
        logger->info("{}", ab->url());
        logger->info("  remote: {} etags", remote.size());
        logger->info("   local: {} etags", local.size());
        logger->info(" deleted: {}", deleted.size());
        logger->info("  needed: {}", needed.size());
    }
    
    vector<shared_ptr<Contact>> updatedGroups;
    
    for (auto chunk : MailUtils::chunksOfVector(needed, 90)) {
        string payload = "";
        for (auto & href : chunk) {
            payload += "<d:href>" + xmlEscape(href) + "</d:href>";
        }

        // Fetch the data
        auto abDoc = performXMLRequest(DAVService::Contacts, ab->url(), "REPORT", "<c:addressbook-multiget xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:carddav\"><d:prop><d:getetag /><c:address-data /></d:prop>" + payload + "</c:addressbook-multiget>");

        // Phase 1: Parse XML and VCard data OUTSIDE the transaction
        vector<ParsedContact> parsed;
        int responsesFound = 0;

        abDoc->evaluateXPath("//D:response", ([&](xmlNodePtr node) {
            responsesFound++;
            auto etag = abDoc->nodeContentAtXPath(".//D:getetag/text()", node);
            auto href = abDoc->nodeContentAtXPath(".//D:href/text()", node);
            auto vcardString = abDoc->nodeContentAtXPath(".//carddav:address-data/text()", node);
            if (vcardString == "") {
                logger->info("Received addressbook entry {} with an empty body", etag);
                return;
            }
            auto vcard = make_shared<VCard>(vcardString);
            if (vcard->incomplete()) {
                logger->info("Unable to decode vcard ({} bytes)", vcardString.size());
                return;
            }
            string id = vcard->getUniqueId()->getValue();
            if (id == "") id = MailUtils::idForCalendar(account->id(), href);
            string email = vcard->getEmails().front()->getValue();
            string name = vcard->displayName();
            bool isGroup = DAVUtils::isGroupCard(vcard);
            parsed.push_back({id, etag, href, vcardString, email, name, isGroup});
        }));

        if (responsesFound == 0 && !chunk.empty()) {
            logger->warn("Multiget for {} hrefs returned 0 D:response nodes - server response may be malformed or empty", chunk.size());
        }

        // Phase 2: Insert/update contacts and process deletions within the same transaction.
        // Most of the time, this results in a contact being replaced within a single transaction.
        {
            MailStoreTransaction transaction{store, "runForAddressBook"};

            if (deleted.size()) {
                ingestContactDeletions(ab, deleted);
                deleted.clear();
            }

            for (auto & p : parsed) {
                auto contact = store->find<Contact>(Query().equal("id", p.id));
                if (!contact) {
                    contact = make_shared<Contact>(p.id, account->id(), p.email, CONTACT_MAX_REFS, CARDDAV_SYNC_SOURCE);
                }
                contact->setInfo(json::object({{"vcf", p.vcardString}, {"href", p.href}}));
                contact->setName(p.name);
                contact->setEmail(p.email);
                contact->setEtag(p.etag);
                contact->setBookId(ab->id());
                if (p.isGroup) {
                    contact->setHidden(true);
                    updatedGroups.push_back(contact);
                } else {
                    store->save(contact.get());
                }
            }
            transaction.commit();
        }
    }

    // Process any remaining deletions if there were no multiget chunks to piggyback on
    if (deleted.size()) {
        MailStoreTransaction transaction{store, "runForAddressBook:deletions"};
        ingestContactDeletions(ab, deleted);
        deleted.clear();
        transaction.commit();
    }
    
    // We need to write updated groups last so that they can update the contacts that they reference
    // Note: We save them down here so that if the sync proceess crashes or exits early we either
    // have full groups or we have nothing.
    for (auto contact : updatedGroups) {
        rebuildContactGroup(contact);
        store->save(contact.get());
    }
}

/*
 * RFC 6578 sync-collection implementation with automatic fallback for non-compliant servers.
 *
 * PROVIDER QUIRKS (from python-caldav project research):
 * - Robur, GMX: No sync-token support at all
 * - Zimbra, Posteo: Return HTTP errors instead of gracefully declining sync-collection
 * - Bedework: Occasionally returns excess content in sync responses
 * - Synology, DAViCal: Unpredictable/unreliable sync-token behavior
 * - SOGo: Uses time-based tokens with second precision, which can miss rapid changes
 *   within the same second (not a concern for our periodic sync model)
 *
 * Our approach: Attempt sync-collection first, then fall back to legacy ETag-based sync
 * (runForAddressBook) if the server doesn't support it or returns errors. This provides
 * efficient sync for compliant servers while maintaining compatibility with all providers.
 *
 * Token expiration is detected via 403/409/410 responses or "valid-sync-token" error,
 * triggering a retry with empty token before falling back to legacy sync.
 */
bool DAVWorker::runForAddressBookWithSyncToken(shared_ptr<ContactBook> ab, int retryCount) {
    const int maxRetries = 1; // Allow one retry for token expiration

    string syncToken = ab->syncToken();
    bool isInitialSync = syncToken.empty();
    const string bookPath = normalizeHref(withScheme(ab->url()));

    // Accumulated data across pagination requests
    vector<string> neededHrefs;
    vector<string> deletedHrefs;
    vector<shared_ptr<Contact>> updatedGroups;

    // RFC 6578 pagination: loop until we get all results
    // Server returns 507 status when results are truncated
    bool hasMorePages = true;
    int pageCount = 0;
    const int maxPages = 100; // Safety limit to prevent infinite loops

    while (hasMorePages && pageCount < maxPages) {
        pageCount++;

        // Build sync-collection request per RFC 6578
        string tokenElement = syncToken.empty() ? "<D:sync-token/>" : "<D:sync-token>" + syncToken + "</D:sync-token>";

        // For incremental sync (with token), request full data since changeset is expected to be small
        // For initial sync (empty token), request only etags, then use multiget for data in chunks
        string props = isInitialSync
            ? "<D:getetag/>"
            : "<D:getetag/><C:address-data/>";

        string query = "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
            "<D:sync-collection xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:carddav\">"
            + tokenElement +
            "<D:sync-level>1</D:sync-level>"
            "<D:prop>" + props + "</D:prop>"
            "</D:sync-collection>";

        shared_ptr<DavXML> syncDoc;
        bool http507Received = false;
        try {
            // RFC 6578 requires Depth: 0 for sync-collection
            syncDoc = performXMLRequest(DAVService::Contacts, ab->url(), "REPORT", query, "0");
        } catch (SyncException & e) {
            // Check for HTTP 507 (Insufficient Storage) - some servers return this as HTTP status
            // instead of embedding it in the 207 Multi-Status response per RFC 6578
            if (e.key.find("507") != string::npos) {
                size_t returnedPos = e.debuginfo.find(" RETURNED ");
                if (returnedPos != string::npos) {
                    string responseBody = e.debuginfo.substr(returnedPos + 10);
                    try {
                        syncDoc = make_shared<DavXML>(responseBody, ab->url());
                        http507Received = true;
                        logger->info("Received HTTP 507, parsing truncated response");
                    } catch (...) {
                        logger->warn("Failed to parse HTTP 507 response body");
                    }
                }
            }

            // If we successfully parsed HTTP 507 response, continue processing
            if (syncDoc) {
                // Fall through to normal processing below
            } else if (e.key.find("403") != string::npos ||
                       e.key.find("409") != string::npos ||
                       e.key.find("410") != string::npos ||
                       e.debuginfo.find("valid-sync-token") != string::npos) {
                // Token expiration - retry with empty token if we haven't exceeded retries
                if (syncToken.empty() || retryCount >= maxRetries) {
                    if (retryCount >= maxRetries) {
                        logger->warn("Max retries ({}) exceeded for address book sync token, falling back to legacy sync", maxRetries);
                    }
                    logger->info("sync-collection not supported or failed for contacts, using legacy sync");
                    return false;
                }
                logger->info("Sync token expired for address book, retrying with full sync (attempt {})", retryCount + 1);
                ab->setSyncToken("");
                store->save(ab.get());
                return runForAddressBookWithSyncToken(ab, retryCount + 1);
            } else {
                // Server doesn't support sync-collection or other error
                logger->info("sync-collection not supported or failed for contacts, using legacy sync");
                return false;
            }
        }

        // Extract new sync-token from response
        string newSyncToken = syncDoc->nodeContentAtXPath("//D:sync-token/text()");

        // Check for 507 (Insufficient Storage) status indicating truncated results
        // RFC 6578 section 3.6: server returns 507 when it can't return all results
        // This can come either as HTTP 507 (handled above) or embedded in 207 response
        hasMorePages = http507Received;
        syncDoc->evaluateXPath("//D:response", ([&](xmlNodePtr node) {
            auto href = syncDoc->nodeContentAtXPath(".//D:href/text()", node);
            // RFC 6578 Section 3.5: Deleted resources have <D:status> as DIRECT child of <D:response>
            // (not inside <D:propstat>). Using "./D:status" (direct child) instead of ".//D:status"
            // (any descendant) to avoid misinterpreting propstat-level 404s (property not available)
            // as resource deletions.
            auto status = syncDoc->nodeContentAtXPath("./D:status/text()", node);

            if (status.find("507") != string::npos) {
                // Truncated response - more pages available (embedded in 207 Multi-Status per RFC 6578)
                hasMorePages = true;
                logger->info("sync-collection page {} truncated (507 in response), continuing...", pageCount);
            } else if (status.find("404") != string::npos) {
                // Item was deleted on server (RFC 6578 section 3.5)
                deletedHrefs.push_back(href);
            } else if (normalizeHref(href) == bookPath) {
                // iCloud lists the address book itself, with an etag, and answers 400 to any multiget naming it.
            } else {
                auto etag = syncDoc->nodeContentAtXPath(".//D:getetag/text()", node);
                auto vcardData = syncDoc->nodeContentAtXPath(".//carddav:address-data/text()", node);

                if (vcardData != "") {
                    // Have full data (incremental sync response) - process directly
                    bool isGroup = false;
                    auto contact = ingestAddressDataNode(syncDoc, node, isGroup);
                    if (contact) {
                        contact->setBookId(ab->id());
                        if (isGroup) {
                            updatedGroups.push_back(contact);
                        } else {
                            store->save(contact.get());
                        }
                    }
                } else if (etag != "") {
                    // Need to fetch data (initial sync response with etags only)
                    neededHrefs.push_back(href);
                }
            }
        }));

        // Update sync token for next iteration (or final storage)
        if (newSyncToken != "") {
            syncToken = newSyncToken;
        }
    }

    if (pageCount >= maxPages) {
        logger->warn("sync-collection hit max pages limit ({}), sync may be incomplete", maxPages);
    }

    logger->info("sync-collection complete ({} pages) for contacts: {} needed, {} deleted",
                 pageCount, neededHrefs.size(), deletedHrefs.size());

    // Fetch needed items (from initial sync) using multiget in chunks
    bool multigetHadEmptyResponse = false;
    if (!neededHrefs.empty()) {
        std::reverse(neededHrefs.begin(), neededHrefs.end());

        for (auto chunk : MailUtils::chunksOfVector(neededHrefs, 90)) {
            string payload = "";
            for (auto & href : chunk) {
                payload += "<d:href>" + xmlEscape(href) + "</d:href>";
            }

            auto abDoc = performXMLRequest(DAVService::Contacts, ab->url(), "REPORT",
                "<c:addressbook-multiget xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:carddav\">"
                "<d:prop><d:getetag /><c:address-data /></d:prop>" + payload + "</c:addressbook-multiget>");

            // Phase 1: Parse XML and VCard data OUTSIDE the transaction
            vector<ParsedContact> parsed;
            int responsesFound = 0;

            abDoc->evaluateXPath("//D:response", ([&](xmlNodePtr node) {
                responsesFound++;
                auto etag = abDoc->nodeContentAtXPath(".//D:getetag/text()", node);
                auto href = abDoc->nodeContentAtXPath(".//D:href/text()", node);
                auto vcardString = abDoc->nodeContentAtXPath(".//carddav:address-data/text()", node);
                if (vcardString == "") {
                    logger->info("Received addressbook entry {} with an empty body", etag);
                    return;
                }
                auto vcard = make_shared<VCard>(vcardString);
                if (vcard->incomplete()) {
                    logger->info("Unable to decode vcard ({} bytes)", vcardString.size());
                    return;
                }
                string id = vcard->getUniqueId()->getValue();
                if (id == "") id = MailUtils::idForCalendar(account->id(), href);
                string email = vcard->getEmails().front()->getValue();
                string name = vcard->displayName();
                bool isGroup = DAVUtils::isGroupCard(vcard);
                parsed.push_back({id, etag, href, vcardString, email, name, isGroup});
            }));

            if (responsesFound == 0 && !chunk.empty()) {
                logger->warn("Multiget for {} hrefs returned 0 D:response nodes - server response may be malformed or empty", chunk.size());
                multigetHadEmptyResponse = true;
            }

            // Phase 2: DB operations INSIDE a short transaction
            MailStoreTransaction transaction{store, "syncToken:contacts:multiget"};
            for (auto & p : parsed) {
                auto contact = store->find<Contact>(Query().equal("id", p.id));
                if (!contact) {
                    contact = make_shared<Contact>(p.id, account->id(), p.email, CONTACT_MAX_REFS, CARDDAV_SYNC_SOURCE);
                }
                contact->setInfo(json::object({{"vcf", p.vcardString}, {"href", p.href}}));
                contact->setName(p.name);
                contact->setEmail(p.email);
                contact->setEtag(p.etag);
                contact->setBookId(ab->id());
                if (p.isGroup) {
                    contact->setHidden(true);
                    updatedGroups.push_back(contact);
                } else {
                    store->save(contact.get());
                }
            }
            transaction.commit();
        }
    }

    // Delete removed items by href - load all contacts once, then find matches
    if (!deletedHrefs.empty()) {
        MailStoreTransaction transaction{store, "syncToken:contacts:deletions"};

        // Load all contacts from this address book once (href is in JSON data column, can't query directly)
        auto allContacts = store->findAll<Contact>(Query().equal("bookId", ab->id()));

        // Build a set of normalized hrefs for O(1) lookup
        set<string> deletedHrefSet;
        for (auto & href : deletedHrefs) {
            deletedHrefSet.insert(normalizeHref(href));
        }

        // Find and delete matching contacts
        for (auto & c : allContacts) {
            if (c->info().count("href")) {
                string contactHref = normalizeHref(c->info()["href"].get<string>());
                if (deletedHrefSet.count(contactHref)) {
                    // Also delete associated group if exists
                    auto group = store->find<ContactGroup>(Query().equal("id", c->id()));
                    if (group) {
                        store->remove(group.get());
                    }
                    store->remove(c.get());
                }
            }
        }
        transaction.commit();
    }

    // Process groups after all contacts are saved
    for (auto contact : updatedGroups) {
        rebuildContactGroup(contact);
        store->save(contact.get());
    }

    // Store final sync-token for next sync.
    // Do NOT advance the token if the multiget returned 0 D:response nodes for requested hrefs.
    // That indicates a server-side anomaly (empty response), and storing the token would permanently
    // skip those contacts since future incremental syncs would not re-request them.
    if (syncToken != "" && syncToken != ab->syncToken()) {
        if (multigetHadEmptyResponse) {
            logger->warn("Not storing sync-token because multiget returned empty responses - will retry contacts on next sync");
        } else {
            ab->setSyncToken(syncToken);
            store->save(ab.get());
            logger->info("Stored new sync-token for address book");
        }
    }

    return true;
}

void DAVWorker::ingestContactDeletions(shared_ptr<ContactBook> ab, vector<string> deleted) {
    if (deleted.size() == 0) {
        return;
    }
    auto deletionChunks = MailUtils::chunksOfVector(deleted, 100);

    for (auto & deletionChunk : deletionChunks) {
        // Delete the contacts
        vector<string> possibleGroupIds {};
        auto deletedItem = store->findAll<Contact>(Query().equal("bookId", ab->id()).equal("etag", deletionChunk));
        for (auto & e : deletedItem) {
            possibleGroupIds.push_back(e->id());
            store->remove(e.get());
        }
        
        // Because contact groups are built from contacts, we might have a group matching the contact's ID.
        // In that case, retrieve and delete the groups too. (The relations are deleted in afterRemove).
        auto deletedGroups = store->findAll<ContactGroup>(Query().equal("id", possibleGroupIds));
        for (auto & g : deletedGroups) {
            store->remove(g.get());
        }
    }
    deletionChunks.clear();
}

shared_ptr<Contact> DAVWorker::ingestAddressDataNode(shared_ptr<DavXML> doc, xmlNodePtr node, bool & isGroup) {
    auto etag = doc->nodeContentAtXPath(".//D:getetag/text()", node);
    auto href = doc->nodeContentAtXPath(".//D:href/text()", node);
    auto vcardString = doc->nodeContentAtXPath(".//carddav:address-data/text()", node);
    if (vcardString == "") {
        logger->info("Received addressbook entry {} with an empty body", etag);
        return nullptr;
    }
    
    auto vcard = make_shared<VCard>(vcardString);
    if (vcard->incomplete()) {
        logger->info("Unable to decode vcard ({} bytes)", vcardString.size());
        return nullptr;
    }
    string id = vcard->getUniqueId()->getValue();
    if (id == "") id = MailUtils::idForCalendar(account->id(), href);
    string email = vcard->getEmails().front()->getValue();
    string name = vcard->displayName();
    
    auto contact = store->find<Contact>(Query().equal("id", id));
    if (!contact) {
        contact = make_shared<Contact>(id, account->id(), email, CONTACT_MAX_REFS, CARDDAV_SYNC_SOURCE);
    }
    contact->setInfo(json::object({{"vcf", vcardString}, {"href", href}}));
    contact->setName(name);
    contact->setEmail(email);
    contact->setEtag(etag);
    
    isGroup = DAVUtils::isGroupCard(vcard);
    if (isGroup) {
        contact->setHidden(true);
    }
    return contact;
}

void DAVWorker::rebuildContactGroup(shared_ptr<Contact> contact) {
    // Support iCloud's "Contact Groups are just Contacts with a member list field" idea
    // by hiding the contact (so it's still synced via etag) and creating a group for it.
    // Note that we have to tear this down when we unsync the contact.
    auto group = store->find<ContactGroup>(Query().equal("id", contact->id()));
    if (!group) {
        group = make_shared<ContactGroup>(contact->id(), account->id());
    }
    group->setName(contact->name());
    group->setBookId(contact->bookId());
    store->save(group.get());
    
    shared_ptr<VCard> vcard = make_shared<VCard>(contact->info()["vcf"].get<string>());
    if (vcard->incomplete()) {
        return;
    }
    
    vector<string> members;
    
    // vcard4 members
    for (const auto & prop : vcard->getMembers()) {
        string mid = prop->getValue();
        if (mid.find("urn:uuid:") == 0) {
            mid = mid.substr(9);
        }
        members.push_back(mid);
    }
    // vcard3 members / icloud
    for (const auto & prop : vcard->getExtendedProperties()) {
        if (prop->baseName() != X_VCARD3_MEMBER) continue;
        string mid = prop->getValue();
        if (mid.find("urn:uuid:") == 0) {
            mid = mid.substr(9);
        }
        members.push_back(mid);
    }
    
    group->syncMembers(store, members);
}

/*
 Whether the server says this calendar's events may be changed.

 DAV:current-user-privilege-set is optional (RFC 3744 section 5.4). A server that omits it is
 not declaring the calendar read-only, so an absent set counts as writable and the server is
 left to reject the write if it disagrees; refusing locally would make every calendar on such
 a server permanently uneditable. DAV:write is an aggregate, and servers may advertise the
 privileges it contains rather than DAV:write itself, so DAV:write-content, DAV:bind and
 DAV:all each independently mean writable. The client holds one boolean per calendar, so a
 calendar granting write-content without bind (RFC 3744 sections 3.9 and 3.10: existing
 events editable, new ones not) is reported writable and the server refuses the create.

 The lookup is scoped to the propstat carrying a 200 status. A multistatus also carries a
 propstat for the properties the server does not have, with those elements present but empty
 (RFC 4918 section 9.1), and an unscoped match finds that one - reporting every calendar
 read-only on exactly the servers that omit the property.

 @param advertised Set to whether the server supplied the property at all.
*/
static bool calendarIsWritable(shared_ptr<DavXML> doc, xmlNodePtr responseNode, bool & advertised) {
    const string found =
        "./D:propstat[contains(./D:status, '200')]/D:prop/D:current-user-privilege-set";

    advertised = false;
    doc->evaluateXPath(found, ([&](xmlNodePtr) { advertised = true; }), responseNode);
    if (!advertised) {
        return true;
    }

    bool writable = false;
    doc->evaluateXPath(found + "//D:write|" + found + "//D:write-content|" + found +
                           "//D:bind|" + found + "//D:all",
                       ([&](xmlNodePtr) { writable = true; }), responseNode);
    return writable;
}

/*
 Whether this calendar belongs to the account we are syncing, rather than being one somebody
 else has shared with it.

 DAV:owner (RFC 3744 section 5.1) names the principal that owns the collection, which is the
 server's own answer to the question. It matters because the client uses "is this calendar
 mine" to pick which copy of an invitation to write an RSVP onto, and the alternative signal
 - the calendar's display name - is text any sharer chooses. Someone who shares a writable
 calendar named after the recipient's own address would otherwise capture their replies.

 Returns "mine", "other", or "" when the server declines to say. runCalendars() only trusts
 "other" when some calendar on the account came back "mine"; see there.
 */
static string calendarOwnership(shared_ptr<DavXML> doc, xmlNodePtr responseNode,
                                const string & principalPath) {
    if (principalPath.empty()) {
        return "";
    }
    const string ownerPath =
        "./D:propstat[contains(./D:status, '200')]/D:prop/D:owner/D:href/text()";
    string owner = doc->nodeContentAtXPath(ownerPath, responseNode);
    if (owner.empty()) {
        return "";
    }

    // Google names the principal "<calendar-home>/user", one segment below the calPrincipal the
    // Gmail branch builds. Case-folded: principalPath keeps the case the user typed.
    const string normalized = lowercased(normalizeHref(owner));
    const string principal = lowercased(principalPath);
    const bool mine = normalized == principal || normalized == principal + "/user";
    return mine ? "mine" : "other";
}

// The periodic pass and a refresh (sync-calendar) run on separate threads. Overlapping, both would
// find a new calendar missing and insert it, and the second insert's constraint error stops calendar sync.
static mutex calendarPassMtx;

void DAVWorker::runCalendars() {
    lock_guard<mutex> pass(calendarPassMtx);
    // Gmail uses calHost/calPrincipal set in constructor.
    // All other accounts use dynamic discovery (cached after first run).
    string calendarHomeURL = "";

    if (calHost != "") {
        calendarHomeURL = calHost + calPrincipal;
    } else {
        if (!calendarsDiscoveryComplete) {
            forgetDataOfAnotherServer(DAVService::Calendar);
            try {
                logger->info("Performing CalDAV calendar home-set discovery");
                cachedCalendarHomeURL = resolveHomeSetURL(DAVService::Calendar);
                calendarsDiscoveryComplete = true;
            } catch (SyncException & e) {
                if (answeredNotThere(e)) {
                    logger->info("CalDAV not supported by server ({}), skipping calendar sync", e.key);
                    calendarsDiscoveryComplete = true;
                    cachedCalendarHomeURL = "";
                    return;
                }
                if (e.isOffline()) {
                    // Do NOT set calendarsDiscoveryComplete — a transient network failure
                    // should not permanently suppress CalDAV for the process lifetime.
                    // Discovery will be retried on the next sync cycle.
                    logger->info("CalDAV server unreachable during discovery ({}), will retry next cycle", e.key);
                    return;
                }
                throw;
            }
        }
        calendarHomeURL = cachedCalendarHomeURL;
        if (calendarHomeURL == "") return;
    }

    // Fetch the list of calendars from the calendar home-set URL
    // Request calendar metadata: color, description, read-only status, order
    string propfindQuery =
        "<d:propfind xmlns:d=\"DAV:\" xmlns:cs=\"http://calendarserver.org/ns/\" "
        "xmlns:c=\"urn:ietf:params:xml:ns:caldav\" xmlns:ical=\"http://apple.com/ns/ical/\">"
        "<d:prop>"
        "<d:resourcetype />"
        "<d:displayname />"
        "<cs:getctag />"
        "<c:supported-calendar-component-set />"
        "<ical:calendar-color />"
        "<c:calendar-description />"
        "<d:current-user-privilege-set />"
        "<d:owner />"
        "<ical:calendar-order />"
        "</d:prop>"
        "</d:propfind>";

    shared_ptr<DavXML> calendarSetDoc;
    try {
        calendarSetDoc = performXMLRequest(DAVService::Calendar, calendarHomeURL, "PROPFIND", propfindQuery);
    } catch (SyncException & e) {
        // Handle servers that don't support CalDAV. Log the error and skip calendar sync rather than crashing.
        if (answeredNotThere(e)) {
            logger->info("CalDAV not supported by server ({}), skipping calendar sync", e.key);
            return;
        }
        // Handle network errors during discovery (DNS resolution failure, connection refused, etc.)
        // These indicate the CalDAV server is unreachable - skip calendar sync rather than crashing.
        if (e.isOffline()) {
            logger->info("CalDAV server unreachable during discovery ({}), skipping calendar sync", e.key);
            return;
        }
        throw;
    }

    auto local = store->findAllMap<Calendar>(Query().equal("accountId", account->id()), "id");
    // `local` is indexed with operator[] below, which adds an entry for every calendar this pass
    // creates, so the set of calendars held before the pass is taken now.
    set<string> heldBefore {};
    for (auto & pair : local) {
        heldBefore.insert(pair.first);
    }

    // Every response counts as listed, not only those passing the VEVENT filter: a 207 is
    // per-resource (RFC 4918 section 9.1), so an error propstat is not an unlisted calendar.
    // The home collection answers for itself too, and never counts.
    string homePath = normalizeHref(withScheme(calendarHomeURL));
    const string homePrefix = normalizeHref(calPathPrefix);
    if (homePrefix != "" && homePath.rfind(homePrefix + "/", 0) == 0) {
        homePath = homePath.substr(homePrefix.size());   // the hrefs it is compared with lack it
    }
    set<string> listedIds {};
    calendarSetDoc->evaluateXPath("//D:response", ([&](xmlNodePtr node) {
        auto path = calendarSetDoc->nodeContentAtXPath("./D:href/text()", node);
        // Answered for, but positively not a calendar: Nextcloud lists a deleted calendar in the
        // home for 30 days with a resourcetype of <nc:deleted-calendar/> instead.
        bool notACalendar = false;
        calendarSetDoc->evaluateXPath(
            "./D:propstat[contains(D:status, ' 200 ')]/D:prop/D:resourcetype[not(caldav:calendar)]",
            ([&](xmlNodePtr) { notACalendar = true; }), node);
        if (!path.empty() && normalizeHref(path) != homePath && !notACalendar) {
            listedIds.insert(MailUtils::idForCalendar(account->id(), path));
        }
    }));

    // calPrincipal is the Gmail path's principal; cachedCalPrincipalPath the discovered one.
    // Exactly one is ever set.
    const string principalPath = calHost != "" ? normalizeHref(calPrincipal) : cachedCalPrincipalPath;

    // Owners named and none of them ours means the principal is wrong (an alias, or a Workspace
    // address the server echoes as the primary), so ownership stays unknown for the pass.
    const string vevent_calendars =
        "//D:response[./D:propstat/D:prop/caldav:supported-calendar-component-set/caldav:comp[@name='VEVENT']]";
    map<string, string> ownershipByPath {};
    bool anyMine = false;
    bool anyOwnerNamed = false;
    calendarSetDoc->evaluateXPath(vevent_calendars, ([&](xmlNodePtr node) {
        auto path = calendarSetDoc->nodeContentAtXPath("./D:href/text()", node);
        auto ownership = calendarOwnership(calendarSetDoc, node, principalPath);
        ownershipByPath[path] = ownership;
        anyMine = anyMine || ownership == "mine";
        anyOwnerNamed = anyOwnerNamed || !ownership.empty();
    }));
    if (anyOwnerNamed && !anyMine) {
        logger->warn("Server named an owner for every calendar and none is principal '{}'; "
                     "leaving ownership unknown", principalPath);
        ownershipByPath.clear();
    }

    // Filter calendars by supported-calendar-component-set to only sync those with VEVENT.
    // This is the RFC 4791 compliant way to discover event calendars, as opposed to
    // task lists (VTODO) or journal calendars (VJOURNAL). By filtering at discovery time,
    // we ensure our subsequent calendar-query requests with <comp-filter name="VEVENT">
    // will succeed. See comment in runForCalendar() for details on server compatibility
    // issues when comp-filter is omitted.
    // A calendar collection's resourcetype includes C:calendar (RFC 4791 section 4.2). Nextcloud
    // keeps a deleted calendar in the home for 30 days as <nc:deleted-calendar/>, still
    // advertising VEVENT, so the component set alone would bring it back as a live calendar.
    calendarSetDoc->evaluateXPath("//D:response[./D:propstat/D:prop/D:resourcetype/caldav:calendar]"
                                  "[./D:propstat/D:prop/caldav:supported-calendar-component-set/caldav:comp[@name='VEVENT']]", ([&](xmlNodePtr node) {
        // Make a few xpath queries relative to the "D:response" calendar node (using "./")
        // to retrieve the attributes we're interested in.
        auto name = calendarSetDoc->nodeContentAtXPath(".//D:displayname/text()", node);
        // Direct child only: DAV:owner nests an href, and nodeContentAtXPath keeps the last match.
        auto path = calendarSetDoc->nodeContentAtXPath("./D:href/text()", node);
        auto ctag = calendarSetDoc->nodeContentAtXPath(".//cs:getctag/text()", node);
        auto id = MailUtils::idForCalendar(account->id(), path);

        // Extract calendar metadata
        auto color = calendarSetDoc->nodeContentAtXPath(".//ical:calendar-color/text()", node);
        auto description = calendarSetDoc->nodeContentAtXPath(".//caldav:calendar-description/text()", node);
        auto orderStr = calendarSetDoc->nodeContentAtXPath(".//ical:calendar-order/text()", node);

        // Whether a calendar is writable decides whether its UI is interactive, and it comes
        // from a property servers may omit, so the two log lines below record what the server
        // said, on discovery and on change, for when the UI is inert.
        bool advertisedPrivileges = false;
        bool readOnly = !calendarIsWritable(calendarSetDoc, node, advertisedPrivileges);
        auto ownership = ownershipByPath.count(path) ? ownershipByPath[path] : "";

        shared_ptr<Calendar> calendar = local[id];
        bool needsSync = true;
        bool metadataChanged = false;

        // upsert the Calendar object
        if (calendar) {
            // Existing calendar - check if ctag changed
            if (calendar->ctag() == ctag && ctag != "") {
                logger->info("Calendar '{}' unchanged (ctag: {}), skipping sync", name, ctag);
                needsSync = false;
            }
            // Check if metadata changed
            if (calendar->name() != name) {
                calendar->setName(name);
                metadataChanged = true;
            }
            if (color != "" && calendar->color() != color) {
                calendar->setColor(color);
                metadataChanged = true;
            }
            if (calendar->description() != description) {
                calendar->setDescription(description);
                metadataChanged = true;
            }
            if (calendar->readOnly() != readOnly) {
                calendar->setReadOnly(readOnly);
                metadataChanged = true;
                logger->info("Calendar '{}' is now {}", name, readOnly ? "read-only" : "writable");
            }
            // Only overwrite a known answer with another known answer: a server that stops
            // returning DAV:owner shouldn't erase what it told us last time.
            if (!ownership.empty() && calendar->ownership() != ownership) {
                calendar->setOwnership(ownership);
                metadataChanged = true;
            }
            if (!orderStr.empty()) {
                try {
                    int order = std::stoi(orderStr);
                    if (calendar->order() != order) {
                        calendar->setOrder(order);
                        metadataChanged = true;
                    }
                } catch (const std::exception &) {
                    logger->warn("Calendar '{}': ignoring non-numeric calendar-order value '{}'", name, orderStr);
                }
            }
            if (metadataChanged) {
                store->save(calendar.get());
            }
        } else {
            // New calendar
            calendar = make_shared<Calendar>(id, account->id());
            calendar->setPath(path);
            calendar->setName(name);
            if (color != "") {
                calendar->setColor(color);
            }
            calendar->setDescription(description);
            calendar->setReadOnly(readOnly);
            calendar->setOwnership(ownership);
            const char * writability = readOnly ? "read-only"
                                     : advertisedPrivileges ? "writable"
                                     : "writable, server advertises no privilege set";
            logger->info("Discovered calendar '{}' ({})", name, writability);
            if (!orderStr.empty()) {
                try {
                    calendar->setOrder(std::stoi(orderStr));
                } catch (const std::exception &) {
                    logger->warn("Calendar '{}': ignoring non-numeric calendar-order value '{}'", name, orderStr);
                }
            }
            store->save(calendar.get());
        }

        // sync if needed
        if (needsSync) {
            if (ctag != "") {
                logger->info("Syncing calendar '{}' (ctag: {} -> {})", name, calendar->ctag(), ctag);
            } else {
                logger->info("Syncing calendar '{}' (server doesn't provide ctag)", name);
            }

            // Try sync-token first (RFC 6578), fall back to legacy ETag-based sync.
            // This fallback handles servers that don't support sync-collection (Robur, GMX),
            // return errors instead of graceful decline (Zimbra, Posteo), or have unreliable
            // implementations (Synology, DAViCal, Bedework, Nextcloud). See function comments.
            string calURL = (path.find("://") != string::npos) ? path : calendarURLForPath(calendarHomeURL, path);
            bool usedSyncToken = runForCalendarWithSyncToken(id, calURL, calendar);
            if (!usedSyncToken) {
                runForCalendar(id, name, calURL);
            }

            // Update ctag after successful sync
            if (ctag != "" && calendar->ctag() != ctag) {
                calendar->setCtag(ctag);
                store->save(calendar.get());
            }
        }
    }));

    /*
     Drop calendars the server no longer lists, and their events. A calendar deleted or
     unshared on the server otherwise stays in the sidebar indefinitely, and its events stay
     in range queries, counting towards conflicts for a calendar the user cannot see.

     Pruning is only trusted when the listing names at least one calendar already held
     locally. Reaching here means the multistatus parsed, but a listing that matches nothing
     we hold is far more likely a change in how the server spells its hrefs (percent-encoding,
     a trailing slash, an absolute URL, a principal suffix), which changes every id at once,
     than the user removing every calendar; acting on it would erase the account's calendars
     and every event, including ones composed here and not yet written to the server.
     */
    bool listingMatchesLocal = false;
    for (auto & id : heldBefore) {
        if (listedIds.count(id)) {
            listingMatchesLocal = true;
            break;
        }
    }
    if (listingMatchesLocal) {
        for (auto & id : heldBefore) {
            if (listedIds.count(id)) {
                continue;
            }
            auto calendar = local[id];
            size_t removed = store->removeCalendarAndEvents(calendar.get());
            logger->info("Removed calendar '{}' and its {} events; the server no longer lists it",
                         calendar->name(), removed);
        }
    }
}

void DAVWorker::runForCalendar(string calendarId, string name, string url) {
    // Get time range for filtering events (RFC 4791 section 7.8)
    auto range = getCalendarSyncRange();

    // Read before the listing, so storeResource can tell the rows a task writes while it runs.
    // Local: href -> (icsUID, etag) - for comparison and stable ID lookup
    CalendarRowEtags listed {};
    map<string, pair<string, string>> local {};
    {
        auto rows = store->findAll<Event>(Query().equal("calendarId", calendarId));
        listed = etagsByUID(rows);
        for (auto & row : rows) {
            if (row->href() != "") {
                local[normalizeHref(row->href())] = make_pair(row->icsUID(), row->etag());
            }
        }
    }

    // Remote: normalized href -> etag (from server), and the href exactly as the server listed
    // it, which the multiget must send: normalizeHref's decoding is for comparison only.
    map<string, string> remote {};
    map<string, string> remoteListedHref {};
    {
        // Request events within the time range. The server expands recurring events
        // and returns any event where at least one instance falls within the range.
        //
        // IMPORTANT: We always include <c:comp-filter name="VEVENT"> in the query.
        // RFC 4791 permits but doesn't require component type filtering, but many CalDAV
        // server implementations fail when the comp-type is omitted:
        //   - SOGo, Xandikos v0.3+: return empty results
        //   - Nextcloud, Cyrus, Posteo, Robur: throw errors (404, 500, etc.)
        //   - Zimbra, DAViCal, Synology, GMX: inconsistent/fragile behavior
        // The Python caldav library (github.com/python-caldav/caldav) implements a
        // three-search fallback for VEVENT/VTODO/VJOURNAL when comp-type is omitted,
        // but since we only sync VEVENT data, we simply always include the filter
        // to ensure compatibility with all known CalDAV providers.
        //
        // Time-range search provider quirks (documented by python-caldav project):
        // - Radicale and GMX: Fail on open-ended searches. We always provide both
        //   start AND end bounds, so this is handled correctly.
        // - Bedework: May return recurring events whose future instances fall outside
        //   the search interval. We accept these extra results without issue.
        // - SOGo: Has fundamentally broken time-range searches that may return
        //   incorrect results. The sync-token path (runForCalendarWithSyncToken)
        //   uses client-side eventOverlapsRange() validation for new events.
        // - Xandikos: Ignores DURATION properties and treats events as zero-duration.
        //   May affect edge cases for events specified with DURATION instead of DTEND.
        // - We only sync VEVENT components, not VTODO, so todo-related quirks in
        //   Zimbra, DAViCal, Synology, and Xandikos (missing DTSTART handling) do
        //   not apply to this implementation.
        string query =
            "<c:calendar-query xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\">"
            "<d:prop><d:getetag /></d:prop>"
            "<c:filter>"
            "<c:comp-filter name=\"VCALENDAR\">"
            "<c:comp-filter name=\"VEVENT\">"
            "<c:time-range start=\"" + range.startStr + "\" end=\"" + range.endStr + "\"/>"
            "</c:comp-filter>"
            "</c:comp-filter>"
            "</c:filter>"
            "</c:calendar-query>";

        auto eventEtagsDoc = performXMLRequest(DAVService::Calendar, url, "REPORT", query);

        eventEtagsDoc->evaluateXPath("//D:response", ([&](xmlNodePtr node) {
            auto etag = eventEtagsDoc->nodeContentAtXPath(".//D:getetag/text()", node);
            auto href = eventEtagsDoc->nodeContentAtXPath(".//D:href/text()", node);
            string key = normalizeHref(href);
            remote[key] = string(etag.c_str());
            remoteListedHref[key] = href;
        }));
    }

    // Identify new, updated, and deleted events by comparing hrefs
    vector<string> deletedIcsUIDs {};
    vector<string> neededHrefs {};
    for (auto & pair : remote) {
        string href = pair.first;
        string remoteEtag = pair.second;
        auto it = local.find(href);
        if (it == local.end()) {
            // New event - need to fetch
            neededHrefs.push_back(remoteListedHref[href]);
            continue;
        }
        if (it->second.second != remoteEtag) {
            // Updated event - etag changed, need to re-fetch
            neededHrefs.push_back(remoteListedHref[href]);
        }
    }
    for (auto & pair : local) {
        if (remote.count(pair.first) == 0) {
            // Not in server response - either deleted or outside time range
            deletedIcsUIDs.push_back(pair.second.first);
        }
    }

    // Request newest events first
    std::reverse(neededHrefs.begin(), neededHrefs.end());
    if (!deletedIcsUIDs.empty() || !neededHrefs.empty()) {
        logger->info("{} (time range: {} to {})", url, range.startStr, range.endStr);
        logger->info("  remote: {} events in range", remote.size());
        logger->info("   local: {} events", local.size());
        logger->info(" removed: {} (deleted or out of range)", deletedIcsUIDs.size());
        logger->info("  needed: {}", neededHrefs.size());
    }

    // Process deletions in their own short transactions before multiget
    for (auto & deletionChunk : MailUtils::chunksOfVector(deletedIcsUIDs, 100)) {
        MailStoreTransaction transaction{store, "runForCalendar:deletions"};
        auto deletionEvents = store->findAll<Event>(Query().equal("calendarId", calendarId).equal("icsuid", deletionChunk));
        for (auto & e : deletionEvents) {
            store->remove(e.get());
        }
        transaction.commit();
    }

    for (auto chunk : MailUtils::chunksOfVector(neededHrefs, 90)) {
        string payload = "";
        for (auto & href : chunk) {
            payload += "<d:href>" + xmlEscape(href) + "</d:href>";
        }

        // Fetch the data (rate limiting is now handled in performXMLRequest)
        auto icsDoc = performXMLRequest(DAVService::Calendar, url, "REPORT", "<c:calendar-multiget xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\"><d:prop><d:getetag /><c:calendar-data /></d:prop>" + payload + "</c:calendar-multiget>");

        // Parse outside the transaction, then store in a short one
        auto resources = resourcesIn(icsDoc, logger);
        MailStoreTransaction transaction{store, "runForCalendar:insertions"};
        for (auto & resource : resources) {
            storeResource(store, logger, account->id(), calendarId, resource, nullptr, &listed);
        }
        transaction.commit();
    }
}

/*
 * RFC 6578 sync-collection implementation for CalDAV with automatic fallback.
 *
 * PROVIDER QUIRKS (from python-caldav project research):
 * - Robur, GMX: No sync-token support at all
 * - Zimbra, Posteo: Return HTTP errors instead of gracefully declining sync-collection
 * - Bedework: Occasionally returns excess content in sync responses
 * - Synology, DAViCal: Unpredictable/unreliable sync-token behavior
 * - SOGo: Uses time-based tokens with second precision, which can miss rapid changes
 *   within the same second (not a concern for our periodic sync model)
 * - Nextcloud: Historically had bugs with deleted objects in sync reports (fixed in PR #44130)
 *
 * Our approach: Attempt sync-collection first, then fall back to legacy ETag-based sync
 * (runForCalendar) if the server doesn't support it or returns errors. This provides
 * efficient sync for compliant servers (200-500x bandwidth reduction per python-caldav)
 * while maintaining compatibility with all providers.
 *
 * Token expiration is detected via 403/409/410 responses or "valid-sync-token" error,
 * triggering a retry with empty token before falling back to legacy sync.
 */
bool DAVWorker::runForCalendarWithSyncToken(string calendarId, string url, shared_ptr<Calendar> calendar, int retryCount) {
    const int maxRetries = 1; // Allow one retry for token expiration

    string syncToken = calendar->syncToken();
    bool isInitialSync = syncToken.empty();

    // Accumulated data across pagination requests
    vector<string> neededHrefs;
    vector<string> deletedHrefs;
    map<string, pair<string, string>> directData; // href -> (etag, icsData)

    // Read before the listing, so storeResource can tell the rows a task writes while it runs.
    CalendarRowEtags listed = etagsByUID(store->findAll<Event>(Query().equal("calendarId", calendarId)));
    vector<string> keptHrefs; // resources storeResource left alone
    bool deletionLeft = false; // a deletion left alone, which a later pass must list again

    // RFC 6578 pagination: loop until we get all results
    // Server returns 507 status when results are truncated
    bool hasMorePages = true;
    int pageCount = 0;
    const int maxPages = 100; // Safety limit to prevent infinite loops

    while (hasMorePages && pageCount < maxPages) {
        pageCount++;

        // Build sync-collection request per RFC 6578
        string tokenElement = syncToken.empty() ? "<D:sync-token/>" : "<D:sync-token>" + syncToken + "</D:sync-token>";

        // For incremental sync (with token), request full data since changeset is expected to be small
        // For initial sync (empty token), request only etags, then use multiget for data in chunks
        string props = isInitialSync
            ? "<D:getetag/>"
            : "<D:getetag/><C:calendar-data/>";

        string query = "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
            "<D:sync-collection xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\">"
            + tokenElement +
            "<D:sync-level>1</D:sync-level>"
            "<D:prop>" + props + "</D:prop>"
            "</D:sync-collection>";

        shared_ptr<DavXML> syncDoc;
        bool http507Received = false;
        try {
            // RFC 6578 requires Depth: 0 for sync-collection
            syncDoc = performXMLRequest(DAVService::Calendar, url, "REPORT", query, "0");
        } catch (SyncException & e) {
            // Check for HTTP 507 (Insufficient Storage) - some servers return this as HTTP status
            // instead of embedding it in the 207 Multi-Status response per RFC 6578
            if (e.key.find("507") != string::npos) {
                size_t returnedPos = e.debuginfo.find(" RETURNED ");
                if (returnedPos != string::npos) {
                    string responseBody = e.debuginfo.substr(returnedPos + 10);
                    try {
                        syncDoc = make_shared<DavXML>(responseBody, url);
                        http507Received = true;
                        logger->info("Received HTTP 507, parsing truncated response");
                    } catch (...) {
                        logger->warn("Failed to parse HTTP 507 response body");
                    }
                }
            }

            // If we successfully parsed HTTP 507 response, continue processing
            if (syncDoc) {
                // Fall through to normal processing below
            } else if (e.key.find("403") != string::npos ||
                       e.key.find("409") != string::npos ||
                       e.key.find("410") != string::npos ||
                       e.debuginfo.find("valid-sync-token") != string::npos) {
                // Token expiration - retry with empty token if we haven't exceeded retries
                if (syncToken.empty() || retryCount >= maxRetries) {
                    if (retryCount >= maxRetries) {
                        logger->warn("Max retries ({}) exceeded for calendar sync token, falling back to legacy sync", maxRetries);
                    }
                    logger->info("sync-collection not supported or failed, using legacy sync");
                    return false;
                }
                logger->info("Sync token expired for calendar, retrying with full sync (attempt {})", retryCount + 1);
                calendar->setSyncToken("");
                store->save(calendar.get());
                return runForCalendarWithSyncToken(calendarId, url, calendar, retryCount + 1);
            } else {
                // Server doesn't support sync-collection or other error
                logger->info("sync-collection not supported or failed, using legacy sync");
                return false;
            }
        }

        // Extract new sync-token from response
        string newSyncToken = syncDoc->nodeContentAtXPath("//D:sync-token/text()");

        // Check for 507 (Insufficient Storage) status indicating truncated results
        // RFC 6578 section 3.6: server returns 507 when it can't return all results
        // This can come either as HTTP 507 (handled above) or embedded in 207 response
        hasMorePages = http507Received;
        syncDoc->evaluateXPath("//D:response", ([&](xmlNodePtr node) {
            auto href = syncDoc->nodeContentAtXPath(".//D:href/text()", node);
            // RFC 6578 Section 3.5: Deleted resources have <D:status> as DIRECT child of <D:response>
            // (not inside <D:propstat>). Using "./D:status" (direct child) instead of ".//D:status"
            // (any descendant) to avoid misinterpreting propstat-level 404s (property not available)
            // as resource deletions. This fixes sync issues with Google Calendar where moved/created
            // events were incorrectly marked as deleted.
            auto status = syncDoc->nodeContentAtXPath("./D:status/text()", node);

            if (status.find("507") != string::npos) {
                // Truncated response - more pages available (embedded in 207 Multi-Status per RFC 6578)
                hasMorePages = true;
                logger->info("sync-collection page {} truncated (507 in response), continuing...", pageCount);
            } else if (status.find("404") != string::npos) {
                // Item was deleted on server (RFC 6578 section 3.5)
                deletedHrefs.push_back(href);
            } else {
                auto etag = syncDoc->nodeContentAtXPath(".//D:getetag/text()", node);
                auto icsData = syncDoc->nodeContentAtXPath(".//caldav:calendar-data/text()", node);

                if (icsData != "") {
                    // Have full data (incremental sync response)
                    directData[href] = make_pair(etag, icsData);
                } else if (etag != "") {
                    // Need to fetch data (initial sync response with etags only)
                    neededHrefs.push_back(href);
                }
            }
        }));

        // Update sync token for next iteration (or final storage)
        if (newSyncToken != "") {
            syncToken = newSyncToken;
        }
    }

    if (pageCount >= maxPages) {
        logger->warn("sync-collection hit max pages limit ({}), sync may be incomplete", maxPages);
    }

    logger->info("sync-collection complete ({} pages): {} direct, {} needed, {} deleted, token={}",
                 pageCount, directData.size(), neededHrefs.size(), deletedHrefs.size(), syncToken);

    // Some providers (observed: Yahoo CalDAV) never return a <D:sync-token> in their
    // sync-collection response, so calendar->syncToken() is always empty and isInitialSync
    // is always true.
    bool anyChangesFound = !directData.empty() || !neededHrefs.empty() || !deletedHrefs.empty();
    if (!anyChangesFound && syncToken == "") {
        logger->info("sync-collection reported 0 change and no token, falling back to full sync");
        return false;
    }

    // A new event is stored only within our time range, so rows outside it don't accumulate as they change
    auto range = getCalendarSyncRange();

    // Process direct data (from incremental sync with full calendar-data)
    if (!directData.empty()) {
        // Parse outside the transaction, then store in a short one
        vector<ParsedCalResource> resources;
        for (auto & pair : directData) {
            string icsData = pair.second.second;
            auto cal = make_shared<ICalendar>(icsData);
            if (cal->Events.empty()) continue;
            resources.push_back({pair.second.first, pair.first, icsData, cal});
        }

        MailStoreTransaction transaction{store, "syncToken:direct"};
        for (auto & resource : resources) {
            if (!storeResource(store, logger, account->id(), calendarId, resource, &range, &listed)) {
                keptHrefs.push_back(resource.href);
            }
        }
        transaction.commit();
    }

    // Fetch needed items (from initial sync) using multiget in chunks
    if (!neededHrefs.empty()) {
        std::reverse(neededHrefs.begin(), neededHrefs.end());

        for (auto chunk : MailUtils::chunksOfVector(neededHrefs, 90)) {
            string payload = "";
            for (auto & icsHref : chunk) {
                payload += "<d:href>" + xmlEscape(icsHref) + "</d:href>";
            }

            auto icsDoc = performXMLRequest(DAVService::Calendar, url, "REPORT",
                "<c:calendar-multiget xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\">"
                "<d:prop><d:getetag /><c:calendar-data /></d:prop>" + payload + "</c:calendar-multiget>");

            auto resources = resourcesIn(icsDoc, logger);
            MailStoreTransaction transaction{store, "syncToken:multiget"};
            for (auto & resource : resources) {
                if (!storeResource(store, logger, account->id(), calendarId, resource, &range, &listed)) {
                    keptHrefs.push_back(resource.href);
                }
            }
            transaction.commit();
        }
    }

    // Delete removed items
    if (!deletedHrefs.empty()) {
        // Build a set of normalized hrefs for O(1) lookup
        set<string> deletedHrefSet;
        for (auto & href : deletedHrefs) {
            deletedHrefSet.insert(normalizeHref(href));
        }

        // href is in the JSON data column (not directly queryable), so the calendar's rows are scanned
        // for the UIDs deleted, outside the write lock. Those UIDs' rows are judged as they stand in
        // the transaction: a task's read-back during the pass can add an exception row. A UID a task
        // wrote since the listing is left alone, as storeResource leaves it.
        set<string> deletedUIDSet;
        for (auto & e : store->findAll<Event>(Query().equal("calendarId", calendarId))) {
            if (deletedHrefSet.count(normalizeHref(e->href()))) deletedUIDSet.insert(e->icsUID());
        }
        vector<string> deletedUIDs(deletedUIDSet.begin(), deletedUIDSet.end());
        MailStoreTransaction transaction{store, "syncToken:deletions"};
        vector<shared_ptr<Event>> rows;
        for (auto & chunk : MailUtils::chunksOfVector(deletedUIDs, 500)) {
            auto chunkRows = store->findAll<Event>(Query().equal("calendarId", calendarId).equal("icsuid", chunk));
            rows.insert(rows.end(), chunkRows.begin(), chunkRows.end());
        }
        CalendarRowEtags current = etagsByUID(rows);
        auto writtenSinceListing = [&](const string & uid) {
            auto before = listed.count(uid) ? listed.at(uid) : map<string, string>{};
            return current[uid] != before;
        };
        vector<shared_ptr<Event>> eventsToDelete;
        set<string> deletedMasterUIDs;

        for (auto & e : rows) {
            if (!deletedHrefSet.count(normalizeHref(e->href()))) continue;
            if (writtenSinceListing(e->icsUID())) {
                deletionLeft = true;
                continue;
            }
            if (e->recurrenceId().empty()) {
                deletedMasterUIDs.insert(e->icsUID());
            }
            eventsToDelete.push_back(e);
        }

        // Cascade: remove exceptions whose master was deleted
        if (!deletedMasterUIDs.empty()) {
            for (auto & e : rows) {
                if (deletedHrefSet.count(normalizeHref(e->href()))) continue;
                if (!e->recurrenceId().empty() && deletedMasterUIDs.count(e->icsUID())) {
                    eventsToDelete.push_back(e);
                }
            }
        }

        for (auto & e : eventsToDelete) {
            store->remove(e.get());
        }
        transaction.commit();
    }

    // A resource left alone holds a task's write, but the listing's copy can also hold a later change
    // by another client, which the next sync wouldn't list once the token moves past it. Each is read
    // again now, and stored unless a task wrote it again meanwhile; then the token is held instead.
    bool keptAgain = false;
    if (!keptHrefs.empty()) {
        CalendarRowEtags current = etagsByUID(store->findAll<Event>(Query().equal("calendarId", calendarId)));
        string payload = "";
        for (auto & icsHref : keptHrefs) {
            payload += "<d:href>" + xmlEscape(icsHref) + "</d:href>";
        }
        auto icsDoc = performXMLRequest(DAVService::Calendar, url, "REPORT",
            "<c:calendar-multiget xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\">"
            "<d:prop><d:getetag /><c:calendar-data /></d:prop>" + payload + "</c:calendar-multiget>");
        auto resources = resourcesIn(icsDoc, logger);
        MailStoreTransaction transaction{store, "syncToken:kept"};
        for (auto & resource : resources) {
            keptAgain |= !storeResource(store, logger, account->id(), calendarId, resource, &range, &current);
        }
        transaction.commit();
    }

    // Store final sync-token for next sync
    if (keptAgain || deletionLeft) {
        logger->info("Not storing sync-token: a kept event is listed again on the next sync");
    } else if (syncToken != "" && syncToken != calendar->syncToken()) {
        calendar->setSyncToken(syncToken);
        store->save(calendar.get());
        logger->info("Stored new sync-token for calendar");
    }

    return true;
}

// HTTP Protocol Quirk: WWW-Authenticate Header Parsing
// Many servers format WWW-Authenticate headers inconsistently with variations in comma
// placement, case (Basic vs BASIC vs basic), newlines, and parameter formatting. The
// Python caldav library handles this with robust parsing that normalizes headers.
// We bypass this issue entirely by using pre-authentication - we send the Authorization
// header with every request rather than waiting for a 401 challenge and parsing
// WWW-Authenticate. This is more efficient (avoids an extra round-trip) and sidesteps
// all server-specific header formatting quirks.
const string DAVWorker::getAuthorizationHeader(DAVService service) {
    // A login of its own (a NAS or Nextcloud apart from the mail host) goes to the services set to
    // use the entered server, and then the mail password never goes to them.
    const bool entered = service == DAVService::Calendar ? account->DAVCalendar() : account->DAVContacts();
    if (entered && account->DAVPassword() != "") {
        string username = account->DAVUsername() != "" ? account->DAVUsername() : account->IMAPUsername();
        string plain = username + ":" + account->DAVPassword();
        string encoded = MailUtils::toBase64(plain.c_str(), strlen(plain.c_str()));
        return "Authorization: Basic " + encoded;
    }

    if (account->refreshToken() != "") {
        auto parts = SharedXOAuth2TokenManager()->partsForAccount(account);
        return "Authorization: Bearer " + parts.accessToken;
    }

    string plain = account->IMAPUsername() + ":" + account->IMAPPassword();
    string encoded = MailUtils::toBase64(plain.c_str(), strlen(plain.c_str()));
    return "Authorization: Basic " + encoded;
}

shared_ptr<DavXML> DAVWorker::performXMLRequest(DAVService service, string _url, string method, string payload, string depth) {
    // Apply rate limiting delay before making request (RFC 6585/7231 compliance)
    applyRateLimitDelay();

    string url = _url.find("http") != 0 ? "https://" + _url : _url;

    // HTTP Protocol Quirk: HTTP/2 Multiplexing Authentication Failures
    // The Baikal server (specifically the chulka/baikal:nginx Docker image) can fail
    // authentication when HTTP/2 connection multiplexing is enabled, returning 401
    // Unauthorized despite correct credentials. The Python caldav library handles this
    // by disabling multiplexing for Baikal or retrying with HTTP/1.1 on auth failures.
    // Currently, we rely on CURL's default HTTP version negotiation. If Baikal users
    // report persistent 401 errors, consider adding:
    //   curl_easy_setopt(curl_handle, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    // for detected Baikal servers (hostname containing "baikal").

    // Note: fetched before allocating requestData, because an OAuth token refresh can throw.
    string authorization = getAuthorizationHeader(service);
    CurlRequestData *requestData = new CurlRequestData();
    requestData->headers = curl_slist_append(requestData->headers, authorization.c_str());
    requestData->headers = curl_slist_append(requestData->headers, "Prefer: return-minimal");
    requestData->headers = curl_slist_append(requestData->headers, "Content-Type: application/xml; charset=utf-8");
    // Note: Do NOT set Accept: text/vcard here. WebDAV REPORT/PROPFIND responses are always
    // XML (207 Multi-Status). Setting Accept: text/vcard confuses some servers into returning
    // raw vCard text or an empty multistatus instead of the expected XML response. The vCard
    // format preference for embedded carddav:address-data should be set via XML request body
    // attributes, not via the HTTP Accept header.
    string depthHeader = "Depth: " + depth;
    requestData->headers = curl_slist_append(requestData->headers, depthHeader.c_str());

    CURL * curl_handle = CreateCurlHandle();
    const char * payloadChars = payload.c_str();
    curl_easy_setopt(curl_handle, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl_handle, CURLOPT_CONNECTTIMEOUT, 40);
    curl_easy_setopt(curl_handle, CURLOPT_CUSTOMREQUEST, method.c_str());
    curl_easy_setopt(curl_handle, CURLOPT_HTTPHEADER, requestData->headers);
    curl_easy_setopt(curl_handle, CURLOPT_POSTFIELDS, payloadChars);
    curl_easy_setopt(curl_handle, CURLOPT_PRIVATE, requestData);

    // Capture response headers for Retry-After extraction
    capturedHeaders.clear();
    curl_easy_setopt(curl_handle, CURLOPT_HEADERFUNCTION, headerCallback);

    try {
        string result = PerformRequest(curl_handle);
        CleanupCurlRequest(curl_handle);
        recordRequestSuccess();
        return make_shared<DavXML>(result, url);
    } catch (const SyncException& e) {
        // Check if this is a rate limit response (429 or 503)
        // The exception key format is "Invalid Response Code: XXX"
        if (e.key.find("429") != string::npos || e.key.find("503") != string::npos) {
            int httpCode = (e.key.find("429") != string::npos) ? 429 : 503;
            string retryAfter = HTTPHeaderValue(capturedHeaders, "Retry-After");
            recordRateLimitResponse(httpCode, retryAfter);
        }
        throw;
    }
}

string DAVWorker::performVCardRequest(string _url, string method, string vcard, ETAG existingEtag) {
    string url = _url.find("http") != 0 ? "https://" + _url : _url;
    
    // Note: fetched before allocating requestData, because an OAuth token refresh can throw.
    string authorization = getAuthorizationHeader(DAVService::Contacts);
    CurlRequestData *requestData = new CurlRequestData();
    requestData->headers = curl_slist_append(requestData->headers, authorization.c_str());
    requestData->headers = curl_slist_append(requestData->headers, "Content-Type: text/vcard; charset=utf-8");
    requestData->headers = curl_slist_append(requestData->headers, "Accept: text/vcard; version=4.0");
    if (existingEtag != "") {
        string etagHeader = "If-Match: " + existingEtag;
        requestData->headers = curl_slist_append(requestData->headers, etagHeader.c_str());
    }

    CURL * curl_handle = CreateCurlHandle();
    const char * payloadChars = vcard.c_str();
    curl_easy_setopt(curl_handle, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl_handle, CURLOPT_CONNECTTIMEOUT, 40);
    curl_easy_setopt(curl_handle, CURLOPT_CUSTOMREQUEST, method.c_str());
    curl_easy_setopt(curl_handle, CURLOPT_HTTPHEADER, requestData->headers);
    curl_easy_setopt(curl_handle, CURLOPT_POSTFIELDS, payloadChars);
    curl_easy_setopt(curl_handle, CURLOPT_PRIVATE, requestData);
    
    if (MailUtils::isVerboseLoggingEnabled()) {
        logger->info("{}: {} {}", _url, vcard, existingEtag);
    } else {
        logger->info("{}: {} bytes etag:{}", _url, vcard.size(), existingEtag);
    }
    string result = PerformRequest(curl_handle);
    CleanupCurlRequest(curl_handle);
    return result;
}

string DAVWorker::performICSRequest(string _url, string method, string icsData, ETAG existingEtag) {
    string url = _url.find("http") != 0 ? "https://" + _url : _url;

    // Note: fetched before allocating requestData, because an OAuth token refresh can throw.
    string authorization = getAuthorizationHeader(DAVService::Calendar);
    CurlRequestData *requestData = new CurlRequestData();
    requestData->headers = curl_slist_append(requestData->headers, authorization.c_str());
    requestData->headers = curl_slist_append(requestData->headers, "Content-Type: text/calendar; charset=utf-8");

    if (existingEtag != "") {
        // For updates, use If-Match to ensure we don't overwrite concurrent changes
        string etagHeader = "If-Match: " + existingEtag;
        requestData->headers = curl_slist_append(requestData->headers, etagHeader.c_str());
    }

    CURL * curl_handle = CreateCurlHandle();
    const char * payloadChars = icsData.c_str();
    curl_easy_setopt(curl_handle, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl_handle, CURLOPT_CONNECTTIMEOUT, 40);
    curl_easy_setopt(curl_handle, CURLOPT_CUSTOMREQUEST, method.c_str());
    curl_easy_setopt(curl_handle, CURLOPT_HTTPHEADER, requestData->headers);
    curl_easy_setopt(curl_handle, CURLOPT_POSTFIELDS, payloadChars);
    curl_easy_setopt(curl_handle, CURLOPT_PRIVATE, requestData);

    // The ICS body carries the event's title, attendees and description, so it only goes to
    // the log when the user has explicitly turned on verbose logging to debug a sync problem.
    if (MailUtils::isVerboseLoggingEnabled()) {
        logger->info("performICSRequest: {} {} etag:{}, data: {}", method, _url, existingEtag, icsData);
    } else {
        logger->info("performICSRequest: {} {} etag:{}, {} bytes", method, _url, existingEtag, icsData.size());
    }
    string result = PerformRequest(curl_handle);
    CleanupCurlRequest(curl_handle);
    return result;
}

// Reads the resource at `href` and stores it in the rows of its UID, as a sync would. Returns
// false when the server returned no copy of it.
bool DAVWorker::storeServerCopy(const string & calendarId, const string & calendarUrl, const string & href) {
    auto icsDoc = performXMLRequest(DAVService::Calendar, calendarUrl, "REPORT",
        "<c:calendar-multiget xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\">"
        "<d:prop><d:getetag /><c:calendar-data /></d:prop>"
        "<d:href>" + xmlEscape(href) + "</d:href>"
        "</c:calendar-multiget>");
    auto resources = resourcesIn(icsDoc, logger);
    MailStoreTransaction transaction{store, "storeServerCopy"};
    for (auto & resource : resources) {
        storeResource(store, logger, account->id(), calendarId, resource, nullptr, nullptr);
        logger->info("- Stored the server's copy of {} (etag {})", href, resource.etag);
    }
    transaction.commit();
    return !resources.empty();
}

// Each ATTENDEE's PARTSTAT, keyed by occurrence (its RECURRENCE-ID, "" for the series) and address.
static map<string, string> answersIn(const string & ics) {
    map<string, string> answers;
    for (const auto & vevent : GraphICS::veventsOf(ics)) {
        string occurrence = vevent.property("RECURRENCE-ID").value;
        for (const auto & property : vevent.properties) {
            if (property.name != "ATTENDEE") continue;
            string partstat = lowercased(property.param("PARTSTAT"));
            answers[occurrence + " " + lowercased(property.calAddress())] = partstat == "" ? "needs-action" : partstat;
        }
    }
    return answers;
}

// Whether `stored` puts one of `ownAddresses` back at NEEDS-ACTION where `written` answered. Other
// attendees are left out: a scheduling server can answer for them, as a room auto-accepts.
static bool ownAnswerReset(const string & written, const string & stored, const set<string> & ownAddresses) {
    set<string> own;
    for (const auto & address : ownAddresses) own.insert(lowercased(address));
    auto storedAnswers = answersIn(stored);
    for (const auto & [key, partstat] : answersIn(written)) {
        if (!own.count(key.substr(key.find(' ') + 1)) || partstat == "needs-action") continue;
        auto it = storedAnswers.find(key);
        if (it != storedAnswers.end() && it->second == "needs-action") return true;
    }
    return false;
}

// Whether a request failed with a refusal that holds on retry: a 4xx other than 408 (timeout) and
// 429 (rate limit). A network error or a 5xx says nothing about whether the server took the write.
static bool refusedByServer(const SyncException & e) {
    const string prefix = "Invalid Response Code: ";
    if (e.key.rfind(prefix, 0) != 0) return false;
    int status = atoi(e.key.c_str() + prefix.size());
    return status >= 400 && status < 500 && status != 408 && status != 429;
}

// A resource (calendar id and UID, which name one resource: RFC 4791 section 4.1) -> the etag of the
// copy our last write to it left. Not keyed by URL: a server can spell the href it stores differently
// from the one a new event was PUT to (iCloud returns "@" as "%40").
static mutex ownWritesMtx;
static map<string, string> ownWrites;

static string resourceKey(shared_ptr<Event> event) {
    return event->calendarId() + " " + event->icsUID();
}

static void recordOwnWrite(shared_ptr<Event> event, const string & etag) {
    lock_guard<mutex> lock(ownWritesMtx);
    ownWrites[resourceKey(event)] = etag;
}

static bool isOwnWrite(shared_ptr<Event> event, const string & etag) {
    lock_guard<mutex> lock(ownWritesMtx);
    auto it = ownWrites.find(resourceKey(event));
    return it != ownWrites.end() && it->second == etag;
}

/*
 Gmail keeps an emailed invitation that the account's "Add invitations to my calendar" setting holds
 back as a hidden private copy. CalDAV neither lists it nor takes a new resource with its UID (a 400
 with an empty DAV:error, measured November 2026); only the Calendar API's showHiddenInvitations finds
 it. Answering it there, as Gmail's own RSVP buttons do, puts it on the calendar. The client has
 emailed its REPLY already, so Google is asked not to send one too. Returns whether a copy took the
 answer `icsData` gives us.
*/
bool DAVWorker::answerHiddenInvitation(shared_ptr<Calendar> calendar, shared_ptr<Event> event, const string & icsData, const set<string> & ownAddresses) {
    if (account->provider() != "gmail") return false;

    // The series' answer, given to every copy Google returns. An invitation to one occurrence has none
    // and keeps the refusal: answering its copies here would answer the whole series.
    auto answers = answersIn(icsData);
    string status;
    for (const auto & address : ownAddresses) {
        auto it = answers.find(" " + lowercased(address));
        if (it != answers.end() && (it->second == "accepted" || it->second == "tentative")) status = it->second;
    }
    if (status == "") return false;

    // A Google calendar's CalDAV path is /caldav/v2/<calendar id, percent-encoded>/events/.
    const string prefix = "/caldav/v2/";
    string path = calendar->path();
    string calendarId = path.substr(prefix.size(), path.find('/', prefix.size()) - prefix.size());
    string eventsUrl = "https://www.googleapis.com/calendar/v3/calendars/" + calendarId + "/events";

    bool answered = false;
    try {
        string authorization = "Bearer " + SharedXOAuth2TokenManager()->partsForAccount(account).accessToken;
        json found = PerformJSONRequest(CreateJSONRequest(eventsUrl + "?showHiddenInvitations=true&iCalUID=" + URLEscape(event->icsUID()), "GET", authorization));
        for (auto & item : found["items"]) {
            json attendees = item["attendees"];
            bool invited = false;
            for (auto & attendee : attendees) {
                if (attendee.value("self", false)) {
                    attendee["responseStatus"] = status;
                    invited = true;
                }
            }
            if (!invited) continue;
            string patch = json{{"attendees", attendees}}.dump();
            PerformJSONRequest(CreateJSONRequest(eventsUrl + "/" + item["id"].get<string>() + "?sendUpdates=none", "PATCH", authorization, patch.c_str()));
            answered = true;
        }
    } catch (std::exception & ex) {
        logger->warn("-X Could not answer a hidden invitation for {}: {}", event->icsUID(), ex.what());
    }
    if (answered) {
        logger->info("- Answered the hidden invitation for {} through the Calendar API ({})", event->icsUID(), status);
    }
    return answered;
}

/*
 Writes `icsData`, the edit a task made on the server copy with etag `baseEtag`. A PUT replaces the
 whole resource, so it goes over that copy or over one our own earlier write left (the second of two
 quick edits is made on the first, before the first's read-back). Any other copy holds a change the
 edit was not made on, as when a sync stores an organizer's update between the task's phases, and the
 write is refused as an etag-conflict rather than put over it.
*/
void DAVWorker::writeAndResyncEvent(shared_ptr<Event> event, const string & icsData, const string & baseEtag, const set<string> & ownAddresses) {
    // 1. Find the calendar to get its URL
    auto calendar = store->find<Calendar>(Query().equal("id", event->calendarId()));
    if (!calendar) {
        throw SyncException("no-calendar", "Calendar not found for event syncback", false);
    }

    string calendarUrl = resolvedCalendarURL(calendar->path());
    string href = event->href();
    string existingEtag = event->etag();

    // 2. Determine the href for the event
    if (href == "") {
        // No href stored — new event, or legacy event synced before hrefs were recorded.
        href = hrefForNewEvent(calendar->path(), event);
    }

    string fullUrl = calendarURLForPath(calendarUrl, href);
    if (existingEtag != baseEtag && !isOwnWrite(event, existingEtag)) {
        logger->info("- {} changed on the server since the edit was made (etag {}, now {})", href, baseEtag, existingEtag);
        throw SyncException("etag-conflict", "Event was modified by another client. Please refresh and try again.", false);
    }

    // 3. Perform PUT request (create or update)
    try {
        performICSRequest(fullUrl, "PUT", icsData, existingEtag);
    } catch (SyncException & e) {
        bool refusedNewEvent = refusedByServer(e) && event->href() == "" && existingEtag == "";
        if (!refusedNewEvent || !answerHiddenInvitation(calendar, event, icsData, ownAddresses)) {
            // The rows still hold the edit the server refused, and a refusal leaves the calendar's ctag
            // unchanged, so no sync would replace them. They take the server's copy back; when the server
            // refused a new event, rows it never held are removed, which no sync would do. Rows with an
            // href or etag came from the server: a new occurrence row can join a series held at an href
            // other than the one tried. A new event that failed for another reason keeps its rows.
            try {
                bool held = storeServerCopy(event->calendarId(), calendarUrl, href);
                if (!held && refusedNewEvent) {
                    MailStoreTransaction transaction{store, "writeAndResyncEvent"};
                    for (auto & row : store->findAll<Event>(Query().equal("calendarId", event->calendarId()).equal("icsuid", event->icsUID()))) {
                        if (row->href() == "" && row->etag() == "") store->remove(row.get());
                    }
                    transaction.commit();
                }
            } catch (std::exception & ex) {
                logger->warn("-X Could not read event {} back: {}", href, ex.what());
            }
            if (e.key.find("412") != string::npos) {
                // Precondition failed - etag conflict, throw a more descriptive error
                throw SyncException("etag-conflict", "Event was modified by another client. Please refresh and try again.", false);
            }
            throw;
        }
    }

    // 4. Read back the server's version (with its new etag) into every row of the series, so the
    // exceptions this write added or dropped show without waiting for the next sync.
    if (!storeServerCopy(event->calendarId(), calendarUrl, href)) {
        logger->warn("Event syncback: received empty response from server");
        return;
    }
    auto stored = store->find<Event>(Query().equal("id", event->id()));

    // 5. Yahoo stores a new resource with every ATTENDEE at NEEDS-ACTION whatever the PUT said, and
    // keeps an answer only when it is written over the stored resource (measured October 2026;
    // SCHEDULE-AGENT=CLIENT, METHOD and STATUS make no difference). A created copy that lost our
    // answer is written once more over the copy the server holds. The event exists either way, so a
    // failure here loses only the answer and the task still succeeds.
    if (existingEtag == "" && stored && ownAnswerReset(icsData, stored->icsData(), ownAddresses)) {
        logger->info("- {} reset the answer it was created with; writing it again", href);
        try {
            performICSRequest(fullUrl, "PUT", icsData, stored->etag());
            storeServerCopy(event->calendarId(), calendarUrl, href);
            stored = store->find<Event>(Query().equal("id", event->id()));
        } catch (std::exception & ex) {
            logger->warn("-X Could not write the answer to {} again: {}", href, ex.what());
        }
    }
    if (stored) {
        recordOwnWrite(event, stored->etag());
    }
    logger->info("Event syncback complete.");
}

void DAVWorker::deleteEvent(shared_ptr<Event> event) {
    // 1. Find the calendar to get its URL
    auto calendar = store->find<Calendar>(Query().equal("id", event->calendarId()));
    if (!calendar) {
        throw SyncException("no-calendar", "Calendar not found for event deletion", false);
    }

    string href = event->href();

    // 2. If no href stored, reconstruct the one writeAndResyncEvent would have used.
    if (href == "") {
        href = hrefForNewEvent(calendar->path(), event);
    }

    // 3. A series and its RECURRENCE-ID exceptions share one resource, so a DELETE here takes
    // the whole series; one occurrence is removed by a PUT that adds an EXDATE instead.
    if (!event->recurrenceId().empty()) {
        size_t vevents = 0;
        ICalendar resource(event->icsData());
        for (auto & vevent : resource.Events) {
            if (vevent->UID == event->icsUID()) vevents++;
        }
        // Sibling rows too, in case ingestion skipped a VEVENT (one with no DTSTART).
        auto siblings = store->findAll<Event>(
            Query().equal("calendarId", event->calendarId()).equal("icsuid", event->icsUID()));
        if (vevents > 1 || siblings.size() > 1) {
            throw SyncException("shared-resource",
                                "Cannot delete a single occurrence by removing its calendar "
                                "resource; the rest of the series shares it",
                                false);
        }
    }

    string calendarUrl = resolvedCalendarURL(calendar->path());
    string fullUrl = calendarURLForPath(calendarUrl, href);

    // 4. Perform DELETE request with If-Match header if we have an etag
    string existingEtag = event->etag();
    performICSRequest(fullUrl, "DELETE", "", existingEtag);

    // 5. Remove from local database, only now that the server has accepted
    store->remove(event.get());
    logger->info("Event deleted successfully: {}", href);
}

