//
//  main.cpp
//  MailSync
//
//  Created by Ben Gotow on 6/15/17.
//  Copyright © 2017 Foundry 376. All rights reserved.
//
//  Use of this file is subject to the terms and conditions defined
//  in 'LICENSE.md', which is part of the Mailspring-Sync package.
//

#include <atomic>
#include <fstream>
#include <iostream>
#include <string>
#include <time.h>
#include <signal.h>
#define SPDLOG_WCHAR_FILENAMES true
#define _TIMESPEC_DEFINED true
#include <pthread.h>
#include <sqlite3.h>

#include <MailCore/MailCore.h>
#include <SQLiteCpp/SQLiteCpp.h>
#include <StanfordCPPLib/exceptions.h>
#include <curl/curl.h>
#include "json.hpp"
#include "spdlog/spdlog.h"
#include "optionparser.h"
#include "exceptions.h"

#include "Account.hpp"
#include "Identity.hpp"
#include "MailUtils.hpp"
#include "MailStore.hpp"
#include "DeltaStream.hpp"
#include "SyncWorker.hpp"
#include "MetadataWorker.hpp"
#include "MetadataExpirationWorker.hpp"
#include "DAVWorker.hpp"
#include "GoogleContactsWorker.hpp"
#include "MicrosoftCalendarWorker.hpp"
#include "MicrosoftContactsWorker.hpp"
#include "SearchWorker.hpp"
#include "SyncException.hpp"
#include "Task.hpp"
#include "TaskProcessor.hpp"
#include "NetworkRequestUtils.hpp"
#include "XOAuth2TokenManager.hpp"
#include "ThreadUtils.h"
#include "constants.h"
#include "SPDLogExtensions.hpp"
#include "date.h"

#if defined(__linux__)
#include "MailspringDynamicTidy.h"
#endif

#ifdef _WIN32
#include <windows.h>
#endif

using namespace nlohmann;
using option::Option;
using option::Descriptor;
using option::Parser;
using option::Stats;
using option::ArgStatus;

shared_ptr<SyncWorker> bgWorker = nullptr;
shared_ptr<SyncWorker> fgWorker = nullptr;
shared_ptr<DAVWorker> davWorker = nullptr;
shared_ptr<GoogleContactsWorker> contactsWorker = nullptr;
shared_ptr<MicrosoftCalendarWorker> microsoftCalendarWorker = nullptr;
shared_ptr<MicrosoftContactsWorker> microsoftContactsWorker = nullptr;
shared_ptr<SearchWorker> searchWorker = nullptr;

shared_ptr<MetadataWorker> metadataWorker = nullptr;
shared_ptr<MetadataExpirationWorker> metadataExpirationWorker = nullptr;

std::atomic<bool> bgWorkerShouldMarkAll{true};

// Whether ICU reads the zone files shipped beside the binary (see useShippedZoneFiles).
static bool shippedZoneFiles = false;

static string zoneDataDescription() {
    return SystemTimeZone::DataVersion() + (shippedZoneFiles ? " (shipped)" : " (platform's own)");
}

std::thread * fgThread = nullptr;
std::thread * bgThread = nullptr;
std::thread * calContactsThread = nullptr;
std::thread * metadataThread = nullptr;
std::thread * metadataExpirationThread = nullptr;


class AccumulatorLogger : public ConnectionLogger {
public:
    string accumulated = "";
    
    void log(string str) {
        accumulated = accumulated + str;
    }

    void log(void * sender, ConnectionLogType logType, Data * buffer) {
        // Private entries are AUTH commands and credential payloads.
        if (buffer && logType != ConnectionLogTypeSentPrivate) {
            accumulated = accumulated + buffer->stringWithCharset("UTF-8")->UTF8Characters();
        }
    }
};

AccumulatorLogger alogger {};

void MCLogToAccumulatorLog(const char * user,
    const char * filename,
    unsigned int line,
    int dumpStack,
    const char * format, ...)
{
    va_list argp;
    va_start(argp, format);
    char buffer [5000];
    if (vsnprintf(buffer, 4999, format, argp) > 0) {
        alogger.log(buffer);
        alogger.log("\r\n");
    }

    va_end(argp);
}

struct CArg: public option::Arg
{
    static ArgStatus Required(const Option& option, bool)
    {
        return option.arg == 0 ? option::ARG_ILLEGAL : option::ARG_OK;
    }
    static ArgStatus Optional(const Option& option, bool)
    {
        return option.arg == 0 ? option::ARG_IGNORE : option::ARG_OK;
    }
    static ArgStatus Empty(const Option& option, bool)
    {
        return (option.arg == 0 || option.arg[0] == 0) ? option::ARG_OK : option::ARG_IGNORE;
    }
};

// Important do not change these without updating result code 2 check below
#define USAGE_STRING "USAGE: CONFIG_DIR_PATH=/path IDENTITY_SERVER=https://id.getmailspring.com mailsync [options]\n\nOptions:"
#define USAGE_IDENTITY "  --identity, -i  \tRequired: Mailspring Identity JSON with credentials."

enum  optionIndex { UNKNOWN, HELP, IDENTITY, ACCOUNT, MODE, ORPHAN, VERBOSE, MANUAL_ATTACHMENT_DOWNLOADS };
const option::Descriptor usage[] =
{
    {UNKNOWN, 0,"" , "",        CArg::None,      USAGE_STRING },
    {HELP,    0,"" , "help",    CArg::None,      "  --help  \tPrint usage and exit." },
    {IDENTITY,0,"a", "identity",CArg::Optional,  USAGE_IDENTITY },
    {ACCOUNT, 0,"a", "account", CArg::Optional,  "  --account, -a  \tRequired: Account JSON with credentials." },
    {MODE,    0,"m", "mode",    CArg::Required,  "  --mode, -m  \tRequired: sync, test, reset, calendar, migrate, or install-check." },
    {ORPHAN,  0,"o", "orphan",  CArg::None,      "  --orphan, -o  \tOptional: allow the process to run without a parent bound to stdin." },
    {VERBOSE, 0,"v", "verbose", CArg::None,      "  --verbose, -v  \tOptional: log all IMAP and SMTP traffic for debugging purposes." },
    {MANUAL_ATTACHMENT_DOWNLOADS, 0, "", "manual-attachment-downloads", CArg::None, "  --manual-attachment-downloads  \tOptional: body fetches skip ordinary attachment payloads; they download when requested." },
    {0,0,0,0,0,0}
};

// Outlook.com intermittently answers AUTHENTICATE with NO for a valid XOAuth2 token: the
// other worker's login with the same token can succeed a second earlier (forum thread 14606).
// A rejected login is retried after each of these delays, with a fresh token for OAuth
// accounts; the next rejection exits, and the client decides whether to relaunch.
static const vector<int> LOGIN_REJECTED_RETRY_DELAYS { 30, 120 };

// Rejections this far apart count as separate episodes. Counted by time rather than reset on
// success because a wake makes the foreground worker return before it logs in.
static const time_t LOGIN_REJECTED_EPISODE_GAP = 10 * 60;

// A wake ends a retry wait early, since the network may be back, but not this soon after the
// rejection. The client wakes every account on resume, on the `online` event and when another
// account reconnects, and a burst of wakes would otherwise use up the attempts in seconds.
static const int LOGIN_REJECTED_MIN_WAIT = 30;

// Gmail refuses a login while the account has too many IMAP connections open, those of other mail
// apps included. That is no verdict on the credentials, and exiting would only have the client
// relaunch mailsync into the same refusal a second later.
static const int TOO_MANY_CONNECTIONS_RETRY_DELAY = 120;

struct LoginRejections {
    size_t count = 0;
    time_t last = 0;
};

