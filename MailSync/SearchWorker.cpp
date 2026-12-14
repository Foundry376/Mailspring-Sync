//
//  SearchWorker.cpp
//  MailSync
//
//  Copyright © 2026 Foundry 376. All rights reserved.
//
//  Use of this file is subject to the terms and conditions defined
//  in 'LICENSE.md', which is part of the Mailspring-Sync package.
//

#include "SearchWorker.hpp"
#include "DeltaStream.hpp"
#include "MailUtils.hpp"
#include "SyncException.hpp"
#include "XOAuth2TokenManager.hpp"
#include "constants.h"
#include "Message.hpp"

#include <algorithm>
#include <chrono>
#include <map>

#define SEARCH_DEFAULT_LIMIT 1000
#define SEARCH_IDLE_DISCONNECT_SEC 300
#define SEARCH_LOGIN_BACKOFF_SEC 30
#define SEARCH_UID_BATCH 500
#define SEARCH_FETCH_BATCH_MESSAGES 20
#define SEARCH_FETCH_BATCH_BYTES (20 * 1024 * 1024)
#define SEARCH_FETCH_MAX_MESSAGE_BYTES (25 * 1024 * 1024)

static int positiveSetting(const char * env, int fallback) {
    int value = atoi(MailUtils::getEnvUTF8(env).c_str());
    return value > 0 ? value : fallback;
}

static int idleDisconnectSeconds() {
    static const int seconds = positiveSetting("SEARCH_IDLE_DISCONNECT", SEARCH_IDLE_DISCONNECT_SEC);
    return seconds;
}

// Yahoo rate-limits logins (`NO [LIMIT] LOGIN Rate limit hit`, live 2026-10-25), and each
// search would otherwise try again at once. 30 s is the sync workers' own minimum wait after
// a rejected login (LOGIN_REJECTED_MIN_WAIT).
static int loginBackoffSeconds() {
    static const int seconds = positiveSetting("SEARCH_LOGIN_BACKOFF", SEARCH_LOGIN_BACKOFF_SEC);
    return seconds;
}

// The fetch knobs are overridable so a scenario can drive several batches through a
// handful of messages.
static size_t fetchBatchMessages() {
    static const size_t n = positiveSetting("SEARCH_FETCH_BATCH_MESSAGES", SEARCH_FETCH_BATCH_MESSAGES);
    return n;
}

static size_t fetchBatchBytes() {
    static const size_t n = positiveSetting("SEARCH_FETCH_BATCH_BYTES", SEARCH_FETCH_BATCH_BYTES);
    return n;
}

static size_t fetchMaxMessageBytes() {
    static const size_t n = positiveSetting("SEARCH_FETCH_MAX_MESSAGE_BYTES", SEARCH_FETCH_MAX_MESSAGE_BYTES);
    return n;
}

static bool isControl(unsigned char c) {
    return c < 0x20 || c == 0x7F;
}

static String * criteriaString(const json & criteria, size_t index) {
    if (criteria.size() <= index || !criteria[index].is_string() || criteria[index].get<string>() == "") {
        throw std::invalid_argument("search criteria " + criteria.dump() + " needs a non-empty string");
    }
    string term = criteria[index].get<string>();
    // LITERAL- servers accept non-synchronizing literals of at most 4096 bytes (RFC 7888).
    if (term.size() > 1024) {
        throw std::invalid_argument("search term is longer than 1024 bytes");
    }
    // libetpan sends an ASCII term as a quoted string and escapes only `"` and `\`
    // (mailimap_quoted_char_send), so a CR LF inside one would end the SEARCH line and run
    // the rest as a second command. RFC 3501 keeps CR and LF out of quoted strings.
    if (any_of(term.begin(), term.end(), [](char c) { return isControl((unsigned char)c); })) {
        throw std::invalid_argument("search term holds a control character");
    }
    return AS_MCSTR(term);
}

// A header name is always sent as a quoted string (mailimap_header_fld_name_send), so it
// is held to RFC 5322's field-name: printable ASCII other than ':'.
static String * headerFieldName(const json & criteria, size_t index) {
    if (criteria.size() <= index || !criteria[index].is_string()) {
        throw std::invalid_argument("search criteria " + criteria.dump() + " needs a header name");
    }
    string name = criteria[index].get<string>();
    bool fieldName = !name.empty() && all_of(name.begin(), name.end(), [](unsigned char c) {
        return c >= 33 && c <= 126 && c != ':';
    });
    if (!fieldName) {
        throw std::invalid_argument("search header name is not an RFC 5322 field name");
    }
    return criteriaString(criteria, index);
}

