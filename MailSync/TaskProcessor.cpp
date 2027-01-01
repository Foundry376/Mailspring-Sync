//
//  Folder.cpp
//  MailSync
//
//  Created by Ben Gotow on 6/17/17.
//  Copyright © 2017 Foundry 376. All rights reserved.
//
//  Use of this file is subject to the terms and conditions defined
//  in 'LICENSE.md', which is part of the Mailspring-Sync package.
//

#include "TaskProcessor.hpp"
#include "MailProcessor.hpp"
#include "MailStoreTransaction.hpp"
#include "MailUtils.hpp"
#include "Thread.hpp"
#include "Message.hpp"
#include "MailUtils.hpp"
#include "DAVWorker.hpp"
#include "MicrosoftCalendarWorker.hpp"
#include "DAVUtils.hpp"
#include "GoogleContactsWorker.hpp"
#include "MicrosoftContactsWorker.hpp"
#include "File.hpp"
#include "ContactGroup.hpp"
#include "Event.hpp"
#include "icalendar.h"
#include "constants.h"
#include "ProgressCollectors.hpp"
#include "SyncException.hpp"
#include "NetworkRequestUtils.hpp"
#include "XOAuth2TokenManager.hpp"
#include "strlib.h"

#include <sstream>
#include <algorithm>
#include <set>
#include <deque>
#include <exception>
#include <iomanip>
#include <thread>
#include <filesystem>
#include <chrono>
#include <mutex>

#if defined(_MSC_VER)
#include <direct.h>
#include <codecvt>
#include <locale>
#include <sys/utime.h>
#else
#include <sys/time.h>
#endif

using namespace std;
using namespace mailcore;
using namespace nlohmann;

static void setFileModificationTime(const string & filepath, time_t timestamp) {
#ifdef _MSC_VER
    wstring_convert<codecvt_utf8<wchar_t>, wchar_t> convert;
    struct _utimbuf times;
    times.actime = timestamp;
    times.modtime = timestamp;
    _wutime(convert.from_bytes(filepath).c_str(), &times);
#else
    struct timeval times[2];
    times[0].tv_sec = timestamp;
    times[0].tv_usec = 0;
    times[1].tv_sec = timestamp;
    times[1].tv_usec = 0;
    utimes(filepath.c_str(), times);
#endif
}

struct PlacementMove {
    Placement placement;
    string destFolderId;
};

static IndexSet * _uidsOf(vector<TaskPlacement *> & items) {
    IndexSet * uids = IndexSet::indexSet();
    for (auto item : items) {
        uids->addIndex(item->placement.remoteUID);
    }
    return uids;
}

static vector<string> _labelsOf(const Placement & p) {
    vector<string> labels;
    for (auto & l : p.labels) {
        labels.push_back(l.get<string>());
    }
    return labels;
}

static json _clientVisibleState(Message & msg) {
    return json{
        {"folders", msg.folders()},
        {"labels", msg.labels()},
        {"unread", msg.isUnread()},
        {"starred", msg.isStarred()},
        {"draft", msg.isDraft()},
    };
}

/*
 A flag task whose STORE failed leaves its copies with the user's new flags while the server
 keeps the old ones, and on a CONDSTORE server the copy's modseq never changed, so
 CHANGEDSINCE never reports it again. Zeroing SyncWorker's LS_LAST_DEEP makes the background
 worker's next pass run the full-folder attributes scan, which compares flags.

 saveFolderStatus writes only this key over the current row, and the background worker's
 own saveFolderStatus writes only keys its pass changed, so the reset survives unless that
 pass ran the full scan itself.
 */
static void _rescanFoldersForFlags(MailStore * store, string accountId, const map<string, vector<TaskPlacement *>> & itemsByFolder) {
    for (auto & pair : itemsByFolder) {
        auto folder = store->find<Folder>(Query().equal("accountId", accountId).equal("id", pair.first));
        if (folder == nullptr) {
            continue;
        }
        json initialStatus = folder->localStatus();
        folder->localStatus()[LS_LAST_DEEP] = 0;
        store->saveFolderStatus(folder.get(), initialStatus);
    }
}

/*
 The UID each item's copy received in `dest`, aligned with `items` (0 when unknown). Copies
 are matched to UIDs by message id, which does not depend on the folder: the headers of the
 COPYUID destination set are fetched when the server returns one, and of the newest UIDs in
 `dest` otherwise.

 COPYUID is not trusted as a pairing. RFC 4315 §3 makes it one, but Yahoo answers a
 multi-message UID MOVE with ascending source and destination ranges while assigning a
 permutation of the destination range (observed on a live Yahoo account, 2026-09-24).
 A single-message COPYUID cannot be permuted and is used as is.
 */
static vector<uint32_t> _resolveNewUIDs(IMAPSession * session, HashMap * uidmap, Folder & dest, vector<TaskPlacement *> & items) {
    vector<uint32_t> result(items.size(), 0);
    ErrorCode err = ErrorCode::ErrorNone;
    String * destPath = AS_MCSTR(dest.path());

    if (items.size() == 1 && uidmap != nullptr && uidmap->count() == 1) {
        Value * newUID = (Value *)uidmap->objectForKey(Value::valueWithUnsignedLongValue(items[0]->placement.remoteUID));
        if (newUID) {
            result[0] = (uint32_t)newUID->unsignedLongValue();
            return result;
        }
    }

    set<uint32_t> copied;
    if (uidmap != nullptr) {
        Array * values = uidmap->allValues();
        for (unsigned int ii = 0; ii < values->count(); ii++) {
            copied.insert((uint32_t)((Value *)values->objectAtIndex(ii))->unsignedLongValue());
        }
    }

    IndexSet * candidates = IndexSet::indexSet();
    if (!copied.empty()) {
        for (uint32_t uid : copied) {
            candidates->addIndex(uid);
        }
    } else {
        auto status = session->folderStatus(destPath, &err);
        if (status == nullptr) {
            return result;
        }
        // Moves append at the top of the destination; twice the item count covers gaps in
        // UID assignment without underflowing below 1.
        uint32_t uidNext = status->uidNext();
        uint32_t searchRange = (uint32_t)items.size() * 2;
        uint32_t min = (uidNext > searchRange) ? (uidNext - searchRange) : 1;
        candidates->addRange(RangeMake(min, UINT64_MAX));
    }

    IMAPMessagesRequestKind kind = MailUtils::messagesRequestKindFor(session->storedCapabilities(), true);
    Array * fetched = session->fetchMessagesByUID(destPath, kind, candidates, nullptr, &err);
    if (fetched == nullptr) {
        return result;
    }
    // Several copies of one message (Exchange duplicates) arrive as several UIDs that
    // hash to the same id; each moved copy takes one so no two commit to the same UID.
    map<string, deque<uint32_t>> uidsById;
    for (unsigned int ii = 0; ii < fetched->count(); ii++) {
        IMAPMessage * m = (IMAPMessage *)fetched->objectAtIndex(ii);
        uidsById[MailUtils::idForMessage(dest.accountId(), dest.path(), m)].push_back(m->uid());
    }
    for (auto & pair : uidsById) {
        std::sort(pair.second.begin(), pair.second.end());
    }
    vector<size_t> unmatched;
    size_t unpaired = 0;
    for (size_t i = 0; i < items.size(); i++) {
        auto it = uidsById.find(items[i]->message->id());
        if (it == uidsById.end() || it->second.empty()) {
            unmatched.push_back(i);
            continue;
        }
        result[i] = it->second.front();
        it->second.pop_front();
        copied.erase(result[i]);
        if (uidmap != nullptr) {
            Value * paired = (Value *)uidmap->objectForKey(Value::valueWithUnsignedLongValue(items[i]->placement.remoteUID));
            if (paired && (uint32_t)paired->unsignedLongValue() != result[i]) {
                unpaired++;
            }
        }
    }
    if (unpaired > 0) {
        spdlog::get("logger")->warn("-- COPYUID into {} paired {} of {} copies with another message's UID", dest.path(), unpaired, items.size());
    }

    // A message without a Date header has an id that includes its folder, so it never
    // matches here; one such copy is identified by the one COPYUID it left unclaimed.
    if (unmatched.size() == 1 && copied.size() == 1) {
        result[unmatched[0]] = *copied.begin();
    }
    return result;
}

// Removes the source copies of a COPY-based move. A plain EXPUNGE would also purge every
// message another client only marked \Deleted (Outlook desktop's "mark for deletion" mode),
// so with UIDPLUS it expunges exactly these UIDs (RFC 4315 2.1), as Thunderbird does; the
// plain EXPUNGE is the fallback when UIDPLUS is absent or the server refuses UID EXPUNGE.
// After a dropped connection the UID EXPUNGE may already have run, so the copies are left
// flagged \Deleted rather than risking a plain EXPUNGE on the reconnected session.
static void _expungeMovedCopies(IMAPSession * session, String * path, IndexSet * uids) {
    ErrorCode err = ErrorCode::ErrorNone;
    session->storeFlagsByUID(path, uids, IMAPStoreFlagsRequestKindAdd, MessageFlagDeleted, &err);
    if (err != ErrorCode::ErrorNone) {
        spdlog::get("logger")->warn("-X Could not flag moved copies \\Deleted in {}, leaving them (error: {})", path->UTF8Characters(), ErrorCodeToTypeMap[err]);
        return;
    }
    if (session->storedCapabilities()->containsIndex(IMAPCapabilityUIDPlus)) {
        session->expungeUIDs(path, uids, &err);
        if (err == ErrorCode::ErrorNone) {
            return;
        }
        spdlog::get("logger")->warn("-X UID EXPUNGE failed in {} (error: {})", path->UTF8Characters(), ErrorCodeToTypeMap[err]);
        if (err != ErrorCode::ErrorExpunge) {
            return;
        }
        err = ErrorCode::ErrorNone;
    }
    spdlog::get("logger")->info("-- Expunging all \\Deleted messages in {}", path->UTF8Characters());
    session->expunge(path, &err);
    if (err != ErrorCode::ErrorNone) {
        throw SyncException(err, "moveMessages(copy cleanup)");
    }
}

// Moves the items' copies out of `path` into `dest` with UID MOVE, or COPY + \Deleted +
// EXPUNGE when the server lacks MOVE, and records each copy's new UID on the item. A copy
// whose new UID cannot be determined is logged and left as it was: its row keeps the
// optimistic marker and the destination's next scan records it.
static void _moveMessagesResilient(IMAPSession * session, String * path, Folder & dest, vector<TaskPlacement *> & items) {
    ErrorCode err = ErrorCode::ErrorNone;
    HashMap * uidmap = nullptr;
    String * destPath = AS_MCSTR(dest.path());
    IndexSet * uids = _uidsOf(items);
    bool mustApplyAttributes = false;

    if (session->storedCapabilities()->containsIndex(IMAPCapabilityMove)) {
        session->moveMessages(path, uids, destPath, &uidmap, &err);
        if (err != ErrorCode::ErrorNone) {
            throw SyncException(err, "moveMessages");
        }
    } else {
        session->copyMessages(path, uids, destPath, &uidmap, &err);
        if (err != ErrorCode::ErrorNone) {
            throw SyncException(err, "moveMessages(copy)");
        }
        _expungeMovedCopies(session, path, uids);
        mustApplyAttributes = true;
    }

    auto newUIDs = _resolveNewUIDs(session, uidmap, dest, items);
    for (size_t i = 0; i < items.size(); i++) {
        if (newUIDs[i] == 0) {
            spdlog::get("logger")->error("-- Could not find new UID for message {} moved to {}", items[i]->message->id(), dest.path());
            continue;
        }
        items[i]->moved = true;
        items[i]->movedUID = newUIDs[i];
    }

    if (mustApplyAttributes) {
        for (auto item : items) {
            if (!item->moved) {
                continue;
            }
            auto & p = item->placement;
            MessageFlag flags = MessageFlagNone;
            if (p.starred)
                flags = (MessageFlag)(flags | MessageFlagFlagged);
            if (!p.unread)
                flags = (MessageFlag)(flags | MessageFlagSeen);
            if (p.draft)
                flags = (MessageFlag)(flags | MessageFlagDraft);
            if (flags != MessageFlagNone) {
                session->storeFlagsByUID(destPath, IndexSet::indexSetWithIndex(item->movedUID), IMAPStoreFlagsRequestKindSet, flags, &err);
            }
        }
    }
}

// A helper function to permanently remove messages by UID from a given folder path. When a trash folder
// and CapabilityMove are present, it moves there and expunges. Otherwises it expunges in place.
// Returns whether the messages have left `path`.

bool _removeMessagesResilient(IMAPSession * session, MailStore * store, string accountId, String * path, IndexSet * uids) {
    ErrorCode err = ErrorCode::ErrorNone;
    bool movedToTrash = false;

    // First, add the "DELETED" flag to the given messages
    session->storeFlagsByUID(path, uids, IMAPStoreFlagsRequestKindAdd, MessageFlagDeleted, &err);
    if (err != ErrorNone) {
        spdlog::get("logger")->info("X- removeMessages could not add deleted flag (error: {})", ErrorCodeToTypeMap[err]);
        return false;
    }
    
    // If possible, move the messages to the identified trash folder.
    // Sometimes [on Gmail] this is necessary to properly mark them as deleted.
    String * trashPath = nullptr;
    if (session->storedCapabilities()->containsIndex(IMAPCapabilityMove)) {
        auto trash = store->find<Folder>(Query().equal("accountId", accountId).equal("role", "trash"));
        if (trash != nullptr) trashPath = AS_MCSTR(trash->path());
    }

    if (trashPath != nullptr) {
        HashMap * uidMapping = nullptr;
        session->moveMessages(path, uids, trashPath, &uidMapping, &err);
        if (err != ErrorNone) {
            spdlog::get("logger")->info("X- removeMessages could not move to {} (error: {})", trashPath->UTF8Characters(), ErrorCodeToTypeMap[err]);
        } else {
            // If we were successful moving to the trash, we will now expunge from here, and the UIDs
            // we had before are no longer valid so we'll need to expunge the entire folder.
            movedToTrash = true;
            uids->removeAllIndexes();
            path = trashPath;
            
            // If we got a UID mapping back, we can make an Expunge UIDs request for the specific deleted UIDs.
            // We also re-flag them as deleted because Gmail removes the Deleted attribute when the items are moved.
            if (uidMapping) {
                Array * uidsInNewFolder = uidMapping->allValues();
                for (unsigned int ii = 0; ii < uidsInNewFolder->count(); ii ++) {
                    Value * val = (Value *)uidsInNewFolder->objectAtIndex(ii);
                    uids->addIndex(val->unsignedLongValue());
                }
                spdlog::get("logger")->info("-- removeMessages re-applying deleted flag after moving to {}", trashPath->UTF8Characters());
                session->storeFlagsByUID(path, uids, IMAPStoreFlagsRequestKindAdd, MessageFlagDeleted, &err);
                if (err != ErrorNone) {
                    spdlog::get("logger")->info("X- removeMessages could not add deleted flag (error: {})", ErrorCodeToTypeMap[err]);
                    err = ErrorNone;
                }
            }
        }
    }
    
    if (uids->count() > 0) {
        spdlog::get("logger")->info("-- removeMessages Expunging (UIDs) from {}", path->UTF8Characters());
        session->expungeUIDs(path, uids, &err);
        if (err != ErrorNone) {
            spdlog::get("logger")->info("-- removeMessages Expunge (UIDs) failed (error: {})", ErrorCodeToTypeMap[err]);
            spdlog::get("logger")->info("-- removeMessages Expunging (Basic) from {}", path->UTF8Characters());
            err = ErrorNone;
            session->expunge(path, &err);
        }
    } else {
        spdlog::get("logger")->info("-- removeMessages Expunging (Basic) from {}", path->UTF8Characters());
        session->expunge(path, &err);
    }

    if (err != ErrorNone) {
        spdlog::get("logger")->info("X- removeMessages Expunge failed (error: {})", ErrorCodeToTypeMap[err]);
    }
    return movedToTrash || err == ErrorNone;
}

// Deletes the message's server copies, grouped by folder. Used for drafts, whose
// copies are never moved anywhere.
static void _removeMessageCopiesResilient(IMAPSession * session, MailStore * store, string accountId, Message & msg) {
    map<string, IndexSet *> uidsByPath;
    for (auto & p : store->placementsForMessage(msg.id())) {
        if (p.remoteUID == 0) {
            continue;
        }
        auto folder = store->folderById(accountId, p.folderId);
        if (folder == nullptr) {
            continue;
        }
        if (!uidsByPath.count(folder->path())) {
            uidsByPath[folder->path()] = IndexSet::indexSet();
        }
        uidsByPath[folder->path()]->addIndex(p.remoteUID);
    }
    for (auto & pair : uidsByPath) {
        spdlog::get("logger")->info("-- Deleting {} copies of {} from {}", pair.second->count(), msg.id(), pair.first);
        _removeMessagesResilient(session, store, accountId, AS_MCSTR(pair.first), pair.second);
    }
}


// Small functions that we pass to the generic ChangeMessages runner.

void _applyUnread(MailStore * store, Message * msg, const vector<Placement> & placements, json & data) {
    store->setPlacementUnread(*msg, data["unread"].get<bool>());
}

void _applyUnreadInIMAPFolder(IMAPSession * session, MailStore * store, string accountId, Folder & source, vector<TaskPlacement *> & items, json & data) {
    ErrorCode err = ErrorCode::ErrorNone;
    String * path = AS_MCSTR(source.path());
    IndexSet * uids = _uidsOf(items);
    if (data["unread"].get<bool>() == false) {
        session->storeFlagsByUID(path, uids, IMAPStoreFlagsRequestKindAdd, MessageFlagSeen, &err);
    } else {
        session->storeFlagsByUID(path, uids, IMAPStoreFlagsRequestKindRemove, MessageFlagSeen, &err);
    }
    if (err != ErrorCode::ErrorNone) {
        throw SyncException(err, "storeFlagsByUID");
    }
}

void _applyStarred(MailStore * store, Message * msg, const vector<Placement> & placements, json & data) {
    store->setPlacementStarred(*msg, data["starred"].get<bool>());
}

void _applyStarredInIMAPFolder(IMAPSession * session, MailStore * store, string accountId, Folder & source, vector<TaskPlacement *> & items, json & data) {
    ErrorCode err = ErrorCode::ErrorNone;
    String * path = AS_MCSTR(source.path());
    IndexSet * uids = _uidsOf(items);
    if (data["starred"].get<bool>() == true) {
        session->storeFlagsByUID(path, uids, IMAPStoreFlagsRequestKindAdd, MessageFlagFlagged, &err);
    } else {
        session->storeFlagsByUID(path, uids, IMAPStoreFlagsRequestKindRemove, MessageFlagFlagged, &err);
    }
    if (err != ErrorCode::ErrorNone) {
        throw SyncException(err, "storeFlagsByUID");
    }
}

/*
 Undo of a ChangeFolderTask. The undo task carries `restorePlacements` ({ messageId:
 [{ folderId, bits }, ...] }, the `undoPlacements` the original recorded: the folder each
 copy it moved was shown in and that copy's PLACEMENT_FLAG_* bits) and `sourceFolderIds` =
 [the original destination]. As many of the message's copies in that destination as there
 are entries go back, one to each recorded folder. Copies of a message share their bytes
 but not their flags - a self-sent message is typically unread in Inbox and read in Sent -
 so each entry first takes a copy whose bits still equal the recorded ones, and the rest
 are paired in order. Within both rounds the copies the original moved are preferred:
 those still in flight to the destination, then the highest UIDs there, since a moved copy
 lands above every UID the folder already held (RFC 3501 2.3.1.1). A copy this undo's local
 phase already marked for a recorded folder keeps that course, which is how the remote
 phase finds the local phase's choice.
 */