// Logs a refused login and returns the seconds to wait before retrying it, or -1 if the exception
// should be handled as usual. A refusal coded UNAVAILABLE is rewritten in `ex` to ErrorConnection,
// so the caller handles it as an unreachable server.
static int handleLoginRejected(SyncException & ex, SyncWorker & worker, LoginRejections & rejections) {
    if (ex.key == "ErrorGmailTooManySimultaneousConnections") {
        spdlog::get("logger")->error("-X Login rejected: {}", worker.lastLoginResponse());
        // The refused connection stays open otherwise, and counts toward the limit.
        worker.disconnect();
        // Not rewritten to ErrorConnection: one worker can be refused while the other syncs. The
        // other's success then ends the connection error, the client answers that with a wake, and
        // only sleepBeforeRetryingLogin keeps the wake from retrying this login at once.
        SharedDeltaStream()->beginConnectionError(worker.account->id());
        return TOO_MANY_CONNECTIONS_RETRY_DELAY;
    }
    if (ex.key != "ErrorAuthentication") {
        return -1;
    }
    string code = worker.lastLoginResponseCode();
    spdlog::get("logger")->error("-X Login rejected: {}{}", code == "" ? "" : "[" + code + "] ", worker.lastLoginResponse());

    // RFC 5530 section 3: a subsystem the server needs is down, which is no verdict on the credentials.
    // Dovecot sends it while its user database is unreachable (Foundry376/Mailspring#3103).
    if (code == "UNAVAILABLE") {
        worker.disconnect();
        ex = SyncException(mailcore::ErrorConnection, ex.debuginfo);
        return -1;
    }

    time_t now = time(0);
    if (now - rejections.last > LOGIN_REJECTED_EPISODE_GAP) {
        rejections.count = 0;
    }
    rejections.last = now;
    if (rejections.count >= LOGIN_REJECTED_RETRY_DELAYS.size()) {
        return -1;
    }
    // mailcore leaves the session connected after a NO, and servers close unauthenticated
    // connections long before the retry.
    worker.disconnect();
    if (worker.account->refreshToken() != "") {
        SharedXOAuth2TokenManager()->invalidateTokenForAccount(worker.account);
    }
    return LOGIN_REJECTED_RETRY_DELAYS[rejections.count++];
}

static void sleepBeforeRetryingLogin(int delay) {
    spdlog::get("logger")->info("--sleeping {}s before retrying login", delay);
    // Measured by wall clock so the wake the client sends on resume ends a wait the machine slept through.
    time_t start = time(0);
    do {
        MailUtils::sleepWorkerUntilWakeOrSec(delay - (time(0) - start));
    } while (time(0) - start < min(delay, LOGIN_REJECTED_MIN_WAIT));
}

void runForegroundSyncWorker() {
    LoginRejections loginRejections;
    while(true) {
        uint64_t wake = MailUtils::workerWakeGeneration();
        try {
            fgWorker->configure();
            fgWorker->idleCycleIteration();
            SharedDeltaStream()->endConnectionError(fgWorker->account->id());
        } catch (SyncException & ex) {
            exceptions::logCurrentExceptionWithStackTrace();
            int retryDelay = handleLoginRejected(ex, *fgWorker, loginRejections);
            if (retryDelay >= 0) {
                sleepBeforeRetryingLogin(retryDelay);
                continue;
            }
            if (!ex.isRetryable()) {
                abort();
            }
            if (ex.isOffline()) {
                SharedDeltaStream()->beginConnectionError(fgWorker->account->id());
            }
            spdlog::get("logger")->info("--sleeping");
            SharedDeltaStream()->emitWorkerState("foreground", {{"state", "sleeping"}, {"error", true}});
            MailUtils::sleepWorkerUntilWakeOrSec(120, wake);
            SharedDeltaStream()->emitWorkerState("foreground", {{"state", "busy"}});
        } catch (...) {
            exceptions::logCurrentExceptionWithStackTrace();
            abort();
        }
    }
}

void runBackgroundSyncWorker() {
    bool started = false;
    LoginRejections loginRejections;
    
    // wait a few seconds before launching. This avoids database locking caused by many
    // sync workers all trying to open several sqlite references at once.
    MailUtils::sleepWorkerUntilWakeOrSec(bgWorker->account->startDelay());

    while(true) {
        uint64_t wake = MailUtils::workerWakeGeneration();
        bool failed = false;
        SharedDeltaStream()->emitWorkerState("background", {{"state", "running"}, {"wake", wake}});
        try {
            bgWorker->configure();
            
            // mark any existing folders as busy so the UI shows us syncing mail until
            // the sync worker gets through its first iteration.
            if (!started || bgWorkerShouldMarkAll) {
                bgWorker->markAllFoldersBusy();
                bgWorkerShouldMarkAll = false;
            }

            if (!started) {
                // Before the foreground worker, which also fetches bodies, starts below.
                bgWorker->releaseUnattemptedBodyFetches();
                bgWorker->syncFoldersAndLabels();
                SharedDeltaStream()->endConnectionError(bgWorker->account->id());

                // start the "foreground" idle worker after we've completed a single
                // pass through all the folders. This ensures we have the folder list
                // and the uidnext / highestmodseq etc are populated.
                if (!fgThread) {
                    fgThread = new std::thread([&]() {
                        SetThreadName("foreground");
                        fgWorker = make_shared<SyncWorker>(bgWorker->account);
                        runForegroundSyncWorker();
                    });
                }

                started = true;
            }
            // run in a hard loop until it returns false, indicating continuation
            // is not necessary. Then sync and sleep for a bit. Interval can be long
            // because we're idling in another thread.
            bool moreToSync = true;
            while(moreToSync) {
                moreToSync = bgWorker->syncNow();
            }
            SharedDeltaStream()->endConnectionError(bgWorker->account->id());

        } catch (SyncException & ex) {
            exceptions::logCurrentExceptionWithStackTrace();
            int retryDelay = handleLoginRejected(ex, *bgWorker, loginRejections);
            if (retryDelay >= 0) {
                sleepBeforeRetryingLogin(retryDelay);
                continue;
            }
            if (!ex.isRetryable()) {
                abort();
            }
            if (ex.isOffline()) {
                SharedDeltaStream()->beginConnectionError(bgWorker->account->id());
            }
            spdlog::get("logger")->info("--sleeping");
            failed = true;
        } catch (...) {
            exceptions::logCurrentExceptionWithStackTrace();
            abort();
        }
        SharedDeltaStream()->emitWorkerState("background", {{"state", "sleeping"}, {"wake", wake}, {"error", failed}});
        MailUtils::sleepWorkerUntilWakeOrSec(120, wake);
    }
}

// Graph contacts take their own token, so a contacts consent the account lacks (or an admin
// revoked) stops contact sync alone. Thrown on, runCalContactsSyncWorker would read the refusal
// as a failed sign-in and stop Graph calendar sync with it.
void runMicrosoftContactsWorker() {
    try {
        microsoftContactsWorker->run();
    } catch (SyncException & ex) {
        if (ex.isOffline()) {
            throw;
        }
        spdlog::get("logger")->warn("-X Microsoft contact sync failed: {} {}", ex.key, ex.debuginfo);
        if (!ex.isRetryable()) {
            spdlog::get("logger")->info("Stopping Microsoft contact sync for this session.");
            microsoftContactsWorker = nullptr;
        }
    }
}

// Set when the server the user entered refuses its login for the service: no pass or refresh sends
// that login for it again this session. One each, since an app password can cover just one of them.
static atomic<bool> calendarLoginRefused { false };
static atomic<bool> contactsLoginRefused { false };

static bool isAuthenticationFailure(const SyncException & ex) {
    return ex.key.find("Code: 403") != string::npos ||
           ex.key.find("Code: 401") != string::npos ||
           ex.debuginfo.find("invalid_grant") != string::npos;
}

// Called when runCalendars() or runContacts() throws. True, with the service's flag set, when the
// failure is the server the user entered refusing its login; the caller then stops there. Anything
// else is the caller's to handle.
static bool noteLoginRefused(DAVService service, const SyncException & ex, shared_ptr<Account> account) {
    const bool calendars = service == DAVService::Calendar;
    const EnteredDAVServer entered = account->enteredDAVServer(service);
    if (!isAuthenticationFailure(ex) || (entered.url == "" && entered.password == "")) {
        return false;
    }
    if (!(calendars ? calendarLoginRefused : contactsLoginRefused).exchange(true)) {
        spdlog::get("logger")->info(calendars ? "Stopping calendar sync - the calendar server refused its login."
                                              : "Stopping contact sync - the contacts server refused its login.");
    }
    return true;
}