static time_t criteriaDate(const json & criteria) {
    String * str = criteriaString(criteria, 1);
    int y = 0, m = 0, d = 0;
    // A field sscanf could not read stays 0, which the range checks reject.
    (void)sscanf(str->UTF8Characters(), "%4d-%2d-%2d", &y, &m, &d);
    if (m < 1 || m > 12 || d < 1 || d > 31) {
        throw std::invalid_argument("search date " + criteria.dump() + " is not YYYY-MM-DD");
    }
    // mailcore formats the IMAP date with localtime_r, so local noon names the same day
    // in every zone.
    struct tm tm = {};
    tm.tm_year = y - 1900;
    tm.tm_mon = m - 1;
    tm.tm_mday = d;
    tm.tm_hour = 12;
    tm.tm_isdst = -1;
    return mktime(&tm);
}

SearchWorker::SearchWorker(shared_ptr<Account> account) :
    account(account),
    store(nullptr),
    processor(nullptr),
    session(IMAPSession()),
    logger(spdlog::get("logger"))
{
}

SearchWorker::~SearchWorker() {
    delete processor;
    delete store;
}

string SearchWorker::searchIdOf(const json & packet) {
    // A non-string searchId reads as missing: json::value would throw, and the listen
    // thread's catch aborts the process over one malformed request.
    if (!packet.contains("searchId") || !packet["searchId"].is_string()) {
        return "";
    }
    return packet["searchId"].get<string>();
}

void SearchWorker::enqueue(json request) {
    if (searchIdOf(request) == "") {
        logger->warn("Search request without a searchId ignored");
        return;
    }
    string replaced;
    {
        std::unique_lock<std::mutex> lck(requestMtx);
        if (hasPending) {
            replaced = searchIdOf(pending);
        }
        generation++;
        pending = request;
        hasPending = true;
        requestCv.notify_one();
    }
    // A request replaced before the worker took it never runs, so it is answered here.
    if (replaced != "") {
        emitSuperseded(replaced);
    }
}

void SearchWorker::cancel(string searchId) {
    bool wasPending = false;
    {
        std::unique_lock<std::mutex> lck(requestMtx);
        if (hasPending && searchIdOf(pending) == searchId) {
            hasPending = false;
            wasPending = true;
        }
        if (activeSearchId == searchId) {
            generation++;
        }
    }
    if (wasPending) {
        emitSuperseded(searchId);
    }
}

bool SearchWorker::superseded(uint64_t gen) {
    return generation.load() != gen;
}

// Ends the active search and says whether a cancel or newer request got in first. Under
// requestMtx, so a cancel either lands before this and the search ends as superseded, or
// finds no active search and reports nothing: one terminal result either way. Every
// terminal result goes through here first, the early superseded exits included, so the
// active search never outlives its done.
bool SearchWorker::finish(uint64_t gen) {
    std::unique_lock<std::mutex> lck(requestMtx);
    activeSearchId = "";
    return superseded(gen);
}

void SearchWorker::run() {
    // MailStore is bound to the thread that creates it.
    store = new MailStore();
    processor = new MailProcessor(account, store);

    while (true) {
        json request;
        uint64_t gen;
        {
            std::unique_lock<std::mutex> lck(requestMtx);
            bool woke = requestCv.wait_for(lck, chrono::seconds(idleDisconnectSeconds()), [&] { return hasPending; });
            if (!woke) {
                lck.unlock();
                if (connected) {
                    // Connections count against per-account limits (Gmail: 15 email
                    // clients at a time), so an idle search connection is given back.
                    logger->info("Search connection idle, disconnecting");
                    disconnect();
                }
                continue;
            }
            request = pending;
            hasPending = false;
            gen = generation.load();
            activeSearchId = searchIdOf(request);
        }

        string searchId = activeSearchId;

        AutoreleasePool pool;
        try {
            perform(request, gen);
        } catch (SyncException & ex) {
            logger->error("Search {} failed: {}", searchId, ex.toJSON().dump());
            emitFailure(searchId, gen, ex.key);
        } catch (std::exception & ex) {
            logger->error("Search {} failed: {}", searchId, ex.what());
            emitFailure(searchId, gen, ex.what());
        }
    }
}

void SearchWorker::connect() {
    time_t sinceRejected = time(0) - loginRejectedAt;
    if (sinceRejected < loginBackoffSeconds()) {
        logger->warn("Search skipped: login rejected {}s ago, retrying after {}s", sinceRejected, loginBackoffSeconds());
        throw SyncException(ErrorCode::ErrorAuthentication, "search login backoff");
    }

    // For XOAuth2 accounts this may refresh the access token over HTTP.
    MailUtils::configureSessionForAccount(session, account);

    ErrorCode err = ErrorCode::ErrorNone;
    session.connectIfNeeded(&err);
    if (err != ErrorCode::ErrorNone) {
        throw SyncException(err, "search connectIfNeeded");
    }
    session.loginIfNeeded(&err);
    if (err != ErrorCode::ErrorNone) {
        if (err == ErrorCode::ErrorAuthentication) {
            loginRejectedAt = time(0);
            logger->warn("Search login rejected, not retrying for {}s", loginBackoffSeconds());
            // The sync workers fetch a fresh token after a rejection too (#163).
            if (account->refreshToken() != "") {
                SharedXOAuth2TokenManager()->invalidateTokenForAccount(account);
            }
        }
        disconnect();
        throw SyncException(err, "search loginIfNeeded");
    }
    connected = true;
}