static vector<PlacementMove> _restoreMovesForMessage(Message * msg, const vector<Placement> & placements, json & data) {
    vector<PlacementMove> moves;
    auto & restore = data["restorePlacements"];
    if (!restore.count(msg->id()) || !restore[msg->id()].is_array() || !data.count("sourceFolderIds") || !data["sourceFolderIds"].is_array() || data["sourceFolderIds"].empty()) {
        return moves;
    }
    string from = data["sourceFolderIds"][0].get<string>();
    vector<pair<string, int>> targets;
    for (auto & entry : restore[msg->id()]) {
        targets.push_back({entry["folderId"].get<string>(), entry["bits"].get<int>()});
    }

    vector<Placement> candidates;
    for (auto & p : placements) {
        if (p.remoteUID == 0) {
            continue;
        }
        auto target = targets.end();
        if (!p.pendingFolderId.empty()) {
            target = std::find(targets.begin(), targets.end(), make_pair(p.pendingFolderId, p.flagBits()));
            if (target == targets.end()) {
                target = std::find_if(targets.begin(), targets.end(), [&](const pair<string, int> & t) { return t.first == p.pendingFolderId; });
            }
        }
        if (target != targets.end()) {
            moves.push_back({p, p.pendingFolderId});
            targets.erase(target);
        } else if (p.reportedFolderId() == from) {
            candidates.push_back(p);
        }
    }
    std::stable_sort(candidates.begin(), candidates.end(), [&](const Placement & a, const Placement & b) {
        bool aInFlight = a.folderId != from;
        bool bInFlight = b.folderId != from;
        if (aInFlight != bInFlight) {
            return aInFlight;
        }
        return !aInFlight && a.remoteUID > b.remoteUID;
    });

    vector<bool> targetPaired(targets.size(), false);
    vector<bool> candidateUsed(candidates.size(), false);
    for (size_t t = 0; t < targets.size(); t++) {
        for (size_t c = 0; c < candidates.size(); c++) {
            if (!candidateUsed[c] && candidates[c].flagBits() == targets[t].second) {
                moves.push_back({candidates[c], targets[t].first});
                targetPaired[t] = candidateUsed[c] = true;
                break;
            }
        }
    }
    size_t c = 0;
    for (size_t t = 0; t < targets.size(); t++) {
        while (c < candidates.size() && candidateUsed[c]) {
            c++;
        }
        if (targetPaired[t] || c == candidates.size()) {
            continue;
        }
        moves.push_back({candidates[c], targets[t].first});
        candidateUsed[c] = true;
    }
    return moves;
}

/*
 Which copies a ChangeFolderTask moves, and where. Both phases derive this from the task
 data and the message's current rows, so the remote phase finds the same copies after the
 local phase (which only marks them) and after an earlier task has moved them on. A copy
 at UID 0 is never selected: no scan can report where it went, so a marker on it would
 show it in the destination forever.

 A move to Trash or Spam takes every copy; any other move takes the copies in
 `sourceFolderIds` when the client named the folder it was looking at, else every copy
 outside Sent and Drafts. A copy is matched by the folder it is in or the one it is
 optimistically shown in, a copy already marked for this destination is always included
 so a re-run finishes it, and a copy already in the destination is only touched to pull
 it back from a pending move elsewhere. A copy is moved even when the destination already
 holds one: two copies in one folder are a state the placement model represents.
 */
static vector<PlacementMove> _movesForMessage(MailStore * store, Message * msg, const vector<Placement> & placements, json & data) {
    if (data.count("restorePlacements") && data["restorePlacements"].is_object()) {
        return _restoreMovesForMessage(msg, placements, data);
    }

    vector<PlacementMove> moves;
    string dest = data["folder"]["id"].get<string>();
    string destRole = data["folder"].count("role") && data["folder"]["role"].is_string() ? data["folder"]["role"].get<string>() : "";
    bool everyCopy = destRole == "trash" || destRole == "spam";
    set<string> sources;
    if (data.count("sourceFolderIds") && data["sourceFolderIds"].is_array()) {
        for (auto & id : data["sourceFolderIds"]) {
            sources.insert(id.get<string>());
        }
    }

    auto matches = [&](const string & folderId) {
        if (everyCopy) {
            return true;
        }
        if (!sources.empty()) {
            return sources.count(folderId) > 0;
        }
        string role = msg->folderRole(store, folderId);
        return role != "sent" && role != "drafts";
    };

    for (auto & p : placements) {
        if (p.remoteUID == 0) {
            continue;
        }
        bool pendingElsewhere = !p.pendingFolderId.empty() && p.pendingFolderId != dest;
        bool selected;
        if (p.pendingFolderId == dest) {
            selected = true;
        } else if (p.folderId == dest) {
            selected = pendingElsewhere && matches(p.pendingFolderId);
        } else {
            selected = matches(p.folderId) || (pendingElsewhere && matches(p.pendingFolderId));
        }
        if (selected) {
            moves.push_back({p, dest});
        }
    }
    return moves;
}

// Marks the selected copies so the client sees them in the destination immediately, and
// records as `undoPlacements` the folder each one was shown in and its flag bits, which is
// where and how its undo sends a copy back (_restoreMovesForMessage).
void _applyFolder(MailStore * store, Message * msg, const vector<Placement> & placements, json & data) {
    json shownIn = json::array();
    for (auto & move : _movesForMessage(store, msg, placements, data)) {
        if (move.placement.reportedFolderId() != move.destFolderId) {
            shownIn.push_back({{"folderId", move.placement.reportedFolderId()}, {"bits", move.placement.flagBits()}});
        }
        store->beginPlacementMove(*msg, move.placement.folderId, move.placement.remoteUID, move.destFolderId);
    }
    if (!shownIn.empty()) {
        data["undoPlacements"][msg->id()] = shownIn;
    }
}

static shared_ptr<Folder> _moveDestination(MailStore * store, string accountId, string folderId, json & data) {
    auto folder = store->folderById(accountId, folderId);
    if (folder == nullptr && data["folder"].is_object() && data["folder"]["id"].get<string>() == folderId) {
        folder = make_shared<Folder>(data["folder"]);
    }
    if (folder == nullptr) {
        throw SyncException("no-matching-folder", "The destination folder no longer exists.", false);
    }
    return folder;
}

// Moves the items' copies out of `source`, one MOVE per destination. A copy already in its
// destination (an undo settling a copy it found at home) is only confirmed in place.
void _applyFolderMoveInIMAPFolder(IMAPSession * session, MailStore * store, string accountId, Folder & source, vector<TaskPlacement *> & items, json & data) {
    map<string, vector<TaskPlacement *>> byDest;
    for (auto item : items) {
        if (item->placement.folderId == item->destFolderId) {
            item->moved = true;
            item->movedUID = item->placement.remoteUID;
        } else {
            byDest[item->destFolderId].push_back(item);
        }
    }
    for (auto & pair : byDest) {
        auto dest = _moveDestination(store, accountId, pair.first, data);
        _moveMessagesResilient(session, AS_MCSTR(source.path()), *dest, pair.second);
    }
}

string _xgmKeyForLabel(json & label) {
    string role = label["role"].get<string>();
    string path = label["path"].get<string>();
    if (role == "inbox") {
        return "\\Inbox";
    }
    if (role == "important") {
        return "\\Important";
    }
    return path;
}

void _applyLabels(MailStore * store, Message * msg, const vector<Placement> & placements, json & data) {
    json & toAdd = data["labelsToAdd"];
    json & toRemove = data["labelsToRemove"];
    vector<string> labels;
    for (auto & existing : msg->labels()) {
        labels.push_back(existing.get<string>());
    }
    
    for (auto & item : toAdd) {
        string xgmValue = _xgmKeyForLabel(item);
        if (std::find(labels.begin(), labels.end(), xgmValue) == labels.end()) {
            labels.push_back(xgmValue);
        }
    }
    for (auto & item : toRemove) {
        string xgmValue = _xgmKeyForLabel(item);
        labels.erase(std::remove(labels.begin(), labels.end(), xgmValue), labels.end());
    }
    // MessageAttributesForMessage sorts the labels it reads from the server and
    // MessageAttributesMatch compares the arrays positionally, so an unsorted local
    // set would register as a change on the next scan and cost a no-op update + delta.
    sort(labels.begin(), labels.end());
    store->setPlacementLabels(*msg, labels);
}

void _applyLabelChangeInIMAPFolder(IMAPSession * session, MailStore * store, string accountId, Folder & source, vector<TaskPlacement *> & items, json & data) {
    AutoreleasePool pool;

    ErrorCode err = ErrorCode::ErrorNone;
    String * path = AS_MCSTR(source.path());
    IndexSet * uids = _uidsOf(items);
    Array * toAdd = new mailcore::Array{};
    toAdd->autorelease();
    for (auto & item : data["labelsToAdd"]) {
        toAdd->addObject(AS_MCSTR(_xgmKeyForLabel(item)));
    }

    Array * toRemove = new mailcore::Array{};
    toRemove->autorelease();
    for (auto & item : data["labelsToRemove"]) {
        toRemove->addObject(AS_MCSTR(_xgmKeyForLabel(item)));
    }
    
    if (toAdd->count() > 0) {
        session->storeLabelsByUID(path, uids, IMAPStoreFlagsRequestKindAdd, toAdd, &err);
        if (err != ErrorCode::ErrorNone) {
            throw SyncException(err, "storeLabelsByUID - add");
        }
    }
    if (toRemove->count() > 0) {
        session->storeLabelsByUID(path, uids, IMAPStoreFlagsRequestKindRemove, toRemove, &err);
        if (err != ErrorCode::ErrorNone) {
            throw SyncException(err, "storeLabelsByUID - remove");
        }
    }
}

// A task whose JSON has (say) a null where we expect a string throws json::type_error,
// which isn't a SyncException and used to reach the worker's `catch (...) { abort(); }`,
// leaving the row at status=remote to kill the next launch too. Fail the task instead
// so it drains — the client reports this through Task.onError().
static json errorJSONForUnexpectedException(string what) {
    // Goes into the task's data JSON, which MailStore dumps to SQLite, and dump()
    // throws on invalid UTF-8 — so scrub to printable ASCII.
    string safe;
    safe.reserve(what.size());
    for (char c : what) {
        safe += (c >= 0x20 && c <= 0x7E) ? c : '?';
    }
    if (safe.size() > 1024) {
        safe.resize(1024);
    }
    return {
        {"what", safe},
        {"key", "unhandled-exception"},
        {"debuginfo", safe},
        {"retryable", false},
        {"offline", false},
    };
}

TaskProcessor::TaskProcessor(shared_ptr<Account> account, MailStore * store, IMAPSession * session) :
    account(account),
    store(store),
    logger(spdlog::get("logger")),
    session(session) {
}

void TaskProcessor::cleanupTasksAfterLaunch() {
    // look for tasks that are in the `local` state. The app most likely crashed while running these
    // tasks, since they're saved immediately before performLocal is run. Delete them to avoid
    // the app crashing again.
    auto stuck = store->findAll<Task>(Query().equal("accountId", account->id()).equal("status", "local"));
    for (auto & t : stuck) {
        store->remove(t.get());
    }

    cleanupOldTasksAtRuntime();
}

void TaskProcessor::cleanupOldTasksAtRuntime() {
    // Keep only the last 100 completed / cancelled tasks
    //
    // Note: We need to load and then delete these rather than using a DELETE query
    // because the app observes the entire Task queue using a QuerySubscription, and
    // if we delete them from under it, it won't release them from the array.
    //
    SQLite::Statement count(store->db(), "SELECT COUNT(id) FROM Task WHERE accountId = ? AND (status = \"complete\" OR status = \"cancelled\")");
    count.bind(1, account->id());
    count.executeStep();
    int countToRemove = count.getColumn(0).getInt() - 100;
    count.reset();

    if (countToRemove > 10) { // slop
        MailStoreTransaction transaction{store, "cleanupOldTasksAtRuntime"};

        SQLite::Statement unneeded(store->db(), "SELECT data FROM Task WHERE accountId = ? AND (status = \"complete\" OR status = \"cancelled\") ORDER BY rowid ASC LIMIT ?");
        unneeded.bind(1, account->id());
        unneeded.bind(2, countToRemove);
        vector<shared_ptr<Task>> unneededTasks{};
        while (unneeded.executeStep()) {
            unneededTasks.push_back(make_shared<Task>(unneeded));
        }
        unneeded.reset();
        for (auto & t : unneededTasks) {
            store->remove(t.get());
        }
        
        transaction.commit();
    }
}

// PerformLocal is run from the main thread as tasks are received from the client

void TaskProcessor::performLocal(Task * task) {
    string cname = task->constructorName();
    
    logger->info("[{}] Running {} performLocal:", task->id(), cname);

    try {
        store->save(task);
    } catch (SQLite::Exception & ex) {
        logger->error("[{}] -- Exception: Task could not be saved to the database. {}", task->id(), ex.what());
        return;
    }

    try {
        if (task->accountId() != account->id()) {
            throw SyncException("generic", "You must provide an account id.", false);
        }

        if (cname == "ChangeUnreadTask") {
            performLocalChangeOnMessages(task, _applyUnread);
            
        } else if (cname == "ChangeStarredTask") {
            performLocalChangeOnMessages(task, _applyStarred);

        } else if (cname == "ChangeFolderTask") {
            task->data()["undoPlacements"] = json::object();
            performLocalChangeOnMessages(task, _applyFolder);
            
        } else if (cname == "ChangeLabelsTask") {
            performLocalChangeOnMessages(task, _applyLabels);
        
        } else if (cname == "SyncbackDraftTask") {
            AttachmentCacheReadLock cacheLock;
            performLocalSaveDraft(task);
            
        } else if (cname == "DestroyDraftTask") {
            performLocalDestroyDraft(task);
            
        } else if (cname == "SyncbackCategoryTask") {
            performLocalSyncbackCategory(task);
            
        } else if (cname == "DestroyCategoryTask") {
            // nothing

        } else if (cname == "SendDraftTask") {
            // nothing

        } else if (cname == "SyncbackMetadataTask") {
            performLocalSyncbackMetadata(task);
            
        } else if (cname == "SendFeatureUsageEventTask") {
            // nothing
        
        } else if (cname == "ChangeRoleMappingTask") {
            performLocalChangeRoleMapping(task);
        
        } else if (cname == "ExpungeAllInFolderTask") {
            // nothing

        } else if (cname == "GetMessageRFC2822Task") {
            // nothing

        } else if (cname == "GetManyRFC2822Task") {
            // nothing — all work happens in performRemote

        } else if (cname == "EventRSVPTask") {
            // nothing

        } else if (cname == "DestroyContactTask") {
            performLocalDestroyContact(task);

        } else if (cname == "SyncbackContactTask") {
            performLocalSyncbackContact(task);

        } else if (cname == "ChangeContactGroupMembershipTask") {
            performLocalChangeContactGroupMembership(task);

        } else if (cname == "SyncbackContactGroupTask") {
            performLocalSyncbackContactGroup(task);

        } else if (cname == "DestroyContactGroupTask") {
            performLocalDestroyContactGroup(task);

        } else if (cname == "SyncbackEventTask") {
            performLocalSyncbackEvent(task);

        } else if (cname == "DestroyEventTask") {
            performLocalDestroyEvent(task);

        } else {
            logger->error("Unsure of how to process this task type {}", cname);
        }

        logger->info("[{}] -- Succeeded. Changing status to `remote`", task->id());
        task->setStatus("remote");

    } catch (SyncException & ex) {
        logger->error("[{}] -- Failed ({}). Changing status to `complete`", task->id(), ex.toJSON().dump());
        logger->flush();
        task->setError(ex.toJSON());
        task->setStatus("complete");

    } catch (SQLite::Exception & ex) {
        // Database errors are usually transient (another mailsync process holding a
        // lock, a busy disk) and say nothing about whether this task is runnable, so
        // keep the existing behavior: leave the task as-is and let it escape, rather
        // than discarding work the user asked for on a problem that will clear.
        logger->error("[{}] -- Database error, not marking the task complete: {}", task->id(), ex.what());
        logger->flush();
        throw;

    } catch (std::exception & ex) {
        logger->error("[{}] -- Failed with an unexpected exception ({}). Changing status to `complete`", task->id(), ex.what());
        logger->flush();
        task->setError(errorJSONForUnexpectedException(ex.what()));
        task->setStatus("complete");

    } catch (...) {
        logger->error("[{}] -- Failed with an unknown exception. Changing status to `complete`", task->id());
        logger->flush();
        task->setError(errorJSONForUnexpectedException("Unknown exception"));
        task->setStatus("complete");
    }

    store->save(task);
}

// PerformRemote is run from the foreground worker

void TaskProcessor::performRemote(Task * task) {
    string cname = task->constructorName();

    logger->info("[{}] Running {} performRemote:", task->id(), cname);
    
    try {
        if (task->accountId() != account->id()) {
            throw SyncException("generic", "You must provide an account id.", false);
        }
        if (task->shouldCancel()) {
            task->setStatus("cancelled");
        } else {
            if (cname == "ChangeUnreadTask") {
                performRemoteChangeOnMessages(task, false, _applyUnreadInIMAPFolder);
                
            } else if (cname == "ChangeStarredTask") {
                performRemoteChangeOnMessages(task, false, _applyStarredInIMAPFolder);
                
            } else if (cname == "ChangeFolderTask") {
                performRemoteChangeOnMessages(task, true, _applyFolderMoveInIMAPFolder);

            } else if (cname == "ChangeLabelsTask") {
                performRemoteChangeOnMessages(task, false, _applyLabelChangeInIMAPFolder);
                
            } else if (cname == "SyncbackDraftTask") {
                // right now we don't syncback drafts
                
            } else if (cname == "DestroyDraftTask") {
                performRemoteDestroyDraft(task);

            } else if (cname == "SyncbackCategoryTask") {
                performRemoteSyncbackCategory(task);
                
            } else if (cname == "DestroyCategoryTask") {
                performRemoteDestroyCategory(task);
            
            } else if (cname == "SendDraftTask") {
                performRemoteSendDraft(task);
                
            } else if (cname == "SyncbackMetadataTask") {
                performRemoteSyncbackMetadata(task);

            } else if (cname == "SendFeatureUsageEventTask") {
                performRemoteSendFeatureUsageEvent(task);

            } else if (cname == "ChangeRoleMappingTask") {
                // no-op

            } else if (cname == "ExpungeAllInFolderTask") {
                performRemoteExpungeAllInFolder(task);

            } else if (cname == "GetMessageRFC2822Task") {
                performRemoteGetMessageRFC2822(task);

            } else if (cname == "GetManyRFC2822Task") {
                performRemoteGetManyRFC2822(task);

            } else if (cname == "EventRSVPTask") {
                performRemoteSendRSVP(task);
                
            } else if (cname == "DestroyContactTask") {
                performRemoteDestroyContact(task);

            } else if (cname == "SyncbackContactTask") {
                performRemoteSyncbackContact(task);

            } else if (cname == "ChangeContactGroupMembershipTask") {
                performRemoteChangeContactGroupMembership(task);

            } else if (cname == "SyncbackContactGroupTask") {
                performRemoteSyncbackContactGroup(task);

            } else if (cname == "DestroyContactGroupTask") {
                performRemoteDestroyContactGroup(task);

            } else if (cname == "SyncbackEventTask") {
                performRemoteSyncbackEvent(task);

            } else if (cname == "DestroyEventTask") {
                performRemoteDestroyEvent(task);

            } else {
                logger->error("Unsure of how to process this task type {}", cname);
            }

            // A long-running task (e.g. GetManyRFC2822Task) can observe a
            // cancel request while it runs and stop early, setting should_cancel
            // on the task. Honor that here so it ends up "cancelled" rather than
            // "complete"; the pre-run check above only covers cancels that
            // arrive before the task starts.
            if (task->shouldCancel()) {
                logger->info("[{}] -- Cancelled. Changing status to `cancelled`", task->id());
                task->setStatus("cancelled");
            } else {
                logger->info("[{}] -- Succeeded. Changing status to `complete`", task->id());
                task->setStatus("complete");
            }
        }
    } catch (SyncException & ex) {
        logger->error("[{}] -- Failed ({}). Changing status to `complete`", task->id(), ex.toJSON().dump());
        logger->flush();
        task->setError(ex.toJSON());
        task->setStatus("complete");

    } catch (SQLite::Exception & ex) {
        // See the note in performLocal: a database error is not the task's fault, so
        // let it escape and leave the task queued for the next pass / next launch.
        logger->error("[{}] -- Database error, not marking the task complete: {}", task->id(), ex.what());
        logger->flush();
        throw;

    } catch (std::exception & ex) {
        logger->error("[{}] -- Failed with an unexpected exception ({}). Changing status to `complete`", task->id(), ex.what());
        logger->flush();
        task->setError(errorJSONForUnexpectedException(ex.what()));
        task->setStatus("complete");

    } catch (...) {
        logger->error("[{}] -- Failed with an unknown exception. Changing status to `complete`", task->id());
        logger->flush();
        task->setError(errorJSONForUnexpectedException("Unknown exception"));
        task->setStatus("complete");
    }
    store->save(task);
}