// A contacts failure must not cost the pass its calendar sync. A CardDAV server that refuses
// part of the account (a 401/403 on its root PROPFIND or a directory address book) would
// otherwise read as a failed sign-in in runCalContactsSyncWorker and stop calendar sync for
// the session. Contacts are retried on the contact cadence, unless the server the user entered
// refused its login; offline and Google quota errors still go to the loop, whose handling covers
// calendar sync as well.
void runContactsWorkers() {
    try {
        if (contactsWorker) {
            contactsWorker->run();
        }
        if (microsoftContactsWorker) {
            runMicrosoftContactsWorker();
        }
        if (!contactsLoginRefused) {
            davWorker->runContacts();
        }
    } catch (SyncException & ex) {
        if (ex.isOffline() || ex.debuginfo.find("dailyLimitExceeded") != string::npos) {
            throw;
        }
        exceptions::logCurrentExceptionWithStackTrace();
        if (noteLoginRefused(DAVService::Contacts, ex, davWorker->account)) {
            return;
        }
        spdlog::get("logger")->warn("-X Contact sync failed; retrying on the contact cadence: {} {}", ex.key, ex.debuginfo);
    }
}

void runCalContactsSyncWorker() {
    // wait a few seconds before launching calendar / contact sync. This gives
    // mailsync a minute to kick off and avoids database locking caused by many
    // sync workers all trying to open several sqlite references at once.
    std::this_thread::sleep_for(std::chrono::seconds(15 + davWorker->account->startDelay()));

    // BG Note: This process does not use MailUtils::sleepWorkerUntilWakeOrSec(), which means
    // cal + contact sync runs on a fixed cadence regardless of how often you slam on the Sync
    // Mail icon. I am trying to narrow down why we are hitting the Google Calendar + People API
    // limits so quickly (in almost exactly 8 hours after the 2AM reset each day).

    // An unchanged calendar costs one PROPFIND (runCalendars() compares ctags first); every Gmail
    // contact pass spends People API quota. Servers without ctag re-list every calendar per pass.
    // CALENDAR_SYNC_INTERVAL (seconds) lets the test harness see later passes.
    const long intervalOverride = atol(MailUtils::getEnvUTF8("CALENDAR_SYNC_INTERVAL").c_str());
    const auto calendarInterval = std::chrono::seconds(intervalOverride > 0 ? intervalOverride : 15 * 60);
    const auto contactInterval = calendarInterval * 5;

    // Due by elapsed time, since a pass can end in one of the long sleeps below. A failed
    // contact pass counts as run, so a failing server is retried on the contact cadence.
    bool contactsEverSynced = false;
    auto lastContactSync = std::chrono::steady_clock::now();

    for (unsigned long pass = 1; ; pass++) {
        const auto now = std::chrono::steady_clock::now();
        const bool syncContacts = !contactsEverSynced || now - lastContactSync >= contactInterval;
        spdlog::get("logger")->info("Calendar sync pass {}{}", pass, syncContacts ? ", with contacts" : "");
        try {
            if (syncContacts) {
                contactsEverSynced = true;
                lastContactSync = now;
                runContactsWorkers();
            }
            if (microsoftCalendarWorker) {
                microsoftCalendarWorker->run();
            } else if (!calendarLoginRefused) {
                try {
                    davWorker->runCalendars();
                } catch (SyncException & ex) {
                    // Contacts keep syncing: runContactsWorkers handles their own failures.
                    if (!noteLoginRefused(DAVService::Calendar, ex, davWorker->account)) {
                        throw;
                    }
                    exceptions::logCurrentExceptionWithStackTrace();
                }
            }
        } catch (SyncException & ex) {
            exceptions::logCurrentExceptionWithStackTrace();

            // Currently we do not allow calendar and contact sync to terminate mailsync (sending the
            // account into an error state.) If we hit something unrecoverable (like a CardDAV server
            // with an invalid SSL cert, we back off aggressively for 50min + 10min and then try again
            // indefinitely. It may never succeed, but if we don't kill the sync worker we must retry
            // eventually (in case the SSL cert error is caused by a boingo hotspot or something.)
            // or when a "wake" is triggered by the user!

            if (ex.debuginfo.find("dailyLimitExceeded") != string::npos) {
                spdlog::get("logger")->info("Suspending sync for 4 hours - Google app API request quota hit.");
                std::this_thread::sleep_for(std::chrono::hours(4));

            } else if (isAuthenticationFailure(ex)) {
                spdlog::get("logger")->info("Stopping sync - unable to authenticate.");
                return;

            } else if (!ex.isRetryable()) {
                spdlog::get("logger")->error("Suspending sync for 90min - unlikely a retry would resolve this error.");
                std::this_thread::sleep_for(std::chrono::minutes(90));
                // abort();
            }
        } catch (...) {
            exceptions::logCurrentExceptionWithStackTrace();
            spdlog::get("logger")->info("Stopping cal/contacts sync. In the future this will kill the mailsync process.");
            return;
            // abort();
        }
        std::this_thread::sleep_for(calendarInterval);
    }
}


// A certificate that failed validation, for the client to show the user. Accepting it stores
// `sha256` in the account's settings as <service>_certificate_sha256.
static json _rejectedCertificate(string service, string host, unsigned int port, Array * chain) {
    json certificate = {{"service", service}, {"host", host}, {"port", port}, {"sha256", ""}, {"chain", json::array()}};
    for (unsigned int i = 0; chain != nullptr && i < chain->count(); i ++) {
        certificate["chain"].push_back(((Data *) chain->objectAtIndex(i))->base64String()->UTF8Characters());
    }
    if (chain != nullptr && chain->count() > 0) {
        certificate["sha256"] = MailUtils::certificateSHA256((Data *) chain->objectAtIndex(0));
    }
    return certificate;
}

static string _notFoundError(DAVService service) {
    return service == DAVService::Calendar ? "ErrorCalendarNotFound" : "ErrorContactsNotFound";
}

// Whether the server entered in the account's settings answers with a calendar or address book home.
// Returns "" when it does, or the error code for the client: the certificate is not trusted,
// the login is refused, nothing names the service there, or the server can't be reached.
static string _testDAVService(DAVService service, shared_ptr<Account> account) {
    const bool calendars = service == DAVService::Calendar;
    try {
        DAVWorker worker(account);
        const HomeSet home = worker.resolveHomeSet(service);
        if (home.url == "") {
            alogger.log(string("No ") + (calendars ? "calendar" : "address book") + " home was found at " + account->enteredDAVServer(service).url + ": " + home.missing + ".\n");
            return _notFoundError(service);
        }
        alogger.log((calendars ? "Calendar home: " : "Address book home: ") + home.url + "\n");
        return "";
    } catch (SyncException & ex) {
        alogger.log(ex.key + ": " + ex.debuginfo + "\n");
        if (ex.key == curl_easy_strerror(CURLE_PEER_FAILED_VERIFICATION)) {
            return calendars ? "ErrorCalendarCertificate" : "ErrorContactsCertificate";
        }
        if (ex.key.find("Code: 401") != string::npos || ex.key.find("Code: 403") != string::npos) {
            return "ErrorAuthentication";
        }
        // A web page, or a server that doesn't know the request (Zoho's calendar host).
        if (ex.key == "Unable to parse CalDav XML" || ex.key.find("Code: 501") != string::npos) {
            return _notFoundError(service);
        }
        return "ErrorConnection";
    }
}

// Checks the entered server for each service set to use it. Returns "" or the error code for the
// client, with the service it is about in `errorService`. A service that isn't found doesn't stop the
// other's check, so the user learns which one the server lacks, or that it has neither.
// Only a server the user entered is checked: a calendar or contacts problem never stops mail sync,
// so a discovered one isn't the user's to fix here.
static string _testDAVServer(shared_ptr<Account> account, string & errorService) {
    string missing = "";
    string missingService = "";
    for (DAVService service : {DAVService::Calendar, DAVService::Contacts}) {
        const bool calendars = service == DAVService::Calendar;
        if (account->enteredDAVServer(service).url == "") {
            continue;
        }
        alogger.log(calendars ? "\n\n----------CALDAV----------\n" : "\n\n----------CARDDAV----------\n");
        errorService = calendars ? "caldav" : "carddav";
        const string error = _testDAVService(service, account);
        if (error == "") {
            continue;
        }
        if (error != _notFoundError(service)) {
            return error;
        }
        if (missing != "") {
            errorService = "dav";
            return "ErrorDAVNotFound";
        }
        missing = error;
        missingService = errorService;
    }
    if (missing != "") {
        errorService = missingService;
    }
    return missing;
}