void SearchWorker::disconnect() {
    session.disconnect();
    connected = false;
}

// After a parse error mailcore marks the session to log in again implicitly at the next
// command (MCIMAPSession.cpp, fetchMessagesRawByUID), past connect()'s backoff and token
// refresh. Dropping it here sends the next command through connect() instead.
void SearchWorker::disconnectAfterParseError(ErrorCode err) {
    if (err == ErrorCode::ErrorParse) {
        disconnect();
    }
}

// mailcore sends no SELECT for the folder already selected, and Dovecot brings a selected
// view up to date only at the end of a command, so a SEARCH there misses mail that arrived
// since this session's last command. A NOOP first syncs the view, as Thunderbird does before
// searching a selected folder (nsImapProtocol::FindAppendedMessageUid).
IndexSet * SearchWorker::searchFolder(shared_ptr<Folder> folder, IMAPSearchExpression * expression, ErrorCode * err) {
    String * selected = session.currentFolder();
    if (selected != NULL && selected->caseInsensitiveCompare(AS_MCSTR(folder->path())) == 0) {
        session.noop(err);
        if (*err != ErrorCode::ErrorNone) {
            return NULL;
        }
    }
    return session.search(AS_MCSTR(folder->path()), expression, err);
}

void SearchWorker::perform(const json & request, uint64_t gen) {
    string searchId = request["searchId"].get<string>();
    size_t limit = SEARCH_DEFAULT_LIMIT;
    if (request.count("limit")) {
        if (!request["limit"].is_number_unsigned() || request["limit"].get<size_t>() == 0) {
            throw std::invalid_argument("search limit must be a positive integer");
        }
        limit = request["limit"].get<size_t>();
    }
    string gmailRaw = request.value("gmailRaw", "");
    // Bodies are downloaded only when the client asks: a client that sends no fetchLimit
    // gets the matched threads alone, as before.
    size_t fetchLimit = 0;
    if (request.count("fetchLimit")) {
        if (!request["fetchLimit"].is_number_unsigned()) {
            throw std::invalid_argument("search fetchLimit must be a non-negative integer");
        }
        fetchLimit = request["fetchLimit"].get<size_t>();
    }

    auto connectStarted = chrono::steady_clock::now();
    connect();
    logger->info("Search {}: connected in {}ms", searchId, chrono::duration_cast<chrono::milliseconds>(chrono::steady_clock::now() - connectStarted).count());
    bool gmail = session.storedCapabilities()->containsIndex(IMAPCapabilityGmail);
    // Fastmail's Cyrus reads its Xapian index only under FUZZY (imapd.conf search_fuzzy_always)
    // and scans every message otherwise. Gated on the provider because Cyrus advertises
    // SEARCH=FUZZY with no index configured, and FUZZY then matches nothing (Cyrus 3.6, 2026-10-22).
    bool fuzzy = account->provider() == "fastmail" && session.supportsFuzzySearch();

    IMAPSearchExpression * expression = nullptr;
    if (gmail && gmailRaw != "") {
        expression = IMAPSearchExpression::searchGmailRaw(criteriaString({"gmailRaw", gmailRaw}, 1));
    } else {
        expression = expressionForCriteria(request.at("criteria"));
        // libetpan's SEARCH cannot send a synchronizing literal, the only standard way to send
        // a non-ASCII term to a server without LITERAL+, LITERAL- or XAPPLELITERAL (RFC 3501 4.3).
        string terms = request["criteria"].dump();
        bool ascii = all_of(terms.begin(), terms.end(), [](char c) { return (unsigned char)c < 0x80; });
        if (!ascii && !session.acceptsNonSynchronizingLiterals()) {
            throw std::invalid_argument("non-ASCII search terms need a server that accepts non-synchronizing literals");
        }
        if (fuzzy) {
            expression = IMAPSearchExpression::searchFuzzy(expression);
        }
    }

    vector<shared_ptr<Folder>> folders = foldersToSearch(request, gmail);
    set<string> searchedFolderIds;
    for (auto & folder : folders) {
        searchedFolderIds.insert(folder->id());
    }
    // The query itself stays out of the log: logs travel with crash reports.
    logger->info("Search {}: {} folder(s), {}", searchId, folders.size(), (gmail && gmailRaw != "") ? "X-GM-RAW" : fuzzy ? "FUZZY criteria" : "criteria");

    SearchResults results;
    json errors = json::array();
    FetchProgress progress;

    // A failed SEARCH is retried once per search on a fresh connection: a BAD can leave the
    // stream out of step with the server (Yahoo). A failure after that ends the search, since
    // the query is the same in every folder (Office 365 refuses non-ASCII in all of them).
    bool reconnected = false;
    for (auto & folder : folders) {
        if (superseded(gen)) {
            finish(gen);
            emitSuperseded(searchId);
            return;
        }
        // Not mailcore's implicit login, which skips the login backoff and token refresh.
        if (!connected) {
            connect();
        }

        auto started = chrono::steady_clock::now();
        ErrorCode err = ErrorCode::ErrorNone;
        IndexSet * uids = searchFolder(folder, expression, &err);
        // The SELECT failed: a folder deleted or renamed since the last folder sync.
        if (err == ErrorCode::ErrorNonExistantFolder) {
            logger->warn("Search {} in {} failed: {}", searchId, folder->path(), ErrorCodeToTypeMap[err]);
            errors.push_back({{"folderId", folder->id()}, {"error", ErrorCodeToTypeMap[err]}});
            continue;
        }
        if (err != ErrorCode::ErrorNone && !reconnected) {
            logger->info("Search {} in {} failed: {}, retrying on a fresh connection", searchId, folder->path(), ErrorCodeToTypeMap[err]);
            reconnected = true;
            disconnect();
            connect();
            err = ErrorCode::ErrorNone;
            uids = searchFolder(folder, expression, &err);
        }
        if (err != ErrorCode::ErrorNone) {
            disconnect();
            if (err == ErrorCode::ErrorConnection) {
                throw SyncException(err, "search " + folder->path());
            }
            logger->warn("Search {} in {} failed: {}, not searching further folders", searchId, folder->path(), ErrorCodeToTypeMap[err]);
            errors.push_back({{"folderId", folder->id()}, {"error", ErrorCodeToTypeMap[err]}});
            break;
        }

        auto searched = chrono::steady_clock::now();
        collectLocalMessages(folder->id(), uids, results);
        logger->info("Search {} in {}: {} match(es), server {}ms, local {}ms", searchId, folder->path(), uids->count(),
            chrono::duration_cast<chrono::milliseconds>(searched - started).count(),
            chrono::duration_cast<chrono::milliseconds>(chrono::steady_clock::now() - searched).count());
        // A cancel or newer request that arrived during this folder's SEARCH ends the
        // search here, so a cancelled search never reports its matches.
        if (superseded(gen)) {
            finish(gen);
            emitSuperseded(searchId);
            return;
        }
        emit(resultJSON(searchId, results, limit, errors, "searching", progress, false));
    }

    if (superseded(gen)) {
        finish(gen);
        emitSuperseded(searchId);
        return;
    }
    if (fetchLimit > 0) {
        vector<SearchMatch> candidates = candidatesToFetch(results, fetchLimit, progress);
        logger->info("Search {}: {} candidate(s), {} stored, {} to fetch", searchId, progress.candidates, progress.fetched, candidates.size());
        emit(resultJSON(searchId, results, limit, errors, "fetching", progress, false));
        fetchCandidates(searchId, gen, candidates, results, limit, errors, progress, searchedFolderIds);
        if (superseded(gen)) {
            finish(gen);
            emitSuperseded(searchId);
            return;
        }
    }
    if (finish(gen)) {
        emitSuperseded(searchId);
        return;
    }
    emit(resultJSON(searchId, results, limit, errors, "done", progress, true));
}

