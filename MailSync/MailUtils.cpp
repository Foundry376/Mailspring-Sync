//
//  MailUtils.cpp
//  MailSync
//
//  Created by Ben Gotow on 6/15/17.
//  Copyright © 2017 Foundry 376. All rights reserved.
//
//  Use of this file is subject to the terms and conditions defined
//  in 'LICENSE.md', which is part of the Mailspring-Sync package.
//

#include "MailUtils.hpp"
#include <algorithm>
#include "MetadataExpirationWorker.hpp"
#include "SyncException.hpp"
#include "sha256.h"
#include "constants.h"
#include "File.hpp"
#include "Label.hpp"
#include "Account.hpp"
#include "Query.hpp"
#include "strlib.h"

#include <atomic>
#include <cstdio>
#include <random>

#if defined(_MSC_VER)
#include <direct.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <codecvt>
#include <locale>
#else
#include <unistd.h>
#endif

using namespace std;
using namespace mailcore;
using namespace nlohmann;

static vector<string> unworthyPrefixes = {
    "noreply",
    "no-reply",
    "no_reply",
    "auto-confirm",
    "donotreply",
    "do-not-reply",
    "do_not_reply",
    "auto-reply",
    "inmail-hit-reply",
    "updates@",
    "unsubscribe@",
    "mailman-owner",
    "email_notifier",
    "announcement",
    "bounce",
    "notification",
    "notify@",
    "support",
    "alert",
    "news",
    "info",
    "automated",
    "list",
    "distribute",
    "catchall",
    "catch-all",
    "mailer-daemon",
    "postmaster"
};

bool create_directory(string dir) {
    int c = 0;
#if defined(_WIN32)
    wstring_convert<codecvt_utf8<wchar_t>, wchar_t> convert;
    wstring dirWide = convert.from_bytes(dir);
    c = _wmkdir(dirWide.c_str());
#else
    c = mkdir(dir.c_str(), S_IRWXU | S_IRWXG | S_IRWXO);
#endif
    return true;
}

/** All alphanumeric characters except for "0", "I", "O", and "l" */
static const char* pszBase58 = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";


// From https://github.com/bitcoin/bitcoin/blob/master/src/base58.cpp
std::string MailUtils::toBase58(const unsigned char * pbegin, size_t len)
{
    const unsigned char * pend = pbegin + len;

    // Skip & count leading zeroes.
    int zeroes = 0;
    int length = 0;
    while (pbegin != pend && *pbegin == 0) {
        pbegin++;
        zeroes++;
    }
    // Allocate enough space in big-endian base58 representation.
    long size = (pend - pbegin) * 138 / 100 + 1; // log(256) / log(58), rounded up.
    std::vector<unsigned char> b58(size);
    // Process the bytes.
    while (pbegin != pend) {
        int carry = *pbegin;
        int i = 0;
        // Apply "b58 = b58 * 256 + ch".
        for (std::vector<unsigned char>::reverse_iterator it = b58.rbegin(); (carry != 0 || i < length) && (it != b58.rend()); it++, i++) {
            carry += 256 * (*it);
            *it = carry % 58;
            carry /= 58;
        }
        
        assert(carry == 0);
        length = i;
        pbegin++;
    }
    // Skip leading zeroes in base58 result.
    std::vector<unsigned char>::iterator it = b58.begin() + (size - length);
    while (it != b58.end() && *it == 0)
        it++;
    // Translate the result into a string.
    std::string str;
    str.reserve(zeroes + (b58.end() - it));
    str.assign(zeroes, '1');
    while (it != b58.end())
        str += pszBase58[*(it++)];
    return str;
}

static const std::string base64_chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string MailUtils::toBase64(const char * pbegin, size_t in_len) {
  std::string ret;
  int i = 0;
  int j = 0;
  unsigned char char_array_3[3];
  unsigned char char_array_4[4];

  while (in_len--) {
    char_array_3[i++] = *(pbegin++);
    if (i == 3) {
      char_array_4[0] = (char_array_3[0] & 0xfc) >> 2;
      char_array_4[1] = ((char_array_3[0] & 0x03) << 4) + ((char_array_3[1] & 0xf0) >> 4);
      char_array_4[2] = ((char_array_3[1] & 0x0f) << 2) + ((char_array_3[2] & 0xc0) >> 6);
      char_array_4[3] = char_array_3[2] & 0x3f;

      for(i = 0; (i <4) ; i++)
        ret += base64_chars[char_array_4[i]];
      i = 0;
    }
  }

  if (i)
  {
    for(j = i; j < 3; j++)
      char_array_3[j] = '\0';

    char_array_4[0] = ( char_array_3[0] & 0xfc) >> 2;
    char_array_4[1] = ((char_array_3[0] & 0x03) << 4) + ((char_array_3[1] & 0xf0) >> 4);
    char_array_4[2] = ((char_array_3[1] & 0x0f) << 2) + ((char_array_3[2] & 0xc0) >> 6);

    for (j = 0; (j < i + 1); j++)
      ret += base64_chars[char_array_4[j]];

    while((i++ < 3))
      ret += '=';

  }

  return ret;

}


string MailUtils::getEnvUTF8(string key) {
#if defined(_MSC_VER)
    size_t wKeyLength = MultiByteToWideChar( CP_UTF8, 0, key.c_str(), (int)key.length(), 0, 0 );
    std::wstring wKey( wKeyLength, L'\0' );
    MultiByteToWideChar( CP_UTF8, 0, key.c_str(), (int)key.length(), &wKey[0], (int)wKey.length());

    wchar_t wstr[MAX_PATH];
    size_t len = _countof(wstr);
    _wgetenv_s(&len, wstr, len, wKey.c_str());
    wstring_convert<codecvt_utf8<wchar_t>, wchar_t> convert;
    string out = convert.to_bytes(wstr);
    return out;
#else
    char * val = getenv(key.c_str());
    if (val == nullptr) {
        return "";
    }
    return string(val);
#endif
}