int runTestAuth(shared_ptr<Account> account, string & errorService) {
    AutoreleasePool pool;

    // Enable very detailed mailcore logging and redirect the messages to our accumulator log
    MCLogEnabled = 1;
    MCLogFn = MCLogToAccumulatorLog;

    // NOTE: This method returns the account upon success but the client is not
    // reading the result. This function cannot mutate the account object.
    
    IMAPSession session;
    SMTPSession smtp;
    Array * folders;
    ErrorCode err = ErrorNone;
    Address * from = Address::addressWithMailbox(AS_MCSTR(account->emailAddress()));
    string tlsAdvice = "";
    json certificates = json::array();
    string containerFolderPath = account->containerFolder();
    string mainPrefix = "";
    string davError = "";
    
    
    // imap
    errorService = "imap";
    alogger.log("----------IMAP----------\n");
    MailUtils::configureSessionForAccount(session, account);
    session.setConnectionLogger(&alogger);
    session.connect(&err);
    if (err != ErrorNone) {
        tlsAdvice = MailUtils::tlsFailureAdvice(err, session);
        if (tlsAdvice != "") {
            alogger.log("\n\n" + tlsAdvice + "\n");
        }
        if (err == ErrorCertificate) {
            certificates.push_back(_rejectedCertificate("imap", account->IMAPHost(), account->IMAPPort(), session.lastCertificateChain()));
            // Check SMTP's certificate too, so the user reviews both at once. connect() stops
            // after the certificate check and EHLO, before any credentials are sent.
            if (!account->sendsViaGraph()) {
                ErrorCode smtpErr = ErrorNone;
                alogger.log("\n\n----------SMTP CERTIFICATE----------\n");
                MailUtils::configureSessionForAccount(smtp, account);
                smtp.setConnectionLogger(&alogger);
                smtp.connect(&smtpErr);
                if (smtpErr == ErrorCertificate) {
                    certificates.push_back(_rejectedCertificate("smtp", account->SMTPHost(), account->SMTPPort(), smtp.lastCertificateChain()));
                }
            }
        }
        goto done;
    }
    folders = session.fetchAllFolders(&err);
    if (err != ErrorNone) {
        goto done;
    }
    
    mainPrefix = MailUtils::namespacePrefixOrBlank(&session);
    
    err = ErrorInvalidAccount;
    for (unsigned int i = 0; i < folders->count(); i ++) {
        // Gmail accounts must have "All Mail" enabled, IMAP accounts must have an Inbox.
        // Ensure we can find at least one folder matching the requirement.
        string role = MailUtils::roleForFolder(containerFolderPath, mainPrefix, (IMAPFolder *)folders->objectAtIndex(i));
        if (account->IMAPHost() == "imap.gmail.com") {
            if (role == "all") {
                err = ErrorNone;
                break;
            }
        } else {
            if (role == "inbox") {
                err = ErrorNone;
                break;
            }
        }
    }
    if (err != ErrorNone) {
        alogger.log("\n\nRequired folder not found. Ensure your account has an `Inbox` folder, or if this is a Gmail account, verify that `All Mail` is enabled for IMAP in your Gmail settings.\n");
        goto done;
    }

    // calendar and contacts, before SMTP: checking SMTP sends the user a test email, so a problem
    // with either must stop the test before it does, or every retry sends one more.
    davError = _testDAVServer(account, errorService);
    if (davError != "") {
        goto done;
    }

    if (account->sendsViaGraph()) {
        // Mail goes out through Graph, so SMTP AUTH (often disabled on Exchange Online) is never
        // exercised. Reading Sent Items proves the token carries the Graph mail scopes; Mail.Send
        // itself cannot be checked without sending.
        alogger.log("\n\n----------MICROSOFT GRAPH----------\n");
        errorService = "microsoft graph";
        XOAuth2Parts parts;
        for (int attempt = 0; ; attempt ++) {
            try {
                parts = SharedXOAuth2TokenManager()->partsForAccount(account, OAuthTokenAudience::MicrosoftGraphMail);
                break;
            } catch (SyncException & ex) {
                // Azure AD can answer AADSTS65001 for a few seconds after the user granted the
                // Graph scopes, until the consent replicates (work tenant, 2026-10-22).
                if (attempt >= 4 || ex.debuginfo.find("AADSTS65001") == string::npos) {
                    throw;
                }
                alogger.log("Microsoft has not finished recording consent (AADSTS65001), retrying in 5s.\n");
                std::this_thread::sleep_for(std::chrono::seconds(5));
            }
        }
        GraphResponse failure;
        if (GraphSentItemsId(parts.accessToken, &failure).empty()) {
            alogger.log("Reading Sent Items returned HTTP " + to_string(failure.status) + ": " + GraphErrorDescription(failure) + "\n");
            err = (failure.status == 401 || failure.status == 403) ? ErrorAuthentication : ErrorConnection;
        } else {
            alogger.log("Sent Items is readable through Microsoft Graph.\n");
        }
        goto done;
    }

    // smtp
    alogger.log("\n\n----------SMTP----------\n");
    errorService = "smtp";
    smtp.setConnectionLogger(&alogger);
    MailUtils::configureSessionForAccount(smtp, account);
    if (account->SMTPVerification() == "login") {
        // checkAccount() transmits a real test email, which is wrong for accounts that
        // may not have send rights (e.g. O365 shared mailboxes without "Send As") and
        // would be visible to every member of a shared mailbox. Verify the connection
        // and credentials only; send permission is exercised on first real send.
        smtp.loginIfNeeded(&err);
    } else {
        smtp.checkAccount(from, &err);
    }
    if (err != ErrorNone) {
        tlsAdvice = MailUtils::tlsFailureAdvice(err, smtp);
        if (tlsAdvice != "") {
            alogger.log("\n\n" + tlsAdvice + "\n");
        }
        if (err == ErrorCertificate) {
            certificates.push_back(_rejectedCertificate("smtp", account->SMTPHost(), account->SMTPPort(), smtp.lastCertificateChain()));
        }
        alogger.log("\n\nSASL_PATH: " + MailUtils::getEnvUTF8("SASL_PATH"));

        if (smtp.lastSMTPResponse()) {
            alogger.log("\n\nSMTP Last Response Code: " + to_string(smtp.lastSMTPResponseCode()));
            alogger.log("\nSMTP Last Response: " + string(smtp.lastSMTPResponse()->UTF8Characters()));
        }
        if (smtp.lastLibetpanError()) {
            int e = smtp.lastLibetpanError();
            string es = LibEtPanCodeToTypeMap.count(e) ? LibEtPanCodeToTypeMap[e] : "Unknown";

            alogger.log("\n\nmailsmtp Last Error Code: " + to_string(e));
            alogger.log("\nmailsmtp Last Error Explanation: " + es);
            alogger.log("\nmailsmtp Last Error Location: " + to_string(smtp.lastLibetpanErrorLocation()));
            alogger.log("\nmailsmtp Last Auth Type: " + to_string(smtp.authType()));
        }
        goto done;
    }

done:
    json resp = {
        {"error", nullptr},
        {"error_service", errorService},
        {"log", alogger.accumulated},
        {"account", nullptr}
    };
    if (err == ErrorNone && davError == "") {
        resp["account"] = account->toJSON();
        cout << resp.dump();
        return 0;
    } else if (davError != "") {
        resp["error"] = davError;
        cout << resp.dump();
        return 1;
    } else {
        resp["error"] = ErrorCodeToTypeMap.count(err) ? ErrorCodeToTypeMap[err] : "Unknown";
        if (tlsAdvice != "") {
            resp["error_advice"] = tlsAdvice;
        }
        if (!certificates.empty()) {
            resp["certificates"] = certificates;
        }
        cout << resp.dump();
        return 1;
    }
}

