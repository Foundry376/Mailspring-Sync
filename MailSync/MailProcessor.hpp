//
//  MailProcessor.hpp
//  MailSync
//
//  Created by Ben Gotow on 6/20/17.
//  Copyright © 2017 Foundry 376. All rights reserved.
//
//  Use of this file is subject to the terms and conditions defined
//  in 'LICENSE.md', which is part of the Mailspring-Sync package.
//

#ifndef MailProcessor_hpp
#define MailProcessor_hpp

#include <stdio.h>
#include <chrono>
#include <functional>

#include <MailCore/MailCore.h>
#include <SQLiteCpp/SQLiteCpp.h>
#include "spdlog/spdlog.h"
#include "json.hpp"

#include "Folder.hpp"
#include "Message.hpp"
#include "Query.hpp"
#include "Thread.hpp"
#include "Contact.hpp"
#include "Account.hpp"

#include "MailStore.hpp"

using namespace mailcore;
using namespace std;

// What refreshing a message's snapshot does with a message left with no rows.
enum class UnplacedMessages {
    KeepAsOrphan, // recorded in MessageOrphan for the end-of-pass sweep
    Remove,       // its copies are gone for good; store->remove cleans up after it
};

// Runs first inside each chunk's transaction and returns the ids to refresh.
typedef std::function<vector<string>(const vector<string> & chunk)> RefreshChunkStep;

// The body as the client stores it: the representation the reader shows, and the plain text that
// search and snippets are built from.
struct RenderedBody {
    string representation;
    String * text = nullptr;
    bool plaintext = false;
};

// An attachment of a body fetched in parts. decodedSize is the size recorded for the file; data
// is nullptr for a metadata-only record whose bytes were not fetched.
struct PartialAttachment {
    Attachment * attachment;
    long long decodedSize;
};

class MailProcessor {
    MailStore * store;
    shared_ptr<Account> account;
    shared_ptr<spdlog::logger> logger;
    bool _isGmail = false;

public:
    MailProcessor(shared_ptr<Account> account, MailStore * store);

    // Set by the owning worker once its session has logged in and knows the capabilities.
    void setIsGmail(bool isGmail);
    shared_ptr<Message> insertFallbackToUpdateMessage(IMAPMessage * mMsg, Folder & folder, time_t syncDataTimestamp);
    shared_ptr<Message> insertMessage(IMAPMessage * mMsg, Folder & folder, time_t syncDataTimestamp);
    shared_ptr<Message> updateMessage(const string & messageId, IMAPMessage * remote, Folder & folder, time_t syncDataTimestamp);
    void retrievedMessageBody(Message * message, MessageParser * parser);
    void retrievedPartialMessageBody(Message * message, MessageParser * textParser, MessageHeader * header,
                                     const vector<PartialAttachment> & attachments);
    bool retrievedFileData(File * file, Data * data);
    void storeRetrievedBody(Message * message, const RenderedBody & body, vector<File> & files, MessageHeader * header);

    // Placement bookkeeping for copies the server no longer reports.
    void deleteVanishedPlacements(Folder & folder, const vector<uint32_t> & uids);
    void deleteVanishedPlacements(Folder & folder, Query & uidQuery);
    void deleteUnassignedPlacements(Folder & folder);
    void sweepExpiredOrphans(time_t before, time_t passStartedAt);
    void detachMessagesFromFolder(string folderId, std::chrono::milliseconds pause = std::chrono::milliseconds(0));

    // Catching snapshots up with rows a caller already changed.
    void refreshMessages(const vector<string> & messageIds, UnplacedMessages unplaced, const string & transactionName,
                         const RefreshChunkStep & inTransaction = nullptr,
                         std::chrono::milliseconds pause = std::chrono::milliseconds(0));
    int refreshMessagesInOpenTransaction(const vector<string> & messageIds, UnplacedMessages unplaced, bool logSubjects = true);

    // Found-in-mail contacts. See upsertContacts.
    static void upsertContacts(MailStore * store, Message * message);
    static void countContactsInOpenTransaction(MailStore * store, Message * message);

private:
    void saveDisplacedMessage(const string & messageId);
    void appendToThreadSearchContent(Thread * thread, Message * messageToAppendOrNull, String * bodyToAppendOrNull);
    void upsertThreadReferences(string threadId, string accountId, string headerMessageId, Array * references);
    shared_ptr<Label> labelForXGMLabelName(string mlname);
};

#endif /* MailProcessor_hpp */