void TaskProcessor::cancel(string taskId) {
    MailStoreTransaction transaction{store, "cancel"};
    auto task = store->find<Task>(Query().equal("id", taskId).equal("accountId", account->id()));
    if (task != nullptr) {
        task->setShouldCancel();
        store->save(task.get());
    }
    transaction.commit();
}

#pragma mark Privates

/*
 Builds the engine's Message for draft JSON the client sent. The client serializes only
 the fields it knows about, so the local copy of the draft (when there is one) supplies
 the rest: engine bookkeeping, metadata and the "folders" snapshot. A "folders" echoed
 by the client may be stale and is discarded; a brand-new draft gets its Drafts placement
 from performLocalSaveDraft.
 */
Message TaskProcessor::inflateClientDraftJSON(json & draftJSON, shared_ptr<Message> existing = nullptr) {
    draftJSON.erase("folders");

    json base;
    if (existing) {
        base = existing->_data;
    } else {
        base = {
            {"draft", true},
            {"unread", false},
            {"starred", false},
            {"folders", json::object()},
            {"date", time(0)},
            {"_sa", 0},
            {"_suc", 0},
            {"labels", json::array()},
            {"id", MailUtils::idForDraftHeaderMessageId(draftJSON["aid"], draftJSON["hMsgId"])},
            {"threadId", ""},
            {"gMsgId", ""},
            {"files", json::array()},
            {"from", json::array()},
            {"to", json::array()},
            {"cc", json::array()},
            {"bcc", json::array()},
            {"replyTo", json::array()},
        };
    }

    // Keys the client sent win; the base fills in the rest.
    draftJSON.insert(base.begin(), base.end());

    // Always update the timestamp
    draftJSON["date"] = time(0);
    
    auto msg = Message{draftJSON};
    
    if (msg.accountId() != account->id()) {
        throw SyncException("bad-accountid", "The draft in this task has the wrong account ID.", false);
    }

    return msg;
}

shared_ptr<Folder> TaskProcessor::draftsFolder() {
    auto folder = store->find<Folder>(Query().equal("accountId", account->id()).equal("role", "drafts"));
    if (folder == nullptr) {
        folder = store->find<Folder>(Query().equal("accountId", account->id()).equal("role", "all"));
    }
    if (folder == nullptr) {
        throw SyncException("no-drafts-folder", "Mailspring can't find your Drafts folder. To create and send mail, visit Preferences > Folders and choose a Drafts folder.", false);
    }
    return folder;
}

ChangeMailModels TaskProcessor::inflateMessages(json & data) {
    ChangeMailModels models;

    if (data.count("threadIds")) {
        vector<string> threadIds{};
        for (auto & member : data["threadIds"]) {
            threadIds.push_back(member.get<string>());
        }
        models.messages = store->findLargeSet<Message>("threadId", threadIds);

    } else if (data.count("messageIds")) {
        vector<string> messageIds{};
        for (auto & member : data["messageIds"]) {
            messageIds.push_back(member.get<string>());
        }
        models.messages = store->findLargeSet<Message>("id", messageIds);
    }
    
    return models;
}

void TaskProcessor::performLocalChangeOnMessages(Task * task, LocalChangeFn modifyLocalMessage) {
    MailStoreTransaction transaction{store, "performLocalChangeOnMessages"};
    
    json & data = task->data();
    ChangeMailModels models = inflateMessages(data);
    bool recomputeThreadAttributes = data.count("threadIds");
    
    for (auto msg : models.messages) {
        // TEMPORARY
        if (recomputeThreadAttributes) {
            msg->_skipThreadUpdatesAfterSave = true;
        }
        
        // perform local changes
        auto placements = store->placementsForMessage(msg->id());
        modifyLocalMessage(store, msg.get(), placements, data);

        // prevent remote changes to this message for 24 hours
        // so the changes aren't reverted by sync before we can syncback.
        msg->setSyncUnsavedChanges(msg->syncUnsavedChanges() + 1);
        msg->setSyncedAt(time(0) + 24 * 60 * 60);

        store->save(msg.get());
    }

    // TEMPORARY
    // if we were given a set of threadIds, we might as well rebalance the counters
    // and correct any refcounting issues the user may be seeing, since we already
    // have all the messages in memory.
    if (recomputeThreadAttributes) {
        vector<string> threadIds{};
        for (auto & member : data["threadIds"]) {
            threadIds.push_back(member.get<string>());
        }
        auto chunks = MailUtils::chunksOfVector(threadIds, 500);

        for (auto chunk : chunks) {
            auto threads = store->findAllMap<Thread>(Query().equal("id", chunk), "id");

            for (auto pair : threads) {
                pair.second->resetCountedAttributes();
            }
            for (auto msg : models.messages) {
                if (threads.count(msg->threadId())) {
                    threads[msg->threadId()]->applyMessageAttributeChanges(MessageEmptySnapshot, msg.get(), store);
                }
            }
            for (auto pair : threads) {
                store->save(pair.second.get());
            }
        }
    }
    // END TEMPORARY

    transaction.commit();
}

/*
 Runs the server side of a message task: every server copy the task addresses is grouped by
 the folder holding it and `applyInFolder` runs once per folder. The network I/O happens
 outside any transaction, so the messages are reloaded afterwards and the outcome applied
 to their rows then, together with releasing the syncedAt lock. The confirm save usually
 changes nothing the client can see (the optimistic marker already reported the
 destination), so its deltas are dropped unless the client-visible state changed.

 A failing folder ends the server work, and the error is rethrown only after the outcome is
 applied: copies already moved are committed, copies that were not go back to the folder the
 server has them in, and the lock is released either way, so later scans and tasks see the
 message normally. Flags a failed flag task wrote locally are left for the folders' next
 full scan to correct (_rescanFoldersForFlags); the task's pre-change values per copy are
 not kept.
 */
void TaskProcessor::performRemoteChangeOnMessages(Task * task, bool isMove, RemoteChangeFn applyInFolder) {
    json & data = task->data();
    vector<shared_ptr<Message>> messages = inflateMessages(data).messages;

    deque<TaskPlacement> items;
    for (auto msg : messages) {
        auto placements = store->placementsForMessage(msg->id());
        if (isMove) {
            for (auto & move : _movesForMessage(store, msg.get(), placements, data)) {
                items.push_back(TaskPlacement{msg, move.placement, move.destFolderId});
            }
        } else {
            for (auto & p : placements) {
                if (p.remoteUID > 0) {
                    items.push_back(TaskPlacement{msg, p, ""});
                }
            }
        }
    }

    map<string, vector<TaskPlacement *>> itemsByFolder;
    map<string, vector<TaskPlacement *>> itemsByMessage;
    for (auto & item : items) {
        itemsByFolder[item.placement.folderId].push_back(&item);
        itemsByMessage[item.message->id()].push_back(&item);
    }
    std::exception_ptr failure = nullptr;
    for (auto & pair : itemsByFolder) {
        auto folder = store->folderById(account->id(), pair.first);
        if (folder == nullptr) {
            logger->warn("-- {} copies are in a folder ({}) that no longer exists, skipping", pair.second.size(), pair.first);
            continue;
        }
        try {
            applyInFolder(session, store, account->id(), *folder, pair.second, data);
        } catch (SQLite::Exception &) {
            throw; // leaves the task queued (see performRemote), so nothing is released twice
        } catch (...) {
            logger->error("-X Changing copies in {} failed; releasing the task's messages", folder->path());
            failure = std::current_exception();
            break;
        }
    }

    {
        MailStoreTransaction transaction{store, "performRemoteChangeOnMessages"};
        bool clientVisibleChange = false;
        vector<shared_ptr<Message>> safeMessages = inflateMessages(data).messages;
        
        vector<string> displacedIds;
        for (auto safe : safeMessages) {
            json before = _clientVisibleState(*safe);
            auto rows = store->placementsForMessage(safe->id());
            for (auto item : itemsByMessage[safe->id()]) {
                if (failure && !item->moved && !item->destFolderId.empty()) {
                    store->abandonPlacementMove(*safe, item->placement.folderId, item->placement.remoteUID, item->destFolderId);
                    continue;
                }
                string displaced = confirmPlacementChange(*safe, *item, rows);
                if (!displaced.empty()) {
                    displacedIds.push_back(displaced);
                }
            }
            if (safe->placementsChanged()) {
                store->refreshMessageFromPlacements(*safe);
            }
            if (_clientVisibleState(*safe) != before) {
                clientVisibleChange = true;
            }

            // performRemote re-inflates the task's threads, so a message that joined one after
            // performLocal is released here without having been locked. Below zero, the counter
            // would never return to 0 and the message's next task would leave syncedAt 24h ahead.
            int suc = std::max(0, safe->syncUnsavedChanges() - 1);
            safe->setSyncUnsavedChanges(suc);
            if (suc == 0) {
                safe->setSyncedAt(time(0));
            }
            store->save(safe.get());
        }
        // A message that lost a stale (folder, UID) row to a moved copy has a snapshot
        // listing a copy it no longer has. Without another row it is an orphan, swept at
        // the end of the pass like any other vanished copy.
        for (auto & id : displacedIds) {
            logger->warn("-- Message {} lost a placement to a moved copy at the same UID", id);
            clientVisibleChange = true;
        }
        MailProcessor{account, store}.refreshMessagesInOpenTransaction(displacedIds, UnplacedMessages::KeepAsOrphan);
        if (!clientVisibleChange) {
            store->unsafeEraseTransactionDeltas();
        }
        transaction.commit();
    }

    if (failure) {
        if (!isMove) {
            _rescanFoldersForFlags(store, account->id(), itemsByFolder);
        }
        std::rethrow_exception(failure);
    }
}

// Applies one moved copy's new location to the reloaded message. A row that no longer
// matches its captured (folder, UID) - reset to UID 0 by a UIDVALIDITY change while the
// task ran - is left alone with its marker; the folder's next scan records where the copy
// is. A marker a later task's local phase put on the row (an undo issued before this move
// reached the server) is carried over to the new row, so the client keeps seeing the copy
// where the later task is sending it. Returns the id of another message displaced from
// the UID the copy claimed (MailStore::commitPlacementMove), or "".
string TaskProcessor::confirmPlacementChange(Message & msg, TaskPlacement & item, const vector<Placement> & rows) {
    if (!item.moved) {
        return "";
    }
    auto & p = item.placement;
    const Placement * current = nullptr;
    for (auto & r : rows) {
        if (r.folderId == p.folderId && r.remoteUID == p.remoteUID) {
            current = &r;
            break;
        }
    }
    if (current == nullptr) {
        logger->warn("-- Message {} no longer has a placement at ({}, {}); leaving its move to be re-derived", msg.id(), p.folderId, p.remoteUID);
        return "";
    }
    string laterPending = current->pendingFolderId;
    string displaced = store->commitPlacementMove(msg, p.folderId, p.remoteUID, item.destFolderId, item.movedUID);
    if (!laterPending.empty() && laterPending != item.destFolderId) {
        store->beginPlacementMove(msg, item.destFolderId, item.movedUID, laterPending);
    }
    return displaced;
}

void TaskProcessor::performLocalSaveDraft(Task * task) {
    json & draftJSON = task->data()["draft"];
    
    {
        MailStoreTransaction transaction{store, "performLocalSaveDraft"};

        // If the draft already exists, we need to visibly change it's attributes
        // to trigger the correct didSave hooks, etc. Find and update it.
        shared_ptr<Message> existing = nullptr;
        if (draftJSON.count("id")) {
            existing = store->find<Message>(Query().equal("id", draftJSON["id"].get<string>()));
        }

        Message draft = inflateClientDraftJSON(draftJSON, existing);

        if (existing) {
            // NOTE: to accept all changes we just swap the data BUT, the new data
            // may have an outdated version and the version dicates whether we
            // INSERT or UPDATE. It's critical we bump the version of `existing`.
            int existingVersion = existing->version();
            existing->_data = draft._data;
            existing->_data["v"] = existingVersion + 1;
            ensureDraftPlacement(*existing);
            store->save(existing.get());
        } else {
            ensureDraftPlacement(draft);
            store->save(&draft);
        }

        if (draftJSON.count("body")) {
            SQLite::Statement insert(store->db(), "REPLACE INTO MessageBody (id, value) VALUES (?, ?)");
            insert.bind(1, draft.id());
            insert.bind(2, draftJSON["body"].get<string>());
            insert.exec();
        }
        transaction.commit();
    }
}

// A draft with no copy anywhere would be swept as an orphan at the end of the next sync
// pass. A brand-new draft, or one whose server copy vanished while the user kept editing
// it, is given a Drafts-folder placement at UID 0 (not on the server).
void TaskProcessor::ensureDraftPlacement(Message & draft) {
    if (!store->placementsForMessage(draft.id()).empty()) {
        return;
    }
    auto folder = draftsFolder();
    MessageAttributes attrs{0, draft.isUnread(), draft.isStarred(), true, {}};
    store->upsertPlacement(draft, *folder, 0, attrs);
}

/*
 Destroys drafts locally right away and leaves an invisible placeholder in their place
 until the deletion reaches the server. The placeholder takes over each draft's server
 placement, so the Drafts scan keeps recognising the UID instead of re-inserting the
 draft, and reports it under Trash so the thread leaves the Drafts view. The draft's id
 is freed immediately because the user can switch a draft between accounts and re-create
 one with the same accountId + headerMessageId.
 */
void TaskProcessor::performLocalDestroyDraft(Task * task) {
    vector<string> messageIds = task->data()["messageIds"];

    logger->info("-- Hiding / detatching drafts while they're deleted...");

    auto trash = store->find<Folder>(Query().equal("accountId", account->id()).equal("role", "trash"));
    auto stubIds = json::array();
    
    {
        MailStoreTransaction transaction{store, "performLocalDestroyDraft"};

        auto drafts = store->findLargeSet<Message>("id", messageIds);
        for (auto & draft : drafts) {
            auto placements = store->placementsForMessage(draft->id());
            store->remove(draft.get());
            
            auto stub = Message::messageWithDeletionPlaceholderFor(draft);
            for (auto & p : placements) {
                if (p.remoteUID == 0) {
                    continue;
                }
                auto folder = store->folderById(account->id(), p.folderId);
                if (folder == nullptr) {
                    continue;
                }
                MessageAttributes attrs{p.remoteUID, p.unread, p.starred, p.draft, _labelsOf(p)};
                store->upsertPlacement(*stub, *folder, p.remoteUID, attrs);
                if (trash != nullptr) {
                    store->beginPlacementMove(*stub, p.folderId, p.remoteUID, trash->id());
                }
            }
            // Rebuilt before the flags below so the save keeps them, and unconditionally so a
            // stub for a draft that was never on the server is recorded as an orphan.
            store->refreshMessageFromPlacements(*stub);
            // The placement keeps the draft's flags so the Drafts scan sees no change;
            // the placeholder itself must not appear in the draft list.
            stub->setDraft(false);
            stub->setUnread(false);
            stub->setStarred(false);
            store->save(stub.get());
            stubIds.push_back(stub->id());

            logger->info("-- Replacing local ID {} with {}", draft->id(), stub->id());
        }

        transaction.commit();
    }
    task->data()["stubIds"] = stubIds;
}

// Placeholders with no placement (the draft was never on the server) are removed here
// too: the orphan sweep only runs at the end of a sync pass and a stub carries a
// syncedAt lock, so nothing else would clean them up promptly.
void TaskProcessor::performRemoteDestroyDraft(Task * task) {
    vector<string> stubIds = task->data()["stubIds"];
    auto stubs = store->findLargeSet<Message>("id", stubIds);

    for (auto & stub : stubs) {
        logger->info("-- Deleting remote draft {}", stub->id());
        _removeMessageCopiesResilient(session, store, account->id(), *stub);

        // remove the stub from our local cache - would eventually get removed
        // during sync, but we don't want to fetch it's body or anything
        store->remove(stub.get());
    }
}

// The service the account's address book syncs with, which is its contacts' `source`.
static string _contactSource(shared_ptr<Account> account) {
    if (account->provider() == "gmail") {
        return GOOGLE_SYNC_SOURCE;
    }
    if (account->syncsContactsViaGraph()) {
        return GRAPH_SYNC_SOURCE;
    }
    return CARDDAV_SYNC_SOURCE;
}

// Outlook's contact lists aren't in Graph's API, so Graph accounts have no contact groups.
static void _refuseGraphContactGroups(shared_ptr<Account> account) {
    if (_contactSource(account) == GRAPH_SYNC_SOURCE) {
        throw SyncException("unsupported", "Contact groups aren't available for Microsoft accounts.", false);
    }
}

// The contact that holds a CardDAV group's card. The group can outlive it, and both go when the
// account's contacts settings change.
static shared_ptr<Contact> _contactGroupCard(MailStore * store, shared_ptr<Account> account, const string & id) {
    auto contact = store->find<Contact>(Query().equal("id", id).equal("accountId", account->id()));
    if (contact == nullptr) {
        throw SyncException("not-found", "Contact group not found", false);
    }
    return contact;
}

void TaskProcessor::performLocalDestroyContact(Task * task) {
    vector<string> contactIds {};
    for (json & c : task->data()["contacts"]) {
        contactIds.push_back(c["id"].get<string>());
    }

    {
        MailStoreTransaction transaction{store, "performLocalDestroyContact"};
        auto deleted = store->findLargeSet<Contact>("id", contactIds);
        if (_contactSource(account) == GRAPH_SYNC_SOURCE) {
            vector<string> graphIds {};
            for (auto & c : deleted) {
                graphIds.push_back(JSONString(c->info(), "id"));
            }
            MicrosoftContactsWorker::noteLocalChange(graphIds);
        }
        for (auto & c : deleted) {
            c->setHidden(true);
            store->save(c.get());
        }
        transaction.commit();
    }
}