// An exception out of runTestAuth reaches the terminate handler and aborts, leaving the
// client no JSON and nothing to report but the exit code. The OAuth token refresh does
// this routinely: a revoked refresh token is answered with 400, and an offline or
// captive-portal machine fails the request outright. Neither is a crash, so report them
// the way a bad password or unreachable host is already reported. error_offline carries
// the isOffline() flag the client used to recover from the crash dump.
int runTestAuthReportingExceptions(shared_ptr<Account> account) {
    string errorService = "imap";
    string error = "";
    bool offline = false;

    try {
        return runTestAuth(account, errorService);
    } catch (SyncException & ex) {
        // isRetryable() already separates a network problem from refused credentials, and
        // those are the two codes the client has localized strings for.
        error = ex.isRetryable() ? "ErrorConnection" : "ErrorAuthentication";
        offline = ex.isOffline();
        alogger.log("\n\n" + ex.key + ": " + ex.debuginfo + "\n");
    } catch (std::exception & ex) {
        // Unclassified, so pass it through unrecognized and let the client report it.
        error = ex.what();
    } catch (...) {
        error = "Unknown error";
    }

    if (error == "") {
        error = "Unknown error"; // never hand the client a blank message
    }

    json resp = {
        {"error", error},
        {"error_service", errorService},
        {"error_offline", offline},
        {"log", alogger.accumulated},
        {"account", nullptr}
    };
    cout << resp.dump();
    return 1;
}

int runSingleFunctionAndExit(std::function<void()> fn) {
    json resp = {{"error", nullptr}};
    int code = 0;
    try {
        fn();
    } catch (std::exception & ex) {
        resp["error"] = ex.what();
        code = 1;
    }
    cout << "\n" << resp.dump();
    return code;
}

int runInstallCheck() {
    AutoreleasePool pool;

    // Enable detailed logging for diagnostics
    alogger.accumulated = "";
    MCLogEnabled = 1;
    MCLogFn = MCLogToAccumulatorLog;

    json resp = {
        {"error", nullptr},
        {"http_check", nullptr},
        {"imap_check", nullptr},
        {"smtp_check", nullptr},
        {"tidy_check", nullptr},
        {"legacy_tls_check", nullptr},
        {"tz_check", nullptr},
        {"log", nullptr}
    };

    // Step 1: Check HTTP connectivity to identity server using curl
    string httpError = "";
    long httpCode = 0;
    try {
        string identityServer = MailUtils::getEnvUTF8("IDENTITY_SERVER");
        string pingUrl = identityServer + "/ping";
        CURL * curl_handle = CreateJSONRequest(pingUrl, "GET");

        string result;
        curl_easy_setopt(curl_handle, CURLOPT_WRITEFUNCTION, _onAppendToString);
        curl_easy_setopt(curl_handle, CURLOPT_WRITEDATA, (void *)&result);

        CURLcode res = curl_easy_perform(curl_handle);
        if (res != CURLE_OK) {
            httpError = string("curl error: ") + curl_easy_strerror(res);
        } else {
            curl_easy_getinfo(curl_handle, CURLINFO_RESPONSE_CODE, &httpCode);
            // Any HTTP response code means curl and SSL worked
        }
        // Use shared cleanup which also frees the header list
        CleanupCurlRequest(curl_handle);
    } catch (std::exception & ex) {
        httpError = ex.what();
    }

    if (httpError != "") {
        resp["http_check"] = {{"error", httpError}};
    } else {
        resp["http_check"] = {{"status_code", httpCode}};
    }

    // Step 2: Check IMAP connectivity to Gmail to verify SSL libraries work
    string imapError = "";
    alogger.log("----------IMAP----------\n");
    try {
        IMAPSession session;
        session.setHostname(MCSTR("imap.gmail.com"));
        session.setPort(993);
        session.setConnectionType(ConnectionType::ConnectionTypeTLS);
        session.setConnectionLogger(&alogger);
        // No username/password - we just want to verify SSL connection works

        ErrorCode err = ErrorNone;
        session.connect(&err);

        // Connection succeeded or failed with auth error (both mean SSL works)
        if (err != ErrorNone && err != ErrorAuthentication && err != ErrorAuthenticationRequired) {
            imapError = ErrorCodeToTypeMap.count(err) ? ErrorCodeToTypeMap[err] : ("IMAP error code: " + to_string(err));
        }
        // If we get here with ErrorAuthentication or ErrorAuthenticationRequired, SSL worked
        session.disconnect();
    } catch (std::exception & ex) {
        imapError = ex.what();
    }

    if (imapError != "") {
        resp["imap_check"] = {{"error", imapError}};
    } else {
        resp["imap_check"] = {{"success", true}};
    }

    // Step 3: Check SMTP connectivity and SASL authentication mechanism loading
    // We use intentionally invalid credentials to test that:
    // 1. SSL/TLS connection works
    // 2. SASL plugins are properly loaded (can attempt authentication)
    // If SASL plugins are missing, we get error 296 (SASL_NOMECH) before the server even sees our credentials.
    // If SASL works, we get a normal authentication error (wrong password) from the server.
    string smtpError = "";
    alogger.log("\n\n----------SMTP----------\n");
    try {
        SMTPSession smtp;
        smtp.setHostname(MCSTR("smtp.gmail.com"));
        smtp.setPort(465);
        smtp.setConnectionType(ConnectionType::ConnectionTypeTLS);
        smtp.setConnectionLogger(&alogger);

        // Use intentionally invalid credentials to test SASL mechanism loading
        // The email format is valid but the credentials are obviously fake
        smtp.setUsername(MCSTR("mailspring-install-check@gmail.com"));
        smtp.setPassword(MCSTR("invalid-password-for-sasl-test"));

        ErrorCode err = ErrorNone;
        smtp.connect(&err);

        if (err != ErrorNone) {
            smtpError = ErrorCodeToTypeMap.count(err) ? ErrorCodeToTypeMap[err] : ("SMTP connect error: " + to_string(err));
        } else {
            // Connection succeeded, now try to authenticate
            // This will fail with wrong credentials, but we're testing that SASL works
            Address * testAddr = Address::addressWithMailbox(MCSTR("mailspring-install-check@gmail.com"));
            smtp.checkAccount(testAddr, &err);

            if (err == ErrorNone) {
                // This shouldn't happen with fake credentials, but if it does, SASL works
                alogger.log("\nSMTP auth unexpectedly succeeded (SASL works)\n");
            } else if (err == ErrorAuthentication) {
                // Check the specific libetpan error to distinguish SASL failure from auth failure
                int libetpanErr = smtp.lastLibetpanError();
                alogger.log("\nSMTP auth error, libetpan code: " + to_string(libetpanErr) + "\n");

                // Error 296 = 300 + (-4) = SASL_NOMECH (no mechanism available)
                // This means SASL plugin DLLs are missing
                if (libetpanErr == 296) {
                    smtpError = "SASL mechanism not available (error 296) - SASL plugin DLLs may be missing. SASL_PATH=" + MailUtils::getEnvUTF8("SASL_PATH");
                } else if (libetpanErr >= 200 && libetpanErr < 300) {
                    // Error 2xx = SASL client initialization failed
                    smtpError = "SASL client initialization failed (error " + to_string(libetpanErr) + ")";
                } else {
                    // Normal authentication failure (e.g., 535 wrong password) - this means SASL worked!
                    alogger.log("\nSMTP SASL mechanism loaded successfully (auth failed as expected with fake credentials)\n");
                    // Clear error - SASL is working, auth failure with fake creds is expected
                }
            } else {
                // Some other error
                smtpError = ErrorCodeToTypeMap.count(err) ? ErrorCodeToTypeMap[err] : ("SMTP error: " + to_string(err));
            }
        }
        smtp.disconnect();
    } catch (std::exception & ex) {
        smtpError = ex.what();
    }

    if (smtpError != "") {
        resp["smtp_check"] = {{"error", smtpError}};
    } else {
        resp["smtp_check"] = {{"success", true}};
    }

    // Step 3b: Check TLS against a server that still uses legacy encryption.
    // imap.shaw.ca offers a DH group that modern OpenSSL rejects ("dh key too
    // small") while Apple's Security.framework accepts it, which is why the
    // account works on macOS and fails on Windows and Linux. This exercises the
    // compatibility fallback in IMAPSession::connect and reports the level it
    // settled on, so a server needing the obsolete tier is visible rather than
    // silently absorbed.
    string legacyTLSError = "";
    alogger.log("\n\n----------LEGACY TLS----------\n");
    try {
        IMAPSession session;
        session.setHostname(MCSTR("imap.shaw.ca"));
        session.setPort(993);
        session.setConnectionType(ConnectionType::ConnectionTypeTLS);
        session.setConnectionLogger(&alogger);
        // Exercise the whole ladder. Real accounts only reach the obsolete tier
        // when the user has enabled "Allow insecure SSL".
        session.setObsoleteTLSAllowed(true);

        ErrorCode err = ErrorNone;
        session.connect(&err);

        int level = session.tlsCompatibilityLevel();

        if (err == ErrorNone || err == ErrorAuthentication || err == ErrorAuthenticationRequired) {
            alogger.log("\nConnected at TLS compatibility level " + to_string(level) + "\n");
            resp["legacy_tls_check"] = {{"success", true}, {"compatibility_level", level}};
        } else if (session.lastTLSErrorDescription() != NULL) {
            // The handshake itself was rejected at every level - the fallback
            // is not doing its job. That is the regression this check catches.
            legacyTLSError = string("TLS handshake rejected: ") + session.lastTLSErrorDescription()->UTF8Characters();
        } else {
            // Unreachable, refused or timed out. That is the server or the
            // network rather than our TLS configuration, so don't fail here.
            alogger.log("\nimap.shaw.ca unreachable, skipping legacy TLS check\n");
            resp["legacy_tls_check"] = {{"skipped", "host unreachable"}};
        }
        session.disconnect();
    } catch (std::exception & ex) {
        legacyTLSError = ex.what();
    }

    if (legacyTLSError != "") {
        resp["legacy_tls_check"] = {{"error", legacyTLSError}};
    }

    // Step 4: Check libtidy by actually processing HTML (Linux only)
    string tidyError = "";
#if defined(__linux__)
    if (!mailspring_tidy_available()) {
        const char* err = mailspring_tidy_error();
        tidyError = err ? err : "libtidy not available";
    } else {
        // Actually test tidy by processing sample HTML, same as MCHTMLCleaner::cleanHTML
        MSTidyBuffer output = {0};
        MSTidyBuffer errbuf = {0};
        MSTidyBuffer docbuf = {0};

        MSTidyDoc tdoc = mailspring_tidyCreate();
        if (tdoc == NULL) {
            tidyError = "tidyCreate returned NULL";
        } else {
            mailspring_tidyBufInit(&output);
            mailspring_tidyBufInit(&errbuf);
            mailspring_tidyBufInit(&docbuf);

            // Test with simple HTML
            const char* testHTML = "<html><body><p>Test</p></body></html>";
            mailspring_tidyBufAppend(&docbuf, (void*)testHTML, strlen(testHTML));

            // Use dynamically resolved option IDs for libtidy version compatibility
            mailspring_tidyOptSetBool(tdoc, mailspring_tidyOptId_XhtmlOut(), MSTidyYes);
            mailspring_tidyOptSetInt(tdoc, mailspring_tidyOptId_DoctypeMode(), MSTidyDoctypeUser);
            mailspring_tidyOptSetBool(tdoc, mailspring_tidyOptId_Mark(), MSTidyNo);
            mailspring_tidySetCharEncoding(tdoc, "utf8");
            mailspring_tidyOptSetBool(tdoc, mailspring_tidyOptId_ForceOutput(), MSTidyYes);
            mailspring_tidyOptSetBool(tdoc, mailspring_tidyOptId_ShowWarnings(), MSTidyNo);
            mailspring_tidyOptSetInt(tdoc, mailspring_tidyOptId_ShowErrors(), 0);
            mailspring_tidySetErrorBuffer(tdoc, &errbuf);

            int parseResult = mailspring_tidyParseBuffer(tdoc, &docbuf);
            int cleanResult = mailspring_tidyCleanAndRepair(tdoc);
            int saveResult = mailspring_tidySaveBuffer(tdoc, &output);

            if (parseResult < 0 || cleanResult < 0 || saveResult < 0) {
                tidyError = "tidy processing failed (parse=" + to_string(parseResult) +
                           ", clean=" + to_string(cleanResult) +
                           ", save=" + to_string(saveResult) + ")";
            } else if (output.bp == NULL) {
                tidyError = "tidy produced no output";
            }

            mailspring_tidyBufFree(&docbuf);
            mailspring_tidyBufFree(&output);
            mailspring_tidyBufFree(&errbuf);
            mailspring_tidyRelease(tdoc);
        }
    }
#endif

    if (tidyError != "") {
        resp["tidy_check"] = {{"error", tidyError}};
    } else {
        resp["tidy_check"] = {{"success", true}};
    }

    // Step 5: Check the time zone data is current. Mexico City dropped DST in October 2022, so
    // noon on 1 July 2026 there is UTC-06:00 only in tzdata 2022f or later.
    string tzError = "";
    string tzVersion = SystemTimeZone::DataVersion();
    auto mexicoCity = SystemTimeZone::Named("America/Mexico_City");
    Date july;
    july = string("20260701T120000");
    int offset = 0;
    if (!mexicoCity || !mexicoCity->OffsetForWallClock(july.WallClockSeconds(), offset)) {
        tzError = "America/Mexico_City is not in the time zone data";
    } else if (offset != -6 * 3600) {
        tzError = "time zone data " + tzVersion + " predates Mexico's 2022 change (offset " + to_string(offset) + ")";
    }
    if (tzError != "") {
        resp["tz_check"] = {{"error", tzError}, {"version", tzVersion}, {"shipped", shippedZoneFiles}};
    } else {
        resp["tz_check"] = {{"success", true}, {"version", tzVersion}, {"shipped", shippedZoneFiles}};
    }

    // Determine overall success
    bool success = (httpError == "" && imapError == "" && smtpError == "" && tidyError == "" && legacyTLSError == "" && tzError == "");
    if (!success) {
        resp["error"] = "One or more checks failed";
    }

    // Include accumulated log for diagnostics
    resp["log"] = alogger.accumulated;

    cout << resp.dump();
    return success ? 0 : 1;
}

