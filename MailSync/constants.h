//
//  constants.h
//  MailSync
//
//  Created by Ben Gotow on 6/15/17.
//  Copyright © 2017 Foundry 376. All rights reserved.
//
//  Use of this file is subject to the terms and conditions defined
//  in 'LICENSE.md', which is part of the Mailspring-Sync package.
//
#include <map>
#include <libetpan/mailsmtp_types.h>

#ifndef constants_h
#define constants_h

#define AS_MCSTR(X)         mailcore::String::uniquedStringWithUTF8Characters(X.c_str())
#ifdef _MSC_VER
// On Windows with newer ICU, UChar is char16_t not wchar_t, so we need reinterpret_cast
#define AS_WIDE_MCSTR(X)    mailcore::String::stringWithCharacters(reinterpret_cast<const UChar*>(X.c_str()))
#else
#define AS_WIDE_MCSTR(X)    mailcore::String::stringWithCharacters(X.c_str())
#endif

#if defined _WIN32 || defined __CYGWIN__
static string FS_PATH_SEP = "\\";
#else
static string FS_PATH_SEP = "/";
#endif

static string MAILSPRING_FOLDER_PREFIX_V1 = "[Mailspring]";
static string MAILSPRING_FOLDER_PREFIX_V2 = "Mailspring";

// These keys are saved to the folder object's "localStatus".
// Starred keys are used in the client to show sync progress.
#define LS_BUSY                     "busy"           // *
#define LS_UIDNEXT                  "uidnext"        // *
#define LS_SYNCED_MIN_UID           "syncedMinUID"   // *
#define LS_BODIES_PRESENT           "bodiesPresent"  // *
#define LS_BODIES_WANTED            "bodiesWanted"   // *
#define LS_LAST_CLEANUP             "lastCleanup"
#define LS_BODY_SYNC_DAYS           "bodySyncDays"   // the --body-sync-days of the last cleanup
/// IMPORTANT: deep/shallow are only used for some IMAP servers
#define LS_LAST_SHALLOW             "lastShallow"
#define LS_LAST_DEEP                "lastDeep"
#define LS_HIGHESTMODSEQ            "highestmodseq"
#define LS_UIDVALIDITY              "uidvalidity"
#define LS_UIDVALIDITY_RESET_COUNT  "uidvalidityResetCount"
#define LS_MESSAGE_COUNT            "messageCount"
#define LS_UNSEEN_COUNT             "unseenCount"
#define LS_RECENT_COUNT             "recentCount"
#define LS_SERVER_SAVES_SENT        "serverSavesSent" // Sent only: the SMTP server has filed a copy

// How long after a send a later copy in Sent is taken to be the server's late copy of it.
#define SENT_COPY_CLEANUP_WINDOW    (30 * 60)

// How much of each message's text ThreadSearch.body holds, in UTF-16 code units as mailcore
// counts them. Existing databases also hold text indexed at SEARCH_BODY_LEGACY_LENGTH, which
// MailProcessor::appendToThreadSearchContent extends in place when the body is fetched again.
#define SEARCH_BODY_MAX_LENGTH      15000
#define SEARCH_BODY_LEGACY_LENGTH   5000

// Microsoft Graph documents a 4 MB request limit. A message is uploaded as base64 MIME, so
// attachments are moved out of it until it fits and added to the draft one request each: in
// one POST below 3 MB, otherwise through an upload session, whose chunks must be multiples of
// 320 KiB. https://learn.microsoft.com/en-us/graph/outlook-large-attachments
//
// Observed on outlook.com and Exchange Online (2026-10-22), GRAPH_MAX_REQUEST_BYTES is very
// conservative: drafts were created from base64 MIME of up to 20 MB, and refused with
// ErrorMessageSizeExceeded at 36 MB. A 2,999,999-byte attachment POST (a 4,000,130-byte
// request) and upload sessions for 1 MB files both succeeded. Moving attachments out is still
// what lets a message reach the client's 25 MB attachment limit: base64 MIME of 25 MB of
// attachments is about 45 MB. Exchange also throttles each app at roughly 150 MB uploaded
// per mailbox per 5 minutes (429 ApplicationThrottled, "IncomingBytes limit").
#define GRAPH_MAX_REQUEST_BYTES         (3500 * 1024)
#define GRAPH_MIN_UPLOAD_SESSION_BYTES  3000000
#define GRAPH_UPLOAD_CHUNK_BYTES        (10 * 320 * 1024)