bool MailUtils::setEnvUTF8(string key, string value) {
#if defined(_MSC_VER)
    // Convert key to wide string
    size_t wKeyLength = MultiByteToWideChar(CP_UTF8, 0, key.c_str(), (int)key.length(), 0, 0);
    std::wstring wKey(wKeyLength, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, key.c_str(), (int)key.length(), &wKey[0], (int)wKey.length());

    // Convert value to wide string
    size_t wValueLength = MultiByteToWideChar(CP_UTF8, 0, value.c_str(), (int)value.length(), 0, 0);
    std::wstring wValue(wValueLength, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.c_str(), (int)value.length(), &wValue[0], (int)wValue.length());

    return _wputenv_s(wKey.c_str(), wValue.c_str()) == 0;
#else
    return setenv(key.c_str(), value.c_str(), 1) == 0;
#endif
}

json MailUtils::merge(const json &a, const json &b)
{
    json result = a.flatten();
    json tmp = b.flatten();
    
    for (json::iterator it = tmp.begin(); it != tmp.end(); ++it)
    {
        result[it.key()] = it.value();
    }
    
    return result.unflatten();
}

json MailUtils::contactJSONFromAddress(Address * addr) {
    json contact;
    // note: for some reason, using ternarys here doesn't work.
    if (addr->displayName()) {
        contact["name"] = addr->displayName()->UTF8Characters();
    }
    if (addr->mailbox()) {
        contact["email"] = addr->mailbox()->UTF8Characters();
    }
    return contact;
}

Address * MailUtils::addressFromContactJSON(json & j) {
    if (j["name"].is_string()) {
        return Address::addressWithDisplayName(AS_MCSTR(j["name"].get<string>()), AS_MCSTR(j["email"].get<string>()));
    }
    return Address::addressWithMailbox(AS_MCSTR(j["email"].get<string>()));
}

/*
 Two kinds of received-mail address that contactKeyForEmail's prefix list doesn't catch and
 that nobody writes back to: a relay signing with a person's name ("Erin Hewgley via
 DocuSign", "Mats Lewan via LinkedIn", Google Groups), and a reply token minted per message
 ("reply+a1b2c3d4e5f6@reply.github.com", "monorail+v2.463707639@chromium.org"). Only the
 ENVELOPE is in hand when contacts are counted, so List-Id, Precedence and Auto-Submitted
 can't be consulted; this is the address-level approximation the review of Sync #178 asked
 for, and it need not be exhaustive.
 */
bool MailUtils::isAutomatedSender(string name, string email) {
    transform(name.begin(), name.end(), name.begin(), ::tolower);
    if (name.find(" via ") != string::npos) {
        return true;
    }
    // A reply token: "+" followed by eight or more characters that include a digit. People's
    // own plus-addresses ("brian+lists") carry a word, not a token.
    const string local = email.substr(0, email.find('@'));
    const size_t plus = local.find('+');
    if (plus != string::npos) {
        const string tag = local.substr(plus + 1);
        if (tag.size() >= 8 && any_of(tag.begin(), tag.end(), [](unsigned char ch) { return isdigit(ch); })) {
            return true;
        }
    }
    return false;
}

string MailUtils::contactKeyForEmail(string email) {
    
    // lowercase the email
    transform(email.begin(), email.end(), email.begin(), ::tolower);

    // check for anything longer then X - likely autogenerated and not a contact
    if (email.length() > 40) {
        return "";
    }
    // fast check for common prefixes we don't want
    for (string & prefix : unworthyPrefixes) {
        if (equal(email.begin(), email.begin() + min(email.size(), prefix.size()), prefix.begin())) {
            return "";
        }
    }
    
    // check for non-prefix scenarios
    if (email.find("@noreply") != string::npos) { // x@noreply.github.com
        return "";
    }
    if (email.find("@notifications") != string::npos) { // x@notifications.intuit.com
        return "";
    }
    if (email.find("noreply@") != string::npos) { // reservations-noreply@bla.com
        return "";
    }
    
    return email;
}

/*
 The display name a found-in-mail contact should carry, or "" when the header's isn't one.
 Old Apple Mail (2006-2011) wrote the address again in angle brackets as the name, `")"`,
 and quoted encoded-words whose decoded text keeps its quotes, and mailcore parses all of
 them faithfully. Matches the client's ContactDisplayName helper.
 */
string MailUtils::contactNameFromHeader(string name, string email) {
    name = trim(name);
    if (name.size() >= 2 && name.front() == '"' && name.back() == '"') {
        name = trim(name.substr(1, name.size() - 2));
    }

    string bare = name;
    if (bare.size() >= 2 && bare.front() == '<' && bare.back() == '>') {
        bare = trim(bare.substr(1, bare.size() - 2));
    }
    if (toLowerCase(bare) == toLowerCase(trim(email))) {
        return "";
    }

    // Note: any non-ASCII byte counts as a letter, so names in other scripts are kept.
    bool hasLetterOrDigit = any_of(name.begin(), name.end(), [](unsigned char c) {
        return c >= 0x80 || isalnum(c);
    });
    return hasLetterOrDigit ? name : "";
}

int MailUtils::compareEmails(void * a, void * b, void * context) {
    return ((String*)a)->compare((String*)b);
}

string MailUtils::localTimestampForTime(time_t time) {
    // Some messages can have date=-1 if no Date: header is present. Win32
    // doesn't allow this value, so we always convert it to one second past 1970.
    if (time == -1) {
        time = 1;
    }

    char buffer[32];
#if defined(_MSC_VER)
    tm ptm;
    localtime_s(&ptm, &time);
    strftime(buffer, 32, "%Y-%m-%d %H:%M:%S", &ptm);
#else
    tm * ptm = localtime(&time);
    strftime(buffer, 32, "%Y-%m-%d %H:%M:%S", ptm);
#endif
    return string(buffer);
}

