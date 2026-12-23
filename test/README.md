# Sync engine integration tests

Black-box tests that run a real `mailsync` binary against a mail server in a known state,
let it sync, optionally change things on the server or queue tasks on stdin, and then check
that the engine's database says what the server says. No C++ is compiled for these; the
engine is exercised exactly as the Mailspring client exercises it.

```
test/
  harness/        drives mailsync, reads its database/log/delta stream, runs scenarios
  fakeimap/       an in-process, scriptable IMAP server with server "personalities"
  fakedav/        the same for CalDAV and CardDAV
  servers/        Dockerfiles + configuration: Dovecot 2.3.21, Cyrus IMAP 3.6
  scenarios/      one YAML file per scenario
  conformance/    proves the fakes answer like Dovecot and Radicale for everything mailsync sends
  tools/          ab.py (before/after regression comparison), record_personality.py,
                  cyrus_server.py (a standalone Cyrus for the Mailspring client)
  docs/           adding-scenarios.md (workflow + gotchas), handoff-refactor-regression.md;
                  tasks/ holds write-ups of engine bugs the suite finds until they are fixed
  runs/           per-run artifacts (gitignored): engine log, DB, server transcript
  ab/             gitignored: baseline binaries and ab.py recordings
```

Start with `docs/adding-scenarios.md` if you are here to add a test, and
`docs/handoff-refactor-regression.md` if you are here to check a refactor for regressions.

## Running

```bash
pip install -r test/requirements.txt   # pytest, pytest-xdist, pyyaml
sudo apt install libsasl2-modules      # SASL PLAIN/LOGIN plugins: every SMTP send fails without them
python3 -m pytest test                 # everything, 16 cases at a time: ~2.5 min
python3 -m pytest test --servers fake -k qresync       # narrow by server kind / name
python3 -m pytest test -n 0 -k baseline-initial-sync   # serially, for debugging
python3 test/run.py test/scenarios/qresync-bulk-expunge-during-idle.yaml --server dovecot:qresync --keep
python3 test/conformance/compare.py -v                  # fake vs Dovecot, full diffs
python3 -m pytest test -k dav                           # CalDAV / CardDAV scenarios and conformance (CI runs these)
```

Server kinds are `fake` (in-process) and, with Docker, `dovecot` and `cyrus`; their images
are built once at session start and re-tagged whenever `servers/<kind>/` changes. The log
prints a line when a case starts and `[gwN] [ 42%] PASSED|FAILED <case>` when it ends; a run
is stuck only if no line appears for ~2 min (the slowest case, modseq-truncation on Cyrus, takes ~80 s). The run ends
with a "scenarios needing attention" section: every FAILED / XFAIL / XPASS case, its reason
and its artifacts directory.

The binary comes from `MAILSYNC_BIN`, else `../app/mailsync`, else the Linux cmake output,
else Xcode's DerivedData; `--mailsync PATH` overrides. Release builds refuse to start unless
argv[0] contains "mailspring"; the harness launches through a symlink so this never bites.
Without Docker, Dovecot runs as a local process if `dovecot`/`doveadm` are installed
(`HARNESS_DOVECOT_MODE=local|docker`). `HARNESS_SERVERS=fake,dovecot` forces the set.

Artifacts go to `test/runs/session-<pid>/<scenario>-<server>/` (one pid per xdist worker;
`HARNESS_RUNS_DIR` overrides), and are kept for failed and xfailed cases: `report.txt` (what
happened, when), `config/mailsync-*.log` (engine log with every IMAP line, per thread; a run of
sent data keeps its first 4 KB), `config/edgehill.db`, `server.log` (server transcript).
`--keep` / `HARNESS_KEEP=1` keeps passing runs too. `run.py --server kind:profile` uses the
scenario's own entry for it.

## How a scenario works

```yaml
name: qresync-bulk-expunge-during-idle
source: Mailspring-Sync PR #141          # the bug or behaviour this protects
servers: [{fake: dovecot}, {dovecot: qresync}]
mailboxes:
  INBOX: {messages: 200}
steps:
  - wait: quiescent
  - server.expunge: {mailbox: INBOX, uids: "140:195"}
  - wait: {quiescent: true}
  - sync: pass
expect:
  db_matches_server: {}
  counts: {INBOX: 144}
  stable: {passes: 1}
  running: true
```

Each `servers` entry becomes one pytest case. `mailboxes` populates the server before
mailsync starts (`messages:` is a count or `{count, html, attachment, thread, self_addressed,
age_days, ...}` for `harness/mailgen.py`; `flags:`; `duplicate_of: {mailbox, uids}` for
byte-identical copies). `setup:` steps run before mailsync starts. On Dovecot and Cyrus,
several messages in one `messages:` or `server.append` go up as a single MULTIAPPEND, so they
land in one commit however slowly the server appends.

Steps:

| step | meaning |
|---|---|
| `wait: quiescent` / `wait: {quiescent: true, timeout: s}` | until the engine has nothing to do (see below) |
| `wait: {seconds: n}`, `wait: {log: regex}`, `wait: {task: label}` | |
| `wait: {expect: {...}, timeout: s}` | until these expectations hold, for work whose end the engine doesn't signal, such as a calendar pass |
| `wait: {counts: {mailbox: n}, timeout: s}` | until the local placement counts match, as `expect: counts`; the outcome, where a log line can arrive as an unparsed continuation |
| `sync: pass` | `wake-workers` on stdin, then wait for that pass to finish |
| `server.expunge / flags / move / copy / duplicate / append / create_mailbox / delete_mailbox / set_uidvalidity / set_uidnext / drop_connections / pause` | what another client does to the mailbox (`pause` changes nothing: with `at` and `delay` it holds one reply, as in `undo-before-remote-phase`); `at: before_fetch_body|idle_start|idle_tick|before_command` defers it to that protocol moment (fake only) |
| `at: {hook, session: foreground|background, command: regex, mailbox, delay: s}` | the same, narrowed to one connection (`foreground` = the one that has idled), one command line (`"^UID FETCH 1:\\*"`) and one selected mailbox; `delay` holds that connection's reply so another connection acts on the change first (`mid-pass-foreground-tombstone`) |
| `server.reject: {at: {hook: before_command, command: regex}, code, text}` | the hooked command is answered `NO [code] text` instead of being run (fake only; commands without literals), as in `move-rejected-by-server` |
| `server.drop_connection: {at: {...}}` | close only the hooked connection, before it answers (fake only; elsewhere, or without `at`, every connection), as in `status-before-idle-connection-dropped` |
| `at: {..., every: true}` | keep the hook armed instead of firing once, e.g. a folder whose STATUS fails on every pass (`orphan-sweep-with-unreadable-folder`) |
| `server.clear_hooks: {}` | disarm every hook still armed, e.g. to end an outage staged with `every: true` (`login-unavailable-during-outage`) |
| `server.flags: {..., per_message: true}` | one STORE per UID, so HIGHESTMODSEQ advances once per message - how a modseq gap larger than one grows on a real server (used by `modseq-truncation`) |
| `client.task: {__cls: ChangeFolderTask, messages: {mailbox, uids}, folder: Archive}` | `Actions.queueTask` on stdin; `messages` resolve to engine ids (`{mailbox, uids}`, or `{header_message_ids: [...]}` for rows without a server placement such as a local draft), `threads: {mailbox, uids}` to their `threadIds`, `folder`/`labelsTo*` to Folder JSON, `sourceFolders: [paths]` to `sourceFolderIds` |
| `client.task: {__cls: SyncbackEventTask, event_of: "icsuid\|rid", ics_replace: [[from, to]]}` | an edit of that Event row as the client sends it, each `from` (found exactly once) replaced in its ICS; `event_like: label` edits the event an earlier task sent instead, as Undo sends its snapshot; `calendar_of: name` makes `event` a new event on that calendar; `events_of: ["icsuid\|rid"]` gives a `DestroyEventTask` its rows (`graph-calendar-event-*`) |
| `client.task: {__cls: SyncbackContactTask, card_of: id, vcf_replace: [[from, to]]}` | the same for an address-book Contact row and its vCard; `cards_of: [id]` gives a `DestroyContactTask` its rows (`carddav-contact-write`) |
| `client.undo_task: {of: label}` | queue the undo of a completed task from its stored data, as `UndoRedoStore` does: for a `ChangeFolderTask` the engine-written `undoPlacements` become `restorePlacements` and the original destination its `sourceFolderIds` |
| `client.need_bodies`, `client.wake`, `client.sync_calendar` | the other stdin commands (`sync_calendar` runs a calendar pass now, as the calendar's refresh does) |
| `client.close_stdin: {}` | close stdin without a signal, as a client that exits or crashes leaves mailsync orphaned (`orphaned-by-client`) |
| `server.smtp_hold` / `server.smtp_release` | queue self-addressed SMTP deliveries, then deliver them, so the INBOX copy of a sent message arrives after the Sent copy; `smtp_release` takes `at:` like any server step (`rules-ready-inbox-copy-first`) |
| `server.graph_calendars: {calendars: [...]}`, `server.graph_events: {calendar, events: [...]}`, `server.graph_failures: {failures: [...]}` | replace the calendars the fake Graph server lists, one calendar's events, or its injected errors (`graph-calendars-*`, `graph-calendar-events*`) |
| `server.graph_events_delay: {seconds: n}` | answer each events listing n seconds late, with the events as they stood when it was asked, so a write lands mid-pass (`graph-calendar-event-create-during-pass`) |
| `server.graph_contacts_page_delay: {seconds: n}` | answer each contact delta page after the first n seconds late, so a write lands mid-read (`graph-contacts-create-during-full-read`) |
| `server.dav_put: {collection, resource, data}`, `server.dav_delete: {collection, resource}`, `server.dav_create_calendar: {collection, name, events, ...}`, `server.dav_delete_collection: {collection}`, `server.dav_expire_sync_tokens: {collection}` | what another client, or the server, does to a calendar or address book (`caldav-*`) |
| `server.dav_personality: {name, kind}`, `server.dav_password: {password, kind}` | the DAV server answers as another personality, or accepts only a new password, from now on; `kind: calendar` picks a separate calendar server |
| `force_scans: {}` | backdate `lastDeep`/`lastShallow` in the DB and wake (see Stopgaps) |
| `db.sql: [statements]` | write the stopped engine's database (only under `restart: {before: [...]}`), to reproduce a stored state whose producing path is unknown; every derived layer must be written consistently |
| `restart: {binary: path, before: [steps], settings: {key: value}}` | stop and relaunch on the same database, optionally with another build; `before:` runs steps while the engine is stopped (server state it did not watch happen); `settings:` changes the account's settings as "Update Settings..." does, a null removing one |
| `snapshot: name`, `assert: {...}` | mid-scenario checkpoints |

A scenario may also start on another build with a top-level `binary: ab/mailsync-0df7864`
(relative to `test/`) and `restart` onto the build under test - how a database written by an
older engine is handed to the current one (`migration-from-pre-placements-db`;
`ab/mailsync-eb246b6`, the last V10 build, for `migration-v11-from-v10-db`;
`ab/mailsync-f7b0239`, the last V12 build, for `migration-v13-repairs-contacts`;
`ab/mailsync-5b8f6bd`, the last V14 build, for `migration-v16-recounts-contacts`). `--mailsync`
still sets the build under test that a `restart` with no `binary:` lands on. The harness runs
`--mode migrate` on every launch, as the client does, so a restart onto a newer build
upgrades the schema.

A top-level `env: {NAME: value}` is added to the engine's environment on every launch, for
the knobs the engine reads from it: `ORPHAN_SWEEP_MAX_WAIT` (seconds; default one day) is how
long the orphan sweep waits for a folder that has not been fully scanned, `CALENDAR_SYNC_NOW`
(seconds since the epoch) pins the calendar sync window's "now", so fixture events keep fixed dates,
and `CALENDAR_SYNC_INTERVAL` (seconds; default 15 minutes) is the time between calendar passes,
with contacts every fifth.

Expectations: `db_matches_server` (placements: every (folder, UID) on the server is a
message locally with the same Message-ID and tracked flags, and nothing local is missing on
the server), `counts`, `shown` (messages per folder as the client sees them: the
`Message.folders` snapshot, so a copy in flight counts in its pending destination), `server_counts`, `server_has: {mailbox: [Message-IDs]}` (those messages are in that mailbox on the server, whatever the engine believes; an entry `{message_id, flags: [...]}` also requires a copy there with exactly those tracked flags), `stable: {passes: N}` (N more passes over an
unchanged mailbox must not move a single placement - the flapping detector), `folder_status`,
`log_present` / `log_absent`, `log_count: {regex: n}` or `{regex: {min, max}}` (how many
log lines match, to bound a loop the engine should take a known number of times),
`deltas: {Message: {unpersist: 0}}`, `rules_ready: {total, messages: {Message-ID or subject:
{count, folders, fetched, metadata}}}` (the one-shot flag mail rules run on: no message carries
it on two deltas, across restarts, and each such delta carries the body; `folders` the
mailboxes that delta must list, `fetched` whether it is the delta that fetched the body),
`folder_roles: {path: role}`, `contacts: {mail: {email: name}, carddav: {id: {email, name}}}`
(Contact rows and the ContactSearch content autocomplete matches), `calendars: {name: {path,
color, read_only, owner}}` (Calendar rows by name, and no others), `events: {"icsuid|rid": {href,
etag, ics_has: [lines], ics_lacks: [text]}}` (Event rows by UID and RECURRENCE-ID, and no others), `event_count: n`, `connection_error: {reported: true, cleared: true}`
(the ProcessState stream behind the client's offline state), `migrate_output: regex` (the
last `--mode migrate` stdout), `test_auth: {error, error_service, log: [regex], log_absent:
[regex]}` (runs `--mode test`, the client's account-add check, and compares its JSON),
`task_error: {label: key or null or {key, debuginfo: regex}}` (how a labelled task finished), `graph: {count, messages:
[{recipients, headers, attachments, calendar: {method, ics_has: [lines]}}], drafts, upload_sessions, graph_mail_token_requests,
graph_calendar_token_requests, distinct_tokens, requests: {regex: n}, max_request_bytes,
event_writes: [[method, route regex, [field names]]], created_subjects, responses_sent}` (what the fake Graph server sent and still holds; `event_writes` every event POST, PATCH, DELETE and answer in order, `created_subjects` the subject each new event was POSTed with, `responses_sent` the answers that told the organizer), `local_search: {FTS5 query:
[thread subjects]}` (the threads a local search finds in `ThreadSearch`),
`unfetched_bodies: {max: n}` (empty `MessageBody` rows reserving a fetch), `unchanged_since:
snapshot`, `running`, `exit`. Any
expectation may carry `xfail: reason` for a known engine bug: it is recorded, not failed,
and reported as XPASS once it starts passing.

**Invariants** run after every scenario's expectations, on every server, without being
listed (`harness/invariants.py`). Once the engine is quiescent they recompute each derived
layer of the engine's state from the stored layer below it, so a bug is reported once, where
it starts: `message_snapshot` (`Message.folders` / `labels` from `MessageFolder` rows),
`message_flags` (message unread / starred / draft from its rows, JSON vs indexed columns),
`thread_refcounts` (thread folder and label `_refs` / `_u`, unread / starred, inAllMail from
its messages' snapshots), `thread_categories` (`ThreadCategory` from the thread's arrays),
`thread_counts` (`ThreadCounts` from `ThreadCategory`), `orphans` (`MessageOrphan` lists
exactly the messages with no `MessageFolder` row, which is how the end-of-pass sweep finds them)
and `thread_search` (each stored plaintext body is in its thread's `ThreadSearch.body`, its
opening words no more often than the thread's stored texts contain them) and `message_suc` (no
message's `_suc` task-lock counter is negative).
A scenario that trips one because of a known engine bug says so rather than skipping it
silently: `expect: {invariants: {skip: [thread_counts]}}` with a comment naming the bug,
`invariants: {xfail: reason}`, or `invariants: false` to disable all of them. They also work
mid-scenario as `assert: {invariants: {}}`.

**Quiescence** is signalled. The harness launches the engine with `WORKER_STATE_EVENTS=1`,
which makes it write `{"type":"worker-state", ...}` lines to stdout, each after flushing its
log and buffered deltas (`DeltaStream::emitWorkerState`): the background worker before every
sleep, the foreground worker on entering and leaving IDLE, and the main thread once a stdin
command is handled. The engine is quiescent when it has handled every command the harness
sent, the background is asleep after a pass that started after the latest `wake-workers`, the
foreground is in IDLE since the latest command that interrupted it, and every Folder's `localStatus.busy` is false
with `syncedMinUID <= 1`. A wait for it typically returns within 50 ms of the engine going
idle. A worker asleep after a retryable error (a dropped connection, `NO` to LIST) would
retry in 120 s; the wait sends `wake-workers` instead, as the client does when it comes back
online, and notes it in the report. The ab/ baselines predate the events and are still judged
by inference from the log (`Sync loop complete.` older than a 2 s settle window, last
foreground command `IDLE`, no recent deltas), which costs ~3 s per wait.

**The oracle.** `harness/db.py` is the only code that knows the engine's schema. It turns
`Message.remoteFolderId/remoteUID` (or `MessageFolder` rows, once they exist) into
`{folder: {uid: Placement}}`, and `Server.truth()` reads the same shape back from the server
over IMAP. Everything else compares those two, which is what lets the scenarios survive the
placements refactor: only `placements_from_db` changes.

## The fake server, and keeping it honest

`fakeimap/` is a stateful IMAP4rev1 server with CONDSTORE, QRESYNC, IDLE, UIDPLUS, MOVE,
ENABLE, ID, NAMESPACE, SPECIAL-USE, STARTTLS and the Gmail extensions (plus a small SMTP
server), driven either in-process (the
harness calls `store.expunge(...)` and the notifications flow to connected sessions exactly
as they would from another client) or at protocol hooks. Sequence numbers are per session;
a session is told about an expunge once; modseqs behave like Dovecot's.

A flaw in the fake would become a "must support" condition on the engine, so the rules are:

1. **The default personality (`dovecot`) is Dovecot 2.3.21**, and `conformance/` proves it.
   `conformance/probes.py` sends every exchange mailsync performs (session setup, LIST /
   STATUS, SELECT / EXAMINE, header and body FETCH shapes, CHANGEDSINCE with and without
   VANISHED, STORE incl. `.SILENT`, COPY / MOVE / APPEND, EXPUNGE, CREATE / RENAME / DELETE,
   what an idling session is told, and which updates arrive with `+ idling`) to both servers from identically populated state and
   diffs the normalized responses. 71 comparisons currently match exactly; a difference is a
   failing test unless it is listed in `ALLOWED_DIFFERENCES` with a reason. Run it after any
   change to `fakeimap/`.
2. **Every deviation from that baseline is a named quirk on a `Personality`** in
   `fakeimap/personalities.py`, with a citation: the PR, forum thread, RFC section or upstream
   commit that shows a real server doing it. Personalities whose exact wire format was
   reconstructed from reports rather than a captured transcript say `NEEDS-RECORDING`; a
   scenario may exercise the engine's branch for them, but their text should be replaced
   with output from a real session (`tools/record_personality.py`, to be written) before
   anything is asserted about that text.
3. **Generated messages are unique** (Message-ID, subject, date) unless a scenario asks for
   duplicates via `duplicate_of` / `server.duplicate`. The first version of this harness
   gave every mailbox `<msg{uid}@example.test>`, so INBOX's message 1 and Archive's message 1
   collapsed onto one row and flapped between folders - a fake-server artefact that looked
   exactly like a real bug.

Things learned from Dovecot while building the conformance suite, all now modelled:

- Attribute order in unsolicited/STORE FETCH responses is `UID`, `MODSEQ`, `FLAGS`; a
  `.SILENT` store still reports `MODSEQ` when CONDSTORE is enabled; a STORE that changes
  nothing reports nothing and does not bump the modseq.
- `UID FETCH ... (CHANGEDSINCE n VANISHED)` reports expunges this session has not yet been
  told about as a plain `* VANISHED`, then everything expunged since `n` as
  `VANISHED (EARLIER)` - **including on a repeat of the same request**. Dovecot does not
  remember what a session was told. (The first harness assumed the opposite.)
- The tagged OK of a command whose response carried a plain VANISHED carries
  `[HIGHESTMODSEQ n]`; after IDLE it is sent untagged.
- Several appends are reported as one `EXISTS`; `RECENT` is per session and only sent when
  the session's count changed; `EXAMINE` reports but does not claim `\Recent`.
- `CREATE a/b` creates `a` as `\Noselect`; deleting the last child deletes it again.
- IDLE notifications for a single change arrive ~0.5 s later; a burst of changes within a
  few milliseconds is reported only partly during IDLE and the rest after `DONE`. With
  maildir the default `mailbox_idle_check_interval` (30 s) is not what causes this.
- **A session's FETCH is answered from its own view.** If another session expunged messages
  since this session last synced, `UID FETCH 1:*` still returns those messages, and the
  `EXPUNGE` / `VANISHED` lines come *after* the FETCH data. `STATUS` on the selected mailbox
  is likewise stale (Dovecot marks it `[CLIENTBUG]`). mailsync's background connection keeps
  the last folder it touched selected, so a deep scan right after a deletion sees the old
  message set and only converges on the following pass (`plain-expunge-found-by-deep-scan`
  records this as an xfail). The fake models this (`probe_stale_fetch`).

## CalDAV and CardDAV

`dav: <personality>` on a `fake` server entry gives the account a DAV host, and top-level
`calendars:` / `address_books:` fill it, as `mailboxes:` does for IMAP:

```yaml
servers:
  - {fake: dovecot, dav: radicale}
  - {fake: dovecot, dav: without-sync-collection}
env: {CALENDAR_SYNC_NOW: 1791936000}   # pins the sync window, so events keep fixed dates
calendars:
  work:                                # its path segment: /test/work/
    name: Work                         # also color, description, order, read_only, components, report_delay
    events:
      planning.ics: {uid: uid-planning, summary: Planning, start: 20261020T090000Z, end: 20261020T100000Z}
address_books:
  people: {cards: {pat.vcf: {uid: uid-pat, name: Pat, email: pat@example.net}}}
```

An event or card may also be its whole iCalendar or vCard text.

`dav_url: "https://{host}/path/"` on the entry sets the account's own DAV address, which the engine
uses instead of asking the identity server; `{host}` is the fake's host and port. Any other host
name reaches the fake too, with `{port}`, if its certificate has the name
(`certificates/make_local_ca.sh`), as `split-hosts` needs. A scenario's top-level `identity:` is the
Mailspring ID the engine starts with; without one the user is signed out.

`separate_dav: {personality, username, password}` on the entry adds a DAV server of its own,
apart from the mail host, that accepts only that login. It holds the `calendars` and
`address_books`; the account gets its address as `dav_url` and the login as `dav_username` and
`dav_password` (no username: the mail username). `calendar: false` or `contacts: false`, the
client's unticked boxes, leaves those collections on `dav` and sets `dav_calendar` or
`dav_contacts`. After every such scenario the harness fails it if the mail password reached the
separate server. `dav: {server: calendar, ...}` checks the server holding the calendars, and
`server: address_book` the one holding the address books.
`path: /dav/` is entered after its host, `self_signed: true` gives it a certificate the engine
doesn't trust, and `entered_password:` puts that password in the account instead of the right one.

- **Oracle.** `calendars_match_server: {}` and `contacts_match_server: {}` compare the engine's
  rows with the server's collections, hrefs and etags, as `db_matches_server` does for mail;
  `missing: [hrefs]` names what the engine rightly leaves out. `dav: {requests, holds}` checks
  what the server was asked and what the engine wrote to it. `events`, `calendars` and
  `contacts` check the rows' contents.
- **Timing.** The first pass starts 15 s after launch and syncs contacts too; later passes come
  every 15 minutes, or every `CALENDAR_SYNC_INTERVAL` seconds, with contacts on every fifth.
  `client.sync_calendar` runs a calendar pass at once. Neither signals its end: wait with
  `wait: {expect: {calendars_match_server: {}}}`. The two kinds of pass take turns, but either
  can come first, so a scenario about what a later pass does waits for `Calendar sync pass 1,
  with contacts` first. `report_delay: n` on a calendar or address book answers every REPORT on
  it n seconds late, so a pass is still running when the other begins (`caldav-refresh-during-pass`).
- **TLS.** The engine talks to DAV hosts over https only, so `harness/tls` makes a throwaway CA
  and preloads a small library, built with `cc`, that has the engine trust it. The engine's own
  certificate checks still run, and no system trust store changes. The same port also answers
  http, as an attacker would: **every scenario with a DAV server fails if the engine makes a
  cleartext DAV request**, without listing it.
- **User-Agent.** Every scenario with a DAV server also fails if a DAV request doesn't name
  itself `Mailspring`: some hosts ban the IP of a client with no User-Agent.
- **Personalities** (`fakedav/personalities.py`) follow the rules above: `radicale` is the
  baseline, and `conformance/test_dav_conformance.py` holds it to the real Radicale, in-process,
  for each request `DAVWorker` makes; the others are named differences with a source. Extend a
  probe there before relying on new behaviour in the fake.
- Each run's `dav.log` lists every request the engine made.

Not covered yet: a sync-collection answered with an HTTP 507, 429 / 503 with Retry-After, new contacts,
the Google-only paths, percent-encoded and absolute hrefs, and real servers as kinds of their own
(Cyrus, already in `servers/`, also serves CalDAV and CardDAV).

## Server kinds

- `fake:<personality>` - `dovecot` (baseline), `plain` (no CONDSTORE/QRESYNC: the deep-scan
  branch), `proton-bridge`, `gateway-duplicate-list`, `netease-coremail`, `courier`, `outlook`,
  `icloud`, `gmail`, `yahoo` (permuted COPYUID), `cyrus-vanished` (Dovecot plus Cyrus's
  VANISHED clipped at `*`, cyrus-imapd #6071), `yahoo-messagelimit` (enforces
  MESSAGELIMIT=50 on UID FETCH, RFC 9738), `inbox-only` (no SPECIAL-USE, only INBOX
  configured: roles by name), `hmailserver` (STATUS reports UIDNEXT 0).
  `fake:dovecot-without-condstore-qresync` style names strip capabilities.
  Hostname-gated engine behaviour (iCloud, Outlook) needs the account's `imap_host` to
  resolve to 127.0.0.1; a scenario declares `{fake: icloud, imap_host: imap.mail.me.com}`
  and is skipped with instructions unless `/etc/hosts` maps it.
- `dovecot:<profile>` - `qresync`, `plain` (capability override, as the #140 control run),
  `no-move` (`plain` without MOVE: COPY + `\\Deleted` + expunge),
  `proton-like` (plain + `\All` "All Mail"), `tls` (self-signed, implicit TLS), `sdbox`.
- `cyrus:<profile>` - Cyrus IMAP 3.6.1 (Debian bookworm's `cyrus-imapd`, `servers/cyrus/`),
  the server Fastmail runs: its own CONDSTORE/QRESYNC, MOVE/COPYUID and SPECIAL-USE, and
  `expunge_mode: delayed` as Fastmail configures it (invisible over IMAP: expunged messages
  never reappear). Profiles: `fastmail` (default: NAMESPACE `(("" "/"))`, i.e.
  `altnamespace` + `unixhierarchysep`, folders at the top level, as a live Fastmail account
  shows), `default-ns` (Debian's out-of-the-box `INBOX.`-rooted folders with `.`; no major
  provider is known to use it, so only four scenarios list it), `plain` (`fastmail` with
  `suppress_capabilities: CONDSTORE QRESYNC`), `no-move` (`fastmail` with
  `suppress_capabilities: MOVE`). One container per run (~3 s); the image is
  built on first use and re-tagged whenever `servers/cyrus/` changes. Docker only.
  - **Namespace.** Scenarios keep their flat names. Under `default-ns` the adapter maps
    `Archive` to `INBOX.Archive` for every server operation, and `Server.scenario_name`
    maps LIST output and the engine's `Folder.path` back (`ScenarioRun._named`), so
    expectations, `counts`, task folders and reports read the same on every server kind
    while the engine sees the real `INBOX.` paths. Both mappings are the identity elsewhere.
  - **UID space** uses Cyrus's tools in the container: `set_uidvalidity` drops the
    mailbox's `cyrus.index` and `reconstruct`s it (a fresh time-based UIDVALIDITY, UIDs
    kept, flags restored over IMAP; the requested value is ignored), then drops every
    connection as Dovecot's `mailbox update` does - a session that had the mailbox selected
    otherwise answers `NO Mailbox does not exist` to everything until it re-SELECTs;
    `set_uidnext` puts a message file `<n-1>.` in the spool, `reconstruct -f`, and
    expunges it; `drop_connections` SIGTERMs every `imapd`, which closes the socket
    without a `BYE`.
  - `server.log` is Cyrus's per-user telemetry log: every session's full protocol
    transcript, the engine's and the harness's own, one `===== imap-<pid>` block each.
  - The Dovecot-only `proton-like` profile has no Cyrus counterpart (Cyrus has no `\All`
    mailbox short of an exotic config), so `proton-all-mail-duplicates` does not list it.

## Scenarios

Every scenario that lists a Dovecot profile also lists `cyrus:fastmail` (`cyrus:plain` where
it lists `dovecot:plain`), except `proton-all-mail-duplicates`; four also list
`cyrus:default-ns`.

| scenario | protects | servers |
|---|---|---|
| baseline-initial-sync | ingestion, flags, threads, attachments, no churn | all |
| attachment-filenames-rfc2231 | attachment names in RFC 2231 parameters, raw UTF-8 and encoded words | fake |
| condstore-initial-sync-large | #140 chunked walk on QRESYNC (2500 msgs) | fake, dovecot |
| sparse-uid-space | #140 review: UIDNEXT 20001 with 1100 msgs; 4500 over a hole | fake, dovecot |
| qresync-bulk-expunge-during-idle | #141 wide VANISHED during IDLE | fake, dovecot |
| qresync-wide-vanished-range | #141 bounded-range query, ghost at range end | fake, dovecot |
| qresync-two-expunges-during-idle | #141 second VANISHED line | fake, dovecot |
| qresync-vanished-during-body-fetch | #141 VANISHED on a non-IDLE command | fake |
| plain-expunge-found-by-deep-scan | deep-scan deletion detection | fake, dovecot |
| remote-move-to-archive | move followed once, no unpersist | fake, dovecot |
| remote-flag-changes | flags via IDLE and CHANGEDSINCE | fake, dovecot |
| new-mail-during-idle | EXISTS during IDLE, folders nobody idles on | fake, dovecot |
| self-addressed-inbox-and-sent | placements: same bytes in INBOX and Sent | fake, dovecot |
| o365-duplicate-sent-copies | placements: identical copies at adjacent UIDs | fake, dovecot |
| proton-all-mail-duplicates | #137 `\All` skip | fake, dovecot |
| gateway-duplicate-list-entries | #139 duplicate LIST lines | fake |
| netease-coremail-id-before-select | #121 ID before SELECT (Coremail greeting), STATUS without UIDNEXT | fake |
| uidvalidity-change | UIDVALIDITY remap | fake, dovecot |
| two-folders-identical-messages | #140 non-converging gap scan must settle | fake, dovecot |
| client-task-move | ChangeFolder/Starred/Unread tasks | fake, dovecot |
| client-task-trash-and-expunge | Trash + ExpungeAllInFolder | fake, dovecot |
| connection-dropped-during-idle | reconnect after the server drops connections | fake, dovecot |
| connection-dropped-during-command | a connection closed without BYE mid-command reads as offline, and the retry reconnects | fake, dovecot, cyrus |
| send-draft | SendDraftTask over SMTP, Sent copy, self-addressed delivery | fake (+smtp) |
| gmail-labels | All Mail + X-GM-LABELS views, webmail archive/label/star, trash task | fake |
| remote-move-destination-scanned-first | placements: move seen "present in B" before "gone from A"; never deleted/re-created | fake ×2, dovecot |
| trash-message-with-two-placements | placements: trash from Inbox takes the Sent copy too; a plain archive does not | fake ×2, dovecot |
| folder-deleted-with-copies-elsewhere | a folder deleted by another client or DestroyCategoryTask: its only-copies removed, copies elsewhere kept | fake, dovecot, cyrus |
| destroy-folder-with-children | DestroyCategoryTask deletes the children LIST shows deepest first (Cyrus refuses the parent, Dovecot keeps the children), not Workshop; refuses when a child holds a role | fake, dovecot, cyrus ×2 |
| destroy-folder-with-children-retried | a child's DELETE refused midway; deleting again finishes the subtree | fake |
| flag-change-on-second-placement | placements: per-placement flags on the Sent copy of a self-addressed message | fake ×2, dovecot |
| gmail-send-and-labels | Gmail: no Sent APPEND on send, one All Mail placement; ChangeLabelsTask keeps one placement | fake |
| migration-from-pre-placements-db | V10 migration of an 0df7864 database + a DB caught mid-sweep | fake, dovecot |
| heavy-fetch-truncation-backlog | #140 1024-header truncation and draining-backlog back-off | fake, dovecot |
| modseq-truncation | CHANGEDSINCE gap > MODSEQ_TRUNCATION_THRESHOLD bounds the request to the newest UIDs | fake, dovecot |
| modseq-truncation-without-qresync | Gmail (CONDSTORE, no QRESYNC): the deep scan records the HIGHESTMODSEQ a limited request left behind, so the next IDLE wake is not limited again (#208) | fake |
| mid-pass-foreground-tombstone | foreground VANISHED while the background's stale FETCH of INBOX is in flight; no resurrection | fake ×2 |
| trash-two-placements-without-uidplus | trash of INBOX+Sent copies without COPYUID (dest-fetch fallback) | fake |
| undo-move-restores-placements | sourceFolderIds move of one copy, and trash of an unread and a read copy, each undone via restorePlacements to the copy's own folder | fake ×2, dovecot ×2 |
| undo-before-remote-phase | undo queued while the move's MOVE is held: the undo's marker survives the move's commit | fake ×2, dovecot |
| move-into-folder-holding-a-copy | move into a folder that already holds a copy leaves two there; undo returns the added one | fake ×2, dovecot |
| mark-read-fans-out-to-all-placements | ChangeUnreadTask by threadIds hits every placement | fake ×2, dovecot |
| uidvalidity-change-large-mailbox | #140 truncated UIDVALIDITY rebuild re-loops (2 500 msgs) | fake ×2 |
| synced-draft-destroy (+ -courier) | DestroyDraftTask on a server-synced draft and a local UID-0 draft | fake ×2, dovecot |
| remote-move-while-task-in-flight | another client moves a message's only copy while a star task holds its syncedAt lock; the new copy is recorded, no unpersist | fake ×2, dovecot |
| move-rejected-by-server | MOVE answered NO [OVERQUOTA]: the copy shows in INBOX again and the syncedAt lock is released | fake ×2 |
| orphan-sweep-with-unreadable-folder | a folder whose STATUS always fails delays the orphan sweep by ORPHAN_SWEEP_MAX_WAIT instead of disabling it | fake |
| orphan-sweep-waits-for-initial-walk | an initial walk that moves down every pass holds the orphan sweep past ORPHAN_SWEEP_MAX_WAIT | fake |
| rules-ready-incoming | rulesReady once per incoming message, on its body delta; Junk never, until moved to INBOX; Sent never; archive and back does not repeat it | fake ×2, dovecot, cyrus |
| rules-ready-self-addressed-send | nothing for mail sent to others; self-addressed mail gets it when the INBOX copy arrives, after a held delivery | fake ×2, dovecot, cyrus (+smtp) |
| rules-ready-inbox-copy-first | INBOX copy recorded before the send path stores the body; the flag survives a coalesced metadata save | fake ×2 (+smtp) |
| rules-ready-across-restart | engine restarted between the Sent copy and the INBOX copy: still exactly one | fake, dovecot, cyrus (+smtp) |
| rules-ready-pre-upgrade-messages | messages ingested by the pre-rulesReady build never get it | fake, dovecot, cyrus (starts on `ab/mailsync-a83cc9a`) |
| rules-ready-gmail | Gmail: \\Inbox mail once, \\Sent-only never, a sent message once when filed under \\Inbox | fake |
| sent-copy-saved-late | Exchange files its Sent copy 6.5 s after SMTP: the late copy is removed and the next send waits for it | fake (+smtp) |
| sent-copy-multisend | tracked send: one server copy per recipient, all deleted, one untracked copy kept | fake (+smtp) |
| sent-copy-cleanup-store-refused | a late copy whose delete is refused keeps its placement and is removed on the next pass (CONDSTORE) | fake (+smtp) |
| sent-copy-multisend-late | as above with the per-recipient copies filed after the engine stopped waiting | fake (+smtp) |
| move-without-move-keeps-other-deleted | no-MOVE fallback expunges only the moved UID; another client's `\\Deleted` message survives | fake, dovecot, cyrus |
| move-without-move-connection-drop | connection lost after the server ran UID EXPUNGE: no plain EXPUNGE on reconnect | fake |
| folder-roles-by-localized-name | roles by name without SPECIAL-USE: modified UTF-7 names, Borradores, `\\Archive` | fake |
| status-uidnext-zero-new-mail | STATUS UIDNEXT 0 (hMailServer): new mail found from the message count on the next pass | fake |
| list-refused-transiently | O365 `NO Server Unavailable` to LIST: offline and retried, not a crash | fake |
| contacts-from-sent-mail | found-in-mail contacts: junk display names stored as "", quotes stripped, a later real name fills a blank one and reaches ContactSearch | fake, dovecot |
| migration-v13-repairs-contacts | V13 repairs junk mail-contact names and CardDAV rows (grouped `item1.EMAIL`, empty FN) from the stored vCard | fake (starts on `ab/mailsync-f7b0239`) |
| contacts-from-received-mail | found-in-mail contacts from the From/To/Cc of received mail too, scored 10 per sent message and 1 per received one; none from Junk, Trash, a draft or a 26-recipient mass mail | fake, dovecot |
| migration-v16-recounts-contacts | V16 rescores every mail contact from every message, keeping names and the hidden flag | fake (starts on `ab/mailsync-5b8f6bd`) |
| search-index-long-body | the first SEARCH_BODY_MAX_LENGTH characters of a long body are searchable, the rest not | fake |
| search-index-legacy-length | text indexed at 5 000 characters is extended in place when the body is fetched again | fake |
| search-index-body-fetched-again | a body fetched again (need-bodies, moved into INBOX) is indexed once | fake ×2, dovecot |
| body-fetch-connection-dropped | a connection lost mid-batch releases the body fetches not yet attempted | fake |
| body-fetch-interrupted-by-quit | a quit (SIGTERM) mid-batch: the next launch releases the body fetches not yet attempted | fake ×2 |
| dav-discovery-stays-on-tls | CalDAV and CardDAV discovery over https alone, whatever .well-known answers; http:// redirects ignored | fake +dav ×4 |
| dav-discovery-tls-refused | discovery with no TLS answer waits for the next pass instead of trying http | fake +dav |
| caldav-initial-sync | calendar metadata, one-off / all-day / recurring events with an exception, the sync window, task lists left out | fake +dav ×2 |
| caldav-remote-changes | events and calendars added, edited and deleted by another client; an unchanged calendar is skipped | fake +dav ×2 |
| caldav-sync-token-expired | a refused sync-token restarts the sync without one | fake +dav |
| caldav-event-write | create, edit, delete, and an edit refused with 412 takes the server's copy | fake +dav |
| caldav-calendar-lists-itself | a sync-collection that lists the calendar itself, and a multiget naming it answered 30 s late (iCloud): a first sync and later events, in every calendar, arrive without the wait | fake +dav ×2 |
| carddav-address-book-lists-itself | a sync-collection that lists the address book itself, and a 400 to a multiget naming it (iCloud): every card still stored | fake +dav ×2 |
| carddav-sync-collection-in-pages | a sync-collection cut after two cards and marked with a 507 for the address book: the engine asks for the rest | fake +dav ×2 |
| caldav-configured-url | a CalDAV URL with a path in the account's settings is the service root; .well-known isn't asked | fake +dav |
| caldav-configured-host | a bare host in the account's settings goes through https and .well-known | fake +dav |
| caldav-proxy-mount | a server whose hrefs leave out the path it is mounted at: sync, create, edit, conflict and delete | fake +dav |
| caldav-separate-login | a calendar server with its own username and password: discovery, sync, create and delete use it; contacts keep the mail login | fake +dav ×2 |
| caldav-separate-password | a calendar password without a username goes with the mail username | fake +dav ×2 |
| caldav-server-changed | clearing the calendar settings moves the calendars to the server discovery names; the old server's calendars and events go, contacts stay | fake +dav ×2 |
| caldav-login-changed | a new calendar username on the same server removes the first account's calendars and events | fake +dav ×2 |
| caldav-discovery-finds-nothing | discovery that finds no calendar server, or a DAV root that answers 404, removes nothing while the settings are unchanged | fake +dav |
| caldav-write-after-settings-change | an event edited after the settings change, before the first pass: its worker removes the previous server's calendars and refuses the edit (`calendar-server-changed`) | fake +dav ×2 |
| caldav-settings-not-remembered | an account synced before calendar settings were remembered keeps its calendars | fake +dav |
| caldav-connect-check, carddav-connect-check (+ -login-refused, -self-signed, -not-found; caldav: -not-for-calendars) | `--mode test` checks the entered server for each service set to use it, before SMTP sends its test email: passes, or fails for that service (SMTP not tried) with `ErrorAuthentication`, its own certificate error, or its own not-found error when the other one is there | fake +smtp +dav |
| dav-connect-check-not-found | neither service is found: one error for the server, also when it answers 403, 501 or a web page, or the address is http:// | fake +smtp +dav ×5 |
| dav-connect-check-refused-after-not-found | a refused login for one service is reported over the other not being found | fake +smtp +dav |
| dav-connect-check-stale-mailspring-id | the lookup for the other service's host goes without the Mailspring ID, whose refusal would read as the DAV server's | fake +smtp +dav |
| caldav-server-login-refused | a mistyped calendar password (401) removes nothing and stops only calendar sync, whose passes and refreshes don't try it again; contacts go on; the right one resumes sync | fake +dav ×2 |
| caldav-refresh-login-refused | a refresh before the first pass gets the 401: it marks the login refused, so later refreshes and the pass skip calendars; contacts go on | fake +dav ×2 |
| caldav-discovered-login-refused | the mail host's DAV server refuses the mail login: calendar and contact sync both stop, and nothing is removed | fake +dav |
| caldav-refresh-during-pass | a refresh and the periodic pass take turns, so neither inserts a calendar the other just did | fake +dav |
| caldav-server-not-for-calendars, carddav-server-not-for-contacts | the entered server is no longer used for a service: what it held goes, and the mail host is asked with the mail login | fake +dav ×2 |
| carddav-separate-login | calendars and contacts on a server of their own, with its own login, neither looked for on the mail host | fake +dav ×2 |
| carddav-contact-write | a contact edited and deleted, also behind a proxy whose path the server's hrefs leave out | fake +dav ×2 |
| carddav-server-changed | clearing the settings removes the previous server's address book, which would go on syncing with the mail password | fake +dav ×2 |
| carddav-write-after-settings-change, carddav-delete-after-settings-change | a contact edited or deleted after the settings change, before the first pass: refused (`contacts-server-changed`), and changes to its group fail too | fake +dav ×2 |
| carddav-server-login-refused | a mistyped password (401) for the contacts' server removes nothing and stops only contact sync; calendars go on; the right one resumes it | fake +dav ×2 |
| carddav-address-book-saved-without-scheme | an address book saved without https://, as versions through 2.0.2 did, is still the same one after an update | fake +dav |
| carddav-group-contact-missing | renaming a group whose contact is gone fails instead of crashing | fake +dav |
| dav-configured-url-no-well-known | a server that names its DAV root nowhere: the entered address serves both services, also without its last slash | fake +dav ×2 |
| dav-configured-url-of-calendars | the entered address is the calendars' alone (Synology): contacts are found through .well-known | fake +dav |
| dav-configured-url-not-found | the entered address is a 404, a redirect or a web page, but .well-known names the DAV root | fake +dav ×3 |
| dav-configured-url-split-hosts | calendars and contacts on two hosts (iCloud, Fastmail): the identity server, asked about the domain alone, names the other | fake +dav |
| dav-configured-url-other-domain | the login isn't sent to a host the identity server names outside the entered server's domain | fake +dav |
| dav-configured-url-web-page-for-now | a server that answers everything with a web page is asked again on later passes | fake +dav |
| dav-same-login-entered | entering the login a blank one stood for removes nothing | fake +dav |
| idle-update-pending-at-start | an expunge pending when the foreground sends IDLE arrives with `+ idling` and is acted on at once | fake ×2 |
| status-before-idle-refused (+ -plain) | STATUS before IDLE answered NO on the foreground: counters of the zeroed status not stored, IDLE still reached, new mail via the background pass (c11ac48) | fake ×2 |
| status-before-idle-connection-dropped | foreground connection closed at the STATUS before IDLE: offline, reconnect, the mail that woke it is fetched (c11ac48) | fake ×2 |
| thread-task-message-joins-mid-task | a reply filed into a thread while the thread's star task's STORE is held: `_suc` never below 0, server flags on it still followed after its next task (2399b4b) | fake ×2 |

Known engine failures are marked `xfail` in the scenario with the reason; `pytest -rxX`
lists them and an `XPASS` line means the marker can be removed. Each open one gets a write-up
in `docs/tasks/` (symptom, failing scenario, how it was found, likely cause, definition of
done) that is deleted when the fix lands. As of 2026-09-22 there are none: the suite found
five engine bugs on 2026-09-19/20 (two VANISHED-accumulator segfaults, the `\\All` mailbox
never clearing `busy`, and two consequences of Dovecot's stale per-connection view) and all
five were fixed within two days (`6c1395e`, `4c25380`, `c5619a8`, `5080fb2`). The invariants
found a sixth on 2026-09-22, both workers applying one server change's thread delta to a
message loaded outside the transaction, fixed the same day.
Bringing up the Cyrus server kind on 2026-09-24 found one latent weakness with no failing
scenario: `docs/tasks/cyrus-stale-selected-mailbox.md` (a connection whose selected mailbox
was replaced keeps getting `NO` and never re-SELECTs; theoretical on Fastmail).

Scenario timing rule: after a server-side change on a QRESYNC server, wait for the engine to
receive it (`wait: {log: "recv \\* VANISHED"}`) before forcing a pass; Dovecot delivers
IDLE notifications ~0.5 s after the change and a `wake-workers` that interrupts IDLE first
defers the notification to the next cycle.

## Live Cyrus server

`tools/cyrus_server.py` runs the harness's Cyrus image as a long-lived container
(`mailsync-cyrus-live`) with a persistent test account, for pointing the Mailspring client
at by hand:

```bash
python3 test/tools/cyrus_server.py start     # create + seed on first run, else resume
python3 test/tools/cyrus_server.py status    # ports, credentials, LIST as the server shows it
python3 test/tools/cyrus_server.py stop      # stop, keeping the mail; `rm` deletes it
```

It uses the `fastmail` profile. The first `start` creates INBOX, `Sent`, `Drafts`, `Trash`,
`Archive` and `Junk` (SPECIAL-USE, top level, `/` separator) and seeds 20 messages: 14 in INBOX (5 unread,
2 flagged), 3 in Archive, and 3 self-addressed ones with a copy in both INBOX and Sent.
`start` also runs the harness's SMTP sink (`fakeimap/smtp.py`) as a detached process,
because Mailspring's account setup verifies SMTP; mail to `test@example.test` is delivered
into the Cyrus INBOX over IMAP, as Fastmail delivers self-addressed mail, and everything
else is accepted and dropped. Its log is `runs/cyrus-live/smtp.log`.

In Mailspring choose "IMAP / SMTP Setup" and enter:

| | |
|---|---|
| email | `test@example.test` |
| IMAP server / port / security | `127.0.0.1` / `1143` / none (allow insecure) |
| IMAP username / password | `test` / `pass` |
| SMTP server / port / security | `127.0.0.1` / `1025` / none (allow insecure) |
| SMTP username / password | `test` / `pass` |

The Cyrus admin is `cyrus` / `admin` (e.g. to `SETACL` or create other users over IMAP), and
`docker exec -u cyrus mailsync-cyrus-live /usr/lib/cyrus/bin/<tool>` reaches `reconstruct`,
`mbpath`, `cyr_expire` and friends. `--imap-port` / `--smtp-port` change the ports.

## Stopgaps and next steps

- **Scan intervals.** `DEEP_SCAN_INTERVAL` (10 min), `SHALLOW_SCAN_INTERVAL`, the CONDSTORE gap
  scan (24 h) and the 120 s worker sleep are compile-time constants. `sync: pass` covers the
  sleep via `wake-workers`; `force_scans` covers the rest by zeroing `lastDeep`/`lastShallow`
  in `Folder.localStatus` (a write to a database the engine owns - safe in practice because
  `syncNow` re-reads folders each pass, but a hack). Environment-variable overrides in the
  engine will replace it.
- **Gmail.** `fakeimap.store.GmailStore` models INBOX / Sent Mail / Starred / Important /
  Drafts / user labels as views of `[Gmail]/All Mail` with per-view UIDs, label changes as
  EXISTS/EXPUNGE in the affected views, deletion-from-a-view as label removal, deletion from
  All Mail as a move to Trash, and `X-GM-LABELS` excluding the selected view's own label.
  Labels are sent as quoted astrings (`"\\Inbox"`), which is what libetpan parses; the
  exact quoting Gmail uses is NEEDS-RECORDING. Unsolicited FETCH responses include
  `X-GM-LABELS`, which real Gmail may not do (also NEEDS-RECORDING).
- **SMTP.** `fakeimap/smtp.py` (AUTH PLAIN/LOGIN, optional Postfix-style HELO rejection,
  delivery of self-addressed mail back into INBOX) is enabled per server spec with
  `{fake: dovecot, smtp: true}`, and on Dovecot and Cyrus the same way, where it delivers by
  APPENDing to INBOX over IMAP; the EHLO fallback (#135) has no scenario yet.
  `smtp_auth_response: "535 5.7.139 ..."` answers every AUTH with that line, as Exchange
  Online does with SMTP AUTH disabled (`o365-smtp-auth-disabled`).
  `{fake: gmail, smtp: true, smtp_sent_copy: "[Gmail]/Sent Mail"}` also files every submitted
  message under the named mailbox, as Gmail's submission service saves sent mail under `\Sent`
  by itself - the copy the engine's send path looks for before it APPENDs its own
  (`gmail-send-and-labels`). `smtp_sent_copy_delay: s` files it that long after the 250, as
  Exchange Online does (`sent-copy-*`).
- **Microsoft Graph.** `fakeimap/graph.py` is the Microsoft token endpoint plus the Graph
  calls the send path makes: a draft from base64 MIME, attachments (one POST, or an upload
  session in 320 KiB-multiple chunks without an Authorization header), `/send`, reading the
  draft by its immutable id, Sent Items, and DELETE; requests over 4 MB get 413. `{fake:
  outlook, graph: true}` turns the account into an `office365` OAuth account (`outlook`, as
  Outlook.com, with `graph_provider: outlook`) whose IMAP (and SMTP) accept the fake's mail
  tokens and, unless `graph_send: false`, sends through Graph. Each sent message's copy is
  appended to `graph_sent_copy` (default `Sent Items`) after `graph_sent_copy_delay` seconds;
  `graph_consented: false` refuses Graph mail scopes with AADSTS65001, as for an account
  authorized before Mail.Send was requested, and `graph_consent_refusals: n` refuses only the
  first n, as while a fresh consent replicates, and `graph_drop_token: true` closes the
  connection on them unanswered, as when offline; `graph_aliases: [address]` are the addresses
  besides the account's own it may send as - a MIME draft from any other address is rewritten
  to the account's, as Exchange does, and /send refuses a From outside them with
  ErrorSendAsDenied; `graph_failures: [{route, method, status, code, message, times,
  retry_after, after, drop}]` injects errors, after carrying out the write with `after: true`
  and as a connection closed unanswered with `drop: true` (`graph-send-*`,
  `graph-contacts-write-lost`). `/me/calendars` lists `graph_calendars:
  [Graph calendar resources]`, `graph_calendars_page_size` to a page (`graph_calendars_delay`
  seconds late each), and each calendar's events come from `graph_events: {calendar id:
  [events in their own zone]}` (`graph_events_page_size` to a page; `graph_generated_events:
  n` adds n one-off events to the first calendar), listed in UTC and read back in the zone
  asked for, one at a time or 20 per `$batch`; the calendar scopes take their own token,
  refused only with `graph_calendars_consented: false`, and `graph_shared_mailbox_owner:
  address` makes the account a shared mailbox signed in as that address (`graph-calendars-*`,
  `graph-calendar-events*`). Events are written through their calendar: POST (deduplicated on
  `transactionId`), PATCH, DELETE, and a guest's `/accept`, `/tentativelyAccept` (which set its
  `responseStatus`) and `/decline` (which removes it) of an event or an occurrence, whose ids
  come from `/instances` (daily and weekly series); a PATCH to a series' times drops its
  exceptions and cancellations. A calendar is writable (`canEdit`) and an event the mailbox's own
  (`isOrganizer`) unless the fixture says otherwise (`graph-calendar-event-*`,
  `graph-calendar-invitations`, `graph-calendar-rsvp*`). Contacts live in the default folder and
  `graph_contact_folders: [{id, displayName}]` inside it, seeded with `graph_contacts: [Graph
  contact resources, `parentFolderId` for another folder]` and read through per-folder delta
  rounds (`Prefer: odata.maxpagesize`, capped by `graph_contacts_page_size`); POST, PATCH and
  DELETE write them, with Graph's 3-email and 2-phone limits, its 500 on a null address, and
  its composed displayName; the contacts scope takes its own token, refused with
  `graph_contacts_consented: false`. Steps `server.graph_contact` / `graph_contact_delete` /
  `graph_contact_folders` / `graph_contacts_expire_delta` stand in for another client, and
  `client.task` takes `contact_of: <Graph id>` (with `info_set`) or `contacts_of` for that
  row as the client sends it (`graph-contacts*`). It also answers the identity server's DAV host lookup as
  production does for a Microsoft account, sending CardDAV discovery to an Outlook on the web
  page that answers 401. The engine reaches it through `MS_GRAPH_URL`, `MS_OAUTH_TOKEN_URL`
  and `IDENTITY_SERVER`, which the server adds to the engine's environment
  (`Server.engine_env`). A draft attachment written as `{filename, bytes, contentType,
  contentId}` is created on disk where the engine looks for it.
- **Recording real providers.** `tools/record_personality.py HOST PORT USER --name NAME`
  captures greeting, capabilities, NAMESPACE, ID, LIST, STATUS/SELECT and FETCH shapes from a
  real account (no message content) into `fakeimap/recordings/`; use it to replace every
  `NEEDS-RECORDING` personality field with the real text.
- **Live accounts.** `Server.truth()` works against any IMAP server, so a pre-merge smoke
  against real accounts (run N passes, assert `stable`) needs only credentials plumbing.
