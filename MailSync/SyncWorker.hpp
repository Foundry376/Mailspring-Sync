//
//  SyncWorker.hpp
//  MailSync
//
//  Created by Ben Gotow on 6/15/17.
//  Copyright © 2017 Foundry 376. All rights reserved.
//
//  Use of this file is subject to the terms and conditions defined
//  in 'LICENSE.md', which is part of the Mailspring-Sync package.
//

#ifndef SyncWorker_hpp
#define SyncWorker_hpp

#include <stdio.h>

#include <atomic>
#include <functional>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <vector>
#include <MailCore/MailCore.h>

#include "Account.hpp"
#include "MailStore.hpp"
#include "MailProcessor.hpp"
#include "DeltaStream.hpp"
#include "Folder.hpp"

using namespace mailcore;

class SyncWorker {
    IMAPSession session;
    
    MailStore * store;
    MailProcessor * processor;
    shared_ptr<spdlog::logger> logger;

    std::atomic<bool> idleShouldReloop{false};
    bool idleExitedWithError = false;
    int iterationsSinceLaunch = 0;

    // Per-folder count of messages the last truncated full-folder scan still needed, used to tell
    // a draining backlog (count falls each pass) from one that can never drain (count stays put).
    // Not persisted: it only has to survive between iterations of the same process.
    std::map<std::string, size_t> lastTruncatedScanNeeded {};

    // Per-folder start of the last pass whose scan covered the folder's whole range, which
    // bounds how old an orphan must be before the sweep may remove it (see syncNow). Not
    // persisted: after a relaunch a folder counts as never covered, which only makes the
    // sweep wait longer. Writing it to localStatus would persist every folder on every pass.
    std::map<std::string, time_t> folderCoveredAt {};
    std::set<std::string> foldersPastOrphanWait {};

    vector<string> idleFetchBodyIDs;

    // Attachment downloads requested by a client, answered by ProcessAttachmentResult deltas.
    struct AttachmentFetchRequest {
        string requestId;
        string fileId;
    };
    vector<AttachmentFetchRequest> idleAttachmentRequests;
    std::mutex idleMtx;
    std::condition_variable idleCv;

public:

    shared_ptr<Account> account;

    SyncWorker(shared_ptr<Account> account);
    void configure();
    string lastLoginResponse();
    string lastLoginResponseCode();
    void disconnect();

#pragma mark Foreground Worker

public:
    
    // `whileLocked` runs under idleMtx, so whatever it emits precedes the next idle event.
    void idleInterrupt(const std::function<void()> & whileLocked = nullptr);
    void idleQueueBodiesToSync(vector<string> & ids);
    void idleQueueAttachmentFetch(const string & requestId, const string & fileId);
    // Set from the client's automatic download preference. When false, body fetches skip ordinary
    // attachment payloads; see storeBodyInParts.
    static void setAutomaticAttachmentDownloads(bool enabled);
    void idleCycleIteration();

    
#pragma mark Background Worker

public:
    
    bool syncNow();

    void markAllFoldersBusy();
    void releaseUnattemptedBodyFetches();

    std::vector<std::shared_ptr<Folder>> syncFoldersAndLabels();

private:
    
    void ensureRootMailspringFolder(vector<string> containerFolderComponents, Array * remoteFolders);
    void removeDuplicateFolders(Array * remoteFolders);

    bool initialSyncFolderIncremental(Folder & folder, IMAPFolderStatus & remoteStatus);

    // Writes every localStatus key that "this folder is fully synced and idle" implies, for a
    // folder the worker deliberately never scans. Not for the end of a real pass, where `busy`
    // reflects work left behind.
    void markFolderStatusSynced(json & localStatus, IMAPFolderStatus & remoteStatus);
        
    // Result of syncing a UID range. `truncated` is set when the range contained more
    // messages needing full headers than we were willing to request at once; in that case
    // `syncedMinUID` is the lowest UID we actually ingested and everything below it in the
    // requested range still needs to be fetched. Callers must not record the range as
    // synced past `syncedMinUID`, or those messages are lost until UIDVALIDITY changes.
    struct UIDRangeSyncResult {
        bool truncated = false;
        uint32_t syncedMinUID = 1;
        // Total messages in the range that needed full headers, before any truncation.
        size_t needed = 0;
    };

    // True if a full-folder scan left work behind AND the backlog is still shrinking, meaning the
    // caller should come straight back for the next batch. Also clears the folder's bookkeeping
    // once a scan completes cleanly, so it must be called for every full-folder scan result.
    bool shouldRetryTruncatedScan(Folder & folder, UIDRangeSyncResult const & scan);

    // A message ingested from a range scan, with the UID it was seen at in that folder so
    // callers can order body fetches newest-first without asking the message for a UID.
    struct SyncedMessage {
        shared_ptr<Message> message;
        uint32_t uid;
    };

    UIDRangeSyncResult syncFolderUIDRange(Folder & folder, Range range, bool heavyInitialRequest, vector<SyncedMessage> * syncedMessages = nullptr);

    void noopSelectedFolder();

    void syncFolderChangesViaCondstore(Folder & folder, IMAPFolderStatus & remoteStatus, bool mustSyncAll);

    void fetchRangeInFolder(String * folder, std::string folderId, Range range);

    void cleanMessageCache(Folder & folder);

    void deleteVanishedUIDs(Folder & folder, IndexSet * vanished, const char * source);
    
    long long countBodiesDownloaded(Folder & folder);
    long long countBodiesNeeded(Folder & folder);
    time_t maxAgeForBodySync(Folder & folder);
    bool shouldCacheBodiesInFolder(Folder & folder);
    bool syncMessageBodies(Folder & folder, IMAPFolderStatus & remoteStatus);
    void syncMessageBody(Message * message, Folder * preferredFolder);
    bool storeFullBody(Message * message, const FetchableCopy & copy, ErrorCode * pError);
    bool storeBodyInParts(Message * message, const FetchableCopy & copy, ErrorCode * pError);

    void fetchQueuedAttachments();
    void fetchAttachment(const string & fileId, const vector<string> & requestIds);
    Encoding attachmentTransferEncoding(const FetchableCopy & copy, const string & partID, ErrorCode * pError);
};


#endif /* SyncWorker_hpp */