string MailUtils::formatDateTimeUTC(time_t time) {
    // Format time as iCalendar UTC date-time for CalDAV time-range filters
    // Format: YYYYMMDDTHHMMSSZ (per RFC 4791 section 9.9)
    char buffer[20];
#if defined(_MSC_VER)
    tm ptm;
    gmtime_s(&ptm, &time);
    strftime(buffer, sizeof(buffer), "%Y%m%dT%H%M%SZ", &ptm);
#else
    tm * ptm = gmtime(&time);
    strftime(buffer, sizeof(buffer), "%Y%m%dT%H%M%SZ", ptm);
#endif
    return string(buffer);
}

string MailUtils::namespacePrefixOrBlank(IMAPSession * session) {
    if (!session->defaultNamespace()->mainPrefix()) {
        return "";
    }
    return session->defaultNamespace()->mainPrefix()->UTF8Characters();
}

vector<string> MailUtils::roles() {
    return {"all", "sent", "drafts", "spam", "important", "starred", "archive", "inbox", "trash", "snoozed"};
}

// An \All mailbox (role "all") is a *duplicate view* of messages that also live in Inbox /
// Sent / Archive - ProtonMail Bridge's "All Mail" is the common case - so it is neither synced
// nor searched (#137). Gmail is the one provider where All Mail is the *primary* message store,
// synced alongside spam/trash with the rest derived from X-GM-LABELS. The containerFolder
// clause keeps a Bridge build that does not advertise SPECIAL-USE (leaving "All Mail" without
// a role) on the same rule.
bool MailUtils::isDuplicateAllMail(Account * account, Folder * folder, bool isGmail) {
    return (!isGmail && folder->role() == "all") ||
           (account->containerFolder() != "" && folder->path() == "All Mail");
}

string MailUtils::roleForFolder(string containerFolderPath, string mainPrefix, IMAPFolder * folder) {
    string role = MailUtils::roleForFolderViaFlags(mainPrefix, folder);
    if (role == "") {
        role = MailUtils::roleForFolderViaPath(containerFolderPath, mainPrefix, folder);
    }
    return role;
}

string MailUtils::roleForFolderViaFlags(string mainPrefix, IMAPFolder * folder) {
    IMAPFolderFlag flags = folder->flags();
    
    if (flags & IMAPFolderFlagAll) {
        return "all";
    }
    if (flags & IMAPFolderFlagSentMail) {
        return "sent";
    }
    if (flags & IMAPFolderFlagDrafts) {
        return "drafts";
    }
    if (flags & IMAPFolderFlagJunk) {
        return "spam";
    }
    if (flags & IMAPFolderFlagSpam) {
        return "spam";
    }
    if (flags & IMAPFolderFlagImportant) {
        return "important";
    }
    if (flags & IMAPFolderFlagStarred) {
        return "starred";
    }
    if (flags & IMAPFolderFlagInbox) {
        return "inbox";
    }
    if (flags & IMAPFolderFlagTrash) {
        return "trash";
    }
    if (flags & IMAPFolderFlagArchive) {
        return "archive";
    }
    return "";
}

// The folder's path without the namespace prefix or the delimiter that follows it.
static string _pathInNamespace(string mainPrefix, IMAPFolder * folder) {
    string delimiter {folder->delimiter()};
    string path = string(folder->path()->UTF8Characters());

    if ((mainPrefix.size() > 0) && (path.size() > mainPrefix.size()) && (path.substr(0, mainPrefix.size()) == mainPrefix)) {
        path = path.substr(mainPrefix.size());
    }
    if (path.size() > 1 && path.substr(0, 1) == delimiter) {
        path = path.substr(1);
    }
    return path;
}

string MailUtils::roleForFolderViaPath(string containerFolderPath, string mainPrefix, IMAPFolder * folder) {
    string role = MailUtils::roleForMailspringFolder(containerFolderPath, mainPrefix, folder);
    if (role != "") {
        return role;
    }

    // COMMON_FOLDER_NAMES is keyed by lowercase UTF-8, but LIST returns non-ASCII names in
    // modified UTF-7 (RFC 3501 5.1.3), e.g. "Ko&AWE-" for "Koš".
    string unprefixedPath = _pathInNamespace(mainPrefix, folder);
    String * name = AS_MCSTR(unprefixedPath);
    if (unprefixedPath.find('&') != string::npos) {
        String * decoded = name->mUTF7DecodedString();
        if (decoded != nullptr) {
            name = decoded;
        }
    }
    auto common = COMMON_FOLDER_NAMES.find(name->lowercaseString()->UTF8Characters());
    if (common != COMMON_FOLDER_NAMES.end()) {
        return common->second;
    }

    return "";
}

// In our Mailspring folders, folder names are roles: [Mailspring]/Snoozed is snoozed.
string MailUtils::roleForMailspringFolder(string containerFolderPath, string mainPrefix, IMAPFolder * folder) {
    string delimiter {folder->delimiter()};
    string path = _pathInNamespace(mainPrefix, folder);
    transform(path.begin(), path.end(), path.begin(), ::tolower);

    for (string prefix : {MAILSPRING_FOLDER_PREFIX_V1, MAILSPRING_FOLDER_PREFIX_V2, containerFolderPath}) {
        if (prefix == "") {
            continue;
        }
        prefix += delimiter;
        transform(prefix.begin(), prefix.end(), prefix.begin(), ::tolower);
        if (path.size() > prefix.size() && path.substr(0, prefix.size()) == prefix) {
            return path.substr(prefix.size());
        }
    }
    return "";
}

static string _roleForGmailSystemMailbox(IMAPFolder * folder) {
    string path = string(folder->path()->UTF8Characters());
    transform(path.begin(), path.end(), path.begin(), ::toupper);
    if (path == "INBOX") {
        return "inbox";
    }
    for (auto & mailbox : GMAIL_SYSTEM_MAILBOXES) {
        if (folder->flags() & mailbox.listFlag) {
            return mailbox.role;
        }
    }
    return "";
}