/*
 The newest `fetchLimit` matched messages, one entry per message (a message in several
 folders is fetched from the first copy the search found), in the order they are fetched in.
 Those whose body is already stored count as fetched at once; the rest are returned for
 downloading. A MessageBody row with no value is a reservation another worker made, or a
 fetch that failed: the search fetches it anyway, since REPLACE INTO leaves one row either way.
 */
vector<SearchMatch> SearchWorker::candidatesToFetch(SearchResults & results, size_t fetchLimit, FetchProgress & progress) {
    stable_sort(results.matches.begin(), results.matches.end(), [](const SearchMatch & a, const SearchMatch & b) {
        return a.date > b.date;
    });
    vector<SearchMatch> candidates;
    set<string> seen;
    for (auto & match : results.matches) {
        if (candidates.size() >= fetchLimit) {
            break;
        }
        if (seen.insert(match.messageId).second) {
            candidates.push_back(match);
        }
    }
    progress.candidates = candidates.size();

    set<string> stored;
    for (size_t start = 0; start < candidates.size(); start += SEARCH_UID_BATCH) {
        size_t end = min(start + SEARCH_UID_BATCH, candidates.size());
        SQLite::Statement query(store->db(), "SELECT id FROM MessageBody WHERE value IS NOT NULL AND id IN (" + MailUtils::qmarks(end - start) + ")");
        for (size_t i = start; i < end; i++) {
            query.bind((int)(1 + i - start), candidates[i].messageId);
        }
        while (query.executeStep()) {
            stored.insert(query.getColumn(0).getString());
        }
    }
    vector<SearchMatch> toFetch;
    for (auto & candidate : candidates) {
        if (stored.count(candidate.messageId)) {
            progress.fetched++;
        } else {
            toFetch.push_back(candidate);
        }
    }
    return toFetch;
}