static vector<string> ACCOUNT_RESET_QUERIES = {
    "DELETE FROM `ThreadCounts` WHERE `categoryId` IN (SELECT id FROM `Folder` WHERE `accountId` = ?)",
    "DELETE FROM `ThreadCounts` WHERE `categoryId` IN (SELECT id FROM `Label` WHERE `accountId` = ?)",
    "DELETE FROM `ThreadCategory` WHERE `id` IN (SELECT id FROM `Thread` WHERE `accountId` = ?)",
    "DELETE FROM `ThreadSearch` WHERE `content_id` IN (SELECT id FROM `Thread` WHERE `accountId` = ?)",
    "DELETE FROM `ThreadReference` WHERE `accountId` = ?",
    "DELETE FROM `Thread` WHERE `accountId` = ?",
    "DELETE FROM `File` WHERE `accountId` = ?",
    "DELETE FROM `EventSearch` WHERE `content_id` IN (SELECT id FROM `Event` WHERE `accountId` = ?)",
    "DELETE FROM `Event` WHERE `accountId` = ?",
    "DELETE FROM `Label` WHERE `accountId` = ?",
    "DELETE FROM `MessageBody` WHERE `id` IN (SELECT id FROM `Message` WHERE `accountId` = ?)",
    "DELETE FROM `MessageFolder` WHERE `accountId` = ?",
    "DELETE FROM `MessageOrphan` WHERE `accountId` = ?",
    "DELETE FROM `Message` WHERE `accountId` = ?",
    "DELETE FROM `Task` WHERE `accountId` = ?",
    "DELETE FROM `Folder` WHERE `accountId` = ?",
    "DELETE FROM `ContactSearch` WHERE `content_id` IN (SELECT id FROM `Contact` WHERE `accountId` = ?)",
    "DELETE FROM `Contact` WHERE `accountId` = ?",
    "DELETE FROM `Calendar` WHERE `accountId` = ?",
    "DELETE FROM `ModelPluginMetadata` WHERE `accountId` = ?",
    "DELETE FROM `DetatchedPluginMetadata` WHERE `accountId` = ?",
    "DELETE FROM `Account` WHERE `id` = ?",
};