/*
 Roles for a Gmail LIST response, in the same order. Gmail's system mailboxes take theirs from
 GMAIL_SYSTEM_MAILBOXES and INBOX from its name. The one role Gmail doesn't give is snoozed,
 which goes to the first of Mailspring's Snoozed labels (a legacy [Mailspring]/Snoozed can sit
 beside Mailspring/Snoozed). Every other label has none: labelForXGMLabelName resolves \Sent
 through the role, and the client archives into an "archive" label in place of All Mail.
*/
vector<string> MailUtils::rolesForGmailFolders(string containerFolderPath, string mainPrefix, Array * folders) {
    vector<string> result;
    bool snoozedAssigned = false;
    for (unsigned int ii = 0; ii < folders->count(); ii++) {
        IMAPFolder * folder = (IMAPFolder *)folders->objectAtIndex(ii);
        string role = _roleForGmailSystemMailbox(folder);
        if (role == "" && !snoozedAssigned && MailUtils::roleForMailspringFolder(containerFolderPath, mainPrefix, folder) == "snoozed") {
            role = "snoozed";
            snoozedAssigned = true;
        }
        result.push_back(role);
    }
    return result;
}

string MailUtils::roleForGmailLabelName(const string & xgmLabel) {
    for (auto & mailbox : GMAIL_SYSTEM_MAILBOXES) {
        if (mailbox.xgmLabel != "" && mailbox.xgmLabel == xgmLabel) {
            return mailbox.role;
        }
    }
    return "";
}

// files/<id[0:2]>/<id[2:4]>/<id>/, the layout the client's AttachmentStore reads.
static vector<string> directoryLevelsForFile(string root, string id) {
    transform(id.begin(), id.end(), id.begin(), ::tolower);
    vector<string> levels { root };
    for (const string & part : { id.substr(0, 2), id.substr(2, 2), id }) {
        levels.push_back(levels.back() + FS_PATH_SEP + part);
    }
    return levels;
}

string MailUtils::filesRootPath() {
    return getEnvUTF8("CONFIG_DIR_PATH") + FS_PATH_SEP + "files";
}

string MailUtils::directoryForFile(string root, string fileId) {
    return directoryLevelsForFile(root, fileId).back();
}

string MailUtils::pathForFile(string root, File * file, bool create) {
    vector<string> levels = directoryLevelsForFile(root, file->id());
    if (create) {
        for (const string & level : levels) {
            if (!create_directory(level)) { return ""; }
        }
    }
    return levels.back() + FS_PATH_SEP + file->filenameOnDisk();
}

AttachmentCacheReadLock::AttachmentCacheReadLock() try :
    database(MailUtils::getEnvUTF8("CONFIG_DIR_PATH") + FS_PATH_SEP + "attachment-cache-lock.sqlite",
             SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE, 30000) {
    database.exec("BEGIN");
    SQLite::Statement read(database, "SELECT count(*) FROM sqlite_master");
    read.executeStep();
} catch (const SQLite::Exception & ex) {
    throw SyncException("attachment-cache-busy", ex.what(), true);
}

string MailUtils::partialPathForFile(const string & finalPath) {
    static std::atomic<unsigned long long> nextPartial { 0 };
    size_t separator = finalPath.find_last_of(FS_PATH_SEP);
    string directory = separator == string::npos ? "" : finalPath.substr(0, separator + 1);
#ifdef _MSC_VER
    auto processId = GetCurrentProcessId();
#else
    auto processId = getpid();
#endif
    return directory + ".partial-" + std::to_string(processId) + "-" + std::to_string(nextPartial++);
}