// Reports that `count` stdin commands of this type have been handled, interrupting the
// foreground first when it has remote work to pick up. That report is written under idleMtx,
// so it precedes the foreground's next idle event. See DeltaStream::emitWorkerState.
static void finishCommands(const string & type, int count, bool interruptForeground) {
    auto emit = [&](bool interrupted) {
        SharedDeltaStream()->emitWorkerState("main", {{"handled", type}, {"count", count}, {"interrupted", interrupted}, {"wake", MailUtils::workerWakeGeneration()}});
    };
    if (interruptForeground && fgWorker) {
        fgWorker->idleInterrupt([&] { emit(true); });
    } else {
        emit(false);
    }
}

void runListenOnMainThread(shared_ptr<Account> account) {
    MailStore store;
    TaskProcessor processor{account, &store, nullptr};

    store.setStreamDelay(5);

    time_t lostCINAt = 0;
    map<string, int> handledCounts;
    static atomic<int> tasksPerformedLocally { 0 };

    processor.cleanupTasksAfterLaunch();
    
    while(true) {
        AutoreleasePool pool;
        json packet = {};
        try {
            packet = SharedDeltaStream()->waitForJSON();
        } catch (std::invalid_argument & ex) {
            json resp = {{"error", ex.what()}};
            spdlog::get("logger")->error(resp.dump());
            cout << "\n" << resp.dump() << "\n";
            continue;
        }

        // cin is interrupted when the debugger attaches, and that's ok. If cin is
        // disconnected for more than 30 seconds, it means we have been oprhaned and
        // we should exit.
        if (cin.good()) {
            lostCINAt = 0;
        } else {
            if (lostCINAt == 0) {
                lostCINAt = time(0);
            }
            if (time(0) - lostCINAt > 30) {
                // _Exit, as SIGTERM from the client would: exit() runs static destructors while the
                // worker threads still wait on them, and glibc's pthread_cond_destroy then blocks (#212).
                spdlog::get("logger")->info("stdin closed for 30s, so the client is gone: exiting");
                spdlog::get("logger")->flush();
                std::_Exit(141);
            }
			std::this_thread::sleep_for(std::chrono::microseconds(1000));
        }

        try {
            string type = packet.count("type") ? packet["type"].get<string>() : "";
            bool interruptForeground = false;

            if (type == "queue-task") {
                packet["task"]["v"] = 0;
                Task task{packet["task"]};
                processor.performLocal(&task);
                tasksPerformedLocally += 1;
        
                // interrupt the foreground sync worker to do the remote part of the task. We wait a short time
                // because we want tasks queued back to back to run ASAP and not fight for locks with remote
                // syncback. This also mitigates any potential remote loads+saves that aren't inside transactions
                // and could overwrite local changes.
                static atomic<bool> queuedForegroundWake { false };
                bool expected = false;
                if (queuedForegroundWake.compare_exchange_strong(expected, true)) {
                    std::thread([]() {
                        std::this_thread::sleep_for(chrono::milliseconds(300));
                        // Cleared before the interrupt: a task whose local phase finishes after this
                        // point queues its own interrupt rather than relying on one already delivered.
                        queuedForegroundWake = false;
                        finishCommands("queue-task", tasksPerformedLocally, true);
                    }).detach();
                }
            }
            
            if (type == "cancel-task") {
                // we can't always dequeue a task (if it's started already or potentially even finished).
                // but if we're deleting a draft we want to dequeue saves, etc.
                processor.cancel(packet["taskId"].get<string>());
            }
            
            if (type == "wake-workers") {
                spdlog::get("logger")->info("Waking all workers...");

                // mark that the background worker should mark all the folders as busy
                // (on it's thread!)
                bgWorkerShouldMarkAll = true;
                
                // Wake the workers
                MailUtils::wakeAllWorkers();
                
                // interrupt the foreground worker's IDLE call, because our network
                // connection may have been reset and it'll sit for a while otherwise
                // and wake-workers is called when waking from sleep
                interruptForeground = true;
            }

            if (type == "need-bodies") {
                // interrupt the foreground sync worker to do the remote part of the task
                vector<string> ids{};
                for (auto id : packet["ids"]) {
                    ids.push_back(id.get<string>());
                }
                if (fgWorker) fgWorker->idleQueueBodiesToSync(ids);
                interruptForeground = true;
            }

            if (type == "attachment-cache-capability") {
                json result = {{"id", packet["requestId"]}, {"version", 1}};
                SharedDeltaStream()->emit(DeltaStreamItem("persist", "ProcessAttachmentCacheCapability", {result}), 0);
            }

            if (type == "attachment-fetch") {
                string requestId = packet["requestId"].get<string>();
                string fileId = packet["fileId"].get<string>();
                if (fgWorker) {
                    fgWorker->idleQueueAttachmentFetch(requestId, fileId);
                    interruptForeground = true;
                } else {
                    // The foreground worker starts after the first background pass, so there is
                    // no session to download with yet. The client retries.
                    json result = {
                        {"id", requestId},
                        {"fileId", fileId},
                        {"status", "failed"},
                        {"errorKind", "connection"},
                        {"retryable", true},
                        {"message", "Mailspring is still syncing this account."},
                    };
                    SharedDeltaStream()->emit(DeltaStreamItem("persist", "ProcessAttachmentResult", {result}), 0);
                }
            }

            if (type == "sync-calendar") {
                // Requests not yet served. One arriving during a pass may follow a write the pass
                // listed too early to see, so it earns one more pass, shared with any others.
                static atomic<int> calendarSyncRequests { 0 };
                if (calendarSyncRequests++ == 0) {
                    std::thread([account]() {
                        SetThreadName("calendar");
                        int served;
                        do {
                            served = calendarSyncRequests;
                            try {
                                // Calendars only: contact sync spends a separate, scarcer API
                                // quota and has no ctag early-out, so it keeps its own cadence
                                // rather than riding every manual calendar refresh.
                                if (account->syncsCalendarsViaGraph()) {
                                    MicrosoftCalendarWorker(account).run();
                                } else if (calendarLoginRefused) {
                                    spdlog::get("logger")->info("Skipping a calendar refresh - the calendar server refused its login.");
                                } else {
                                    DAVWorker(account).runCalendars();
                                }
                            } catch (SyncException & ex) {
                                // A refresh can be the first to reach an entered server with a wrong
                                // password; once refused, no later refresh or pass sends it again.
                                exceptions::logCurrentExceptionWithStackTrace();
                                noteLoginRefused(DAVService::Calendar, ex, account);
                            } catch (...) {
                                // A refresh failing must not take the process down; the periodic
                                // worker retries on its own schedule.
                                exceptions::logCurrentExceptionWithStackTrace();
                            }
                        } while ((calendarSyncRequests -= served) > 0);
                    }).detach();
                }
            }

            if (type == "search-remote") {
                if (!searchWorker) {
                    searchWorker = make_shared<SearchWorker>(account);
                    std::thread([]() {
                        SetThreadName("search");
                        searchWorker->run();
                    }).detach();
                }
                searchWorker->enqueue(packet);
            }

            if (type == "search-remote-cancel" && searchWorker) {
                searchWorker->cancel(SearchWorker::searchIdOf(packet));
            }

            if (type == "test-crash") {
                throw SyncException("test", "triggered via cin", false);
            }
            if (type == "test-segfault") {
                raise(SIGSEGV);
            }
            if (type != "" && type != "queue-task") {
                finishCommands(type, ++handledCounts[type], interruptForeground);
            }
        } catch (...) {
            exceptions::logCurrentExceptionWithStackTrace();
            abort();
        }
    }
}