static vector<string> V1_SETUP_QUERIES = {
    "CREATE TABLE IF NOT EXISTS `_State` (id VARCHAR(40) PRIMARY KEY, value TEXT)",

    "CREATE TABLE IF NOT EXISTS `File` (id VARCHAR(40) PRIMARY KEY, version INTEGER, data BLOB, accountId VARCHAR(8), filename TEXT)",
    
    "CREATE TABLE IF NOT EXISTS `Event` (id VARCHAR(40) PRIMARY KEY, data BLOB, accountId VARCHAR(8), calendarId VARCHAR(40), _start INTEGER, _end INTEGER, is_search_indexed INTEGER DEFAULT 0)",
    "CREATE INDEX IF NOT EXISTS EventIsSearchIndexedIndex ON `Event` (is_search_indexed, id)",

    "CREATE VIRTUAL TABLE IF NOT EXISTS `EventSearch` USING fts5(tokenize = 'porter unicode61', content_id UNINDEXED, title, description, location, participants)",

    "CREATE TABLE IF NOT EXISTS Label ("
      "id VARCHAR(40) PRIMARY KEY,"
      "accountId VARCHAR(8),"
      "version INTEGER,"
      "data TEXT,"
      "path VARCHAR(255),"
      "role VARCHAR(255),"
      "createdAt DATETIME,"
      "updatedAt DATETIME)",
    
    "CREATE TABLE IF NOT EXISTS Folder ("
       "id VARCHAR(40) PRIMARY KEY,"
       "accountId VARCHAR(8),"
       "version INTEGER,"
       "data TEXT,"
       "path VARCHAR(255),"
       "role VARCHAR(255),"
       "createdAt DATETIME,"
       "updatedAt DATETIME)",

    "CREATE TABLE IF NOT EXISTS Thread ("
        "id VARCHAR(42) PRIMARY KEY,"
        "accountId VARCHAR(8),"
        "version INTEGER,"
        "data TEXT,"
        "gThrId VARCHAR(20),"
        "subject VARCHAR(500),"
        "snippet VARCHAR(255),"
        "unread INTEGER,"
        "starred INTEGER,"
        "firstMessageTimestamp DATETIME,"
        "lastMessageTimestamp DATETIME,"
        "lastMessageReceivedTimestamp DATETIME,"
        "lastMessageSentTimestamp DATETIME,"
        "inAllMail TINYINT(1),"
        "isSearchIndexed TINYINT(1),"
        "participants TEXT,"
        "hasAttachments INTEGER)",
    
    "CREATE INDEX IF NOT EXISTS ThreadDateIndex ON `Thread` (lastMessageReceivedTimestamp DESC)",
    "CREATE INDEX IF NOT EXISTS ThreadUnreadIndex ON `Thread` (accountId, lastMessageReceivedTimestamp DESC) WHERE unread = 1 AND inAllMail = 1",
    "CREATE INDEX IF NOT EXISTS ThreadUnifiedUnreadIndex ON `Thread` (lastMessageReceivedTimestamp DESC) WHERE unread = 1 AND inAllMail = 1",
    "CREATE INDEX IF NOT EXISTS ThreadStarredIndex ON `Thread` (accountId, lastMessageReceivedTimestamp DESC) WHERE starred = 1 AND inAllMail = 1",
    "CREATE INDEX IF NOT EXISTS ThreadUnifiedStarredIndex ON `Thread` (lastMessageReceivedTimestamp DESC) WHERE starred = 1 AND inAllMail = 1",
    "CREATE INDEX IF NOT EXISTS ThreadGmailLookup ON `Thread` (gThrId) WHERE gThrId IS NOT NULL",
    "CREATE INDEX IF NOT EXISTS ThreadIsSearchIndexedIndex ON `Thread` (isSearchIndexed, id)",
    "CREATE INDEX IF NOT EXISTS ThreadIsSearchIndexedLastMessageReceivedIndex ON `Thread` (isSearchIndexed, lastMessageReceivedTimestamp)",

    "CREATE TABLE IF NOT EXISTS ThreadReference ("
        "threadId VARCHAR(42),"
        "accountId VARCHAR(8),"
        "headerMessageId VARCHAR(255),"
        "PRIMARY KEY (accountId, headerMessageId, threadId)) WITHOUT ROWID",
                                                
    "CREATE TABLE IF NOT EXISTS ThreadCategory ("
        "id VARCHAR(40),"
        "value VARCHAR(40),"
        "inAllMail TINYINT(1),"
        "unread TINYINT(1),"
        "lastMessageReceivedTimestamp DATETIME,"
        "lastMessageSentTimestamp DATETIME,"
        "PRIMARY KEY (id, value))",
    
    "CREATE UNIQUE INDEX IF NOT EXISTS `ThreadCategory_val_id` ON `ThreadCategory` (`value` ASC, `id` ASC)",
    "CREATE INDEX IF NOT EXISTS ThreadListCategoryIndex ON `ThreadCategory` (lastMessageReceivedTimestamp DESC, value, inAllMail, unread, id)",
    "CREATE INDEX IF NOT EXISTS ThreadListCategorySentIndex ON `ThreadCategory` (lastMessageSentTimestamp DESC, value, inAllMail, unread, id)",

    "CREATE TABLE IF NOT EXISTS `ThreadCounts` (`categoryId` TEXT PRIMARY KEY, `unread` INTEGER, `total` INTEGER)",
    
    "CREATE VIRTUAL TABLE IF NOT EXISTS `ThreadSearch` USING fts5(tokenize = 'porter unicode61', content_id UNINDEXED, subject, to_, from_, categories, body)",

    "CREATE TABLE IF NOT EXISTS `Account` (id VARCHAR(40) PRIMARY KEY, data BLOB, accountId VARCHAR(8), email_address TEXT)",

    "CREATE TABLE IF NOT EXISTS Message ("
        "id VARCHAR(40) PRIMARY KEY,"
        "accountId VARCHAR(8),"
        "version INTEGER,"
        "data TEXT,"
        "headerMessageId VARCHAR(255),"
        "gMsgId VARCHAR(255),"
        "gThrId VARCHAR(255),"
        "subject VARCHAR(500),"
        "date DATETIME,"
        "draft TINYINT(1),"
        "unread TINYINT(1),"
        "starred TINYINT(1),"
        "replyToHeaderMessageId VARCHAR(255),"
        "threadId VARCHAR(40))",
    
    "CREATE INDEX IF NOT EXISTS MessageListThreadIndex ON Message(threadId, date ASC)",
    "CREATE INDEX IF NOT EXISTS MessageListHeaderMsgIdIndex ON Message(headerMessageId)",
    "CREATE INDEX IF NOT EXISTS MessageListDraftIndex ON Message(accountId, date DESC) WHERE draft = 1",
    "CREATE INDEX IF NOT EXISTS MessageListUnifiedDraftIndex ON Message(date DESC) WHERE draft = 1",
    
    "CREATE TABLE IF NOT EXISTS `ModelPluginMetadata` (id VARCHAR(40), `accountId` VARCHAR(8), `objectType` VARCHAR(15), `value` TEXT, `expiration` DATETIME, PRIMARY KEY (`value`, `id`))",
    "CREATE INDEX IF NOT EXISTS `ModelPluginMetadata_id` ON `ModelPluginMetadata` (`id` ASC)",
    "CREATE INDEX IF NOT EXISTS `ModelPluginMetadata_expiration` ON `ModelPluginMetadata` (`expiration` ASC) WHERE expiration IS NOT NULL",

    "CREATE TABLE IF NOT EXISTS `DetatchedPluginMetadata` (objectId VARCHAR(40), objectType VARCHAR(15), accountId VARCHAR(8), pluginId VARCHAR(40), value BLOB, version INTEGER, PRIMARY KEY (`objectId`, `accountId`, `pluginId`))",

    "CREATE TABLE IF NOT EXISTS `MessageBody` (id VARCHAR(40) PRIMARY KEY, `value` TEXT)",
    
    "CREATE TABLE IF NOT EXISTS `Contact` (id VARCHAR(40) PRIMARY KEY, data BLOB, accountId VARCHAR(8), email TEXT, version INTEGER, refs INTEGER DEFAULT 0)",
    "CREATE INDEX IF NOT EXISTS ContactEmailIndex ON Contact(email)",
    "CREATE INDEX IF NOT EXISTS ContactAccountEmailIndex ON Contact(accountId, email)",

    "CREATE VIRTUAL TABLE IF NOT EXISTS `ContactSearch` USING fts5(tokenize = 'porter unicode61', content_id UNINDEXED, content)",

    "CREATE TABLE IF NOT EXISTS `Calendar` (id VARCHAR(40) PRIMARY KEY, data BLOB, accountId VARCHAR(8))",
    
    "CREATE TABLE IF NOT EXISTS `Task` (id VARCHAR(40) PRIMARY KEY, version INTEGER, data BLOB, accountId VARCHAR(8), status VARCHAR(255))",
};