bool MailUtils::publishFileAtomically(const string & partialPath, const string & finalPath) {
#ifdef _MSC_VER
    wstring_convert<codecvt_utf8<wchar_t>, wchar_t> convert;
    return MoveFileExW(convert.from_bytes(partialPath).c_str(), convert.from_bytes(finalPath).c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    return std::rename(partialPath.c_str(), finalPath.c_str()) == 0;
#endif
}

shared_ptr<Label> MailUtils::labelForXGMLabelName(string mlname, vector<shared_ptr<Label>> allLabels) {
    for (const auto & label : allLabels) {
        if (label->path() == mlname) {
            return label;
        }
    }
    
    // A system label is shown by the Label with its role (GMAIL_SYSTEM_MAILBOXES): \Sent is
    // "[Gmail]/Sent Mail" or its localized name, \Inbox is INBOX. None has it while the user
    // hides that label from IMAP, which is expected and not worth a log line.
    string role = MailUtils::roleForGmailLabelName(mlname);
    if (role != "") {
        for (const auto & label : allLabels) {
            if (label->role() == role) {
                return label;
            }
        }
        return shared_ptr<Label>{};
    }

    cout << "\n\nIMPORTANT --- Label not found: " << mlname;
    return shared_ptr<Label>{};
}

vector<Query> MailUtils::queriesForUIDRangesInIndexSet(string folderId, IndexSet * set) {
    vector<Query> results {};
    vector<uint32_t> uids {};
    
    for (int ii = 0; ii < set->rangesCount(); ii++) {
        uint64_t left = RangeLeftBound(set->allRanges()[ii]);
        uint64_t right = RangeRightBound(set->allRanges()[ii]);

        spdlog::get("logger")->info("- Building queries for range {}-{}", left, right);

        if (left == UINT64_MAX) {
            // an empty range
            continue;
        }

        if (left > right) {
            // an invalid range
            spdlog::get("logger")->error("- IndexSet UID range ({}-{}) has a lower bound greater than it's upper bound.", left, right);
            continue;
        }

        if (right == UINT64_MAX) {
            // this range has a * upper bound, we need to represent it as a "uid > X" query.
            results.push_back(Query().equal("folderId", folderId).gte("remoteUID", left));
        } else if (right - left > 50) {
            // this range has many items, just express it as a bounded range query. Both ends
            // are inclusive because IndexSet ranges are. It has to be one BETWEEN clause -
            // Query keys clauses by column, so chaining gte() and lte() drops the lower bound.
            results.push_back(Query().equal("folderId", folderId).betweenInclusive("remoteUID", left, right));
        } else {
            // this range has a few items, throw them in a pile and we'll make a few queries for these specific UIDs
            for (uint64_t x = left; x <= right; x ++) {
                uids.push_back((uint32_t)x);
            }
        }
    }

    if (uids.size() > 0) {
        for (vector<uint32_t> chunk : MailUtils::chunksOfVector(uids, 200)) {
            results.push_back(Query().equal("folderId", folderId).equal("remoteUID", chunk));
        }
    }

    return results;
}

vector<uint32_t> MailUtils::uidsOfArray(Array * array) {
    vector<uint32_t> uids {};
    uids.reserve(array->count());
    for (int ii = 0; ii < array->count(); ii++) {
        uids.push_back(((IMAPMessage*)array->objectAtIndex(ii))->uid());
    }
    return uids;
}

string MailUtils::idForFolder(string accountId, string folderPath) {
    vector<unsigned char> hash(32);
    string src_str = accountId + ":" + folderPath;
    picosha2::hash256(src_str.begin(), src_str.end(), hash.begin(), hash.end());
    return toBase58(hash.data(), 30);
}

string MailUtils::idForFile(Message * message, Attachment * attachment) {
    vector<unsigned char> hash(32);
    string src_str = message->id() + ":" + message->accountId();
    bool has_something_unique = false;
    
    if (attachment->partID() != nullptr) {
        src_str = src_str + ":" + attachment->partID()->UTF8Characters();
        has_something_unique = true;
    }
    if (attachment->uniqueID() != nullptr) {
        src_str = src_str + ":" + attachment->uniqueID()->UTF8Characters();
        has_something_unique = true;
    }
    
    if (has_something_unique == false) {
        string description = attachment->description()->UTF8Characters();
        spdlog::get("logger")->warn("Encountered an attachment with no partID or uniqueID to form a unique ID. Falling back to description. Debug Info:\n" + description);
        src_str = src_str + ":" + description;
    }
    
    picosha2::hash256(src_str.begin(), src_str.end(), hash.begin(), hash.end());
    return toBase58(hash.data(), 30);
}

string MailUtils::idRandomlyGenerated() {
    static const string charset = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ1234567890";
    // One generator per thread, seeded from the OS entropy source. Mailspring runs one mailsync
    // process per account against a shared database, and Contact / ContactGroup use these IDs as
    // their sole primary key - a time-seeded generator produced identical ID streams in two
    // processes launched in the same second, and the second insert died on a UNIQUE violation.
    static thread_local std::mt19937 generator{std::random_device{}()};
    std::uniform_int_distribution<size_t> pick(0, charset.length() - 1);

    string result;
    result.resize(40);
    for (int i = 0; i < 40; i++) {
        result[i] = charset[pick(generator)];
    }
    return result;
}

string MailUtils::idForDraftHeaderMessageId(string accountId, string headerMessageId)
{
    vector<unsigned char> hash(32);
    string src_str = accountId + ":" + headerMessageId;
    picosha2::hash256(src_str.begin(), src_str.end(), hash.begin(), hash.end());
    return toBase58(hash.data(), 30);
}

/*
 The rowid of a model's ContactSearch or EventSearch row. FTS5 can only look a row up by rowid
 or MATCH (the content_id column is UNINDEXED, so `WHERE content_id = ?` reads the whole table),
 and the model's own rowid is no substitute because VACUUM renumbers it. Deriving the rowid from
 the id means it never has to be stored. Two ids sharing one of 2^63 values is not a concern at
 address-book scale; if it happened, INSERT OR REPLACE would leave one of them unsearchable.
 */
long long MailUtils::searchRowIdForId(const string & id)
{
    vector<unsigned char> hash(32);
    picosha2::hash256(id.begin(), id.end(), hash.begin(), hash.end());
    uint64_t value = 0;
    for (int i = 0; i < 8; i++) {
        value = (value << 8) | hash[i];
    }
    return (long long)(value & INT64_MAX);
}

#define SCHEMA_1_START_DATE 1518652800 // 2/15/2018

static int _baseIDSchemaVersion = 0;

void MailUtils::setBaseIDVersion(time_t identityCreationDate) {
    if (identityCreationDate > SCHEMA_1_START_DATE) {
        _baseIDSchemaVersion = 1;
    } else {
        _baseIDSchemaVersion = 0;
    }
    spdlog::get("logger")->info("Identity created at {} - using ID Schema {}", identityCreationDate, _baseIDSchemaVersion);
}

string MailUtils::idForEvent(string accountId, string calendarId, string icsUID, string recurrenceId) {
    // Use icsUID (iCalendar UID) for stable IDs across event modifications.
    // The etag changes on every modification, but icsUID is the stable identifier.
    // For recurring event exceptions, include recurrenceId to distinguish from master.
    string src_str = accountId;
    src_str = src_str.append("-");
    src_str = src_str.append(calendarId);
    src_str = src_str.append("-");
    src_str = src_str.append(icsUID);
    if (!recurrenceId.empty()) {
        src_str = src_str.append("-");
        src_str = src_str.append(recurrenceId);
    }
    vector<unsigned char> hash(32);
    picosha2::hash256(src_str.begin(), src_str.end(), hash.begin(), hash.end());
    return toBase58(hash.data(), 30);
}

string MailUtils::idForCalendar(string accountId, string url) {
    string src_str = accountId;
    src_str = src_str.append("-");
    src_str = src_str.append(url);
    vector<unsigned char> hash(32);
    picosha2::hash256(src_str.begin(), src_str.end(), hash.begin(), hash.end());
    return toBase58(hash.data(), 30);
}

string MailUtils::idForMessage(string accountId, string folderPath, IMAPMessage * msg) {
    
    /* I want to correct flaws in the ID algorithm, but changing this will cause
     duplicate messages to appear in threads and message metadata to be lost.
     
     - Use the new scheme for ANY messages dated > 2/15/2018
     - Use the new scheme for ALL messages if identity was created after 2/15/2018
     
     This should ensure that:
     - old users get old IDs on old mail, new IDs on new mail
     - new users get new IDs on all mail
     
     Scheme is 0 or 1
    */
    int scheme = _baseIDSchemaVersion;
    if (msg->header()->date() > SCHEMA_1_START_DATE || msg->header()->date() <= 0) {
        scheme = 1;
    }
    
    Array * addresses = new Array();
    addresses->addObjectsFromArray(msg->header()->to());
    addresses->addObjectsFromArray(msg->header()->cc());
    addresses->addObjectsFromArray(msg->header()->bcc());
    
    Array * emails = new Array();
    for (int i = 0; i < addresses->count(); i ++) {
        Address * addr = (Address*)addresses->objectAtIndex(i);
        emails->addObject(addr->mailbox());
    }
    
    emails->sortArray(compareEmails, NULL);
    
    String * participants = emails->componentsJoinedByString(MCSTR(""));

    addresses->release();
    emails->release();
    
    String * messageID = msg->header()->isMessageIDAutoGenerated() ? MCSTR("") : msg->header()->messageID();
    String * subject = msg->header()->subject();
    
    string src_str = accountId;
    src_str = src_str.append("-");
    if (scheme == 1) {
        time_t date = msg->header()->date();
        if (date == -1) {
            date = msg->header()->receivedDate();
        }
        if (date > 0) {
            // Use the unix timestamp, not a formatted (localized) date
            src_str = src_str.append(to_string(date));
        } else {
            // This message has no date information and subject + recipients alone are not enough
            // to build a stable ID across the mailbox.
            
            // As a fallback, we use the Folder + UID. The UID /will/ change when UIDInvalidity
            // occurs and if the message is moved to another folder, but seeing it as a delete +
            // create (and losing metadata) is better than sync thrashing caused by it thinking
            // many UIDs are all the same message.
            src_str = src_str.append(folderPath + ":" + to_string(msg->uid()));
        }
    } else {
        src_str = src_str.append(localTimestampForTime(msg->header()->date()));
    }
    if (subject) {
        src_str = src_str.append(subject->UTF8Characters());
    }
    src_str = src_str.append("-");
    src_str = src_str.append(participants->UTF8Characters());
    src_str = src_str.append("-");
    src_str = src_str.append(messageID->UTF8Characters());

    vector<unsigned char> hash(32);
    picosha2::hash256(src_str.begin(), src_str.end(), hash.begin(), hash.end());
    return toBase58(hash.data(), 30);
}

string MailUtils::qmarks(size_t count) {
    if (count == 0) {
        return "";
    }
    string qmarks{"?"};
    for (int i = 1; i < count; i ++) {
        qmarks = qmarks + ",?";
    }
    return qmarks;
}

string MailUtils::qmarkSets(size_t count, size_t perSet) {
    if (count == 0) {
        return "";
    }
    string one = "(" + MailUtils::qmarks(perSet) + ")";
    string qmarks{one};
    for (int i = 1; i < count; i ++) {
        qmarks = qmarks + "," + one;
    }
    return qmarks;
}

// *******************************
// Sessions and Logging

static bool _verboseLogging = false;

void MailUtils::enableVerboseLogging() {
    _verboseLogging = true;
}

bool MailUtils::isVerboseLoggingEnabled() {
    return _verboseLogging;
}

// libetpan logs each 4 KB stream write, so a cap per record would still log a whole APPEND or
// SMTP DATA and rotate the 5 MB log.
static const size_t SENT_RUN_LOG_LIMIT = 4096;

class MailcoreSPDLogger : public ConnectionLogger {
    size_t _sentRunBytes = 0;

  public:
    void log(void *sender, ConnectionLogType logType, Data *buffer) {
        string logTypeString{"unknown"};
        switch (logType)
        {
        case ConnectionLogTypeReceived:
            logTypeString = "recv";
            break;

        case ConnectionLogTypeSent:
            logTypeString = "sent";
            break;

        // mailcore tags AUTH commands and their credential payloads (passwords,
        // XOAUTH2 bearer tokens) as private; they must never reach the log.
        case ConnectionLogTypeSentPrivate:
            return;

        case ConnectionLogTypeErrorParse:
            logTypeString = "error-parse";
            break;

        case ConnectionLogTypeErrorReceived:
            logTypeString = "error-received";
            break;

        case ConnectionLogTypeErrorSent:
            logTypeString = "error-sent";
            break;

        default:
            break;
        }
        string msg;
        if (logType == ConnectionLogTypeSent) {
            size_t logged = min(_sentRunBytes, SENT_RUN_LOG_LIMIT);
            _sentRunBytes += buffer->length();
            if (logged == SENT_RUN_LOG_LIMIT) {
                return;
            }
            msg = buffer->stringWithCharset("UTF-8")->UTF8Characters();
            msg.resize(min(msg.size(), SENT_RUN_LOG_LIMIT - logged));
        } else {
            if (_sentRunBytes > SENT_RUN_LOG_LIMIT) {
                spdlog::get("logger")->info("sent [{} bytes not logged]", _sentRunBytes - SENT_RUN_LOG_LIMIT);
            }
            _sentRunBytes = 0;
            msg = buffer != nullptr ? buffer->stringWithCharset("UTF-8")->UTF8Characters() : "";
        }
        spdlog::get("logger")->info("{} {}", logTypeString, msg);
    }
};

// OpenSSL reports "error:0A00018A:SSL routines::dh key too small". Only the reason
// after the last "::" is worth showing; the full string stays in the connection log.
static string _tlsRejectionReason(mailcore::String * tlsErrorDescription) {
    if (tlsErrorDescription == nullptr) {
        return "";
    }
    string reason = tlsErrorDescription->UTF8Characters();
    size_t sep = reason.rfind("::");
    if (sep != string::npos && sep + 2 < reason.size()) {
        reason = reason.substr(sep + 2);
    }
    return reason;
}

string MailUtils::certificateSHA256(Data * der) {
    const unsigned char * bytes = (const unsigned char *) der->bytes();
    return picosha2::hash256_hex_string(bytes, bytes + der->length());
}

static string _certificateFingerprintAdvice(Array * chain, String * acceptedSHA256) {
    if (chain == nullptr || chain->count() == 0) {
        return "";
    }
    string presented = MailUtils::certificateSHA256((Data *) chain->objectAtIndex(0));
    string accepted = acceptedSHA256 != nullptr ? acceptedSHA256->lowercaseString()->UTF8Characters() : "";
    string advice = "The server presented the certificate with SHA-256 fingerprint " + presented;
    if (accepted != "" && accepted != presented) {
        advice += ", not the certificate accepted for this account (" + accepted +
                  "). The server's certificate has changed since it was accepted. ";
    } else {
        advice += ". ";
    }
    return advice;
}

static string _tlsFailureAdvice(mailcore::ErrorCode err, mailcore::String * tlsErrorDescription, bool obsoleteTLSAllowed,
                                Array * certificateChain, String * acceptedCertificateSHA256) {
    string reason = _tlsRejectionReason(tlsErrorDescription);

    // A certificate rejection carries no TLS reason string: mailcore runs checkCertificate()
    // after the handshake has already succeeded, and IMAPSession::connect releases the
    // description unless OpenSSL rejected the negotiation itself, so this case cannot be
    // gated on one. It must also never point at "Allow insecure SSL", which only lowers the
    // OpenSSL handshake security level and leaves validation on.
    //
    // The trust store is necessary but not always sufficient on macOS. The check there is
    // SecPolicyCreateSSL(true, hostname), and under Apple's requirements for trusted
    // certificates in iOS 13 / macOS 10.15 a TLS server certificate is rejected however the
    // user has trusted it if it is SHA-1 signed, carries an RSA key under 2048 bits, has no
    // DNS SAN, lacks the serverAuth EKU, or is valid for more than 825 days. The advice says
    // so rather than promising that installing the certificate is always enough.
    if (err == mailcore::ErrorCertificate) {
        string advice = "Mailspring could not verify this server's certificate";
        advice += reason.empty() ? string(". ") : " (" + reason + "). ";
        advice += _certificateFingerprintAdvice(certificateChain, acceptedCertificateSHA256);
        advice += "Reconnect the account to review the certificate and accept it. If it is self-signed "
                  "or issued by a private certificate authority, you can instead install it in your "
                  "operating system's trust store (Keychain Access on macOS, the Windows certificate "
                  "store, or the system CA directory on Linux) - on macOS it must also meet Apple's "
                  "current requirements for TLS server certificates.";
        return advice;
    }

    // Otherwise only speak up when negotiating the connection is what failed, and only when
    // OpenSSL said why. Anything later - authentication above all - has its own cause. A
    // successful connect() clears the reason, so a dropped connection afterwards has none.
    if (err != mailcore::ErrorConnection &&
        err != mailcore::ErrorTLSNotAvailable &&
        err != mailcore::ErrorStartTLSNotAvailable) {
        return "";
    }
    if (reason.empty()) {
        return "";
    }

    string advice = "The server rejected the secure connection (" + reason + "). ";
    advice += "This server uses outdated encryption.";

    if (!obsoleteTLSAllowed) {
        advice += " Enabling \"Allow insecure SSL\" in this account's settings may allow Mailspring to connect.";
    }
    return advice;
}

string MailUtils::tlsFailureAdvice(mailcore::ErrorCode err, IMAPSession & session) {
    return _tlsFailureAdvice(err, session.lastTLSErrorDescription(), session.isObsoleteTLSAllowed(),
                             session.lastCertificateChain(), session.acceptedCertificateSHA256());
}

string MailUtils::tlsFailureAdvice(mailcore::ErrorCode err, SMTPSession & session) {
    return _tlsFailureAdvice(err, session.lastTLSErrorDescription(), session.isObsoleteTLSAllowed(),
                             session.lastCertificateChain(), session.acceptedCertificateSHA256());
}

void MailUtils::configureSessionForAccount(IMAPSession &session, shared_ptr<Account> account) {
    if (account->refreshToken() != "") {
        XOAuth2Parts parts = SharedXOAuth2TokenManager()->partsForAccount(account);
        session.setUsername(AS_MCSTR(parts.username));
        session.setOAuth2Token(AS_MCSTR(parts.accessToken));
        session.setAuthType(AuthTypeXOAuth2);
    } else {
        session.setUsername(AS_MCSTR(account->IMAPUsername()));
        session.setPassword(AS_MCSTR(account->IMAPPassword()));
    }
    session.setHostname(AS_MCSTR(account->IMAPHost()));
    session.setPort(account->IMAPPort());

    // Coremail servers reject SELECT with "Unsafe Login" until the client sends RFC 2971
    // ID. MailCore sends this identity only to servers whose greeting is Coremail's.
    IMAPIdentity clientIdentity;
    clientIdentity.setName(MCSTR("Mailspring"));
    clientIdentity.setVersion(MCSTR("1.0"));
    clientIdentity.setVendor(MCSTR("Foundry 376"));
    clientIdentity.setInfoForKey(MCSTR("support-email"), MCSTR("support@getmailspring.com"));
    session.setClientIdentity(&clientIdentity);

    if (account->IMAPSecurity() == "SSL / TLS") {
        session.setConnectionType(ConnectionType::ConnectionTypeTLS);
    } else if (account->IMAPSecurity() == "STARTTLS") {
        session.setConnectionType(ConnectionType::ConnectionTypeStartTLS);
    } else {
        session.setConnectionType(ConnectionType::ConnectionTypeClear);
    }
    // Certificate validation stays enabled for every account: mailcore checks the chain
    // against the operating system trust store (SecTrust on macOS, the CryptoAPI chain
    // engine on Windows, the OpenSSL CA paths on Linux) and the hostname against its
    // subjectAltNames. A certificate that fails is still used when it is exactly the one
    // the user reviewed and accepted, such as ProtonMail Bridge's self-signed certificate.
    // "Allow insecure SSL" only lowers the OpenSSL handshake security level to 0, for
    // undersized DH groups and legacy protocol versions, and never weakens validation.
    if (account->IMAPAllowInsecureSSL()) {
        session.setObsoleteTLSAllowed(true);
    }
    if (account->IMAPCertificateSHA256() != "") {
        session.setAcceptedCertificateSHA256(AS_MCSTR(account->IMAPCertificateSHA256()));
    }

    // iCloud's QRESYNC implementation has known issues: it returns malformed VANISHED
    // responses and doesn't send the ENABLED untagged response per RFC. This causes
    // messages to be incorrectly detected as deleted. Disable QRESYNC before login
    // so the ENABLE QRESYNC command is never sent to the server.
    // See: https://developer.apple.com/forums/thread/694251
    if (account->isICloud()) {
        session.setQResyncEnabled(false);
    }

    if (_verboseLogging) {
        session.setConnectionLogger(new MailcoreSPDLogger());
    }
}

void MailUtils::configureSessionForAccount(SMTPSession & session, shared_ptr<Account> account) {
    if (account->refreshToken() != "") {
        XOAuth2Parts parts = SharedXOAuth2TokenManager()->partsForAccount(account);
        // O365 shared mailboxes authenticate IMAP as the shared mailbox, but SMTP AUTH
        // only accepts the signed-in user's identity, so a distinct smtp_username must
        // take precedence over the IMAP-derived XOAuth2 username here.
        string smtpUsername = account->SMTPUsername() != "" ? account->SMTPUsername() : parts.username;
        session.setUsername(AS_MCSTR(smtpUsername));
        session.setOAuth2Token(AS_MCSTR(parts.accessToken));
        session.setAuthType(AuthTypeXOAuth2);
    } else {
        session.setUsername(AS_MCSTR(account->SMTPUsername()));
        session.setPassword(AS_MCSTR(account->SMTPPassword()));
    }
    session.setHostname(AS_MCSTR(account->SMTPHost()));
    session.setPort(account->SMTPPort());
    if (account->SMTPSecurity() == "SSL / TLS") {
        session.setConnectionType(ConnectionType::ConnectionTypeTLS);
    } else if (account->SMTPSecurity() == "STARTTLS") {
        session.setConnectionType(ConnectionType::ConnectionTypeStartTLS);
    } else {
        session.setConnectionType(ConnectionType::ConnectionTypeClear);
    }
    // See the IMAP overload above.
    if (account->SMTPAllowInsecureSSL()) {
        session.setObsoleteTLSAllowed(true);
    }
    if (account->SMTPCertificateSHA256() != "") {
        session.setAcceptedCertificateSHA256(AS_MCSTR(account->SMTPCertificateSHA256()));
    }

    if (_verboseLogging) {
        session.setConnectionLogger(new MailcoreSPDLogger());
    }
}

IMAPMessagesRequestKind MailUtils::messagesRequestKindFor(IndexSet * capabilities, bool heavyOrNeedToComputeIDs) {
    bool gmail = capabilities->containsIndex(IMAPCapabilityGmail);
    
    if (heavyOrNeedToComputeIDs) {
        if (gmail) {
            return IMAPMessagesRequestKind(IMAPMessagesRequestKindHeaders | IMAPMessagesRequestKindInternalDate | IMAPMessagesRequestKindFlags | IMAPMessagesRequestKindGmailLabels | IMAPMessagesRequestKindGmailThreadID | IMAPMessagesRequestKindGmailMessageID);
        }
        return IMAPMessagesRequestKind(IMAPMessagesRequestKindHeaders | IMAPMessagesRequestKindInternalDate | IMAPMessagesRequestKindFlags);
    }
    
    if (gmail) {
        return IMAPMessagesRequestKind(IMAPMessagesRequestKindFlags | IMAPMessagesRequestKindGmailLabels);
    }
    return IMAPMessagesRequestKind(IMAPMessagesRequestKindFlags);
}


// *******************************
// Worker Sleep Implementation

std::mutex workerSleepMtx;
std::condition_variable workerSleepCV;
uint64_t workerWakes = 0;

uint64_t MailUtils::workerWakeGeneration() {
    lock_guard<mutex> lck(workerSleepMtx);
    return workerWakes;
}

void MailUtils::sleepWorkerUntilWakeOrSec(int sec) {
    sleepWorkerUntilWakeOrSec(sec, workerWakeGeneration());
}

void MailUtils::sleepWorkerUntilWakeOrSec(int sec, uint64_t sinceWake) {
    auto desiredTime = std::chrono::system_clock::now();
    desiredTime += chrono::milliseconds(sec * 1000);
    unique_lock<mutex> lck(workerSleepMtx);
    workerSleepCV.wait_until(lck, desiredTime, [&] { return workerWakes != sinceWake; });
}

void MailUtils::wakeAllWorkers() {
    // wake sync workers that sleep between cycles
    {
        lock_guard<mutex> lck(workerSleepMtx);
        workerWakes += 1;
        workerSleepCV.notify_all();
    }
    
    // wake the metadata expiration thread to look for metadata
    // that may have missed it's expiration
    WakeAllMetadataExpirationWorkers();
}