void TaskProcessor::performRemoteDestroyContact(Task * task) {
    vector<string> contactIds {};
    for (json & c : task->data()["contacts"]) {
        contactIds.push_back(c["id"].get<string>());
    }

    string source = _contactSource(account);
    if (source == GOOGLE_SYNC_SOURCE) {
        auto deleted = store->findLargeSet<Contact>("id", contactIds);
        auto gpeople = make_shared<GoogleContactsWorker>(account);
        for (auto & contact : deleted) {
            gpeople->deleteContact(contact);
        }
    } else if (source == GRAPH_SYNC_SOURCE) {
        auto deleted = store->findLargeSet<Contact>("id", contactIds);
        MicrosoftContactsWorker graph(account);
        // One contact Graph refuses doesn't keep the rest from being deleted; the first failure is the task's.
        std::exception_ptr failure = nullptr;
        for (auto & contact : deleted) {
            // Another account's Graph id means nothing to this mailbox (a 404, read as already deleted).
            if (contact->source() != GRAPH_SYNC_SOURCE || contact->accountId() != account->id()) {
                continue;
            }
            try {
                graph.deleteContact(contact);
            } catch (SyncException &) {
                if (!failure) {
                    failure = std::current_exception();
                }
            }
        }
        if (failure) {
            std::rethrow_exception(failure);
        }
    } else {

        auto deleted = store->findLargeSet<Contact>("id", contactIds);
        auto dav = make_shared<DAVWorker>(account);
        for (auto & contact : deleted) {
            dav->deleteContact(contact);
        }
    }
}

void TaskProcessor::performLocalSyncbackContactGroup(Task * task) {
    string id = task->data()["group"].count("id") ? task->data()["group"]["id"].get<string>() : "";
    string name = task->data()["group"]["name"].get<string>();
    shared_ptr<ContactBook> book = store->find<ContactBook>(Query().equal("accountId", account->id()));
    _refuseGraphContactGroups(account);

    if (account->provider() == "gmail") {
        // Create or update ContactGroup
        if (id == "") {
            id = MailUtils::idRandomlyGenerated();
            task->data()["group"]["id"] = id;
            store->save(task);
        }
        auto local = store->find<ContactGroup>(Query().equal("id", id));
        if (!local) {
            local = make_shared<ContactGroup>(id, account->id());
        }
        local->setBookId(book->id());
        local->setName(name);
        store->save(local.get());
        
    } else {
        if (id != "") {
            // Update ContactGroup
            auto existing = store->find<ContactGroup>(Query().equal("id", id));
            if (!existing) {
                return;
            }
            auto contact = _contactGroupCard(store, account, id);
            existing->setName(name);
            store->save(existing.get());

            // Update underlying contact and VCF
            contact->setName(name);
            contact->mutateCardInInfo([&](shared_ptr<VCard> card) {
                if (card->getName()) {
                    card->getName()->setValue(name);
                }
                if (card->getFormattedName()) {
                    card->getFormattedName()->setValue(name);
                }
            });
            store->save(contact.get());
        } else {
            // Create vcf and autogen Contact and ContactGroup
            auto uid = MailUtils::idRandomlyGenerated();
            auto contact = make_shared<Contact>(uid, account->id(), "", CONTACT_MAX_REFS, CARDDAV_SYNC_SOURCE);
            contact->setInfo(json::object({{"vcf", "BEGIN:VCARD\r\nVERSION:3.0\r\nUID:"+uid+"\r\nEND:VCARD\r\n"}, {"href", ""}}));
            contact->setHidden(true);
            contact->setName(name);
            contact->mutateCardInInfo([&](shared_ptr<VCard> vcard) {
                vcard->setName(name);
                vcard->addProperty(make_shared<VCardProperty>("FN", name));
                vcard->addProperty(make_shared<VCardProperty>(X_VCARD3_KIND, "group"));
            });

            task->data()["group"]["id"] = uid;
            store->save(task);

            store->save(contact.get());
            auto dav = make_shared<DAVWorker>(account);
            dav->rebuildContactGroup(contact);
        }
    }
}

void TaskProcessor::performRemoteSyncbackContactGroup(Task * task) {
    string id = task->data()["group"].count("id") ? task->data()["group"]["id"].get<string>() : "";
    if (id == "") {
        logger->error("performRemoteSyncbackContactGroup: Group did not get assigned an ID.");
        return;
    }

    if (account->provider() == "gmail") {
        auto group = store->find<ContactGroup>(Query().equal("id", id));
        auto gpeople = make_shared<GoogleContactsWorker>(account);
        gpeople->upsertContactGroup(group);
    } else {
        auto contact = _contactGroupCard(store, account, id);
        auto dav = make_shared<DAVWorker>(account);
        dav->writeAndResyncContact(contact);
    }
}

void TaskProcessor::performLocalDestroyContactGroup(Task * task) {
    string id = task->data()["group"]["id"].get<string>();
    auto deleted = store->find<ContactGroup>(Query().equal("id", id));
    if (!deleted) return;
    _refuseGraphContactGroups(account);

    if (account->provider() == "gmail") {
        task->data()["googleResourceName"] = deleted->googleResourceName();
        store->save(task);
    }
    store->remove(deleted.get());
}

void TaskProcessor::performRemoteDestroyContactGroup(Task * task) {
    string id = task->data()["group"]["id"].get<string>();

    if (account->provider() == "gmail") {
        if (!task->data().count("googleResourceName")) {
            logger->error("performRemoteDestroyContactGroup: Group did not have a googleResourceName.");
            return;
        }
        auto resourceName = task->data()["googleResourceName"].get<string>();
        auto gpeople = make_shared<GoogleContactsWorker>(account);
        gpeople->deleteContactGroup(resourceName);
    } else {
        auto contact = store->find<Contact>(Query().equal("id", id));
        if (!contact) return;
        auto dav = make_shared<DAVWorker>(account);
        dav->deleteContact(contact);
    }
}


void TaskProcessor::performLocalChangeContactGroupMembership(Task * task) {
    vector<string> contactIds {};
    for (json & c : task->data()["contacts"]) {
        contactIds.push_back(c["id"].get<string>());
    }
    auto direction = task->data()["direction"].get<string>();
    auto groupId = task->data()["group"]["id"].get<string>();
    _refuseGraphContactGroups(account);

    if (account->provider() == "gmail") {
        auto group = store->find<ContactGroup>(Query().equal("id", groupId));
        auto groupMemberIds = group->getMembers(store);
        if (direction == "add") {
            groupMemberIds.insert(groupMemberIds.end(), contactIds.begin(), contactIds.end());
        } else {
            for (auto id : contactIds) {
                auto pos = std::find(groupMemberIds.begin(), groupMemberIds.end(), id);
                if (pos != groupMemberIds.end()) groupMemberIds.erase(pos);
            }
        }
        group->syncMembers(store, groupMemberIds);

    } else {
        // Note: loaded here, not above: findLargeSet empties contactIds, which the gmail branch reads.
        auto contacts = store->findLargeSet<Contact>("id", contactIds);
        auto contactForGroup = _contactGroupCard(store, account, groupId);

        contactForGroup->mutateCardInInfo([&](shared_ptr<VCard> card) {
            if (direction == "add") {
                DAVUtils::addMembersToGroupCard(card, contacts);
            } else {
                DAVUtils::removeMembersFromGroupCard(card, contacts);
            }
        });
        
        auto dav = make_shared<DAVWorker>(account);
        dav->rebuildContactGroup(contactForGroup);
        store->save(contactForGroup.get());
    }
}


void TaskProcessor::performRemoteChangeContactGroupMembership(Task * task) {
    auto groupId = task->data()["group"]["id"].get<string>();
    
    if (account->provider() == "gmail") {
        auto direction = task->data()["direction"].get<string>();
        vector<string> contactIds {};
        for (json & c : task->data()["contacts"]) {
            contactIds.push_back(c["id"].get<string>());
        }
        auto contacts = store->findLargeSet<Contact>("id", contactIds);
        auto group = store->find<ContactGroup>(Query().equal("id", groupId));
        auto gpeople = make_shared<GoogleContactsWorker>(account);
        gpeople->updateContactGroupMembership(group, contacts, direction);

    } else {
        auto contactForGroup = _contactGroupCard(store, account, groupId);
        auto dav = make_shared<DAVWorker>(account);
        dav->writeAndResyncContact(contactForGroup);
    }
}


void TaskProcessor::performLocalSyncbackContact(Task * task) {
    auto clientside = make_shared<Contact>(task->data()["contact"]);
    auto source = _contactSource(account);
    if (clientside->source() != "" && clientside->source() != source) {
        logger->error("performLocalSyncbackContact: Client picked incorrect source for new contact: {} != {}", source, clientside->source());
        return;
    }

    auto local = task->data()["contact"].count("id")
        ? store->find<Contact>(Query().equal("id", clientside->id()))
        : make_shared<Contact>(MailUtils::idRandomlyGenerated(), account->id(), "", CONTACT_MAX_REFS, source);
    if (local == nullptr) {
        throw SyncException("not-found", "Contact not found for syncback", false);
    }
    if (source == GRAPH_SYNC_SOURCE) {
        // Graph takes an edit as the fields it changed: performRemote compares the client's
        // contact with the one the row held, which is replaced below.
        task->data()["previousInfo"] = local->info();
        MicrosoftContactsWorker::noteLocalChange({JSONString(local->info(), "id")});
    }

    // Note: The client may not be aware of all of the key/value pairs we store in contact JSON,
    // so it's JSON in the task may omit some properties. To make sure we don't damage the
    // contact, find and update only the allowed attributes.
    local->setInfo(clientside->info());
    local->setName(clientside->name());
    local->setEmail(clientside->email());
    store->save(local.get());
    
    task->data()["contact"]["id"] = local->id();
    store->save(task);
}

void TaskProcessor::performRemoteSyncbackContact(Task * task) {
    string id = task->data()["contact"]["id"].get<string>();
    auto contact = store->find<Contact>(Query().equal("id", id).equal("accountId", account->id()));
    if (contact == nullptr) {
        throw SyncException("not-found", "Contact not found for syncback", false);
    }

    if (contact->source() == CONTACT_SOURCE_MAIL) {
        return;
    }

    string source = _contactSource(account);
    if (source == GOOGLE_SYNC_SOURCE) {
        auto gpeople = make_shared<GoogleContactsWorker>(account);
        gpeople->upsertContact(contact);
    } else if (source == GRAPH_SYNC_SOURCE) {
        // The edit comes from the task, not the row: a sync pass may have stored Graph's copy over it.
        MicrosoftContactsWorker(account).upsertContact(contact, task->data()["contact"]["info"],
                                                       task->data().value("previousInfo", json::object()));
    } else {
        auto dav = make_shared<DAVWorker>(account);
        dav->writeAndResyncContact(contact);
    }
}


// Graph takes an edit as the fields it changed, not as a resource: performRemote compares the
// client's ICS with the one the row held, which the local phase is about to replace.
static void _keepPreviousIcs(shared_ptr<Account> account, Task * task, Event * existing) {
    if (account->syncsCalendarsViaGraph()) {
        task->data()["previousIcs"] = existing->icsData();
    }
}

// A Graph create gives the event Graph's UID, and with it a new row id. Tasks the client queued
// before then, or built from the event it held, still carry the old id.
static std::mutex replacedEventIdsMtx;
static map<string, string> replacedEventIds;

static string _currentEventId(const string & id) {
    lock_guard<mutex> lock(replacedEventIdsMtx);
    auto it = replacedEventIds.find(id);
    return it == replacedEventIds.end() ? id : it->second;
}

void TaskProcessor::performLocalSyncbackEvent(Task * task) {
    json & eventJSON = task->data()["event"];
    string calendarId = task->data()["calendarId"].get<string>();

    // Check if event already exists
    string eventId = eventJSON.count("id") ? _currentEventId(eventJSON["id"].get<string>()) : "";
    shared_ptr<Event> existing = nullptr;

    if (eventId != "") {
        existing = store->find<Event>(Query().equal("id", eventId));
    }

    if (existing) {
        // UPDATE: Merge client changes into existing event
        if (eventJSON.count("ics")) {
            _keepPreviousIcs(account, task, existing.get());
            // The server copy the edit was made on, which a sync can replace before the remote phase.
            task->data()["baseEtag"] = existing->etag();
            existing->setIcsData(eventJSON["ics"].get<string>());
            // Re-parse ICS to update recurrence fields
            ICalendar cal(existing->icsData());
            if (!cal.Events.empty()) {
                // Find the VEVENT matching our event's recurrenceId
                string eventRecurrenceId = existing->recurrenceId();
                ICalendarEvent* matchingEvent = nullptr;

                for (auto icsEvent : cal.Events) {
                    if (icsEvent->RecurrenceId == eventRecurrenceId) {
                        matchingEvent = icsEvent;
                        break;
                    }
                }

                // Fall back to first event if no match
                if (!matchingEvent) {
                    matchingEvent = cal.Events.front();
                }

                existing->_data["rs"] = matchingEvent->DtStart.toUnix();
                existing->_data["re"] = endOf(matchingEvent);
                existing->_data["icsuid"] = matchingEvent->UID;
                existing->setRecurrenceId(matchingEvent->RecurrenceId);
                existing->setStatus(matchingEvent->Status.empty() ? "CONFIRMED" : matchingEvent->Status);
            }
        }
        store->save(existing.get());
        task->data()["event"]["id"] = existing->id();
    } else {
        string icsData = eventJSON["ics"].get<string>();
        ICalendar cal(icsData);

        if (cal.Events.empty()) {
            throw SyncException("invalid-ics", "ICS data does not contain any events", false);
        }

        // The series master is the event's identity; the file may also carry RECURRENCE-ID
        // overrides, in any order.
        ICalendarEvent * icsEvent = cal.Events.front();
        for (auto & vevent : cal.Events) {
            if (vevent->RecurrenceId.empty()) {
                icsEvent = vevent;
                break;
            }
        }
        // The UID names the resource and the row. icalendarlib substitutes a one-byte counter
        // ("\0", "\1", ...) for a missing or empty one.
        const string & uid = icsEvent->UID;
        if (uid.empty() || (uid.size() == 1 && (unsigned char)uid[0] < 0x20)) {
            throw SyncException("invalid-ics", "VEVENT has no UID", false);
        }

        // Answering a synced invitation creates an event the calendar already holds. Match on UID
        // and RECURRENCE-ID as runForCalendar() does, or the server answers 409 no-uid-conflict.
        auto existing = store->find<Event>(Query()
                                               .equal("calendarId", calendarId)
                                               .equal("icsuid", icsEvent->UID)
                                               .equal("recurrenceId", icsEvent->RecurrenceId));
        if (!existing) {
            // The Event constructor derives the id from account, calendar, UID and
            // RECURRENCE-ID; a row can already hold that id if its UID columns were rewritten
            // by an earlier update. Saving over it is right; inserting would violate the
            // primary key and abort the process.
            Event derived("", account->id(), calendarId, icsData, icsEvent);
            existing = store->find<Event>(Query().equal("id", derived.id()));
        }

        if (existing) {
            // Each row stores the whole resource. A file with fewer VEVENTs for this UID than
            // the stored one would, once PUT, erase the server's exceptions to the series.
            size_t stored = 0, incoming = 0;
            ICalendar storedResource(existing->icsData());
            for (auto & vevent : storedResource.Events) {
                if (vevent->UID == icsEvent->UID) stored++;
            }
            for (auto & vevent : cal.Events) {
                if (vevent->UID == icsEvent->UID) incoming++;
            }
            if (incoming < stored) {
                throw SyncException("ics-incomplete",
                                    "The calendar already holds this series with exceptions; "
                                    "send the whole resource",
                                    false);
            }
            _keepPreviousIcs(account, task, existing.get());
            existing->applyICSEventData(existing->etag(), existing->href(), icsData, icsEvent);
            store->save(existing.get());
            task->data()["event"]["id"] = existing->id();
        } else {
            Event event("", account->id(), calendarId, icsData, icsEvent);
            store->save(&event);
            // Hand the id back: the client composed the event without knowing it.
            task->data()["event"]["id"] = event.id();
        }
    }

    store->save(task);
}

void TaskProcessor::performRemoteSyncbackEvent(Task * task) {
    // Graph takes an answer through the EventRSVPTask beside this one, which stores the outcome: a read-back
    // here could show the meeting unanswered, and a declined meeting's rows may already be gone.
    if (account->syncsCalendarsViaGraph() && task->data().count("rsvp")) {
        logger->info("- Answer to event {} is left to its EventRSVPTask", task->data()["event"]["id"].get<string>());
        return;
    }

    string eventId = _currentEventId(task->data()["event"]["id"].get<string>());
    auto event = store->find<Event>(Query().equal("id", eventId).equal("accountId", account->id()));

    if (event == nullptr) {
        throw SyncException("not-found", "Event not found for syncback", false);
    }

    // An edit comes from its task: a sync, or an earlier task's read-back, can store the server's copy
    // over the row after this task's local phase, as when Undo follows a move. A new event comes from
    // its row, which neither replaces and which holds any edit made since.
    string ics = event->href() == "" ? event->icsData() : task->data()["event"]["ics"].get<string>();

    if (account->syncsCalendarsViaGraph()) {
        string previousIcs = task->data().count("previousIcs") ? task->data()["previousIcs"].get<string>() : "";
        string writtenId = MicrosoftCalendarWorker(account).writeEvent(event, previousIcs, ics);
        if (writtenId != eventId) {
            lock_guard<mutex> lock(replacedEventIdsMtx);
            replacedEventIds[eventId] = writtenId;
        }
        task->data()["event"]["id"] = writtenId;
        return;
    }
    auto dav = make_shared<DAVWorker>(account);
    string baseEtag = task->data().count("baseEtag") ? task->data()["baseEtag"].get<string>() : event->etag();
    // The address a new copy of an invitation was answered as can be one of the account's aliases.
    set<string> ownAddresses{account->emailAddress()};
    if (task->data().count("createdAnswer")) {
        ownAddresses.insert(task->data()["createdAnswer"]["email"].get<string>());
    }
    dav->writeAndResyncEvent(event, ics, baseEtag, ownAddresses);
}

void TaskProcessor::performLocalDestroyEvent(Task * task) {
    // Rows go in performRemote once the server accepts: a refused DELETE leaves the ctag
    // unchanged, so no later sync would restore rows removed here.
}

void TaskProcessor::performRemoteDestroyEvent(Task * task) {
    vector<string> eventIds {};
    for (json & e : task->data()["events"]) {
        eventIds.push_back(_currentEventId(e["id"].get<string>()));
    }

    // findLargeSet empties eventIds (MailUtils::chunksOfVector erases from it).
    const size_t requested = eventIds.size();

    auto events = store->findLargeSet<Event>("id", eventIds);
    if (events.size() != requested) {
        logger->warn("Destroying {} of {} requested events; the rest are no longer present",
                     events.size(), requested);
    }

    std::function<void(shared_ptr<Event>)> deleteEvent;
    if (account->syncsCalendarsViaGraph()) {
        auto graph = make_shared<MicrosoftCalendarWorker>(account);
        deleteEvent = [graph](shared_ptr<Event> event) { graph->deleteEvent(event); };
    } else {
        auto dav = make_shared<DAVWorker>(account);
        deleteEvent = [dav](shared_ptr<Event> event) { dav->deleteEvent(event); };
    }
    // One failure must not strand the rest: this loop is the only thing that removes these rows.
    vector<SyncException> failures {};
    for (auto & event : events) {
        try {
            deleteEvent(event);
        } catch (SyncException & ex) {
            bool gone = ex.key.find("404") != string::npos || ex.key.find("410") != string::npos;
            // Gone from the server's own href is what was asked; from a guessed one, maybe not.
            // No href and no etag: the server never confirmed this row, so the guessed URL is the
            // one our PUT used. An etag without an href means it exists at an address we don't know.
            bool neverConfirmed = event->href().empty() && event->etag().empty();
            if (gone && (!event->href().empty() || neverConfirmed)) {
                logger->info("Event {} was already gone from the server; removing locally", event->id());
                store->remove(event.get());
                continue;
            }
            logger->error("Could not delete event {}: {}", event->id(), ex.toJSON().dump());
            failures.push_back(ex);
        }
    }
    if (failures.size() == 1) {
        throw failures.front(); // the reason itself, not a count, when there is only one
    }
    if (!failures.empty()) {
        throw SyncException("delete-failed",
                            "Could not delete " + to_string(failures.size()) + " of " +
                                to_string(events.size()) + " events; first: " + failures.front().key,
                            false);
    }
}