static vector<string> V3_SETUP_QUERIES = {
    "ALTER TABLE `MessageBody` ADD COLUMN fetchedAt DATETIME",
    "UPDATE `MessageBody` SET fetchedAt = datetime('now')",
};

static vector<string> V4_SETUP_QUERIES = {
    "DELETE FROM Task WHERE Task.status = \"complete\" OR Task.status = \"cancelled\"",
    "CREATE INDEX IF NOT EXISTS TaskByStatus ON Task(accountId, status)",
};

static vector<string> V6_SETUP_QUERIES = {
    "DROP TABLE IF EXISTS `Event`",
    "CREATE TABLE IF NOT EXISTS `Event` (id VARCHAR(40) PRIMARY KEY, data BLOB, accountId VARCHAR(8), etag VARCHAR(40), calendarId VARCHAR(40), recurrenceStart INTEGER, recurrenceEnd INTEGER)",
    "CREATE INDEX IF NOT EXISTS EventETag ON Event(calendarId, etag)",
};

static vector<string> V7_SETUP_QUERIES = {
    "ALTER TABLE `Event` ADD COLUMN icsuid VARCHAR(150)",
    "CREATE INDEX IF NOT EXISTS EventUID ON Event(accountId, icsuid)",
};

static vector<string> V8_SETUP_QUERIES = {
    "DELETE FROM Contact WHERE refs = 0;",
    "ALTER TABLE `Contact` ADD COLUMN hidden TINYINT(1) DEFAULT 0",
    "ALTER TABLE `Contact` ADD COLUMN source VARCHAR(10) DEFAULT 'mail'",
    "ALTER TABLE `Contact` ADD COLUMN bookId VARCHAR(40)",
    "ALTER TABLE `Contact` ADD COLUMN etag VARCHAR(40)",
    "CREATE INDEX IF NOT EXISTS ContactBrowseIndex ON Contact(hidden,refs,accountId)",
    "CREATE TABLE `ContactGroup` (`id` varchar(40),`accountId` varchar(40),`bookId` varchar(40), `data` BLOB, `version` INTEGER, `name` varchar(300), PRIMARY KEY (id))",
    "CREATE TABLE `ContactContactGroup` (`id` varchar(40),`value` varchar(40), PRIMARY KEY (id, value));",
    "CREATE TABLE `ContactBook` (`id` varchar(40),`accountId` varchar(40), `data` BLOB, `version` INTEGER, PRIMARY KEY (id));",
};

// V9: Add recurrenceId column for recurring event exception support
static vector<string> V9_SETUP_QUERIES = {
    "ALTER TABLE `Event` ADD COLUMN recurrenceId VARCHAR(50) DEFAULT ''",
    "CREATE INDEX IF NOT EXISTS EventRecurrenceId ON Event(calendarId, icsuid, recurrenceId)",
};

// V10: MessageFolder holds one row per physical copy of a message on the server
// (account, folder, UID) with that copy's IMAP flags, so a message can live in several
// folders at once. Message.unread/starred/draft are OR-derived from these rows and the
// Message JSON carries a { folderId: flagBits } snapshot of them. MessageOrphan lists the
// messages that have no row at all and since when, for the end-of-pass sweep; it is a
// table rather than a Message column because MailStore::save rebinds every Message column.
static vector<string> V10_SETUP_QUERIES = {
    "CREATE TABLE IF NOT EXISTS MessageFolder ("
        "rowid INTEGER PRIMARY KEY,"
        "accountId VARCHAR(8) NOT NULL,"
        "messageId VARCHAR(40) NOT NULL,"
        "folderId VARCHAR(40) NOT NULL,"
        "remoteUID INTEGER NOT NULL,"
        "unread TINYINT(1) NOT NULL DEFAULT 0,"
        "starred TINYINT(1) NOT NULL DEFAULT 0,"
        "draft TINYINT(1) NOT NULL DEFAULT 0,"
        "remoteXGMLabels TEXT NOT NULL DEFAULT '[]',"
        "pendingFolderId VARCHAR(40) NULL)",
    "CREATE TABLE IF NOT EXISTS MessageOrphan ("
        "messageId VARCHAR(40) PRIMARY KEY,"
        "accountId VARCHAR(8) NOT NULL,"
        "since INTEGER NOT NULL)",
};