/*
 Downloads the candidates' bodies newest first, a window at a time: the next candidates up to
 the batch message and byte limits, grouped by folder into one UID FETCH per folder. The client
 sees rows only when progress is emitted, once per window, so the order inside a window does not
 matter; windows still arrive newest first, and the number of fetches is bounded by the folders
 in each window rather than by how their dates interleave. A folder is sized (RFC822.SIZE, for
 all of its candidates) the first time a window reaches it, which sizes the windows and finds
 messages over the limit before any of its bodies is transferred. Bodies are stored through
 MailProcessor::retrievedMessageBody, the path the sync workers use: the body, its attachments
 and the search index land exactly as if the user had opened the thread.
 */
void SearchWorker::fetchCandidates(string searchId, uint64_t gen, vector<SearchMatch> candidates, SearchResults & results,
                                   size_t limit, json & errors, FetchProgress & progress, const set<string> & searchedFolderIds) {
    // A dropped connection is reconnected once per search; a second drop fails the search.
    bool reconnected = false;

    // Folder id -> the folder and its candidates' sizes; a null folder is one that is gone
    // locally or whose sizing failed, and its candidates are skipped.
    map<string, pair<shared_ptr<Folder>, map<uint32_t, uint32_t>>> sized;

    auto sizeFolder = [&](const string & folderId) {
        auto & entry = sized[folderId];
        entry.first = store->find<Folder>(Query().equal("id", folderId));
        if (entry.first == nullptr) {
            return;
        }
        AutoreleasePool pool;
        String path(AS_MCSTR(entry.first->path()));
        IndexSet * all = IndexSet::indexSet();
        for (auto & candidate : candidates) {
            if (candidate.folderId == folderId) {
                all->addIndex(candidate.uid);
            }
        }
        ErrorCode err = ErrorCode::ErrorNone;
        if (!connected) {
            connect();
        }
        Array * headers = session.fetchMessagesByUID(&path, IMAPMessagesRequestKindSize, all, nullptr, &err);
        if (err == ErrorCode::ErrorConnection && !reconnected) {
            logger->info("Search {}: connection lost sizing {}, reconnecting", searchId, entry.first->path());
            reconnected = true;
            disconnect();
            connect();
            err = ErrorCode::ErrorNone;
            headers = session.fetchMessagesByUID(&path, IMAPMessagesRequestKindSize, all, nullptr, &err);
        }
        if (err == ErrorCode::ErrorConnection) {
            disconnect();
            throw SyncException(err, "search fetch sizes " + entry.first->path());
        }
        if (err != ErrorCode::ErrorNone || headers == nullptr) {
            logger->warn("Search {}: sizing {} failed: {}, skipping its {} candidate(s)", searchId, entry.first->path(), ErrorCodeToTypeMap[err], all->count());
            disconnectAfterParseError(err);
            errors.push_back({{"folderId", entry.first->id()}, {"error", ErrorCodeToTypeMap[err]}});
            entry.first = nullptr;
            return;
        }
        for (unsigned int i = 0; i < headers->count(); i++) {
            IMAPMessage * header = (IMAPMessage *)headers->objectAtIndex(i);
            entry.second[header->uid()] = header->size();
        }
    };

    // One UID FETCH for a window's candidates in one folder.
    auto fetchFromFolder = [&](Folder & folder, vector<SearchMatch> & batch, map<uint32_t, uint32_t> & sizes) {
        AutoreleasePool pool;
        String path(AS_MCSTR(folder.path()));
        size_t batchBytes = 0;
        IndexSet * uids = IndexSet::indexSet();
        for (auto & match : batch) {
            uids->addIndex(match.uid);
            batchBytes += sizes.count(match.uid) ? sizes[match.uid] : 0;
        }
        auto started = chrono::steady_clock::now();
        ErrorCode err = ErrorCode::ErrorNone;
        if (!connected) {
            connect();
        }
        HashMap * raw = session.fetchMessagesRawByUID(&path, uids, nullptr, &err);
        if (err == ErrorCode::ErrorConnection && !reconnected) {
            logger->info("Search {}: connection lost fetching from {}, reconnecting", searchId, folder.path());
            reconnected = true;
            disconnect();
            connect();
            err = ErrorCode::ErrorNone;
            raw = session.fetchMessagesRawByUID(&path, uids, nullptr, &err);
        }
        if (err == ErrorCode::ErrorConnection) {
            disconnect();
            throw SyncException(err, "search fetch " + folder.path());
        }
        if (err != ErrorCode::ErrorNone || raw == nullptr) {
            // A NO, a BAD or a parse error. After a BAD the stream may be out of step with the
            // server (Yahoo): the batch is retried one message at a time on a fresh connection,
            // the search's one reconnect, so one message the server refuses or libetpan cannot
            // parse costs only itself. A batch that fails after that reconnect is skipped.
            logger->warn("Search {}: fetching {} message(s) from {} failed: {}", searchId, batch.size(), folder.path(), ErrorCodeToTypeMap[err]);
            if (reconnected) {
                errors.push_back({{"folderId", folder.id()}, {"error", ErrorCodeToTypeMap[err]}});
                progress.skipped += batch.size();
                disconnectAfterParseError(err);
            } else {
                reconnected = true;
                disconnect();
                logger->info("Search {}: retrying {} message(s) from {} one at a time on a fresh connection", searchId, batch.size(), folder.path());
                bool skippedAlone = false;
                for (auto & match : batch) {
                    if (superseded(gen)) {
                        return;
                    }
                    if (!connected) {
                        connect();
                    }
                    ErrorCode one = ErrorCode::ErrorNone;
                    HashMap * single = session.fetchMessagesRawByUID(&path, IndexSet::indexSetWithIndex(match.uid), nullptr, &one);
                    if (one == ErrorCode::ErrorConnection) {
                        disconnect();
                        throw SyncException(one, "search fetch " + folder.path());
                    }
                    if (one != ErrorCode::ErrorNone || single == nullptr) {
                        logger->warn("Search {}: fetching message {} ({} UID {}) alone failed: {}, skipped", searchId, match.messageId, folder.path(), match.uid, ErrorCodeToTypeMap[one]);
                        progress.skipped++;
                        skippedAlone = true;
                        disconnectAfterParseError(one);
                        continue;
                    }
                    Data * data = (Data *)single->objectForKey(Value::valueWithUnsignedIntValue(match.uid));
                    if (data ? storeFetchedBody(match, data) : fetchFromAnotherCopy(match, searchedFolderIds)) {
                        progress.fetched++;
                    } else {
                        progress.skipped++;
                    }
                }
                // The folder is an error only if the retry still lost a message to the server.
                if (skippedAlone) {
                    errors.push_back({{"folderId", folder.id()}, {"error", ErrorCodeToTypeMap[err]}});
                }
            }
        } else {
            for (auto & match : batch) {
                Data * data = (Data *)raw->objectForKey(Value::valueWithUnsignedIntValue(match.uid));
                // A UID the server left out was expunged since the last scan; the message
                // may still have a copy elsewhere.
                bool stored = data ? storeFetchedBody(match, data) : fetchFromAnotherCopy(match, searchedFolderIds);
                if (stored) {
                    progress.fetched++;
                } else {
                    progress.skipped++;
                }
            }
        }
        logger->info("Search {}: fetched {} message(s) ({} bytes) from {} in {}ms, {} of {} stored", searchId, batch.size(), batchBytes, folder.path(),
            chrono::duration_cast<chrono::milliseconds>(chrono::steady_clock::now() - started).count(), progress.fetched, progress.candidates);
    };

    size_t next = 0;
    while (next < candidates.size()) {
        vector<SearchMatch> window;
        size_t windowBytes = 0;
        for (; next < candidates.size(); next++) {
            if (superseded(gen)) {
                return;
            }
            // Before sizing: a window already full by count never sizes the next window's folder.
            if (window.size() >= fetchBatchMessages()) {
                break;
            }
            auto & match = candidates[next];
            if (!sized.count(match.folderId)) {
                sizeFolder(match.folderId);
            }
            auto & entry = sized[match.folderId];
            if (entry.first == nullptr) {
                progress.skipped++;
                continue;
            }
            // A UID the size fetch left out is gone from the server; it rides along in the
            // window, where the body fetch leaves it out too and its other copies are tried.
            uint32_t bytes = entry.second.count(match.uid) ? entry.second[match.uid] : 0;
            if (bytes > fetchMaxMessageBytes()) {
                logger->info("Search {}: message {} is {} bytes, over the {} byte limit, skipped", searchId, match.messageId, bytes, fetchMaxMessageBytes());
                progress.skipped++;
                continue;
            }
            if (!window.empty() && windowBytes + bytes > fetchBatchBytes()) {
                break;
            }
            window.push_back(match);
            windowBytes += bytes;
        }

        // Folders in the order of their newest candidate in the window.
        vector<string> folderOrder;
        map<string, vector<SearchMatch>> byFolder;
        for (auto & match : window) {
            if (!byFolder.count(match.folderId)) {
                folderOrder.push_back(match.folderId);
            }
            byFolder[match.folderId].push_back(match);
        }
        for (auto & folderId : folderOrder) {
            if (superseded(gen)) {
                return;
            }
            fetchFromFolder(*sized[folderId].first, byFolder[folderId], sized[folderId].second);
        }
        emit(resultJSON(searchId, results, limit, errors, "fetching", progress, false));
    }
}