void TaskProcessor::performLocalSyncbackCategory(Task * task) {
    
}

void TaskProcessor::performRemoteSyncbackCategory(Task * task) {
    json & data = task->data();
    string accountId = task->accountId();
    string path = data["path"].get<string>();
    string existingPath = data.count("existingPath") ? data["existingPath"].get<string>() : "";

    // if the requested path includes "/" delimiters, replace them with the real delimiter
    char delimiter = session->defaultNamespace()->mainDelimiter();
    std::replace(path.begin(), path.end(), '/', delimiter);

    // if the requested path is missing the namespace prefix, add it
    // note: the prefix may or may not end with the delimiter character
    string mainPrefix = MailUtils::namespacePrefixOrBlank(session);
    if (mainPrefix != "" && path.find(mainPrefix) != 0) {
        if (mainPrefix[mainPrefix.length() - 1] == delimiter) {
            path = mainPrefix + path;
        } else {
            path = mainPrefix + delimiter + path;
        }
    }
    
    ErrorCode err = ErrorCode::ErrorNone;

    if (existingPath != "") {
        session->renameFolder(AS_MCSTR(existingPath), AS_MCSTR(path), &err);
    } else {
        session->createFolder(AS_MCSTR(path), &err);
    }
    
    if (err != ErrorNone) {
        data["created"] = nullptr;
        logger->error("Syncback of folder/label '{}' failed.", path);
        throw SyncException(err, "create/renameFolder");
    }
    
    // must go beneath the first use of session above.
    bool isGmail = session->storedCapabilities()->containsIndex(IMAPCapabilityGmail);
    shared_ptr<Folder> localModel = nullptr;
    
    if (existingPath != "") {
        auto query = Query().equal("accountId", accountId).equal("id", MailUtils::idForFolder(accountId, existingPath));
        localModel = isGmail ? store->find<Label>(query) : store->find<Folder>(query);
    }

    if (!localModel) {
        string id = MailUtils::idForFolder(accountId, path);
        localModel = isGmail ? make_shared<Label>(id, accountId, 0) : make_shared<Folder>(id, accountId, 0);
    }

    localModel->setPath(path);
    data["created"] = localModel->toJSON();
    store->save(localModel.get());
    
    logger->info("Syncback of folder/label '{}' succeeded.", path);
}


void TaskProcessor::performLocalSyncbackMetadata(Task * task) {
    json & data = task->data();
    string aid = task->accountId();
    string id = data["modelId"];
    string type = data["modelClassName"];
    string pluginId = data["pluginId"];
    json & value = data["value"];
    
    {
        MailStoreTransaction transaction{store, "performLocalSyncbackMetadata"};
        
        auto model = store->findGeneric(type, Query().equal("id", id).equal("accountId", aid));
        if (model) {
            int metadataVersion = model->upsertMetadata(pluginId, value);
            data["modelMetadataNewVersion"] = metadataVersion;
            store->save(model.get());
        } else {
            logger->info("cannot apply metadata locally because no model matching type:{} id:{}, aid:{} could be found.", type, id, aid);
        }

        transaction.commit();
    }
}


void TaskProcessor::performRemoteSyncbackMetadata(Task * task) {
    if (Identity::GetGlobal() == nullptr) {
        logger->info("Skipped metadata sync, not logged in.");
        return;
    }
    
    json & data = task->data();
    string id = data["modelId"];
    string pluginId = data["pluginId"];

    json payload = {
        {"objectType", data["modelClassName"]},
        {"version", data["modelMetadataNewVersion"]},
        {"value", data["value"]},
    };

    if (data["modelHeaderMessageId"].is_string()) {
        payload["headerMessageId"] = data["modelHeaderMessageId"].get<string>();
    }

    const json results = PerformIdentityRequest("/metadata/" + account->id() + "/" + id + "/" + pluginId, "POST", payload);
    logger->info("Syncback of metadata {}:{} = {} succeeded.", id, pluginId, payload.dump());
}

/*
 RFC 3501 6.3.4 leaves DELETE of a mailbox with children to the server: Cyrus refuses it
 ("Mailbox has inferior hierarchical names"), and Dovecot removes the named mailbox's mail
 but keeps its children under a \Noselect placeholder, orphans the sidebar can no longer
 nest. The client shows the children under the folder the user deletes, so the subtree
 goes: the children the server lists under it, deepest first, then the folder. A child that
 holds a role (Trash, Sent, Snoozed...) is never deleted: the task fails before anything is.
 Children are read from LIST, not the local rows, so ones not synced yet go too, and a rerun
 after a partial failure finds only what is left. The local rows go with the next folder
 sync, as for any folder that leaves the server.
*/
void TaskProcessor::performRemoteDestroyCategory(Task * task) {
    json & data = task->data();
    string accountId = task->accountId();
    string path = data["path"].get<string>();
    ErrorCode err = ErrorCode::ErrorNone;

    Array * remoteFolders = session->fetchAllFolders(&err);
    if (err != ErrorNone) {
        throw SyncException(err, "deleteFolder - fetchAllFolders");
    }

    // The folder's own delimiter says how its children are spelled ("Work/x", "INBOX.Work.x").
    // NIL, or a folder the server does not list, has none.
    char delimiter = 0;
    for (unsigned int ii = 0; ii < remoteFolders->count(); ii++) {
        IMAPFolder * remote = (IMAPFolder *)remoteFolders->objectAtIndex(ii);
        if (string(remote->path()->UTF8Characters()) == path) {
            delimiter = remote->delimiter();
            break;
        }
    }

    map<string, IMAPFolder *> children {};
    if (delimiter != 0) {
        string prefix = path + delimiter;
        for (unsigned int ii = 0; ii < remoteFolders->count(); ii++) {
            IMAPFolder * remote = (IMAPFolder *)remoteFolders->objectAtIndex(ii);
            string remotePath = remote->path()->UTF8Characters();
            if (remotePath.size() > prefix.size() && remotePath.compare(0, prefix.size(), prefix) == 0) {
                children[remotePath] = remote;
            }
        }
    }

    if (!children.empty()) {
        map<string, string> localRoles {};
        for (auto & folder : store->findAll<Folder>(Query().equal("accountId", accountId))) {
            localRoles[folder->path()] = folder->role();
        }
        for (auto & label : store->findAll<Label>(Query().equal("accountId", accountId))) {
            localRoles[label->path()] = label->role();
        }
        for (auto & child : children) {
            string role = localRoles.count(child.first) ? localRoles[child.first] : "";
            if (role == "") {
                role = MailUtils::roleForFolderViaFlags("", child.second);
            }
            if (role != "") {
                throw SyncException("folder-has-role-children", "Nothing was deleted: '" + child.first + "' inside '" + path + "' is your " + role + " folder.", false);
            }
        }
    }

    // A child's path is longer than its parent's, so longest first is deepest first.
    vector<string> order {};
    for (auto & child : children) {
        order.push_back(child.first);
    }
    sort(order.begin(), order.end(), [](const string & a, const string & b) { return a.size() > b.size(); });

    for (auto & childPath : order) {
        session->deleteFolder(AS_MCSTR(childPath), &err);
        if (err != ErrorNone) {
            // A \Noselect placeholder holds no mail, and the server may drop it by itself once
            // its last child goes. If it is still there, the parent's DELETE below says so.
            if (err == ErrorDelete && (children[childPath]->flags() & IMAPFolderFlagNoSelect)) {
                logger->info("Deletion of placeholder '{}' failed; continuing.", childPath);
                err = ErrorNone;
                continue;
            }
            throw SyncException(err, "deleteFolder - child " + childPath);
        }
        logger->info("Deletion of folder/label '{}' (inside '{}') succeeded.", childPath, path);
    }

    session->deleteFolder(AS_MCSTR(path), &err);
    if (err != ErrorNone) {
        throw SyncException(err, "deleteFolder");
    }

    logger->info("Deletion of folder/label '{}' succeeded.", path);
}

// Deletes copies from Sent on the server and drops their placements, so they leave the
// client now rather than on the folder's next deep scan. A copy the server kept keeps its
// placement: on a CONDSTORE server nothing would report it again until the 24h gap scan.
static void _removeSentCopies(IMAPSession * session, MailStore * store, shared_ptr<Account> account, Folder & sent, IndexSet * uids) {
    vector<uint32_t> removed;
    for (unsigned int ii = 0; ii < uids->rangesCount(); ii++) {
        for (uint64_t uid = RangeLeftBound(uids->allRanges()[ii]); uid <= RangeRightBound(uids->allRanges()[ii]); uid++) {
            removed.push_back((uint32_t)uid);
        }
    }
    if (_removeMessagesResilient(session, store, account->id(), AS_MCSTR(sent.path()), uids)) {
        MailProcessor{account, store}.deleteVanishedPlacements(sent, removed);
    }
}

/*
 A sent message we appended to Sent because the server's own copy had not appeared yet may
 get that copy minutes later: Exchange Online made one visible over IMAP ~3 min after the
 send (2026-09-27), and each recipient of a multisend adds one carrying that recipient's
 tracking pixel. Both arrive as more placements of the same message. Within
 SENT_COPY_CLEANUP_WINDOW of the send, while the copy we appended is still there, every
 other copy of the message in Sent is removed from the server and the store.
 */
void TaskProcessor::removeLateSentCopies(Folder & sent) {
    AutoreleasePool pool;
    vector<string> messageIds;
    {
        // Runs every pass: start from the messages dated within the window (their Date is
        // the send time) so the account's date index keeps this off the rest of Sent.
        SQLite::Statement query(store->db(),
            "SELECT mf.messageId FROM Message m JOIN MessageFolder mf ON mf.messageId = m.id "
            "WHERE m.accountId = ? AND m.date >= ? AND mf.folderId = ? AND mf.remoteUID > 0 "
            "GROUP BY mf.messageId HAVING COUNT(*) > 1");
        query.bind(1, account->id());
        query.bind(2, (long long)(time(0) - SENT_COPY_CLEANUP_WINDOW));
        query.bind(3, sent.id());
        while (query.executeStep()) {
            messageIds.push_back(query.getColumn("messageId").getString());
        }
    }

    for (auto & messageId : messageIds) {
        auto msg = store->find<Message>(Query().equal("id", messageId));
        if (msg == nullptr || !msg->_data.count("_asc")) {
            continue;
        }
        json & asc = msg->_data["_asc"];
        if (asc["f"].get<string>() != sent.id() || asc["x"].get<time_t>() < time(0)) {
            continue;
        }
        uint32_t keepUID = asc["u"].get<uint32_t>();
        IndexSet * late = IndexSet::indexSet();
        bool keptPresent = false;
        for (auto & p : store->placementsForMessage(messageId)) {
            if (p.folderId != sent.id() || p.remoteUID == 0) {
                continue;
            }
            if (p.remoteUID == keepUID) {
                keptPresent = true;
            } else {
                late->addIndex(p.remoteUID);
            }
        }
        if (!keptPresent || late->count() == 0) {
            continue;
        }

        if (!sent.localStatus().count(LS_SERVER_SAVES_SENT)) {
            json initialLocalStatus = sent.localStatus();
            sent.localStatus()[LS_SERVER_SAVES_SENT] = true;
            store->saveFolderStatus(&sent, initialLocalStatus);
        }
        logger->info("- Removing {} late server copies of sent message {} from {}, keeping UID {}", late->count(), messageId, sent.path(), keepUID);
        _removeSentCopies(session, store, account, sent, late);
    }
}

// Sending through Microsoft Graph
//
// Exchange Online can refuse SMTP AUTH for a whole tenant (5.7.139), so accounts that consented
// to Graph Mail.Send send through Graph instead. The message is created as a draft from our own
// MIME (so Message-ID, References and the body are exactly what SMTP would have sent), oversized
// attachments are added to the draft separately, and the draft is sent. A composed draft is marked
// delete-after-submit, so Exchange files no Sent Items copy and the engine APPENDs its own, as
// it does for SMTP servers that keep none: that copy has the sender's `self` body, without the
// tracking pixel and rewritten links recipients get.

static size_t _base64Length(size_t length) {
    return 4 * ((length + 2) / 3);
}

static string _mcString(String * value, string fallback = "") {
    return (value != nullptr && value->length() > 0) ? string(value->UTF8Characters()) : fallback;
}

// Fetched for every request: the token is cached until a minute before it expires, and a slow
// upload of large attachments can outlast one token.
static string _graphAccessToken(shared_ptr<Account> account) {
    try {
        return SharedXOAuth2TokenManager()->partsForAccount(account, OAuthTokenAudience::MicrosoftGraphMail).accessToken;
    } catch (SyncException & ex) {
        if (ex.isOffline()) {
            throw SyncException("send-failed", "ErrorConnection", false);
        }
        throw SyncException("send-failed", "Microsoft did not authorize sending. Reconnect this account in Preferences > Accounts. " + ex.debuginfo, false);
    }
}

// Graph ids are base64 and may contain '/' and '+'.
static string _graphMessageURL(const string & graphId) {
    return MicrosoftGraphURL() + "/me/messages/" + URLEscape(graphId);
}

static void _throwGraphSendFailed(const string & step, const GraphResponse & resp, const string & advice = "") {
    string description = GraphErrorDescription(resp);
    spdlog::get("logger")->error("-X Microsoft Graph could not {} (HTTP {}): {}", step, resp.status, description);
    throw SyncException("send-failed", "Microsoft could not " + step + ". " + advice + description, false);
}

static void _graphDeleteQuietly(shared_ptr<Account> account, const string & messageURL) {
    try {
        PerformGraphRequest("DELETE", messageURL, _graphAccessToken(account));
    } catch (std::exception & ex) {
        spdlog::get("logger")->warn("-- Could not delete the unsent Graph draft: {}", ex.what());
    }
}

static void _graphAddAttachment(shared_ptr<Account> account, const string & messageURL, Attachment * a) {
    Data * data = a->data();
    string name = _mcString(a->filename(), "attachment");
    json item = {
        {"name", name},
        {"contentType", _mcString(a->mimeType(), "application/octet-stream")},
        {"isInline", a->isInlineAttachment()},
    };
    if (a->contentID() != nullptr) {
        item["contentId"] = _mcString(a->contentID());
    }

    if (data->length() < GRAPH_MIN_UPLOAD_SESSION_BYTES) {
        spdlog::get("logger")->info("-- Adding attachment {} ({} bytes) to the Graph draft", name, data->length());
        item["@odata.type"] = "#microsoft.graph.fileAttachment";
        item["contentBytes"] = MailUtils::toBase64(data->bytes(), data->length());
        auto resp = PerformGraphRequest("POST", messageURL + "/attachments", _graphAccessToken(account), item.dump());
        if (!resp.ok()) {
            _throwGraphSendFailed("attach " + name, resp);
        }
        return;
    }

    spdlog::get("logger")->info("-- Uploading attachment {} ({} bytes) to the Graph draft", name, data->length());
    item["attachmentType"] = "file";
    item["size"] = data->length();
    json payload = {{"AttachmentItem", item}};
    auto session = PerformGraphRequest("POST", messageURL + "/attachments/createUploadSession", _graphAccessToken(account), payload.dump());
    string uploadURL = JSONString(session.body, "uploadUrl");
    if (!session.ok() || uploadURL.empty()) {
        _throwGraphSendFailed("start uploading " + name, session);
    }

    size_t total = data->length();
    for (size_t offset = 0; offset < total; offset += GRAPH_UPLOAD_CHUNK_BYTES) {
        size_t length = (std::min)((size_t)GRAPH_UPLOAD_CHUNK_BYTES, total - offset);
        string chunk(data->bytes() + offset, length);
        string range = "Content-Range: bytes " + to_string(offset) + "-" + to_string(offset + length - 1) + "/" + to_string(total);
        // The upload URL carries its own credential and rejects an Authorization header.
        auto resp = PerformGraphRequest("PUT", uploadURL, "", chunk, "application/octet-stream", {range});
        if (!resp.ok()) {
            _throwGraphSendFailed("upload " + name, resp);
        }
    }
}

static json _graphRecipients(Array * addresses) {
    json recipients = json::array();
    for (unsigned int i = 0; i < addresses->count(); i ++) {
        Address * a = (Address *)addresses->objectAtIndex(i);
        recipients.push_back({{"emailAddress", {{"name", _mcString(a->displayName())}, {"address", _mcString(a->mailbox())}}}});
    }
    return recipients;
}

/*
 Sets what the MIME cannot carry, in one PATCH before the draft is sent:
 - `from`, when it differs: Exchange replaces a MIME From naming one of the mailbox's aliases with
   its primary address, but keeps an alias set on the draft's `from` (outlook.com alias,
   2026-10-22). An address the mailbox may not send as still fails with ErrorSendAsDenied.
 - `bccRecipients`: the MIME has no Bcc header, which Graph does not document honoring and which
   must never reach the other recipients.
 - PidTagDeleteAfterSubmit (0x0E01), when asked, so Exchange deletes the message once it is
   submitted instead of filing it in Sent Items, as EWS does for MessageDisposition SendOnly.
   https://learn.microsoft.com/en-us/office/client-developer/outlook/mapi/pidtagdeleteaftersubmit-canonical-property
*/
static void _graphPrepareDraft(shared_ptr<Account> account, const string & messageURL, Address * from, Array * bcc, const json & created, bool deleteAfterSubmit) {
    json payload = json::object();
    if (deleteAfterSubmit) {
        payload["singleValueExtendedProperties"] = {{{"id", "Boolean 0x0E01"}, {"value", "true"}}};
    }
    if (bcc->count() > 0) {
        payload["bccRecipients"] = _graphRecipients(bcc);
    }

    string wanted = from != nullptr ? _mcString(from->mailbox()) : "";
    string actual = JSONString(JSONObject(JSONObject(created, "from"), "emailAddress"), "address");
    if (wanted != "" && !equalsIgnoreCase(wanted, actual)) {
        spdlog::get("logger")->info("-- Graph changed From to {}, restoring {}", actual, wanted);
        payload["from"] = {{"emailAddress", {{"name", _mcString(from->displayName())}, {"address", wanted}}}};
    }
    if (payload.empty()) {
        return;
    }

    auto resp = PerformGraphRequest("PATCH", messageURL, _graphAccessToken(account), payload.dump());
    if (!resp.ok()) {
        _throwGraphSendFailed(payload.count("from") ? "send from " + wanted : "prepare the message", resp);
    }
}

// Removes the largest attachments from the builder until its MIME fits in one Graph request,
// and returns them. The builder is left without them.
static vector<Attachment *> _detachAttachmentsForGraph(MessageBuilder & builder) {
    vector<Attachment *> detached;
    Array * attachments = Array::array();
    attachments->addObjectsFromArray(builder.attachments());
    Array * related = Array::array();
    related->addObjectsFromArray(builder.relatedAttachments());

    while (_base64Length(builder.data()->length()) > GRAPH_MAX_REQUEST_BYTES) {
        Array * owner = nullptr;
        Attachment * largest = nullptr;
        for (Array * list : {attachments, related}) {
            for (unsigned int i = 0; i < list->count(); i ++) {
                Attachment * a = (Attachment *)list->objectAtIndex(i);
                if (largest == nullptr || a->data()->length() > largest->data()->length()) {
                    largest = a;
                    owner = list;
                }
            }
        }
        if (largest == nullptr) {
            break; // the body alone is too large; Graph's 413 will say so
        }
        detached.push_back(largest);
        owner->removeObject(largest);
        builder.setAttachments(attachments);
        builder.setRelatedAttachments(related);
    }
    return detached;
}