// Upgrade of a pre-V10 database (a fresh one gets the final Message shape from V1 and
// skips this). One placement per message is backfilled from remoteFolderId / remoteUID:
// - data.folder != remoteFolderId is a move whose remote phase has not run, so the row
//   gets pendingFolderId = data.folder.id and the queued task's remote phase commits it.
// - Unlink sentinels (UINT32_MAX - phase) and "deleted-*" draft placeholders at UID 0
//   (the draft was never on the server, so no scan could ever retire them) get no row and
//   an orphan record dated now, which the first sweep removes through Message::afterRemove.
//   Their JSON keeps its folder key: the pre-V10 thread counted them in that folder, and
//   afterRemove balances the refcount from the snapshot, so until then the snapshot lists
//   a folder the message has no row in.
// The Message table is then rebuilt without the location columns (one table rewrite
// instead of one per DROP COLUMN) and each row's JSON gains "folders" keyed by the folder
// the client saw the message in. Rows with and without a folder are copied by separate
// statements rather than one CASE: json_set only embeds its argument as an object when
// the JSON subtype reaches it, and whether the subtype survives a CASE expression depends
// on the SQLite version; a lost subtype would store the map as a string.
static vector<string> V10_UPGRADE_QUERIES = {
    "INSERT INTO MessageFolder (accountId, messageId, folderId, remoteUID, unread, starred, draft, remoteXGMLabels, pendingFolderId) "
    "SELECT accountId, id, remoteFolderId, remoteUID, "
           "IFNULL(unread, 0), IFNULL(starred, 0), IFNULL(draft, 0), IFNULL(remoteXGMLabels, '[]'), "
           "CASE WHEN json_extract(data, '$.folder.id') != remoteFolderId THEN json_extract(data, '$.folder.id') ELSE NULL END "
    "FROM Message WHERE remoteFolderId IS NOT NULL AND remoteFolderId != '' "
    "AND remoteUID <= 4294967290 AND NOT (id LIKE 'deleted-%' AND remoteUID = 0)",

    "INSERT INTO MessageOrphan (messageId, accountId, since) "
    "SELECT id, accountId, strftime('%s', 'now') FROM Message "
    "WHERE remoteFolderId IS NULL OR remoteFolderId = '' "
    "OR remoteUID > 4294967290 OR (id LIKE 'deleted-%' AND remoteUID = 0)",

    "CREATE TABLE Message_v10 ("
        "id VARCHAR(40) PRIMARY KEY,"
        "accountId VARCHAR(8),"
        "version INTEGER,"
        "data TEXT,"
        "headerMessageId VARCHAR(255),"
        "gMsgId VARCHAR(255),"
        "gThrId VARCHAR(255),"
        "subject VARCHAR(500),"
        "date DATETIME,"
        "draft TINYINT(1),"
        "unread TINYINT(1),"
        "starred TINYINT(1),"
        "replyToHeaderMessageId VARCHAR(255),"
        "threadId VARCHAR(40))",

    "INSERT INTO Message_v10 (id, accountId, version, data, headerMessageId, gMsgId, gThrId, subject, date, draft, unread, starred, replyToHeaderMessageId, threadId) "
    "SELECT id, accountId, version, "
           "json_set(json_remove(data, '$.folder', '$.remoteFolder', '$.remoteUID', '$.remoteFolderId'), '$.folders', "
               "json_object(COALESCE(NULLIF(json_extract(data, '$.folder.id'), ''), remoteFolderId), "
                           "IFNULL(unread, 0) | (IFNULL(starred, 0) << 1) | (IFNULL(draft, 0) << 2))), "
           "headerMessageId, gMsgId, gThrId, subject, date, draft, unread, starred, replyToHeaderMessageId, threadId "
    "FROM Message WHERE remoteFolderId IS NOT NULL AND remoteFolderId != ''",

    "INSERT INTO Message_v10 (id, accountId, version, data, headerMessageId, gMsgId, gThrId, subject, date, draft, unread, starred, replyToHeaderMessageId, threadId) "
    "SELECT id, accountId, version, "
           "json_set(json_remove(data, '$.folder', '$.remoteFolder', '$.remoteUID', '$.remoteFolderId'), '$.folders', json('{}')), "
           "headerMessageId, gMsgId, gThrId, subject, date, draft, unread, starred, replyToHeaderMessageId, threadId "
    "FROM Message WHERE remoteFolderId IS NULL OR remoteFolderId = ''",

    "DROP TABLE Message",
    "ALTER TABLE Message_v10 RENAME TO Message",
    "CREATE INDEX IF NOT EXISTS MessageListThreadIndex ON Message(threadId, date ASC)",
    "CREATE INDEX IF NOT EXISTS MessageListHeaderMsgIdIndex ON Message(headerMessageId)",
    "CREATE INDEX IF NOT EXISTS MessageListDraftIndex ON Message(accountId, date DESC) WHERE draft = 1",
    "CREATE INDEX IF NOT EXISTS MessageListUnifiedDraftIndex ON Message(date DESC) WHERE draft = 1",
};

// Built after the bulk insert; a (folder, UID) pair is unique on the server until
// UIDVALIDITY changes and UID 0 rows (drafts, resets) are exempt.
static vector<string> V10_INDEX_QUERIES = {
    "CREATE UNIQUE INDEX IF NOT EXISTS MessageFolderUIDIndex ON MessageFolder (accountId, folderId, remoteUID) WHERE remoteUID > 0",
    "CREATE INDEX IF NOT EXISTS MessageFolderMessageIndex ON MessageFolder (messageId)",
    "CREATE INDEX IF NOT EXISTS MessageOrphanSinceIndex ON MessageOrphan (accountId, since)",
    // Drives the body-sync queries newest-first with a correlated placement check
    // (SyncWorker::syncMessageBodies).
    "CREATE INDEX IF NOT EXISTS MessageListDateIndex ON Message (accountId, date DESC)",
};