bool SearchWorker::storeFetchedBody(const SearchMatch & match, Data * data) {
    auto message = store->find<Message>(Query().equal("id", match.messageId));
    if (message == nullptr) {
        logger->info("Search: message {} was removed before its body was stored", match.messageId);
        return false;
    }
    MessageParser * parser = MessageParser::messageParserWithData(data);
    if (parser == nullptr) {
        logger->error("Search: MessageParser::messageParserWithData returned null for message {} ({} UID {})", match.messageId, match.folderId, match.uid);
        return false;
    }
    processor->retrievedMessageBody(message.get(), parser);
    return true;
}

/*
 The copy the search found is gone from the server, and the foreground connection, which
 saw the expunge, has already dropped that placement: fetch whichever copies remain, one at
 a time, the way SyncWorker::syncMessageBody does. A copy in Spam or Trash is fetched only
 when the search named that folder: the search bar leaves both out, so a candidate found
 only there could never be shown, and the server may purge the copy at any time.
 */
bool SearchWorker::fetchFromAnotherCopy(const SearchMatch & match, const set<string> & searchedFolderIds) {
    auto message = store->find<Message>(Query().equal("id", match.messageId));
    if (message == nullptr) {
        return false;
    }
    bool leftInSpamOrTrash = false;
    for (auto & copy : store->fetchableCopiesOfMessage(*message, nullptr)) {
        const string role = copy.folder->role();
        if ((role == "spam" || role == "trash") && !searchedFolderIds.count(copy.folder->id())) {
            leftInSpamOrTrash = true;
            continue;
        }
        AutoreleasePool pool;
        ErrorCode err = ErrorCode::ErrorNone;
        String path(AS_MCSTR(copy.folder->path()));
        if (!connected) {
            connect();
        }
        Data * data = session.fetchMessageByUID(&path, copy.uid, nullptr, &err);
        if (err == ErrorCode::ErrorConnection) {
            disconnect();
            throw SyncException(err, "search fetch copy " + copy.folder->path());
        }
        if (err != ErrorCode::ErrorNone || data == nullptr) {
            disconnectAfterParseError(err);
            continue;
        }
        return storeFetchedBody(match, data);
    }
    if (leftInSpamOrTrash) {
        logger->info("Search: the only copies of message {} are in Spam or Trash", match.messageId);
    } else {
        logger->info("Search: no copy of message {} could be fetched", match.messageId);
    }
    return false;
}

