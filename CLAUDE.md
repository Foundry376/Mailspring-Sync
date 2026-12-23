# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project Overview

Mailspring-Sync is the native C++17 sync engine for the Mailspring email client. It handles email, contact, and calendar synchronization via IMAP/SMTP using MailCore2, storing data in SQLite with a JSON-based schema.

## Build Commands

### Linux
```bash
# Install dependencies (Ubuntu)
sudo apt install libc-ares-dev libicu-dev libctemplate-dev libtidy-dev uuid-dev libxml2-dev libsasl2-dev libsasl2-modules liblzma-dev libcurl4-openssl-dev libglib2.0-dev libssl-dev

# Build (from project root)
cd Vendor/libetpan && ./autogen.sh --disable-db && make && sudo make install prefix=/usr
cd Vendor/mailcore2 && mkdir -p build && cd build && cmake .. && make
cmake . && make

# Unit tests for code with no mailcore dependency (VCard parsing, Graph events to iCalendar); CI runs both on Linux
make vcard_test && ./vcard_test
make graph_ics_test && ./graph_ics_test
```

### macOS
```bash
xcodebuild -scheme mailsync -configuration Release
```

### Windows

Windows builds use [vcpkg](https://vcpkg.io/) for dependency management. Dependencies are defined in `vcpkg.json` at the project root.

**Local Development:**
```cmd
# Install vcpkg (one-time setup)
git clone https://github.com/microsoft/vcpkg.git C:\vcpkg
C:\vcpkg\bootstrap-vcpkg.bat
set VCPKG_ROOT=C:\vcpkg

# Install dependencies (from project root)
vcpkg install --triplet x86-windows

# Build
cd Windows
msbuild.exe mailsync.sln /property:Configuration=Release;Platform=Win32
```

**CI/CD:** GitHub Actions automatically installs vcpkg dependencies during the build (see `.github/workflows/build-windows.yml`).

**vcpkg-managed dependencies:** openssl, curl, libxml2, zlib, icu, libiconv, tidy-html5, ctemplate, pthreads, cyrus-sasl

## Running Mailsync

Requires environment variables and command-line arguments:
```bash
CONFIG_DIR_PATH=/path/to/config IDENTITY_SERVER=https://id.getmailspring.com \
  ./mailsync --identity "<identity-json>" --account "<account-json>" --mode sync
```

Modes: `sync`, `test` (auth validation), `reset` (clear account data), `migrate` (run migrations)

In `sync` mode the engine logs to `mailsync-<accountId>.log` in `CONFIG_DIR_PATH`, rotating at 5 MB. `--verbose` adds every IMAP and SMTP session's traffic except AUTH payloads; each unbroken run of sent data keeps only its first 4 KB, so an APPEND, SMTP DATA or command over 4 KB ends in one `sent [N bytes not logged]` line. The client passes `--verbose` while the "Enable verbose IMAP / SMTP logging" preference is on, and the test harness always does.

`--body-sync-days N` (0 to 36500, default 90) is the body sync window: `syncMessageBodies` downloads the bodies of messages from the last N days ahead of time, and `cleanMessageCache` purges older ones 14 days after they were fetched. 0 keeps every body outside Spam and Trash; it finds them by walking each folder's copies by UID (`findMissingBodiesByUID`) instead of by date. The client passes it from its `core.sync.bodySyncDays` preference and relaunches the process when that changes; `LS_BODY_SYNC_DAYS` makes the first pass after a change run the cleanup and recount `LS_BODIES_WANTED`. An invalid value fails option parsing (exit 1).

For debugging in Xcode/Visual Studio, configure the debugger to pass `--identity`, `--account`, and `--mode` arguments.

## Architecture

### Reactive Data Flow (Core Path)

All database changes flow through an entity layer and are emitted as a JSON event stream to stdout, enabling the Mailspring UI to reactively update.

**Data Flow:**
1. **Model modification** → Caller modifies a `MailModel` subclass (Message, Thread, Folder, etc.)
2. **Save via MailStore** → `store->save(model)` increments version, calls `beforeSave()`, writes to SQLite, calls `afterSave()`
3. **Delta creation** → Save/remove creates a `DeltaStreamItem` with type "persist" or "unpersist"
4. **Delta emission** → `_emit()` queues the delta (immediately or within transaction)
5. **Output to stdout** → `DeltaStream` flushes buffered deltas as newline-separated JSON

**Transaction Behavior:**
```cpp
MailStoreTransaction transaction(store, "operationName");
store->save(model1);  // Delta accumulated
store->save(model2);  // Delta accumulated
transaction.commit(); // All deltas emitted together
// Destructor auto-rollbacks if commit() not called
```

**Delta Coalescing:** Multiple saves of the same object within a flush window are merged—only the final state is emitted, with keys merged to preserve conditionally-included fields (e.g., `message.body`, `message.rulesReady`).

**Mail rules:** the client runs rules on the one Message delta per incoming message that carries `rulesReady` (`Message::_updateRulesReady`): the first save on which the message has a stored body and a copy outside Sent/Drafts/Spam/Trash. `rr` in `_data` (`RulesReadyState`) tracks it from ingestion, and `retrievedMessageBody` advances it when the body is stored; rows without it never fire. That delta always carries `body`.

**Output Format:**
```json
{"type":"persist","modelClass":"Message","modelJSONs":[{...}]}
{"type":"unpersist","modelClass":"Thread","modelJSONs":[{"id":"..."}]}
```

**Key Classes:**
- `MailModel` (`MailSync/Models/MailModel.hpp`) - Base class with `_data` JSON, lifecycle hooks, version tracking
- `MailStore` (`MailSync/MailStore.hpp`) - Database layer, emits deltas on save/remove
- `MailStoreTransaction` - RAII transaction wrapper, batches deltas until commit
- `DeltaStream` (`MailSync/DeltaStream.hpp`) - Singleton (`SharedDeltaStream()`) managing stdout output with buffering

### Process Model
Each mailsync process handles a single email account. Mailspring runs one process per connected account. The process communicates via:
- **stdout**: Emits newline-separated JSON for all model changes (see Reactive Data Flow above)
- **stdin**: Accepts JSON task objects and commands (queue-task, cancel-task, wake-workers, need-bodies)

### Threading Model
- **Main thread**: Listens on stdin for tasks and commands
- **Background thread** (`SyncWorker`): Iterates folders, performs incremental sync using CONDSTORE/QRESYNC, and runs the end-of-pass orphan sweep
- **Foreground thread** (`SyncWorker`): IDLEs on primary folder, handles body fetches and task execution
- **CalContacts thread** (`DAVWorker`, `GoogleContactsWorker`, `MicrosoftContactsWorker`, `MicrosoftCalendarWorker`): Contact sync via CardDAV, the Google People API, or Microsoft Graph; calendar sync via CalDAV, or Microsoft Graph for Office 365 / Outlook accounts
- **Calendar thread**: started by the `sync-calendar` command, runs calendar passes until every request is served. Its passes and the CalContacts thread's take turns, through a pass mutex in each calendar worker
- **Metadata threads** (`MetadataWorker`, `MetadataExpirationWorker`): Syncs plugin metadata to/from id.getmailspring.com

### Key Components
- `MailStore`: SQLite database wrapper with template-based queries. Uses "fat" rows with a `data` JSON column plus indexed columns for queryable fields. See Reactive Data Flow above.
- `TaskProcessor`: Handles local (immediate) and remote (network) task execution for operations like sending mail, modifying flags, etc.
- `MailProcessor`: Parses IMAP messages, creates stable IDs from headers, upserts placements on ingest, deletes vanished copies and sweeps expired orphans (see Message Identity and Placements)

### Models (in `MailSync/Models/`)
Account, Message, Thread, Folder, Label, Contact, ContactBook, ContactGroup, Calendar, Event, File, Task, Identity

`Placement` (`MailSync/Placement.hpp`) is a plain struct over a `MessageFolder` row, not a `MailModel`: it is never streamed to the client on its own.

### Message Identity and Placements

A `Message` is the *logical* message: its `id` is a deterministic hash of headers
(`MailUtils::idForMessage` — account, date, subject, sorted recipients, Message-ID; the
folder is deliberately not part of it). That is what lets the engine recognise a message
after it moves and keep plugin metadata (snooze, reminders, open/link tracking) attached
to the same id on every device.

A **placement** is one physical copy of that message on the server: a `MessageFolder` row
`(accountId, messageId, folderId, remoteUID, unread, starred, draft, remoteXGMLabels,
pendingFolderId)`, unique on `(accountId, folderId, remoteUID)` for
`remoteUID > 0`. A message has one or more placements, because the same message legitimately
exists in several folders at once — a self-addressed mail is delivered to Inbox by SMTP and
saved to Sent by the client on every provider; Exchange stores duplicate Sent copies at
adjacent UIDs; ProtonMail Bridge exposes `Labels/*` folders; iCloud and NetEase duplicate
freely. Two copies in the same folder are two placements. `remoteUID = 0` means "not on the
server" (a local draft, or a row awaiting relink after a UIDVALIDITY change).

**Invariants — read these before touching anything that writes a message's location:**

- **The `MessageFolder` table is canonical.** `Message._data["folders"]` is a snapshot map
  `{ "<folderId>": bits }` (`1` unread, `2` starred, `4` draft, per copy) plus derived
  message-level `unread`/`starred`/`draft` (OR over placements; `draft` is also true for
  any copy in a `drafts`-role folder). The snapshot exists so the Thread refcount diff and
  the client never need a join. It carries folder ids only — no path or role; resolve those
  through `MailStore::folderById`.
- **The snapshot is rebuilt from the rows when the message is saved.** Every row change
  goes through a `MailStore` placement helper (`upsertPlacement`,
  `setPlacementUnread/Starred/Labels`, `beginPlacementMove` / `commitPlacementMove`,
  `removePlacement`; bulk SQL-only `deleteVanishedPlacements`, `resetPlacementUIDs`,
  `deleteUnassignedPlacements`, `deletePlacementsForMessage/Folder`). A per-message helper
  sets `Message::_placementsChanged`, and `Message::beforeSave` then runs
  `refreshMessageFromPlacements` (one indexed query, plus `MessageOrphan` bookkeeping) once
  however many helpers ran; saves that touched no rows run no query. Callers that must see
  the result before deciding whether to save (`updateMessage`, `insertMessage`'s thread
  diff) call `refreshMessageFromPlacements` themselves, which clears the flag. Bulk helpers
  return the affected message ids; the caller loads, refreshes and saves those. Do not write
  `MessageFolder` or `folders` anywhere else, and save every message a helper marked. After every scenario the test harness (`test/harness/invariants.py`)
  recomputes each derived layer from the one below it and fails on any difference:
  `folders`/`labels`/flags from `MessageFolder`, thread `_refs`/`_u` and counters from the
  message snapshots, `ThreadCategory` from the thread arrays, `ThreadCounts` from
  `ThreadCategory`, and `MessageOrphan` against the messages with no `MessageFolder` row.
- **A move never deletes the `Message`.** When a folder scan (range diff, QRESYNC VANISHED,
  untagged EXPUNGE) or a UID taken over by another message finds a copy gone, its row is
  deleted, the folder key is dropped from the snapshot and the message saved, so the client
  sees the copy leave that folder within seconds. A message left with no row keeps its
  flags and is recorded in `MessageOrphan (messageId, accountId, since)` by the same helper,
  in the same transaction; `refreshMessageFromPlacements` records and clears it, so any
  later upsert of a copy clears it. At the end of every background `syncNow` pass,
  `MailProcessor::sweepExpiredOrphans(sweepBefore)` removes the messages orphaned before
  `sweepBefore` through `store->remove`, so `Message::afterRemove` fixes the thread, body,
  metadata and orphan record. `sweepBefore` is the pass start, lowered for each folder the
  pass did not cover in full (STATUS failed, still in initial sync, a truncated fetch or
  rebuild, a failed gap scan) to the start of the last pass that did (kept in memory,
  `SyncWorker::folderCoveredAt`; never covered since launch counts as 0) — but never below
  `ORPHAN_SWEEP_MAX_WAIT` (24h; env `ORPHAN_SWEEP_MAX_WAIT` overrides) ago, so one folder
  that is never covered delays the sweep instead of disabling it. A folder whose initial
  walk moved down during the pass is exempt from that floor and holds the bound at its
  last coverage however long the walk takes; a walk that stops moving falls back to the
  floor. Skipped `\All` folders
  count as covered. Deleting a folder (or ExpungeAllInFolder) removes the messages
  whose only copy was there right away. A plain-IMAP MOVE seen
  source-first therefore streams `persist {folders: {}}` then `persist {folders: {dest}}`
  on the same id — never `unpersist` — and metadata survives. Both workers share this
  grace rule because it is keyed on the pass timestamp, not on a per-worker phase.
- **The `syncedAt` guard is message-level.** While `Message._sa` is in the future (now + 24h
  from a task's local phase; `_suc` counts the tasks holding it, and each task's remote
  phase releases its hold, whether it succeeds or fails), `updateMessage` ignores server data for copies it has already
  recorded. This is what stops a scan of the *source* folder from
  resurrecting a copy the user just moved away or reverting a flag the user just changed;
  after the local phase the source placement is the thing in flight, so a per-placement
  timestamp would have nowhere to live. A copy at a (folder, UID) the message has no row for
  is always recorded, with the server's flags: another client may have moved the message's
  only copy, and skipping it would leave the message to the orphan sweep. A scan never
  clears a row's `pendingFolderId`; only the task's commit or its failure does.
- **Optimistic moves are pending placements.** A task's local phase sets
  `pendingFolderId` on the placements it decided to move; the snapshot reports them under
  the pending folder, so the client updates immediately. The remote phase MOVEs (or
  COPY + `\Deleted` + EXPUNGE without MOVE) per source folder and rewrites each row in
  place with the new UID. A copy is moved even when the destination already holds one
  (two copies in one folder are two placements). `ChangeFolderTask` carries
  `sourceFolderIds[]` from the client (destination role trash/spam → every placement;
  otherwise the listed folders, or every non-sent/drafts placement when empty), and the
  engine writes `undoPlacements` (`{ messageId: [{ folderId, bits }] }`, one entry per
  moved copy with its `PLACEMENT_FLAG_*` bits) into the task during its local phase. The
  undo task carries it as `restorePlacements` with `sourceFolderIds = [original
  destination]` and moves that many of the message's copies in the destination back, one
  to each recorded folder: each entry first takes a copy whose bits still match (so an
  unread Inbox copy and a read Sent copy each go home), then the rest pair in order, copies
  still in flight first, then the highest UIDs. A later task's pending marker survives an earlier task's
  commit, so an undo queued before the move reached the server still lands. When a
  folder's MOVE fails, the copies already moved are committed and the task's markers on
  the rest are dropped, so they show where the server has them.
- **Flags fan out.** Mark-read / star set every placement locally and STORE in every
  folder that holds a copy; per-folder thread unread counts use the copy's own bit, so a
  message unread in Inbox and read in Sent bolds the thread in Inbox only.
- **Gmail keeps exactly one placement** (All Mail, Spam or Trash) with X-GM-LABELS on it;
  a placement upserted into one of those three removes the other two (Gmail has no QRESYNC
  to VANISH the old copy promptly). The send path finds the sent message in All Mail and
  creates the placement there — a Label is never a placement folder. ProtonMail's `\All`
  mailbox is still skipped (`isDuplicateAllMail`): placements would make it safe, but it
  doubles every scan and a delete from All Mail on Bridge is a delete everywhere.
- **UIDVALIDITY** resets the folder's placements to `remoteUID = 0` silently (no deltas),
  the heavy `1:*` rebuild relinks `(messageId, folderId)` rows in place, and whatever is
  still at UID 0 when the rebuild completes is deleted like a vanished copy — except drafts.

The design, rationale and migration are in
`../docs/message-placements-plan.md` (client repo). Schema version 10 introduced
`MessageFolder` and `MessageOrphan` and rebuilt `Message` without `remoteFolderId`/`remoteUID`/
`remoteXGMLabels`; downgrading past V10 is unsupported (the remedy is Rebuild database —
the local store is an IMAP cache).

### Vendor Libraries
Located in `Vendor/` - these are built from source and some contain local modifications:
- **libetpan** - IMAP/SMTP library (modified from upstream)
- **mailcore2** - High-level mail library (modified from upstream)
- **SQLiteCpp** - SQLite C++ wrapper
- **nlohmann-json** - JSON library (header-only)
- **spdlog** - Logging library
- **icalendarlib** - iCalendar parsing
- **StanfordCPPLib** - Utility library

On Windows, external binary dependencies (OpenSSL, curl, libxml2, etc.) are managed via vcpkg rather than vendored binaries.

## Comment Style

Write for a technical reader who prefers self-documenting code. Prefer clearer names and
smaller functions over commentary; a comment that restates the code should be deleted.

- State **current behavior and rationale** — why the code is the way it is, and what a
  reader would otherwise get wrong. Never narrate thought process, stream of
  consciousness, or the path you took to the answer.
- Never describe history: where code used to live, what it was folded out of, what the
  previous implementation did, or what a diff changed. Git records that.
- Cite external evidence when it exists — a Sentry issue ID (`MAILSPRING-CLIENT-AC`), an
  upstream commit or PR in mailcore2/libetpan/Electron, a spec section, a provider quirk.
  These justify code that otherwise looks arbitrary and are the most valuable comments in
  the codebase.
- Paragraph-length comments should be rare, and almost always attach to a function, class,
  or module rather than sitting inline. Inline comments belong on one non-obvious line and
  should be one or two lines long.

## Coding Conventions

These are the conventions the codebase already follows; match them rather than introducing
new ones.

**Naming.** Methods are camelCase verb phrases grouped by prefix: `performLocalX` /
`performRemoteX` (TaskProcessor), `sync*` / `fetch*` (SyncWorker, MailStore), `find*` /
`findAll<T>`. Free helper functions in TaskProcessor.cpp carry a leading underscore
(`_moveMessagesResilient`, `_applyUnread`); MailProcessor.cpp uses an anonymous namespace.
Member fields and private methods are underscore-prefixed (`_data`, `_lastSnapshot`,
`_saveInsertQueries`, `_emit`). Tunables and `localStatus` keys are `#define`s (`LS_*`,
`SHALLOW_SCAN_INTERVAL`); file-scope values are `static`. JSON keys are terse for
engine-internal fields (`_sa`, `_suc`, `hMsgId`, `aid`, `v`, `lmrt`) and descriptive for
client-facing ones (`folders`, `labels`, `participants`). SQL identifiers are camelCase;
indexes are named `<Table><What>Index`.

**Logging.** Top-level steps are unprefixed ("Sync loop complete."); sub-steps use `"- "`
then `"-- "`; failures use `"-X "`. Present tense, one line.

**Database access.** SQL is written inline as uppercase literals. A `SQLite::Statement` is
either a local, or cached in a per-purpose map on `MailStore` (`_saveInsertQueries`,
`_placementQueries`) that `rollbackTransaction` drops wholesale; every use is
`bind` → `executeStep`/`exec` → `reset`, and every store method starts with
`assertCorrectThread()`. Model loads go through `findAll<T>(Query)`; joins, counts and bulk
updates are raw SQL. Writes that must batch deltas use
`MailStoreTransaction transaction{store, "<functionName>"}` in a scoped block;
`unsafeEraseTransactionDeltas()` is reserved for saves that change only engine-internal
fields. Chunk sizes: 900 for `findLargeSet`, 500 for thread refreshes, 200 for UID lists,
100 for removes per transaction, with short sleeps between heavy chunks. DDL lives in
`constants.h` as `Vn_SETUP_QUERIES` vectors (`CREATE TABLE IF NOT EXISTS`) that `migrate()`
loops over; a migration that needs its own transaction or a precondition (V10) gets a
dedicated function called from the same place.

**Models.** A `MailModel` subclass declares `static string TABLE_NAME`, constructors
`(id, accountId, version)`, `(SQLite::Statement &)` and `(json)`, `columnsForQuery()` with a
matching `bindToQuery()` binding `:column`, and `beforeSave` / `afterSave` / `afterRemove`
hooks that call the base first. Getters return `json &` for arrays and objects and values for
scalars; setters are `setX(...)`. Derived thread state comes from a before/after
`MessageSnapshot` diff in `Thread::applyMessageAttributeChanges`. Small helper structs live
in the header of their primary user (`MessageAttributes` in MailStore.hpp,
`UIDRangeSyncResult` in SyncWorker.hpp); a struct with methods and several consumers gets its
own file (`Placement.hpp`).

**Errors.** mailcore `ErrorCode` out-params become `throw SyncException(err, "<call>")`;
logical failures are `SyncException("<key>", message, retryable)`. Constraint races on insert
use `catch (SQLite::Exception & ex) { if (ex.getErrorCode() != 19) throw; }`. Non-fatal
remote failures log (`warn`/`error`) and continue.

**Memory.** mailcore objects are created through their autoreleased factories
(`Array::array()`, `IndexSet::indexSet()`, `String` via `MCSTR`/`AS_MCSTR`), never `new`
without `autorelease()`; every thread entry point and every long function that touches
mailcore objects opens with `AutoreleasePool pool;`. Objects returned by `session.fetch*`
are consumed inside the owning pool. C resources from libetpan/curl are freed on every exit
path.

**Comments.** Comment density is roughly 10–20% of lines. `// Note:` for a one-to-three
line inline remark; a `/* */` block above a function only for a non-obvious contract; longer
inline blocks only for protocol or provider quirks, with the issue, commit or spec cited. See
the Comment Style section for what a comment should and should not say.

## Gmail-Specific Behavior
Gmail accounts sync only Spam, All Mail, and Trash folders, using X-GM-LABELS extension for label handling. Virtual folders are ignored. Every message has exactly one placement, in whichever of those three folders holds it (see Message Identity and Placements).

Roles on Gmail come only from `GMAIL_SYSTEM_MAILBOXES` (`constants.h`): a Label or Folder takes the role of its LIST attribute (`MailUtils::rolesForGmailFolders`), plus INBOX by name and `snoozed` for the first of Mailspring's Snoozed labels; every other label has none, and a message is in Inbox, Sent or Drafts when its X-GM-LABELS carry `\Inbox`, `\Sent` or `\Draft` (`MailUtils::roleForGmailLabelName`). No folder-name matching, and `syncFoldersAndLabels` sets every role again on each pass, so a remapped role does not last. Messages are read by label name rather than through the account's Labels because a user can hide Sent Mail or Drafts from IMAP: LIST then omits the label while messages still carry `\Sent`. With no Label holding `sent`, `performRemoteSendDraft` uses All Mail as the sent folder, and labels a copy it appends there `\Sent`.

## Microsoft Graph Sending
Office 365 / Outlook accounts whose settings carry `graph_send: true` (the client sets it at sign-in when the user granted Graph `Mail.Send` and `Mail.ReadWrite`) still sync over IMAP but send through Microsoft Graph, because Exchange Online tenants can disable SMTP AUTH (`5.7.139`, surfaced to the client as `smtp-auth-disabled`). `XOAuth2TokenManager` caches one access token per audience (`OAuthTokenAudience`: IMAP/SMTP, Graph mail, Graph calendars, Graph contacts) from the same refresh token, and the send takes it again for every request. `performRemoteSendDraft` creates a Graph draft from the same MIME SMTP would send, without the Bcc header, then PATCHes the draft once: `bccRecipients`, `from` when Exchange rewrote an alias to the mailbox's primary address, and PidTagDeleteAfterSubmit (`Boolean 0x0E01`) so Exchange files no Sent Items copy. It adds attachments that do not fit Graph's 4 MB request limit separately (upload sessions from 3 MB), sends the draft, and then APPENDs its own Sent copy, as for an SMTP server that keeps none. That copy has the `self` body, so the tracking pixel and rewritten links the recipients got never reach the sender's Sent folder; a copy Exchange files anyway is removed by `removeLateSentCopies`. `/send` is retried only on 429; after a 5xx or a lost connection the engine checks whether the draft was submitted before reporting a failure. Graph sends one body to every recipient, so `perRecipientBodies` may hold only `self`. An emailed REPLY or COUNTER (`performRemoteSendRSVP`) goes through Graph the same way, its hand-built MIME made into the draft as it is, but without PidTagDeleteAfterSubmit: nothing APPENDs a copy of it, so Exchange's stays in Sent Items. Accounts without `graph_send` are untouched. `MS_GRAPH_URL` / `MS_OAUTH_TOKEN_URL` point the engine at the test harness's fake Graph server.

## Microsoft Graph Calendars
Office 365 / Outlook accounts have no CalDAV, so `MicrosoftCalendarWorker` replaces `DAVWorker::runCalendars` for them (`Account::syncsCalendarsViaGraph`), on the CalContacts thread and for the `sync-calendar` command. It uses the Graph calendars audience, whose scopes every Microsoft account has granted since 2020, so it needs neither `graph_send` nor a reconnect. Shared mailboxes stay on the CalDAV path: they sign in as their owner, whose calendars `/me` would list. No Microsoft account runs CardDAV discovery (`DAVWorker::runContacts`): Microsoft serves none, and the 401 discovery gets from Outlook on the web would stop the CalContacts thread before the calendar pass. Each pass lists a calendar's events in UTC (single instances and series masters), keeps those that can fall in the sync window, and reads in full only those whose `changeKey` differs from the rows' etag, 20 per `$batch` through `PerformGraphBatch` (`NetworkRequestUtils`, which retries a throttled request on its own after its Retry-After): each in its own zone (`Prefer: outlook.timezone`, UTC for zone names Graph refuses there) with a text body, a series master with its `cancelledOccurrences` and `exceptionOccurrences`. `GraphICS` turns each into the iCalendar resource its Event rows hold (one row per VEVENT, `href` the Graph id), without folding lines (icalendarlib keeps a fold's `\r` inside the value). Events no longer listed lose their rows; a row with no `href` is a new event whose create hasn't reached Graph, and the pass leaves it alone. The pass reads its rows before the listing, so rows a write stores meanwhile aren't removed.

A calendar is writable where Graph's `canEdit` says so, and `TaskProcessor` sends a Microsoft account's event writes to `MicrosoftCalendarWorker` instead of `DAVWorker`. Graph takes an edit as the fields it changed, not as a resource: the local phase keeps the row's ICS in the task (`previousIcs`), and `GraphICS::changesBetween` compares it with the client's. The remote phase takes an edit from its task, since an earlier task's read-back can replace the row first, and a new event from its row, which holds any edit made before the create ran. A new event is POSTed with a `transactionId`, so a retried POST creates nothing new; its rows take Graph's UID and with it a new id, and tasks still carrying the old one are pointed at the new one (`_currentEventId` in `TaskProcessor`, for the life of the process); a changed field is PATCHed; an override or EXDATE becomes a PATCH or DELETE of that occurrence, found among the series' exceptions by `originalStart` or else through `/instances`. A change to the series' times or recurrence applies every override and EXDATE again. Fields iCalendar can't carry (an HTML body, Show As tentative) survive because they are written only when the user changed them, and so does an Outlook reminder an edit left alone: the reminder (`isReminderOn`, `reminderMinutesBeforeStart`) is the first VALARM, a new event without one is created with it off rather than Outlook's default, and an override's is its occurrence's own; notes on an online meeting are refused (`online-meeting-notes`), since text would replace the join details. So are an RRULE `patternedRecurrence` can't express (`unsupported-recurrence`) and bringing back a cancelled occurrence (`cannot-restore-occurrence`). After a write the event is read back as the pass reads it; a read-back that fails leaves the rows without an etag for the next pass, and the task succeeds. After a refusal the rows the client already changed are read back too, and a new event Graph refused is removed. For a meeting someone else organizes (`isOrganizer` false), an answer's `SyncbackEventTask` writes nothing; the client's `EventRSVPTask` beside it accepts, tentatively accepts or declines the user's copy, or the occurrence its REPLY names, through Graph, which tells the organizer, and is emailed only when none of the user's own calendars holds its UID, as with an invitation Exchange never filed or one to an occurrence alone, whose copy keeps a dated UID (`MicrosoftCalendarWorker::answerEvent`). Exchange takes a declined meeting off the calendar, so its rows go at once. A series Exchange reports tentatively accepted with no response time, after an Accept or Maybe on one occurrence, reads as unanswered. Deleting the meeting or an occurrence declines it with a response (or deletes it, once the organizer cancelled it). A guest's Show as (`showAs`) is written to their own copy, of the whole meeting or of one occurrence without its times, and any other edit fails as `not-organizer`, a moved occurrence included. An emailed invitation the client adds to the calendar isn't created, since Exchange already put it there. Exchange sends guests their invitations, updates and cancellations itself. Writes don't take the pass mutex, because they run on the foreground thread; the `sync-calendar` the client sends after a write reads the event again if a pass stored an older copy over it.

## Microsoft Graph Contacts
Office 365 / Outlook accounts sync contacts through Graph (`MicrosoftContactsWorker`, `Account::syncsContactsViaGraph`, the same accounts as Graph calendars) on the CalContacts thread's contact cadence, with the Graph contacts audience (`Contacts.ReadWrite`, granted since Microsoft sign-in began). Like Google contacts, a row's `info` is the service's own JSON (the contact resource, as `CONTACT_FIELDS` selects it), which the client maps to and from its editor; its source and ContactBook source are `graph`, its `etag` the changeKey, and the Graph id is `info.id`. Graph has no contact groups, so group tasks fail as `unsupported`. Each pass reads the default folder (well-known name `contacts`) and every folder `/me/contactFolders` lists in it, each through its own delta link (`graph-contacts-delta-<accountId>` in the key-value table, saved when the pass ends); a link Graph answers 410 is replaced by a full read, after which the rows stored before it began that it didn't list go. Removals wait for every folder to be read and apply only to a row still in the folder that reported it, since another client's move shows up as removed from one folder and changed in another. The ContactBook is created after the first request succeeds, and a refusal that isn't retryable (consent missing) stops contact sync for the session without reaching the calendar pass. Writes (`TaskProcessor` → `upsertContact` / `deleteContact`) take the edit from the task: the local phase keeps the row's info as `previousInfo`, and an update PATCHes only the writable fields that differ, with `displayName` beside a name field (Graph otherwise composes a new one); a dropped address is sent as `{}`, since Graph answers `null` there with a 500. A create is POSTed once, retried only when throttled. After any failure, a lost answer included, the row is read back from Graph, or reset to `previousInfo` when Graph can't be reached (a failed create is removed); a failed DELETE shows its hidden row again, and the task's other contacts are still deleted. Writes and a pass's page share a mutex, and a pass reloads its rows after any write, so a contact the engine just created is never inserted twice. Each task write, local phase included, records its Graph id with a write count, and a pass skips a contact written since its delta round began: the round's pages may hold it as it was before. Graph stores at most 3 emails, 2 business and 2 home phones, and refuses more.

## Adding New Files
New source files must be manually added to:
- `CMakeLists.txt` (Linux)
- `MailSync.xcodeproj` (macOS)
- `Windows/mailsync.vcxproj` (Windows)