// Whether a draft whose /send got no answer or a 5xx was submitted anyway: once Exchange accepts
// it, the draft is deleted (delete-after-submit) or at least no longer a draft.
static bool _graphDraftWasSubmitted(shared_ptr<Account> account, const string & messageURL) {
    for (int delay : {1, 2, 4}) {
        std::this_thread::sleep_for(std::chrono::seconds(delay));
        try {
            auto resp = PerformGraphRequest("GET", messageURL + "?$select=isDraft", _graphAccessToken(account));
            if (resp.status == 404) {
                return true;
            }
            if (resp.status == 200 && resp.body.is_object() && resp.body.value("isDraft", true) == false) {
                return true;
            }
        } catch (std::exception & ex) {
            spdlog::get("logger")->warn("-- Could not check whether the message was sent: {}", ex.what());
        }
    }
    return false;
}

// Creates a Graph draft from `mime`, fills it and sends it. The MIME must not carry Bcc; `bcc` is
// set on the draft instead.
static void _sendMIMEViaGraph(shared_ptr<Account> account, Data * mime, Address * from, Array * bcc, const vector<Attachment *> & detached, bool deleteAfterSubmit) {
    auto logger = spdlog::get("logger");
    string token = _graphAccessToken(account);

    logger->info("-- Creating Graph draft ({} bytes of MIME, {} attachments added separately)", mime->length(), detached.size());

    string encoded = MailUtils::toBase64(mime->bytes(), mime->length());
    auto created = PerformGraphRequest("POST", MicrosoftGraphURL() + "/me/messages", token, encoded, "text/plain");
    string graphId = JSONString(created.body, "id");
    if (created.status != 201 || graphId.empty()) {
        _throwGraphSendFailed("create the message", created);
    }
    string messageURL = _graphMessageURL(graphId);

    try {
        _graphPrepareDraft(account, messageURL, from, bcc, created.body, deleteAfterSubmit);
        for (Attachment * a : detached) {
            _graphAddAttachment(account, messageURL, a);
        }
    } catch (...) {
        _graphDeleteQuietly(account, messageURL);
        throw;
    }

    string sendToken;
    try {
        sendToken = _graphAccessToken(account);
    } catch (...) {
        _graphDeleteQuietly(account, messageURL);
        throw;
    }

    logger->info("-- Sending Graph draft");
    GraphResponse sent;
    string lostConnection;
    try {
        sent = PerformGraphRequest("POST", messageURL + "/send", sendToken, "", "application/json", {}, GraphRetry::ThrottledOnly);
    } catch (SyncException & ex) {
        lostConnection = ex.debuginfo.empty() ? ex.key : ex.debuginfo;
    }
    if (lostConnection.empty() && sent.ok()) {
        return;
    }
    if (lostConnection.empty() && sent.status < 500) {
        _graphDeleteQuietly(account, messageURL);
        _throwGraphSendFailed("send the message", sent);
    }

    // No answer, or a 5xx: Exchange may have accepted the message anyway. A draft that is still
    // a draft is left alone, since deleting it could cancel a submission in progress. The Sent
    // folder cannot settle it: a message submitted after we stop looking leaves no copy there.
    if (_graphDraftWasSubmitted(account, messageURL)) {
        logger->info("-- Exchange accepted the message despite {}", lostConnection.empty() ? "HTTP " + to_string(sent.status) : "the lost connection");
        return;
    }
    static const string UNCONFIRMED = "Microsoft did not confirm whether the message was sent, and it may still be delivered. Check with a recipient before sending it again. ";
    if (!lostConnection.empty()) {
        throw SyncException("send-failed", "The connection to Microsoft was lost while sending. " + UNCONFIRMED + lostConnection, false);
    }
    _throwGraphSendFailed("send the message", sent, UNCONFIRMED);
}

// Sends a composed draft through Graph. The builder's MIME must not carry Bcc.
static void _sendViaGraph(shared_ptr<Account> account, MessageBuilder & builder, Array * bcc) {
    vector<Attachment *> detached = _detachAttachmentsForGraph(builder);
    _sendMIMEViaGraph(account, builder.data(), builder.header()->from(), bcc, detached, true);
}

/*
To do multisend, we need to hit the SMTP gateway more than once. If one request fails we stop and
mark the task as failed, but keep track of who got the message.
*/
static void _sendViaSMTP(shared_ptr<Account> account, MessageBuilder & builder, Data * messageDataForSent, json & perRecipientBodies, bool plaintext, bool multisend) {
    auto logger = spdlog::get("logger");
    ErrorCode err = ErrorNone;
    SMTPSession smtp;
    SMTPProgress sprogress;
    MailUtils::configureSessionForAccount(smtp, account);
    string succeeded;

    if (multisend) {
        logger->info("-- Sending customized message bodies to each recipient:");

        for (json::iterator it = perRecipientBodies.begin(); it != perRecipientBodies.end(); ++it) {
            if (it.key() == "self") {
                continue;
            }
        
            logger->info("--- Sending to {}", it.key());
            if (plaintext) {
                builder.setTextBody(AS_MCSTR(it.value().get<string>()));
            } else {
                builder.setHTMLBody(AS_MCSTR(it.value().get<string>()));
            }
            Address * to = Address::addressWithMailbox(AS_MCSTR(it.key()));
            Data * messageData = builder.data();
            smtp.sendMessage(builder.header()->from(), Array::arrayWithObject(to), messageData, &sprogress, &err);
            if (err != ErrorNone) {
                break;
            }
            succeeded += "\n - " + it.key();
        }

    } else {
        logger->info("-- Sending a single message body to all recipients:");
        smtp.sendMessage(messageDataForSent, &sprogress, &err);
    }

    if (err != ErrorNone) {
        int e = smtp.lastLibetpanError();
        string es = LibEtPanCodeToTypeMap.count(e) ? LibEtPanCodeToTypeMap[e] : to_string(e);
        logger->info("-X An SMTP error occurred: {} LibEtPan code: {}", ErrorCodeToTypeMap[err], es);
        string advice = MailUtils::tlsFailureAdvice(err, smtp);
        if (advice != "") {
            logger->error("-X {}", advice);
        }
        String * response = smtp.lastSMTPResponse();
        if (succeeded.size() > 0) {
            throw SyncException("send-partially-failed", ErrorCodeToTypeMap[err] + ":::" + succeeded, false);
        } else if (response != nullptr && string(response->UTF8Characters()).find("5.7.139") != string::npos) {
            // Exchange Online refuses SMTP AUTH for this tenant or mailbox (or under security
            // defaults). Reconnecting the account switches it to Graph. https://aka.ms/smtp_auth_disabled
            throw SyncException("smtp-auth-disabled", response->UTF8Characters(), false);
        } else {
            throw SyncException("send-failed", ErrorCodeToTypeMap[err], false);
        }
    }
}

// Polls the Sent folder for copies of a just-sent message, sleeping `delays` seconds before
// each look, until `expected` copies are visible or the delays run out.
static IndexSet * _waitForSentCopies(IMAPSession * session, String * sentPath, const string & headerMessageId, const vector<int> & delays, size_t expected) {
    IndexSet * uids = IndexSet::indexSet();
    for (int delay : delays) {
        if (delay) {
            spdlog::get("logger")->info("-- Found {} of {} copies. Sleeping {} to wait for sent folder to settle...", uids->count(), expected, delay);
            std::this_thread::sleep_for(std::chrono::seconds(delay));
        }
        uids->removeAllIndexes();
        session->findUIDsOfRecentHeaderMessageID(sentPath, AS_MCSTR(headerMessageId), uids);
        if (uids->count() >= expected) {
            break;
        }
    }
    return uids;
}

void TaskProcessor::performRemoteSendDraft(Task * task) {
    AutoreleasePool pool;
    ErrorCode err = ErrorNone;

    // We never intend for a send task to run more than once. We set this bit
    // to ensure that - even if we don't report failures properly - we never
    // get a send task "stuck" in the queue sending over and over. All retries
    // are user-triggered and create a new task.
    if (task->data().count("_performRemoteRan")) { return; }
    task->data()["_performRemoteRan"] = true;
    store->save(task);

    // load the draft and body from the task
    json & draftJSON = task->data()["draft"];
    json & perRecipientBodies = task->data()["perRecipientBodies"];
    string body = draftJSON["body"].get<string>();
    
    bool plaintext = draftJSON["plaintext"].get<bool>();
    bool multisend = perRecipientBodies.is_object();

    shared_ptr<Message> existing = nullptr;
    if (draftJSON.count("id")) {
        existing = store->find<Message>(Query().equal("id", draftJSON["id"].get<string>()));
    }
    Message draft = inflateClientDraftJSON(draftJSON, existing);
    
    logger->info("- Sending draft {}", draft.headerMessageId());

    // find the sent folder: folder OR label
    bool isGmail = session->storedCapabilities()->containsIndex(IMAPCapabilityGmail);
    bool sentIsGmailAllMail = false;
    auto sent = store->find<Folder>(Query().equal("accountId", account->id()).equal("role", "sent"));
    if (sent == nullptr) {
        sent = store->find<Label>(Query().equal("accountId", account->id()).equal("role", "sent"));
    }
    if (sent == nullptr && isGmail) {
        // The user can hide Sent Mail from IMAP. Gmail's SMTP still files the copy in All Mail
        // with \Sent, and a copy appended there gets \Sent below.
        sent = store->find<Folder>(Query().equal("accountId", account->id()).equal("role", "all"));
        sentIsGmailAllMail = sent != nullptr;
    }
    if (sent == nullptr) {
        throw SyncException("no-sent-folder", "Mailspring doesn't know which folder to use for sent mail. Visit Preferences > Folders to assign a sent folder.", false);
    }
    String * sentPath = AS_MCSTR(sent->path());
    logger->info("-- Identified `sent` folder: {}", sent->path());
    
    // build the MIME message
    MessageBuilder builder;
    if (multisend) {
        if (!perRecipientBodies.count("self")) {
            throw SyncException("no-self-body", "If `perRecipientBodies` is populated, you must provide a `self` entry.", false);
        }
        if (plaintext) {
            builder.setTextBody(AS_MCSTR(perRecipientBodies["self"].get<string>()));
        } else {
            builder.setHTMLBody(AS_MCSTR(perRecipientBodies["self"].get<string>()));
        }
    } else {
        if (plaintext) {
            builder.setTextBody(AS_MCSTR(body));
        } else {
            builder.setHTMLBody(AS_MCSTR(body));
        }
    }

    builder.header()->setSubject(AS_MCSTR(draft.subject()));
    builder.header()->setMessageID(AS_MCSTR(draft.headerMessageId()));
    builder.header()->setUserAgent(MCSTR("Mailspring"));
    builder.header()->setDate(time(0));
    
    // todo: lookup thread reference entire chain?

    if (draft.replyToHeaderMessageId() != "") {
        builder.header()->setReferences(Array::arrayWithObject(AS_MCSTR(draft.replyToHeaderMessageId())));
        builder.header()->setInReplyTo(Array::arrayWithObject(AS_MCSTR(draft.replyToHeaderMessageId())));
    }
    if (draft.forwardedHeaderMessageId() != "") {
        builder.header()->setReferences(Array::arrayWithObject(AS_MCSTR(draft.forwardedHeaderMessageId())));
    }

    Array * to = Array::array();
    for (json & p : draft.to()) {
        to->addObject(MailUtils::addressFromContactJSON(p));
    }
    builder.header()->setTo(to);

    Array * cc = Array::array();
    for (json & p : draft.cc()) {
        cc->addObject(MailUtils::addressFromContactJSON(p));
    }
    builder.header()->setCc(cc);

    Array * bcc = Array::array();
    for (json & p : draft.bcc()) {
        bcc->addObject(MailUtils::addressFromContactJSON(p));
    }
    builder.header()->setBcc(bcc);

    Array * replyTo = Array::array();
    for (json & p : draft.replyTo()) {
        replyTo->addObject(MailUtils::addressFromContactJSON(p));
    }
    builder.header()->setReplyTo(replyTo);

    json & fromP = draft.from().at(0);
    builder.header()->setFrom(MailUtils::addressFromContactJSON(fromP));

    // Inject importance/priority headers for max client compatibility.
    // Front-end stores the canonical value under `hImportance` ("high" | "low" | "normal").
    if (draft._data.count("hImportance") && draft._data["hImportance"].is_string()) {
        string importance = draft._data["hImportance"].get<string>();
        if (importance == "high") {
            builder.header()->setExtraHeader(MCSTR("Importance"), MCSTR("high"));
            builder.header()->setExtraHeader(MCSTR("X-Priority"), MCSTR("1 (Highest)"));
            builder.header()->setExtraHeader(MCSTR("X-MSMail-Priority"), MCSTR("High"));
        } else if (importance == "low") {
            builder.header()->setExtraHeader(MCSTR("Importance"), MCSTR("low"));
            builder.header()->setExtraHeader(MCSTR("X-Priority"), MCSTR("5 (Lowest)"));
            builder.header()->setExtraHeader(MCSTR("X-MSMail-Priority"), MCSTR("Low"));
        }
    }

    for (json & fileJSON : draft.files()) {
        File file{fileJSON};
        string path = MailUtils::pathForFile(MailUtils::filesRootPath(), &file, false);
        // attachmentWithContentsOfFile reads a missing file as an empty attachment, which would go out as 0 bytes.
        std::error_code ec;
        if (!std::filesystem::exists(std::filesystem::u8path(path), ec)) {
            throw SyncException("send-failed", "The attachment \"" + file.filename() + "\" is missing from Mailspring's files. Remove it from the draft and attach it again.", false);
        }

#ifdef _MSC_VER
        wstring_convert<codecvt_utf8<wchar_t>, wchar_t> convert;
        Attachment * a = Attachment::attachmentWithContentsOfFile(AS_WIDE_MCSTR(convert.from_bytes(path)));
#else
        Attachment * a = Attachment::attachmentWithContentsOfFile(AS_MCSTR(path));
#endif

        // mailcore names the attachment after the path, whose last part is the name on disk.
        a->setFilename(AS_MCSTR(file.filename()));

        if (file.contentId().is_string()) {
            a->setContentID(AS_MCSTR(file.contentId().get<string>()));
            a->setInlineAttachment(true);
            builder.addRelatedAttachment(a);
        } else {
            builder.addAttachment(a);
        }
    }

    // Save the message data / body we'll write to the sent folder
    Data * messageDataForSent = builder.data();

    bool viaGraph = account->sendsViaGraph();

    if (viaGraph) {
        // Graph sends one message to every recipient and has no separate envelope, so the only
        // separate body it can use is `self`, for the Sent copy. Recipients get the draft's body.
        if (multisend && perRecipientBodies.size() > 1) {
            throw SyncException("send-failed", "Separate per-recipient bodies cannot be sent through Microsoft Graph.", false);
        }
        if (multisend) {
            if (plaintext) {
                builder.setTextBody(AS_MCSTR(body));
            } else {
                builder.setHTMLBody(AS_MCSTR(body));
            }
        }
        builder.header()->setBcc(Array::array());
        logger->info("-- Sending through Microsoft Graph:");
        _sendViaGraph(account, builder, bcc);
    } else {
        _sendViaSMTP(account, builder, messageDataForSent, perRecipientBodies, plaintext, multisend);
    }
    
    /* 
     Sending complete! First, delete the draft from the server so the user knows it has been sent
     and we don't re-sync it to the app after we delete it below.
     */
    _removeMessageCopiesResilient(session, store, account->id(), draft);

     /* Next, scan the sent folder for the message(s) we just sent through the SMTP
     gateway and clean them up. Some mail servers automatically place messages in the sent
     folder, others don't. A Graph send leaves none (delete-after-submit), so it goes straight
     to the APPEND below.
     */
    uint32_t sentFolderMessageUID = 0;
    bool appendedToSent = false;
    if (!viaGraph) {
        // Exchange Online files its copy 0.5-3.5 s after the SMTP 250, sometimes 6-8 s, and
        // was seen to take ~3 min (76 sends, 2026-09-27); Gmail, Yahoo and Zoho file one too,
        // iCloud and Fastmail by default do not. A Sent folder where a copy has turned up
        // before is given longer, so providers that never file one don't slow every send.
        // A multisend is one SMTP submission per recipient, and the server files one copy each.
        bool serverSaves = sent->localStatus().count(LS_SERVER_SAVES_SENT) > 0;
        vector<int> delays = serverSaves ? vector<int>{0, 1, 1, 2, 2, 3, 3} : vector<int>{0, 1, 1, 2};
        size_t expected = multisend ? perRecipientBodies.size() - 1 : 1;
        IndexSet * uids = _waitForSentCopies(session, sentPath, draft.headerMessageId(), delays, expected);

        if (uids->count() > 0 && !serverSaves) {
            json initialLocalStatus = sent->localStatus();
            sent->localStatus()[LS_SERVER_SAVES_SENT] = true;
            store->saveFolderStatus(sent.get(), initialLocalStatus);
        }

        if (multisend && (uids->count() > 0)) {
            // If we sent separate messages to each recipient, we end up with a bunch of sent
            // messages. Delete all of them since they contain the targeted bodies with link/open tracking.
            logger->info("-- Deleting {} messages added to {} by the SMTP gateway.", uids->count(), sentPath->UTF8Characters());
            _removeSentCopies(session, store, account, *sent, uids);
            
            // In Gmail, moving the messages from Sent -> Trash and expunging them just places them in All Mail
            // for some reason. Deleting them AGAIN from All Mail works properly, so we do that here.
            auto all = store->find<Folder>(Query().equal("accountId", account->id()).equal("role", "all"));
            if (all != nullptr) {
                uids->removeAllIndexes();
                session->findUIDsOfRecentHeaderMessageID(AS_MCSTR(all->path()), AS_MCSTR(draft.headerMessageId()), uids);
                if (uids->count() > 0) {
                    logger->info("-- Deleting {} messages just moved to {} by the SMTP gateway.", uids->count(), all->path());
                    _removeMessagesResilient(session, store, account->id(), AS_MCSTR(all->path()), uids);
                }
            }

        } else if (!multisend && (uids->count() > 0)) {
            sentFolderMessageUID = (uint32_t)uids->allRanges()[0].location;
            logger->info("-- Found a message added to the sent folder by the SMTP gateway (UID {}, {} copies)", sentFolderMessageUID, uids->count());
            
        } else {
            logger->info("-- No messages matching the message-id were found in the Sent folder.");
        }
        
        if (err != ErrorNone) {
            logger->error("-X IMAP Error: {}. This may result in duplicate messages in the Sent folder.", ErrorCodeToTypeMap[err]);
            err = ErrorNone;
        }
    }

    if (sentFolderMessageUID == 0) {
        // Manually place a single message in the sent folder
        IMAPProgress iprogress;
        logger->info("-- Placing a new message with `self` body in the sent folder.");
        session->appendMessage(sentPath, messageDataForSent, MessageFlagSeen, &iprogress, &sentFolderMessageUID, &err);
        if (err != ErrorNone) {
            logger->error("-X IMAP Error: {}. Could not place a message into the Sent folder. This means no metadata will be attached!", ErrorCodeToTypeMap[err]);
            err = ErrorNone;
        } else {
            appendedToSent = true;
        }

        // If the user is on Gmail and the thread had labels, apply those same
        // labels to the new sent message. Otherwise the thread moves /only/ to
        // the sent folder.
        if (isGmail && sentFolderMessageUID != 0) {
            Array * xgmValues = Array::array();
            if (sentIsGmailAllMail) {
                xgmValues->addObject(MCSTR("\\Sent"));
            }
            if (draft.threadId() != "") {
                auto thread = store->find<Thread>(Query().equal("id", draft.threadId()));
                if (thread) {
                    for (auto & l : thread->labels()) {
                        string role = l["role"].get<string>();
                        if (role == "inbox" || role == "sent" || role == "drafts") { continue; }
                        string xgm = _xgmKeyForLabel(l);
                        logger->info("-- Will add label to new message: {}", xgm);
                        xgmValues->addObject(AS_MCSTR(xgm));
                    }
                }
            }
            if (xgmValues->count() > 0) {
                session->storeLabelsByUID(sentPath, IndexSet::indexSetWithIndex(sentFolderMessageUID), IMAPStoreFlagsRequestKindAdd, xgmValues, &err);
                if (err != ErrorNone) {
                    logger->error("-X IMAP Error: {}. Could not add labels to new message in sent folder. This means the thread may disappear from the inbox.", ErrorCodeToTypeMap[err]);
                    err = ErrorNone;
                }
            }
        }
    }

    if (sentFolderMessageUID == 0) {
        // If we still don't have a message in the sent folder, there's nothing we can do.
        // Delete the draft and exit.
        store->remove(&draft);
        return;
    }

    /*
     Finally, pull down the message we created to get it's labels, thread ID, etc. and
     associate our metadata with it.
     
     Note: Yes, it's a bit weird that we sync up a message to the sent folder and then
     immediately pull it's attributes, but we want to get the Thread ID on Gmail, etc.
     We don't pull down the entire message body.

     On Gmail the sent "folder" is a label and the copy's real home is All Mail, the one
     folder the sync worker SELECTs. The placement is recorded there when Gmail already
     shows the message in All Mail; if it lags, the copy is filed under the Sent label
     for now and the next All Mail scan replaces that transient placement (Gmail keeps
     one placement per message - see MailStore::removePlacementsOutsideFolder).
     */

    MailProcessor processor{account, store};
    shared_ptr<Message> localMessage = nullptr;
    IMAPMessage * remoteMessage = nullptr;
    shared_ptr<Folder> placementFolder = sent;
    String * placementPath = sentPath;
    uint32_t placementUID = sentFolderMessageUID;

    IMAPMessagesRequestKind kind = (IMAPMessagesRequestKind)(IMAPMessagesRequestKindHeaders | IMAPMessagesRequestKindFlags);
    if (session->storedCapabilities()->containsIndex(IMAPCapabilityGmail)) {
        kind = (IMAPMessagesRequestKind)(kind | IMAPMessagesRequestKindGmailLabels | IMAPMessagesRequestKindGmailThreadID | IMAPMessagesRequestKindGmailMessageID);

        auto all = store->find<Folder>(Query().equal("accountId", account->id()).equal("role", "all"));
        if (all != nullptr) {
            String * allPath = AS_MCSTR(all->path());
            IndexSet * allUIDs = IndexSet::indexSet();
            session->select(allPath, &err);
            if (err == ErrorNone) {
                session->findUIDsOfRecentHeaderMessageID(allPath, AS_MCSTR(draft.headerMessageId()), allUIDs);
            }
            err = ErrorNone;
            if (allUIDs->count() == 1) {
                placementFolder = all;
                placementPath = allPath;
                placementUID = (uint32_t)allUIDs->allRanges()[0].location;
                logger->info("-- Found the sent message in {} (UID {})", all->path(), placementUID);
            } else {
                logger->info("-- Sent message not yet visible in {} ({} matches), recording it under {} until the next scan", all->path(), allUIDs->count(), sent->path());
            }
        }
    }

    logger->info("-- Syncing sent message ({} UID {}) to the local mail store", placementFolder->path(), placementUID);
    
    // Important: Courier (and maybe other IMAP servers) won't show us new messages we've created
    // in the folder unless we re-select the folder. (I think they're treating UIDs like sequence
    // numbers?). We must re-select the sent folder to pull down the message we created.
    session->select(placementPath, &err);

    time_t syncDataTimestamp = time(0);
    IndexSet * uids = IndexSet::indexSetWithIndex(placementUID);
    Array * remote = session->fetchMessagesByUID(placementPath, kind, uids, nullptr, &err);

    // Delete the draft. We do this as close as possible to when we write the message in
    // so there isn't any flicker in the client, but before error checking because we always
    // want it to always disppear since sending succeeded.
    store->remove(&draft);

    if (err != ErrorNone) {
        logger->error("-X Error: {} occurred syncing the sent message to the local mail store. Metadata will not be attached.", ErrorCodeToTypeMap[err]);
        return;
    }
    if (remote->count() == 0) {
        logger->error("-X Error: No messages were returned. Metadata will not be attached!");
        return;
    }

    MessageParser * messageParser = MessageParser::messageParserWithData(messageDataForSent);
    remoteMessage = (IMAPMessage *)(remote->lastObject());
    localMessage = processor.insertFallbackToUpdateMessage(remoteMessage, *placementFolder, syncDataTimestamp);
    if (localMessage == nullptr) {
        logger->error("-X Error: processor.insert did not return a message.");
        return;
    }

    processor.retrievedMessageBody(localMessage.get(), messageParser);

    // A copy the server files after we gave up waiting for it is removed by a later scan of
    // Sent (removeLateSentCopies), which keeps the one we appended. `_asc` is that copy.
    if (appendedToSent && placementFolder->id() == sent->id()) {
        MailStoreTransaction transaction{store, "performRemoteSendDraft"};
        auto fresh = store->find<Message>(Query().equal("id", localMessage->id()));
        if (fresh != nullptr) {
            fresh->_data["_asc"] = {{"f", sent->id()}, {"u", placementUID}, {"x", time(0) + SENT_COPY_CLEANUP_WINDOW}};
            store->save(fresh.get());
            store->unsafeEraseTransactionDeltas();
            transaction.commit();
        }
    }
    
    logger->info("-- Synced sent message ({} UID {} = Local ID {})", placementFolder->path(), placementUID, localMessage->id());
    
    // retrieve the new message and queue metadata tasks on it.
    // Metadata entries whose pluginId starts with "thread:" are promoted to the
    // thread (with the prefix stripped) rather than attached to the message.
    // This lets plugins declare thread-level intent at draft-write time.
    static const string THREAD_PREFIX = "thread:";
    for (const auto & m : draft.metadata()) {
        auto pluginId = m["pluginId"].get<string>();

        if (pluginId.substr(0, THREAD_PREFIX.size()) == THREAD_PREFIX) {
            string actualPluginId = pluginId.substr(THREAD_PREFIX.size());
            string threadId = localMessage->threadId();
            logger->info("-- Queueing task to attach {} draft metadata to thread {} (thread: prefix).", actualPluginId, threadId);
            Task mTask{"SyncbackMetadataTask", account->id(), {
                {"modelId", threadId},
                {"modelClassName", "thread"},
                {"pluginId", actualPluginId},
                {"value", m["value"]},
            }};
            performLocal(&mTask); // will call save
        } else {
            logger->info("-- Queueing task to attach {} draft metadata to new message.", pluginId);
            Task mTask{"SyncbackMetadataTask", account->id(), {
                {"modelId", localMessage->id()},
                {"modelClassName", "message"},
                {"modelHeaderMessageId", localMessage->headerMessageId()},
                {"pluginId", pluginId},
                {"value", m["value"]},
            }};
            performLocal(&mTask); // will call save
        }
    }
}