json SearchWorker::resultJSON(string searchId, SearchResults & results, size_t limit, const json & errors,
                              string phase, const FetchProgress & progress, bool done) {
    // The newest `limit` threads by message date, the order the thread list shows them in,
    // whichever folder each match came from.
    stable_sort(results.matches.begin(), results.matches.end(), [](const SearchMatch & a, const SearchMatch & b) {
        return a.date > b.date;
    });
    vector<string> threadIds;
    set<string> keptThreads;
    for (auto & match : results.matches) {
        if (threadIds.size() < limit && keptThreads.insert(match.threadId).second) {
            threadIds.push_back(match.threadId);
        }
    }
    return {{"id", searchId}, {"accountId", account->id()}, {"done", done}, {"phase", phase}, {"threadIds", threadIds}, {"errors", errors},
            {"candidates", progress.candidates}, {"fetched", progress.fetched}, {"skipped", progress.skipped}};
}

vector<shared_ptr<Folder>> SearchWorker::foldersToSearch(const json & request, bool gmail) {
    auto all = store->findAll<Folder>(Query().equal("accountId", account->id()));

    if (request.count("folderIds")) {
        set<string> wanted;
        for (auto & id : request["folderIds"]) {
            wanted.insert(id.get<string>());
        }
        vector<shared_ptr<Folder>> result;
        for (auto & folder : all) {
            if (wanted.count(folder->id())) {
                result.push_back(folder);
            }
        }
        return result;
    }

    // Every folder but Spam and Trash, which Gmail's search also leaves out unless asked
    // for in:anywhere, and but a duplicate \All view, whose messages are found in their own
    // folders. On Gmail that leaves All Mail alone: labels are views of it.
    vector<shared_ptr<Folder>> result;
    for (auto & folder : all) {
        if (folder->role() != "spam" && folder->role() != "trash" && !MailUtils::isDuplicateAllMail(account.get(), folder.get(), gmail)) {
            result.push_back(folder);
        }
    }
    return result;
}