/*
 The directory holding the running binary, in a form ICU can open. On Windows ICU opens data
 files with CreateFileA (umapfile.cpp), which reads a path in the ANSI code page, and argv[0]
 has already lost any character outside it, as under a profile named in another script. The
 directory's short (8.3) path is ASCII wherever the volume keeps short names.
*/
static string executableDirectory(const string & argv0) {
#ifdef _WIN32
    wchar_t path[4 * MAX_PATH];
    DWORD length = GetModuleFileNameW(nullptr, path, 4 * MAX_PATH);
    if (length > 0 && length < 4 * MAX_PATH) {
        wstring directory(path, length);
        directory = directory.substr(0, directory.find_last_of(L"\\/"));
        wchar_t shortPath[4 * MAX_PATH];
        DWORD shortLength = GetShortPathNameW(directory.c_str(), shortPath, 4 * MAX_PATH);
        const wchar_t * chosen = (shortLength > 0 && shortLength < 4 * MAX_PATH) ? shortPath : directory.c_str();
        BOOL lossy = FALSE;
        int bytes = WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, chosen, -1, nullptr, 0, nullptr, &lossy);
        if (bytes > 1 && !lossy) {
            string narrow(bytes - 1, '\0');
            WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, chosen, -1, &narrow[0], bytes, nullptr, nullptr);
            return narrow;
        }
    }
#endif
    size_t separator = argv0.find_last_of("/\\");
    return separator == string::npos ? "." : argv0.substr(0, separator);
}

/*
 Points ICU at the zone files shipped in icu-tzdata/ beside the binary, so every platform reads
 the same, current tzdata. Without them the static ICU 70 linked on Linux reads 2021a3, where
 Mexico City still observes DST, unless the distro's tzdata ships /usr/share/zoneinfo-icu as
 Ubuntu's does; vcpkg's ICU reads its release's and macOS's libicucore the OS's.
 ICU_TIMEZONE_FILES_DIR, when set, is left to choose. Returns whether the shipped files are used.
*/
static bool useShippedZoneFiles(const string & argv0) {
    if (getenv("ICU_TIMEZONE_FILES_DIR")) {
        return false;
    }
    string directory = executableDirectory(argv0) + "/icu-tzdata";
    if (!ifstream(directory + "/zoneinfo64.res").good()) {
        return false;
    }
    SystemTimeZone::UseZoneFilesIn(directory);
    return true;
}