// V14 upgrade of an existing database (a fresh one gets these shapes from V1).
// - ThreadReference is keyed for its one lookup, MailProcessor's "which thread holds any of
//   these Message-IDs in this account". Keyed by threadId first, that lookup read every row.
// - ThreadReference becomes WITHOUT ROWID: its primary key was a second b-tree holding every
//   column again (61 MB -> 33 MB for 253k references). ThreadCategory stays a rowid table:
//   the client's thread lists find rows through ThreadCategory_val_id, and fetching each row
//   by its text primary key instead of a rowid made the unified Inbox query twice as slow.
// - ThreadCategory_id and MessageBodyIndex duplicated their table's primary key.
// - ContactSearch and EventSearch are rebuilt by MailStore::_rekeySearchTable under rowids
//   derived from the model id (MailUtils::searchRowIdForId); these are their V1 definitions.
// ThreadReference rows are copied in key order so its new b-tree is written sequentially.
static vector<string> V14_UPGRADE_QUERIES = {
    "CREATE TABLE ThreadReference_v14 ("
        "threadId VARCHAR(42),"
        "accountId VARCHAR(8),"
        "headerMessageId VARCHAR(255),"
        "PRIMARY KEY (accountId, headerMessageId, threadId)) WITHOUT ROWID",
    "INSERT OR IGNORE INTO ThreadReference_v14 (threadId, accountId, headerMessageId) "
    "SELECT threadId, accountId, headerMessageId FROM ThreadReference ORDER BY accountId, headerMessageId, threadId",
    "DROP TABLE ThreadReference",
    "ALTER TABLE ThreadReference_v14 RENAME TO ThreadReference",

    "DROP INDEX IF EXISTS `ThreadCategory_id`",
    "DROP INDEX IF EXISTS MessageBodyIndex",

    "CREATE VIRTUAL TABLE ContactSearch_v14 USING fts5(tokenize = 'porter unicode61', content_id UNINDEXED, content)",
    "CREATE VIRTUAL TABLE EventSearch_v14 USING fts5(tokenize = 'porter unicode61', content_id UNINDEXED, title, description, location, participants)",
};

static map<string, string> COMMON_FOLDER_NAMES = {
    {"gel\xc3\xb6scht", "trash"},
    {"papierkorb", "trash"},
    {"\xd0\xba\xd0\xbe\xd1\x80\xd0\xb7\xd0\xb8\xd0\xbd\xd0\xb0", "trash"},
    {"[imap]/trash", "trash"},
    {"papelera", "trash"},
    {"ko\xc5\xa1", "trash"},
    {"[imap]/\xd0\xba\xd0\xbe\xd1\x80", "trash"},
    {"\xd0\xb7\xd0\xb8\xd0\xbd\xd0\xb0", "trash"},
    {"deleted items", "trash"},
    {"\xd1\x81\xd0\xbc\xd1\x96\xd1\x82\xd1\x82\xd1\x8f", "trash"},
    {"papierkorb/trash", "trash"},
    {"gel\xc3\xb6schte elemente", "trash"},
    {"deleted messages", "trash"},
    {"[gmail]/trash", "trash"},
    {"trash", "trash"},
    {"удаленные", "trash"},
    {"kosz", "trash"},
    {"удалённые", "trash"},
    
    {"roskaposti", "spam"},
    {"skr\xc3\xa4ppost", "spam"},
    {"spamverdacht", "spam"},
    {"spam", "spam"},
    {"[gmail]/spam", "spam"},
    {"[imap]/spam", "spam"},
    {"\xe5\x9e\x83\xe5\x9c\xbe\xe9\x82\xae\xe4\xbb\xb6", "spam"},
    {"junk", "spam"},
    {"junk mail", "spam"},
    {"junk e-mail", "spam"},
    {"junk email", "spam"},
    {"bulk mail", "spam"},
    {"спам", "spam"},

    {"inbox", "inbox"},
    
    {"dateneintrag", "archive"},
    {"archivio", "archive"},
    {"archive", "archive"},
    
    {"postausgang", "sent"},
    {"sent", "sent"},
    {"[gmail]/sent mail", "sent"},
    {"\xeb\xb3\xb4\xeb\x82\xbc\xed\x8e\xb8\xec\xa7\x80\xed\x95\xa8", "sent"},
    {"elementos enviados", "sent"},
    {"sent items", "sent"},
    {"sent messages", "sent"},
    {"odeslan\xc3\xa9", "sent"},
    {"sent-mail", "sent"},
    {"sentmail", "sent"},
    {"gesendet", "sent"},
    {"ko\xc5\xa1/sent items", "sent"},
    {"gesendete elemente", "sent"},
    {"отправленные", "sent"},
    {"sentbox", "sent"},
    {"wys\xc5\x82" "ane", "sent"},
    
    {"drafts", "drafts"},
    {"draft", "drafts"},
    {"brouillons", "drafts"},
    {"borradores", "drafts"},
    {"черновики", "drafts"},
    {"draftbox", "drafts"},
    {"robocze", "drafts"},

    {"Mailspring/Snoozed", "snoozed"},
    {"Mailspring.Snoozed", "snoozed"},
};