void SearchWorker::collectLocalMessages(string folderId, IndexSet * uids, SearchResults & results) {
    vector<uint32_t> all;
    for (int ii = 0; ii < uids->rangesCount(); ii++) {
        uint64_t left = RangeLeftBound(uids->allRanges()[ii]);
        uint64_t right = RangeRightBound(uids->allRanges()[ii]);
        for (uint64_t uid = left; uid <= right; uid++) {
            all.push_back((uint32_t)uid);
        }
    }

    for (size_t start = 0; start < all.size(); start += SEARCH_UID_BATCH) {
        size_t end = min(start + SEARCH_UID_BATCH, all.size());
        string placeholders = "";
        for (size_t i = start; i < end; i++) {
            placeholders += (i == start) ? "?" : ",?";
        }
        SQLite::Statement query(store->db(),
            "SELECT Message.threadId, Message.date, Message.id, MessageFolder.remoteUID FROM MessageFolder "
            "INNER JOIN Message ON Message.id = MessageFolder.messageId "
            "WHERE MessageFolder.accountId = ? AND MessageFolder.folderId = ? AND MessageFolder.remoteUID IN (" + placeholders + ")");
        query.bind(1, account->id());
        query.bind(2, folderId);
        for (size_t i = start; i < end; i++) {
            query.bind((int)(3 + i - start), (long long)all[i]);
        }
        while (query.executeStep()) {
            results.matches.push_back({query.getColumn(0).getString(), query.getColumn(1).getDouble(), query.getColumn(2).getString(), folderId, (uint32_t)query.getColumn(3).getInt64()});
        }
    }
}

void SearchWorker::emitFailure(string searchId, uint64_t gen, string error) {
    // A search cancelled or superseded before it failed is one the client has left: it
    // ends as superseded, not with the failure.
    if (finish(gen)) {
        emitSuperseded(searchId);
        return;
    }
    emit({{"id", searchId}, {"accountId", account->id()}, {"done", true}, {"error", error}});
}

void SearchWorker::emitSuperseded(string searchId) {
    logger->info("Search {} superseded", searchId);
    emit({{"id", searchId}, {"accountId", account->id()}, {"done", true}, {"error", "superseded"}});
}

void SearchWorker::emit(const json & result) {
    SharedDeltaStream()->sendSearchResult(result);
}

IMAPSearchExpression * SearchWorker::expressionForCriteria(const json & criteria) {
    if (!criteria.is_array() || criteria.empty() || !criteria[0].is_string()) {
        throw std::invalid_argument("search criteria " + criteria.dump() + " is not [op, ...]");
    }
    string op = criteria[0].get<string>();

    if (op == "and" || op == "or") {
        if (criteria.size() < 2) {
            throw std::invalid_argument("search " + op + " needs at least one operand");
        }
        IMAPSearchExpression * result = expressionForCriteria(criteria[1]);
        for (size_t i = 2; i < criteria.size(); i++) {
            IMAPSearchExpression * next = expressionForCriteria(criteria[i]);
            result = (op == "and") ? IMAPSearchExpression::searchAnd(result, next) : IMAPSearchExpression::searchOr(result, next);
        }
        return result;
    }
    if (op == "not") {
        if (criteria.size() != 2) {
            throw std::invalid_argument("search not takes one operand");
        }
        return IMAPSearchExpression::searchNot(expressionForCriteria(criteria[1]));
    }
    if (op == "all") return IMAPSearchExpression::searchAll();
    if (op == "from") return IMAPSearchExpression::searchFrom(criteriaString(criteria, 1));
    if (op == "to") return IMAPSearchExpression::searchTo(criteriaString(criteria, 1));
    if (op == "cc") return IMAPSearchExpression::searchCc(criteriaString(criteria, 1));
    if (op == "bcc") return IMAPSearchExpression::searchBcc(criteriaString(criteria, 1));
    if (op == "subject") return IMAPSearchExpression::searchSubject(criteriaString(criteria, 1));
    if (op == "text") return IMAPSearchExpression::searchContent(criteriaString(criteria, 1));
    if (op == "body") return IMAPSearchExpression::searchBody(criteriaString(criteria, 1));
    if (op == "header") return IMAPSearchExpression::searchHeader(headerFieldName(criteria, 1), criteriaString(criteria, 2));
    if (op == "unread") return IMAPSearchExpression::searchUnread();
    if (op == "read") return IMAPSearchExpression::searchRead();
    if (op == "flagged") return IMAPSearchExpression::searchFlagged();
    if (op == "unflagged") return IMAPSearchExpression::searchUnflagged();
    // SINCE and BEFORE compare the server's internal (received) date, the date the client's
    // local search and thread list sort by; SENTSINCE would read the sender's Date header.
    if (op == "since") return IMAPSearchExpression::searchSinceReceivedDate(criteriaDate(criteria));
    if (op == "before") return IMAPSearchExpression::searchBeforeReceivedDate(criteriaDate(criteria));
    if (op == "larger" || op == "smaller") {
        if (criteria.size() != 2 || !criteria[1].is_number_unsigned()) {
            throw std::invalid_argument("search " + op + " takes a byte count");
        }
        uint32_t size = criteria[1].get<uint32_t>();
        return (op == "larger") ? IMAPSearchExpression::searchSizeLarger(size) : IMAPSearchExpression::searchSizeSmaller(size);
    }
    throw std::invalid_argument("unknown search criteria " + op);
}