int main(int argc, const char * argv[]) {
    SetThreadName("main");
    shippedZoneFiles = useShippedZoneFiles(argv[0]);
#ifndef _WIN32
    // A write to a connection the server has closed raises SIGPIPE on Linux, which kills the
    // process: a LOGOUT sent after a rejected login once the server dropped the connection
    // did exactly that (search-remote-failures). libetpan sets SO_NOSIGPIPE only where the
    // socket option exists (connect.c), and the error path is EPIPE / a stream error.
    // Windows has no SIGPIPE: a send on a closed socket fails with an error code.
    signal(SIGPIPE, SIG_IGN);
#endif

    // indicate we use cout, not stdout
    std::cout.sync_with_stdio(false);

string exectuablePath = argv[0];

    // Note: On Windows, SASL plugin path is configured in libetpan's mailsasl.c
    // It defaults to the executable directory, but can be overridden via SASL_PATH env var.

#ifndef DEBUG
    // check path to executable in an obtuse way, prevent re-use of
    // Mailspring-Sync in products / forks not called Mailspring.
    transform(exectuablePath.begin(), exectuablePath.end(), exectuablePath.begin(), ::tolower);
    string headerMessageId = string(USAGE_STRING).substr(59, 4) + string(USAGE_IDENTITY).substr(33, 6);
    if (exectuablePath.find(headerMessageId) == string::npos) {
        return 2;
    }
#endif

    // initialize the stanford exception handler
    exceptions::setProgramNameForStackTrace(exectuablePath.c_str());
    exceptions::setTopLevelExceptionHandlerEnabled(true);

    // parse launch arguments, skip program name argv[0] if present
    argc-=(argc>0); argv+=(argc>0);
    option::Stats stats(usage, argc, argv);
    vector<option::Option> options(stats.options_max);
    vector<option::Option> buffer(stats.buffer_max);
    option::Parser parse(usage, argc, argv, &options[0], &buffer[0]);

    if (parse.error())
        return 1;
    
    if (options[HELP] || argc == 0) {
        option::printUsage(std::cout, usage);
        return 0;
    }
    
    // check required environment
    string eConfigDirPath = MailUtils::getEnvUTF8("CONFIG_DIR_PATH");
    string eIdentityServer = MailUtils::getEnvUTF8("IDENTITY_SERVER");

    if ((eConfigDirPath == "") || (eIdentityServer == "")) {
        option::printUsage(std::cout, usage);
        return 1;
    }

    // initialize SQLite3 cache directory to the config dir path, ensuring we store
    // /everything/ in the place the user has specified in case it's symlinked, on
    // another volume, etc.
    sqlite3_temp_directory = sqlite3_mprintf("%s", eConfigDirPath.c_str());

    // handle --mode migrate early for speed
    string mode(options[MODE].arg);
    
    if (mode == "migrate") {
        return runSingleFunctionAndExit([](){
            MailStore store;
            store.migrate();
        });
    }

    if (mode == "install-check") {
        // setup curl for install check
        curl_global_init(CURL_GLOBAL_ALL);
        return runInstallCheck();
    }

	// get the account via param or stdin
    string accountJSON = "";
    if (options[ACCOUNT].count() > 0) {
        Option ac = options[ACCOUNT];
        accountJSON = string(options[ACCOUNT].arg);
    } else {
        cout << "\nWaiting for Account JSON:\n";
        getline(cin, accountJSON);
    }
    shared_ptr<Account> account = nullptr;
    try {
        account = make_shared<Account>(json::parse(accountJSON));
    } catch (json::exception& e) {
        json resp = { { "error", "Invalid Account JSON: " + string(e.what()) }, { "log", accountJSON } };
        cout << "\n" << resp.dump();
        return 1;
    }


	if (account->valid() != "") {
		json resp = { { "error", "Account is missing required fields:" + account->valid() } };
		cout << "\n" << resp.dump();
		return 1;
	}
    
    if (mode == "reset") {
        return runSingleFunctionAndExit([&](){
            MailStore store;
            store.resetForAccount(account->id());
        });
    }

	// get the identity via param or stdin
    string identityJSON = "";
	if (options[IDENTITY].count() > 0) {
		Option ac = options[IDENTITY];
		identityJSON = string(options[IDENTITY].arg);
	} else {
		cout << "\nWaiting for Identity JSON:\n";
        getline(cin, identityJSON);
	}
    try {
        if (identityJSON == "null") {
            Identity::SetGlobal(nullptr);
        } else {
            Identity::SetGlobal(make_shared<Identity>(json::parse(identityJSON)));
        }
    } catch (json::exception& e) {
        json resp = { { "error", "Invalid Identity JSON: " + string(e.what()) }, { "log", identityJSON } };
        cout << "\n" << resp.dump();
        return 1;
    }

	if (Identity::GetGlobal() && !Identity::GetGlobal()->valid()) {
		json resp = { { "error", "ErrorIdentityMissingFields" } };
		cout << "\n" << resp.dump();
		return 1;
	}
    
    std::vector<shared_ptr<spdlog::sinks::sink>> sinks;
    bool logToFile = mode == "sync" && !options[ORPHAN];

    try {
        if (logToFile) {
            // If we're attached to the mail client, log everything to a
            // rotating log file with the default logger format.
            // IMPORANT: On Windows, only one sync worker can have this file open at once.
            spdlog::set_formatter(std::make_shared<SPDFormatterWithThreadNames>("%P %+"));
    #if defined(_MSC_VER)
            wstring_convert<codecvt_utf8<wchar_t>, wchar_t> convert;
            wstring logPath = convert.from_bytes(eConfigDirPath) + convert.from_bytes(FS_PATH_SEP + "mailsync-" + account->id() + ".log");
    #else
            string logPath = eConfigDirPath + FS_PATH_SEP + "mailsync-" + account->id() + ".log";
    #endif
            sinks.push_back(make_shared<spdlog::sinks::rotating_file_sink_mt>(logPath, 1048576 * 5, 3));
            sinks.push_back(make_shared<SPDFlusherSink>());
        } else {
            // If we're attached to a debugger / console, log everything to
            // stdout in an abbreviated format.
            spdlog::set_formatter(std::make_shared<SPDFormatterWithThreadNames>("%l: %v"));
    #if defined(_MSC_VER)
            sinks.push_back(make_shared<spdlog::sinks::stdout_sink_mt>());
    #else
            sinks.push_back(make_shared<spdlog::sinks::ansicolor_stdout_sink_mt>());
    #endif
        }
    } catch (spdlog::spdlog_ex& e) {
        json resp = { { "error", "Setup Failed: " + string(e.what()) } };
        cout << "\n" << resp.dump();
        return 1;
    }

    // Always log critical errors to the stderr as well as a log file / stdout.
    // When attached to the client, these are saved and if we terminate, reported.
    auto stderr_sink = make_shared<spdlog::sinks::stderr_sink_mt>();
    stderr_sink->set_level(spdlog::level::critical);
    sinks.push_back(stderr_sink);
    
    spdlog::create("logger", std::begin(sinks), std::end(sinks));

    time_t createdAt = Identity::GetGlobal() ? Identity::GetGlobal()->createdAt() : time(0);
    MailUtils::setBaseIDVersion(createdAt);
    if (options[MANUAL_ATTACHMENT_DOWNLOADS]) {
        SyncWorker::setAutomaticAttachmentDownloads(false);
    }

    if (options[VERBOSE]) {
        MailUtils::enableVerboseLogging();
    }

    // setup curl
    curl_global_init(CURL_GLOBAL_ALL);

    if (mode == "test") {
        return runTestAuthReportingExceptions(account);
    }

    if (mode == "sync") {
        spdlog::get("logger")->info("------------- Starting Sync ({}) ---------------", account->emailAddress());
        spdlog::get("logger")->info("- Time zone data {}", zoneDataDescription());

        fgThread = nullptr; // started after background iteration
        bgThread = new std::thread([&]() {
            SetThreadName("background");
            bgWorker = make_shared<SyncWorker>(account);
            runBackgroundSyncWorker();
        });
        calContactsThread = new std::thread([&]() {
            SetThreadName("calContacts");
            if (account->provider() == "gmail") {
                contactsWorker = make_shared<GoogleContactsWorker>(account);
            }
            if (account->syncsCalendarsViaGraph()) {
                microsoftCalendarWorker = make_shared<MicrosoftCalendarWorker>(account);
            }
            if (account->syncsContactsViaGraph()) {
                microsoftContactsWorker = make_shared<MicrosoftContactsWorker>(account);
            }
            davWorker = make_shared<DAVWorker>(account);
            runCalContactsSyncWorker();
        });
        metadataThread = new std::thread([&]() {
             SetThreadName("metadata");
             metadataWorker = make_shared<MetadataWorker>(account);
             metadataWorker->run();
        });
        metadataExpirationThread = new std::thread([&]() {
            SetThreadName("metadataExpiration");
            metadataExpirationWorker = make_shared<MetadataExpirationWorker>(account->id());
            metadataExpirationWorker->run();
        });
        
        if (!options[ORPHAN]) {
            runListenOnMainThread(account);
        } else {
            bgThread->join(); // will block forever.
        }
    }
    
    return 0;
}