void TaskProcessor::performRemoteSendFeatureUsageEvent(Task * task) {
    if (Identity::GetGlobal() == nullptr) {
        logger->info("Skipped metadata sync, not logged in.");
        return;
    }
    const auto feature = task->data()["feature"].get<string>();
    json payload = {
        {"feature", feature}
    };

    logger->info("Incrementing usage of feature: {}", feature);
    auto result = PerformIdentityRequest("/api/feature_usage_event", "POST", payload);
    logger->info("Incrementing usage of feature succeeded: {}", result.dump());
}

void TaskProcessor::performLocalChangeRoleMapping(Task * task) {
    const auto path = task->data()["path"].get<string>();
    const auto role = task->data()["role"].get<string>();
    
    {
        MailStoreTransaction transaction{store, "performLocalChangeRoleMapping"};
        auto query = Query().equal("accountId", task->accountId()).equal("path", path);
        shared_ptr<Folder> category = store->find<Folder>(query);
        if (category == nullptr) {
            category = store->find<Label>(query);
        }
        if (category == nullptr) {
            throw SyncException("no-matching-folder", "", false);
        }
        
        // find any category with the role already and clear it
        auto existingQuery = Query().equal("accountId", task->accountId()).equal("role", role);
        shared_ptr<Folder> existing = store->find<Folder>(existingQuery);
        if (existing == nullptr) {
            existing = store->find<Label>(existingQuery);
        }
        if (existing != nullptr) {
            existing->setRole("");
            store->save(existing.get());
        }
    
        // save role onto the new category
        category->setRole(role);
        store->save(category.get());
        
        transaction.commit();
    }
}

void TaskProcessor::performRemoteExpungeAllInFolder(Task * task) {
    AutoreleasePool pool;
    ErrorCode err = ErrorNone;
    const auto path = task->data()["folder"]["path"].get<string>();
    const auto id = task->data()["folder"]["id"].get<string>();

    IndexSet set;
    set.addRange(RangeMake(1, UINT64_MAX));
    session->storeFlagsByUID(AS_MCSTR(path), &set, IMAPStoreFlagsRequestKindAdd, MessageFlagDeleted, &err);
    if (err != ErrorNone) {
        throw SyncException(err, "storeFlagsByUID");
    }
    session->expunge(AS_MCSTR(path), &err);
    if (err != ErrorNone) {
        throw SyncException(err, "expunge");
    }
    logger->info("-- Expunged {}", path);
    
    // Drop the folder's placements and rewrite the affected messages. This runs in
    // performRemote because it takes too long for performLocal, in chunks with a pause so
    // the app can keep up with the mass deletion.
    MailProcessor processor{account, store};
    processor.detachMessagesFromFolder(id, std::chrono::milliseconds(300));
}

void TaskProcessor::performRemoteGetMessageRFC2822(Task * task) {
    AutoreleasePool pool;
    const auto id = task->data()["messageId"].get<string>();
    const auto filepath = task->data()["filepath"].get<string>();
    
    auto msg = store->find<Message>(Query().equal("id", id));
    if (msg == nullptr) {
        throw SyncException("not-found", "Message not found for RFC2822 fetch", false);
    }

    Data * data = nullptr;
    for (auto & copy : store->fetchableCopiesOfMessage(*msg)) {
        IMAPProgress cb;
        ErrorCode err = ErrorNone;
        data = session->fetchMessageByUID(AS_MCSTR(copy.folder->path()), copy.uid, &cb, &err);
        if (err != ErrorNone) {
            logger->error("Unable to fetch rfc2822 for message ({} UID {}). Error {}", copy.folder->path(), copy.uid, ErrorCodeToTypeMap[err]);
            if (err == ErrorFetch) {
                data = nullptr;
                continue; // this copy may have been expunged since our last scan
            }
            throw SyncException(err, "performRemoteGetMessageRFC2822");
        }
        if (data != nullptr) {
            break;
        }
        logger->error("fetchMessageByUID returned null data for message ({} UID {})", copy.folder->path(), copy.uid);
    }
    if (data == nullptr) {
        throw SyncException(ErrorFetch, "performRemoteGetMessageRFC2822 - no copy on the server");
    }
#ifdef _MSC_VER
    wstring_convert<codecvt_utf8<wchar_t>, wchar_t> convert;
    data->writeToFile(AS_WIDE_MCSTR(convert.from_bytes(filepath)));
#else
    data->writeToFile(AS_MCSTR(filepath));
#endif
    setFileModificationTime(filepath, msg->date());
}

std::string TaskProcessor::sanitizeEmlFilename(const std::string & subject, time_t date, int index) {
    // Start with the subject, or "untitled" if empty
    std::string safe = subject.empty() ? "untitled" : subject;

    // Truncate to 80 characters (respecting multi-byte boundaries isn't critical
    // since illegal chars are replaced anyway, and truncation mid-char produces
    // a replacement underscore at worst)
    if (safe.size() > 80) {
        safe.resize(80);
    }

    // Replace filesystem-illegal characters and control characters with '_'
    for (size_t i = 0; i < safe.size(); i++) {
        unsigned char c = static_cast<unsigned char>(safe[i]);
        if (c <= 0x1f || c == 0x7f ||
            safe[i] == '/' || safe[i] == '?' || safe[i] == '<' || safe[i] == '>' ||
            safe[i] == '\\' || safe[i] == ':' || safe[i] == '*' || safe[i] == '|' || safe[i] == '"') {
            safe[i] = '_';
        }
    }

    // Strip trailing dots and spaces (Windows requirement)
    while (!safe.empty() && (safe.back() == '.' || safe.back() == ' ')) {
        safe.pop_back();
    }
    if (safe.empty()) {
        safe = "untitled";
    }

    // Format date as YYYY-MM-DD in UTC
    char dateBuf[16];
    struct tm utc;
#ifdef _MSC_VER
    gmtime_s(&utc, &date);
#else
    gmtime_r(&date, &utc);
#endif
    strftime(dateBuf, sizeof(dateBuf), "%Y-%m-%d", &utc);

    // Build filename: {index} - {subject} - {date}.eml
    std::ostringstream oss;
    oss << std::setw(5) << std::setfill('0') << index
        << " - " << safe << " - " << dateBuf << ".eml";

    std::string filename = oss.str();

#ifdef _MSC_VER
    // Clamp to 200 characters for Windows MAX_PATH safety
    if (filename.size() > 200) {
        // Rebuild with a truncated subject to fit
        size_t overhead = 5 + 3 + 3 + strlen(dateBuf) + 4; // index + " - " + " - " + date + ".eml"
        size_t maxSubject = 200 - overhead;
        if (safe.size() > maxSubject) {
            safe.resize(maxSubject);
            // Re-strip trailing dots/spaces after truncation
            while (!safe.empty() && (safe.back() == '.' || safe.back() == ' ')) {
                safe.pop_back();
            }
            if (safe.empty()) safe = "untitled";
        }
        oss.str("");
        oss.clear();
        oss << std::setw(5) << std::setfill('0') << index
            << " - " << safe << " - " << dateBuf << ".eml";
        filename = oss.str();
    }
#endif

    return filename;
}

void TaskProcessor::performRemoteGetManyRFC2822(Task * task) {
    const auto folderId = task->data()["folderId"].get<string>();
    const auto folderPath = task->data()["folderPath"].get<string>();
    const auto outputDir = task->data()["outputDir"].get<string>();

    // Get total count without loading all message objects into memory
    int total = 0;
    {
        // The same join as the page query below, so a placement whose Message row is
        // missing is not counted as an export that never happens.
        SQLite::Statement count(store->db(),
            "SELECT COUNT(*) FROM MessageFolder INNER JOIN Message ON Message.id = MessageFolder.messageId "
            "WHERE MessageFolder.accountId = ? AND MessageFolder.folderId = ? AND MessageFolder.remoteUID > 0");
        count.bind(1, task->accountId());
        count.bind(2, folderId);
        if (count.executeStep()) {
            total = count.getColumn(0).getInt();
        }
    }

    // Initialize or resume progress
    json progress;
    progress["total"] = total;
    progress["exported"] = 0;
    progress["failed"] = 0;
    progress["errors"] = json::array();

    // If resuming, carry forward previous progress
    uint32_t cursorUID = 0;
    int globalIndex = 0;
    if (task->data().count("progress")) {
        auto & prev = task->data()["progress"];
        if (prev.count("exported")) {
            progress["exported"] = prev["exported"];
            globalIndex = prev["exported"].get<int>();
        }
        if (prev.count("failed")) {
            progress["failed"] = prev["failed"];
        }
        if (prev.count("errors")) {
            progress["errors"] = prev["errors"];
        }
        if (prev.count("lastUID")) {
            cursorUID = prev["lastUID"].get<uint32_t>();
        }
    }

    int exported = progress["exported"].get<int>();
    int failed = progress["failed"].get<int>();
    const int chunkSize = 50;

    // Paginate through the folder's placements ordered by remoteUID ascending, using a
    // cursor to avoid skipping/duplicating messages if the folder changes during export.
    // This walks MessageFolderUIDIndex (accountId, folderId, remoteUID) and joins the
    // Message row only for the subject and date the filename needs.
    struct Export {
        uint32_t uid;
        string id;
        string subject;
        time_t date;
    };
    while (true) {
        AutoreleasePool pool;

        vector<Export> messages;
        {
            SQLite::Statement page(store->db(),
                "SELECT MessageFolder.remoteUID, Message.id, Message.subject, Message.date FROM MessageFolder "
                "INNER JOIN Message ON Message.id = MessageFolder.messageId "
                "WHERE MessageFolder.accountId = ? AND MessageFolder.folderId = ? AND MessageFolder.remoteUID > ? "
                "ORDER BY MessageFolder.remoteUID ASC LIMIT ?");
            page.bind(1, task->accountId());
            page.bind(2, folderId);
            page.bind(3, (long long)cursorUID);
            page.bind(4, chunkSize);
            while (page.executeStep()) {
                messages.push_back({
                    (uint32_t)page.getColumn(0).getInt64(),
                    page.getColumn(1).getString(),
                    page.getColumn(2).isNull() ? "" : page.getColumn(2).getString(),
                    (time_t)page.getColumn(3).getDouble(),
                });
            }
        }

        if (messages.empty()) {
            break;
        }

        for (auto & msg : messages) {
            std::string filename = sanitizeEmlFilename(msg.subject, msg.date, globalIndex);
            std::string filepath = outputDir + FS_PATH_SEP + filename;

            IMAPProgress cb;
            ErrorCode err = ErrorNone;

            try {
                Data * data = session->fetchMessageByUID(
                    AS_MCSTR(folderPath), msg.uid, &cb, &err);

                if (err != ErrorNone) {
                    throw SyncException(err, "GetManyRFC2822 fetch");
                }
                if (data == nullptr) {
                    throw SyncException(ErrorFetch, "GetManyRFC2822 - null data");
                }

#ifdef _MSC_VER
                wstring_convert<codecvt_utf8<wchar_t>, wchar_t> convert;
                data->writeToFile(AS_WIDE_MCSTR(convert.from_bytes(filepath)));
#else
                data->writeToFile(AS_MCSTR(filepath));
#endif
                setFileModificationTime(filepath, msg.date);
                exported++;
            } catch (SyncException & ex) {
                logger->error("GetManyRFC2822: failed to export message {} (UID {}): {}",
                    msg.id, msg.uid, ex.toJSON().dump());
                failed++;
                json errEntry;
                errEntry["messageId"] = msg.id;
                errEntry["subject"] = msg.subject;
                errEntry["error"] = ex.toJSON()["error"];
                progress["errors"].push_back(errEntry);
            }

            cursorUID = msg.uid;
            globalIndex++;
        }

        // After each chunk, persist progress and check for a cancel request in
        // a single write transaction.
        //
        // Electron sets should_cancel on this same Task row from the main
        // thread (TaskProcessor::cancel), using a different MailStore
        // connection. Previously this code saved our in-memory task copy — in
        // which should_cancel is false — and only then re-read the row, so the
        // progress save clobbered a concurrently-set cancel flag and the
        // re-read almost never saw it: once the export had started it could not
        // be cancelled. Re-reading and saving inside one BEGIN IMMEDIATE
        // transaction serializes against that cancel write, so a request is
        // either already visible here or ordered strictly after our commit and
        // seen on the next chunk — never lost.
        progress["exported"] = exported;
        progress["failed"] = failed;
        progress["lastUID"] = cursorUID;

        bool cancelled = false;
        {
            MailStoreTransaction transaction{store, "GetManyRFC2822 progress"};
            auto refreshed = store->find<Task>(Query().equal("id", task->id()));
            if (refreshed != nullptr && refreshed->shouldCancel()) {
                cancelled = true;
                progress["cancelled"] = true;
                // Carry the flag onto our in-memory copy so this save preserves
                // it and performRemote marks the task cancelled, not complete.
                task->setShouldCancel();
            }
            task->data()["progress"] = progress;
            store->save(task);
            transaction.commit();
        }
        if (cancelled) {
            logger->info("GetManyRFC2822: cancelled after exporting {} of {} messages", exported, total);
            return;
        }

        // Sleep to let sync and other tasks breathe
        if ((int)messages.size() == chunkSize) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
    }

    // Write final result
    json result;
    result["total"] = total;
    result["exported"] = exported;
    result["failed"] = failed;
    result["outputDir"] = outputDir;
    result["errors"] = progress["errors"];
    task->data()["result"] = result;
    store->save(task);

    logger->info("GetManyRFC2822: completed. Exported {} of {} messages ({} failed)",
        exported, total, failed);
}