/*
 Gmail's system mailboxes: the role each takes, the attribute LIST marks it with (RFC 6154, as
 mailcore reads it), and the name X-GM-LABELS gives it on a message, empty for All Mail, which
 is never a label. Gmail fixes both spellings (developers.google.com/gmail/imap/imap-extensions)
 and they differ: LIST says \Drafts and \Flagged where a message says \Draft and \Starred.
 On a Gmail account these are the only roles the server gives, to Labels and to messages alike:
 a user label called "Sent Items" has none, and a message keeps \Sent while the user hides Sent
 Mail from IMAP. INBOX carries no attribute; RFC 3501 reserves its name.
 */
struct GmailSystemMailbox {
    string role;
    int listFlag;
    string xgmLabel;
};

static vector<GmailSystemMailbox> GMAIL_SYSTEM_MAILBOXES = {
    {"inbox", mailcore::IMAPFolderFlagInbox, "\\Inbox"},
    {"sent", mailcore::IMAPFolderFlagSentMail, "\\Sent"},
    {"drafts", mailcore::IMAPFolderFlagDrafts, "\\Draft"},
    {"important", mailcore::IMAPFolderFlagImportant, "\\Important"},
    {"starred", mailcore::IMAPFolderFlagStarred, "\\Starred"},
    {"all", mailcore::IMAPFolderFlagAll, ""},
    {"spam", mailcore::IMAPFolderFlagSpam, "\\Spam"},
    {"trash", mailcore::IMAPFolderFlagTrash, "\\Trash"},
};

static map<int, string> LibEtPanCodeToTypeMap = {
    {MAILSMTP_NO_ERROR, "MAILSMTP_NO_ERROR"},
    {MAILSMTP_ERROR_UNEXPECTED_CODE, "MAILSMTP_ERROR_UNEXPECTED_CODE"},
    {MAILSMTP_ERROR_SERVICE_NOT_AVAILABLE, "MAILSMTP_ERROR_SERVICE_NOT_AVAILABLE"},
    {MAILSMTP_ERROR_STREAM, "MAILSMTP_ERROR_STREAM"},
    {MAILSMTP_ERROR_HOSTNAME, "MAILSMTP_ERROR_HOSTNAME"},
    {MAILSMTP_ERROR_NOT_IMPLEMENTED, "MAILSMTP_ERROR_NOT_IMPLEMENTED"},
    {MAILSMTP_ERROR_ACTION_NOT_TAKEN, "MAILSMTP_ERROR_ACTION_NOT_TAKEN"},
    {MAILSMTP_ERROR_EXCEED_STORAGE_ALLOCATION, "MAILSMTP_ERROR_EXCEED_STORAGE_ALLOCATION"},
    {MAILSMTP_ERROR_IN_PROCESSING, "MAILSMTP_ERROR_IN_PROCESSING"},
    {MAILSMTP_ERROR_INSUFFICIENT_SYSTEM_STORAGE, "MAILSMTP_ERROR_INSUFFICIENT_SYSTEM_STORAGE"},
    {MAILSMTP_ERROR_MAILBOX_UNAVAILABLE, "MAILSMTP_ERROR_MAILBOX_UNAVAILABLE"},
    {MAILSMTP_ERROR_MAILBOX_NAME_NOT_ALLOWED, "MAILSMTP_ERROR_MAILBOX_NAME_NOT_ALLOWED"},
    {MAILSMTP_ERROR_BAD_SEQUENCE_OF_COMMAND, "MAILSMTP_ERROR_BAD_SEQUENCE_OF_COMMAND"},
    {MAILSMTP_ERROR_USER_NOT_LOCAL, "MAILSMTP_ERROR_USER_NOT_LOCAL"},
    {MAILSMTP_ERROR_TRANSACTION_FAILED, "MAILSMTP_ERROR_TRANSACTION_FAILED"},
    {MAILSMTP_ERROR_MEMORY, "MAILSMTP_ERROR_MEMORY"},
    {MAILSMTP_ERROR_AUTH_NOT_SUPPORTED, "MAILSMTP_ERROR_AUTH_NOT_SUPPORTED"},
    {MAILSMTP_ERROR_AUTH_LOGIN, "MAILSMTP_ERROR_AUTH_LOGIN"},
    {MAILSMTP_ERROR_AUTH_REQUIRED, "MAILSMTP_ERROR_AUTH_REQUIRED"},
    {MAILSMTP_ERROR_AUTH_TOO_WEAK, "MAILSMTP_ERROR_AUTH_TOO_WEAK"},
    {MAILSMTP_ERROR_AUTH_TRANSITION_NEEDED, "MAILSMTP_ERROR_AUTH_TRANSITION_NEEDED"},
    {MAILSMTP_ERROR_AUTH_TEMPORARY_FAILTURE, "MAILSMTP_ERROR_AUTH_TEMPORARY_FAILTURE"},
    {MAILSMTP_ERROR_AUTH_ENCRYPTION_REQUIRED, "MAILSMTP_ERROR_AUTH_ENCRYPTION_REQUIRED"},
    {MAILSMTP_ERROR_STARTTLS_TEMPORARY_FAILURE, "MAILSMTP_ERROR_STARTTLS_TEMPORARY_FAILURE"},
    {MAILSMTP_ERROR_STARTTLS_NOT_SUPPORTED, "MAILSMTP_ERROR_STARTTLS_NOT_SUPPORTED"},
    {MAILSMTP_ERROR_CONNECTION_REFUSED, "MAILSMTP_ERROR_CONNECTION_REFUSED"},
    {MAILSMTP_ERROR_AUTH_AUTHENTICATION_FAILED, "MAILSMTP_ERROR_AUTH_AUTHENTICATION_FAILED"},
    {MAILSMTP_ERROR_SSL, "MAILSMTP_ERROR_SSL"},
};

static map<ErrorCode, string> ErrorCodeToTypeMap = {
    {ErrorNone, "ErrorNone"}, // 0
    {ErrorRename, "ErrorRename"},
    {ErrorDelete, "ErrorDelete"},
    {ErrorCreate, "ErrorCreate"},
    {ErrorSubscribe, "ErrorSubscribe"},
    {ErrorAppend, "ErrorAppend"},
    {ErrorCopy, "ErrorCopy"},
    {ErrorExpunge, "ErrorExpunge"},
    {ErrorFetch, "ErrorFetch"},
    {ErrorIdle, "ErrorIdle"}, // 20
    {ErrorIdentity, "ErrorIdentity"},
    {ErrorNamespace, "ErrorNamespace"},
    {ErrorStore, "ErrorStore"},
    {ErrorCapability, "ErrorCapability"},
    {ErrorSendMessageIllegalAttachment, "ErrorSendMessageIllegalAttachment"},
    {ErrorStorageLimit, "ErrorStorageLimit"},
    {ErrorSendMessageNotAllowed, "ErrorSendMessageNotAllowed"},
    {ErrorSendMessage, "ErrorSendMessage"}, // 30
    {ErrorFetchMessageList, "ErrorFetchMessageList"},
    {ErrorDeleteMessage, "ErrorDeleteMessage"},
    {ErrorFile, "ErrorFile"},
    {ErrorCompression, "ErrorCompression"},
    {ErrorNoSender, "ErrorNoSender"},
    {ErrorNoRecipient, "ErrorNoRecipient"},
    {ErrorNoop, "ErrorNoop"},
    {ErrorServerDate, "ErrorServerDate"},
    {ErrorCustomCommand, "ErrorCustomCommand"},
    {ErrorYahooSendMessageSpamSuspected, "ErrorYahooSendMessageSpamSuspected"},
    {ErrorYahooSendMessageDailyLimitExceeded, "ErrorYahooSendMessageDailyLimitExceeded"},
    {ErrorOutlookLoginViaWebBrowser, "ErrorOutlookLoginViaWebBrowser"},
    {ErrorTiscaliSimplePassword, "ErrorTiscaliSimplePassword"},
    {ErrorConnection, "ErrorConnection"},
    {ErrorInvalidAccount, "ErrorInvalidAccount"},
    {ErrorInvalidRelaySMTP, "ErrorInvalidRelaySMTP"},
    {ErrorNoImplementedAuthMethods, "ErrorNoImplementedAuthMethods"},
    {ErrorTLSNotAvailable, "ErrorTLSNotAvailable"},
    {ErrorParse, "ErrorParse"},
    {ErrorCertificate, "ErrorCertificate"},
    {ErrorAuthentication, "ErrorAuthentication"},
    {ErrorGmailIMAPNotEnabled, "ErrorGmailIMAPNotEnabled"},
    {ErrorGmailExceededBandwidthLimit, "ErrorGmailExceededBandwidthLimit"},
    {ErrorGmailTooManySimultaneousConnections, "ErrorGmailTooManySimultaneousConnections"},
    {ErrorMobileMeMoved, "ErrorMobileMeMoved"},
    {ErrorYahooUnavailable, "ErrorYahooUnavailable"},
    {ErrorNonExistantFolder, "ErrorNonExistantFolder"},
    {ErrorStartTLSNotAvailable, "ErrorStartTLSNotAvailable"},
    {ErrorGmailApplicationSpecificPasswordRequired, "ErrorGmailApplicationSpecificPasswordRequired"},
    {ErrorOutlookLoginViaWebBrowser, "ErrorOutlookLoginViaWebBrowser"},
    {ErrorNeedsConnectToWebmail, "ErrorNeedsConnectToWebmail"},
    {ErrorNoValidServerFound, "ErrorNoValidServerFound"},
    {ErrorAuthenticationRequired, "ErrorAuthenticationRequired"},
};

#endif /* constants_h */