/*
 The body of a base64 MIME part: 76-character lines, each CRLF-terminated, per RFC 2045
 section 6.8. mailcore's base64String() (MCEncodeBase64 in
 Vendor/mailcore2/src/core/basetypes/MCBase64.c) writes no line breaks at all, so a calendar
 part of a few hundred bytes already exceeds that limit, and past about 740 input bytes the one
 line also exceeds RFC 5321's 1000-octet line limit, which an MTA may enforce by refusing or
 truncating the message. A guest list and a description get an invitation there easily.
 */
static string base64PartBody(String * text) {
    string bytes = text->dataUsingEncoding("utf-8")->base64String()->UTF8Characters();
    const size_t width = 76;
    string out;
    out.reserve(bytes.size() + (bytes.size() / width + 1) * 2);
    for (size_t i = 0; i < bytes.size(); i += width) {
        out += bytes.substr(i, width);
        out += "\r\n";
    }
    return out;
}

/*
 A slot as a person reads it: "Fri, Oct 9, 2026 at 2:30 PM to 3:00 PM CDT", crossing a day
 "... at 11:00 PM to Sat, Oct 10, 2026 at 1:00 AM CDT", all-day "Fri, Oct 9, 2026" or
 "Fri, Oct 9 to Sat, Oct 10, 2026" (DTEND is exclusive, RFC 5545 section 3.6.1). With a zone,
 start and end are that zone's wall clock and it is named as written ("9:00 AM to 10:00 AM
 America/Los_Angeles"), since the engine has no zone database; without one they are instants
 read in this machine's zone. The recipient's calendar takes the exact instant from the
 text/calendar part.
 */
static string readableSlot(time_t start, time_t end, bool allDay, const string & zone) {
    auto read = [&zone](time_t when) {
        struct tm parts {};
#ifdef _MSC_VER
        if (zone.empty()) localtime_s(&parts, &when); else gmtime_s(&parts, &when);
#else
        if (zone.empty()) localtime_r(&when, &parts); else gmtime_r(&when, &parts);
#endif
        return parts;
    };
    auto day = [](const struct tm & parts, bool withYear) {
        char buffer[32];
        strftime(buffer, sizeof(buffer), "%a, %b ", &parts);
        string out = string(buffer) + to_string(parts.tm_mday);
        return withYear ? out + ", " + to_string(parts.tm_year + 1900) : out;
    };
    auto clock = [](const struct tm & parts) {
        char minute[4];
        snprintf(minute, sizeof(minute), "%02d", parts.tm_min);
        int hour = parts.tm_hour % 12 == 0 ? 12 : parts.tm_hour % 12;
        return to_string(hour) + ":" + minute + (parts.tm_hour < 12 ? " AM" : " PM");
    };
    struct tm from = read(start);
    if (allDay) {
        // The exclusive DTEND is the midnight after the last day; a missing DTEND is one day.
        struct tm to = read(end > start ? end - 1 : start);
        bool sameDay = from.tm_year == to.tm_year && from.tm_yday == to.tm_yday;
        return sameDay ? day(from, true) : day(from, false) + " to " + day(to, true);
    }
    char zoneHere[64];
    strftime(zoneHere, sizeof(zoneHere), "%Z", &from);
    string out = day(from, true) + " at " + clock(from);
    if (end > start) {
        struct tm to = read(end);
        bool sameDay = from.tm_year == to.tm_year && from.tm_yday == to.tm_yday;
        out += " to " + (sameDay ? clock(to) : day(to, true) + " at " + clock(to));
    }
    return out + " " + (zone.empty() ? string(zoneHere) : zone);
}

/** What places a DATE-TIME for readableSlot: a zoned value's wall clock, read as if UTC, else its instant. */
static time_t slotSeconds(Date value) {
    if (!value.TzId.empty()) {
        value.IsUTC = true;
    }
    return value.toUnix();
}

static string readableSlot(ICalendarEvent * event) {
    time_t from = slotSeconds(event->DtStart);
    time_t to = event->DtEnd.IsEmpty() ? from + (event->EndUnix() - event->DtStart.toUnix())
                                       : slotSeconds(event->DtEnd);
    return readableSlot(from, to, !event->DtStart.WithTime, event->DtStart.TzId);
}

/*
 The slot the organizer last sent for what a COUNTER counters, from the calendar's copy of the
 invitation; empty when no calendar holds the UID. A COUNTER names only the proposed time
 (RFC 5546 section 3.2.7). Each row stores the whole resource, so the countered occurrence is
 the exception VEVENT whose RECURRENCE-ID it names, otherwise an unmoved occurrence starting
 at that RECURRENCE-ID for the series' duration, and without a RECURRENCE-ID the master.
 */
static string currentSlotOfCountered(MailStore * store, string accountId, ICalendarEvent * counter) {
    auto rows = store->findAll<Event>(Query().equal("accountId", accountId).equal("icsuid", counter->UID));
    if (rows.empty()) {
        return "";
    }
    ICalendar stored(rows.front()->icsData());
    Date countered;
    if (!counter->RecurrenceId.empty()) {
        countered = counter->RecurrenceId;
        countered.TzId = counter->RecurrenceIdTzId;
    }
    ICalendarEvent * master = nullptr;
    for (auto & vevent : stored.Events) {
        if (vevent->UID != counter->UID) {
            continue;
        }
        if (vevent->RecurrenceId.empty()) {
            master = vevent;
            continue;
        }
        Date recurrenceId;
        recurrenceId = vevent->RecurrenceId;
        if (!countered.IsEmpty() && recurrenceId.toUnix() == countered.toUnix()) {
            return readableSlot(vevent);
        }
    }
    if (!master) {
        return "";
    }
    if (countered.IsEmpty()) {
        return readableSlot(master);
    }
    time_t duration = master->EndUnix() - master->DtStart.toUnix();
    time_t from = slotSeconds(countered);
    return readableSlot(from, from + duration, !master->DtStart.WithTime, countered.TzId);
}

void TaskProcessor::performRemoteSendRSVP(Task * task) {
    AutoreleasePool pool;
    ErrorCode err = ErrorNone;

    // Validate required fields exist
    if (!task->data().count("ics") || !task->data().count("subject") || !task->data().count("to")) {
        throw SyncException("missing-json", "Missing required fields: ics, subject, or to", false);
    }

    // Load task data
    string ics = task->data()["ics"].get<string>();
    string subject = task->data()["subject"].get<string>();
    string organizer = task->data()["to"].get<string>();
    string icsRSVPStatus = task->data().count("icsRSVPStatus")
        ? task->data()["icsRSVPStatus"].get<string>()
        : "ACCEPTED";

    // The iTIP method being sent to the organizer. REPLY answers the invitation; COUNTER
    // proposes a different time (RFC 5546 section 3.2.7). Absent means REPLY.
    string method = task->data().count("method")
        ? task->data()["method"].get<string>()
        : "REPLY";
    if (method != "REPLY" && method != "COUNTER") {
        throw SyncException("invalid-ics", "Unsupported iTIP method: " + method, false);
    }

    // =========================================================================
    // RFC 5546/6047 Validation
    // =========================================================================

    // Validation 1: the ICS must declare the method we're sending it as (RFC 5546)
    if (ics.find("METHOD:" + method) == string::npos) {
        throw SyncException("invalid-ics", "ICS data must contain METHOD:" + method, false);
    }

    // Parse the ICS to validate and extract event information
    ICalendar cal(ics);

    if (cal.Events.empty()) {
        throw SyncException("invalid-ics", "ICS data does not contain any VEVENT components", false);
    }

    ICalendarEvent* event = cal.Events.front();

    // Validation 2: UID is required (RFC 5546 Section 3.2.3 - MUST match original REQUEST)
    if (event->UID.empty()) {
        throw SyncException("invalid-ics",
            "ICS " + method + " must contain UID property matching the original invitation", false);
    }

    // Validation 3: DTSTAMP is required (RFC 5546 Section 3.2.3)
    if (event->DtStamp.IsEmpty()) {
        throw SyncException("invalid-ics",
            "ICS " + method + " must contain DTSTAMP property", false);
    }

    // Validation 4: ORGANIZER is required (RFC 5546 Section 3.2.3)
    if (event->Organizer.empty()) {
        throw SyncException("invalid-ics",
            "ICS " + method + " must contain ORGANIZER property", false);
    }

    // Validation 5: a REPLY carries exactly one ATTENDEE, the person replying (RFC 5546
    // Section 3.2.3). A COUNTER carries the proposing attendee and may repeat the rest of
    // the guest list, so it only needs at least one (Section 3.2.7).
    if (method == "REPLY" && event->Attendees.size() != 1) {
        throw SyncException("invalid-ics",
            "ICS REPLY must contain exactly one ATTENDEE (the replying user), found " + to_string(event->Attendees.size()), false);
    }
    if (method == "COUNTER" && event->Attendees.empty()) {
        throw SyncException("invalid-ics",
            "ICS COUNTER must contain the ATTENDEE making the proposal", false);
    }

    // Validation 6: a REPLY states a participation status (RFC 5545 Section 3.2.12); a
    // COUNTER states a time instead, so it needs DTSTART rather than a PARTSTAT.
    if (method == "REPLY") {
        bool hasValidPartstat = (ics.find("PARTSTAT=ACCEPTED") != string::npos ||
                                 ics.find("PARTSTAT=DECLINED") != string::npos ||
                                 ics.find("PARTSTAT=TENTATIVE") != string::npos);
        if (!hasValidPartstat) {
            throw SyncException("invalid-ics",
                "ATTENDEE must have valid PARTSTAT parameter (ACCEPTED, DECLINED, or TENTATIVE)", false);
        }
    } else if (method == "COUNTER" && event->DtStart.IsEmpty()) {
        throw SyncException("invalid-ics",
            "ICS COUNTER must contain the proposed DTSTART", false);
    }

    // Exchange tells the organizer of an answer made on the user's copy, so a REPLY emailed beside
    // it would be a second answer.
    if (method == "REPLY" && account->syncsCalendarsViaGraph() &&
        MicrosoftCalendarWorker(account).answerEvent(ics, icsRSVPStatus)) {
        return;
    }

    // The ICalendar library returns attendee as "Name <email>" or just "email"
    auto emailOf = [](const string & attendeeInfo) {
        size_t emailStart = attendeeInfo.find('<');
        size_t emailEnd = attendeeInfo.find('>');
        if (emailStart != string::npos && emailEnd != string::npos && emailEnd > emailStart) {
            return attendeeInfo.substr(emailStart + 1, emailEnd - emailStart - 1);
        }
        return attendeeInfo;
    };
    auto lowercased = [](string value) {
        transform(value.begin(), value.end(), value.begin(),
                  [](unsigned char c) { return (char)tolower(c); });
        return value;
    };

    // Validation 7: Verify From address matches ATTENDEE email (RFC 6047 requirement)
    // Mismatches may cause the RSVP to be rejected by the organizer's calendar. A REPLY has
    // one ATTENDEE, the sender. A COUNTER may carry the whole guest list, so the sender is
    // whichever entry matches the account; the first entry is only the fallback that makes
    // the mismatch below visible.
    string fromEmail = account->emailAddress();
    string lowerFromEmail = lowercased(fromEmail);
    string attendeeEmail = emailOf(event->Attendees.front());
    for (auto & attendee : event->Attendees) {
        if (lowercased(emailOf(attendee)) == lowerFromEmail) {
            attendeeEmail = emailOf(attendee);
            break;
        }
    }
    string lowerAttendeeEmail = lowercased(attendeeEmail);

    if (lowerFromEmail != lowerAttendeeEmail) {
        // Warn but don't fail - email aliases and forwarding may cause legitimate mismatches
        logger->warn("RSVP From address ({}) does not match ATTENDEE email in ICS ({}). "
                     "This may cause the RSVP to be rejected.", fromEmail, attendeeEmail);
    }

    // =========================================================================
    // Build RFC 6047-compliant iMIP message with multipart/alternative structure
    // =========================================================================

    // Extract event summary for human-readable message
    string eventSummary = event->Summary.empty() ? "Calendar Event" : event->Summary;

    // Generate human-readable text based on RSVP status (per RFC 6047 recommendation)
    string humanReadableText;
    if (method == "COUNTER") {
        humanReadableText = fromEmail + " proposed a new time for: " + eventSummary;
        string current = currentSlotOfCountered(store, account->id(), event);
        if (!current.empty()) {
            humanReadableText += "\r\n\r\nCurrently: " + current;
        }
        humanReadableText += (current.empty() ? "\r\n\r\n" : "\r\n") +
            string("Proposed: ") + readableSlot(event);
        if (task->data().count("comment")) {
            string comment = task->data()["comment"].get<string>();
            if (!comment.empty()) {
                humanReadableText += "\r\n\r\n" + comment;
            }
        }
    } else if (icsRSVPStatus == "ACCEPTED") {
        humanReadableText = fromEmail + " has accepted the invitation to: " + eventSummary;
    } else if (icsRSVPStatus == "DECLINED") {
        humanReadableText = fromEmail + " has declined the invitation to: " + eventSummary;
    } else if (icsRSVPStatus == "TENTATIVE") {
        humanReadableText = fromEmail + " has tentatively accepted the invitation to: " + eventSummary;
    } else {
        humanReadableText = fromEmail + " has responded to the invitation: " + eventSummary;
    }

    // Generate a unique boundary for multipart message
    string boundary = "----=_Mailspring_" + method + "_" + to_string(time(0)) + "_" + to_string(rand());

    // Build MIME headers
    MessageBuilder builder;
    builder.header()->setSubject(AS_MCSTR(subject));
    builder.header()->setUserAgent(MCSTR("Mailspring"));
    builder.header()->setDate(time(0));

    Array * toArray = Array::array();
    toArray->addObject(Address::addressWithMailbox(AS_MCSTR(organizer)));
    builder.header()->setTo(toArray);

    Address * me = Address::addressWithMailbox(AS_MCSTR(fromEmail));
    builder.header()->setFrom(me);
    builder.header()->setReplyTo(Array::arrayWithObject(me));

    // Construct the multipart/alternative body per RFC 6047 Section 2.4
    // Structure: text/plain (human-readable) + text/calendar (machine-readable)
    stringstream mimeBody;
    mimeBody << "--" << boundary << "\r\n";
    mimeBody << "Content-Type: text/plain; charset=UTF-8\r\n";
    // The summary and note are UTF-8; 8-bit bytes under 7bit break RFC 2045 section 6.2 and may
    // be refused by a relay without 8BITMIME (RFC 6152).
    mimeBody << "Content-Transfer-Encoding: base64\r\n";
    mimeBody << "\r\n";
    mimeBody << base64PartBody(AS_MCSTR(humanReadableText));
    mimeBody << "--" << boundary << "\r\n";
    // Critical: Content-Type MUST include the method parameter (RFC 6047 Section 2.4), and
    // it MUST agree with the METHOD inside the ICS or receiving calendars discard it.
    mimeBody << "Content-Type: text/calendar; method=" << method << "; charset=UTF-8\r\n";
    mimeBody << "Content-Transfer-Encoding: base64\r\n";
    // Use inline disposition, not attachment (RFC 6047 Section 2.4)
    mimeBody << "Content-Disposition: inline; filename=\"invite.ics\"\r\n";
    mimeBody << "\r\n";
    mimeBody << base64PartBody(AS_MCSTR(ics));
    mimeBody << "--" << boundary << "--\r\n";

    // Build the complete message by getting headers and appending our body
    // We set a dummy body first, then replace it
    builder.setTextBody(MCSTR("placeholder"));
    Data * headerData = builder.data();
    string headerStr = string(headerData->bytes(), headerData->length());

    // Find where headers end (double CRLF) and extract just the headers
    size_t headerEnd = headerStr.find("\r\n\r\n");
    if (headerEnd == string::npos) {
        headerEnd = headerStr.find("\n\n");
    }

    // Reconstruct message with correct Content-Type and our multipart body
    stringstream fullMessage;

    // Write original headers but replace Content-Type
    string headers = headerStr.substr(0, headerEnd);

    // Remove the original Content-Type and Content-Transfer-Encoding headers
    string newHeaders;
    istringstream headerStream(headers);
    string line;
    while (getline(headerStream, line)) {
        // Remove \r if present
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        // Skip the MIME headers we write below for the multipart body
        string lowerLine = line;
        transform(lowerLine.begin(), lowerLine.end(), lowerLine.begin(), ::tolower);
        if (lowerLine.find("content-type:") == 0 || lowerLine.find("content-transfer-encoding:") == 0 ||
            lowerLine.find("mime-version:") == 0) {
            continue;
        }
        newHeaders += line + "\r\n";
    }

    fullMessage << newHeaders;
    fullMessage << "Content-Type: multipart/alternative; boundary=\"" << boundary << "\"\r\n";
    fullMessage << "MIME-Version: 1.0\r\n";
    fullMessage << "\r\n";
    fullMessage << mimeBody.str();

    string messageStr = fullMessage.str();
    Data * messageData = Data::dataWithBytes(messageStr.c_str(), (unsigned int)messageStr.length());

    // =========================================================================
    // Send the RSVP through Microsoft Graph or SMTP
    // =========================================================================

    logger->info("-- Sending RFC 6047-compliant {} to organizer {}",
                 method == "REPLY" ? method + " (" + icsRSVPStatus + ")" : method, organizer);

    if (account->sendsViaGraph()) {
        // Nothing APPENDs a copy of an RSVP, so Exchange keeps its own in Sent Items, as it does
        // for an answer sent through /accept.
        _sendMIMEViaGraph(account, messageData, me, Array::array(), {}, false);
        logger->info("-- {} sent successfully", method);
        return;
    }

    SMTPSession smtp;
    SMTPProgress sprogress;
    MailUtils::configureSessionForAccount(smtp, account);
    smtp.sendMessage(messageData, &sprogress, &err);

    if (err != ErrorNone) {
        int e = smtp.lastLibetpanError();
        string es = LibEtPanCodeToTypeMap.count(e) ? LibEtPanCodeToTypeMap[e] : to_string(e);
        logger->info("-X An SMTP error occurred: {} LibEtPan code: {}", ErrorCodeToTypeMap[err], es);
        string advice = MailUtils::tlsFailureAdvice(err, smtp);
        if (advice != "") {
            logger->error("-X {}", advice);
        }
        throw SyncException("send-failed", ErrorCodeToTypeMap[err], false);
    }

    logger->info("-- {} sent successfully", method);
}
