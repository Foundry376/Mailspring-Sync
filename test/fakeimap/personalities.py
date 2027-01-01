"""
Server personalities: the capability set, greeting, folder layout and named quirks of a
real IMAP server family.

Every personality carries a `source` and every quirk a citation. The baseline is
`dovecot`, whose behaviour test/conformance/ checks against a real Dovecot container; the
others differ from it only in the listed, sourced ways. Fields marked NEEDS-RECORDING are
best-effort reconstructions from bug reports rather than captured transcripts and should
be replaced with output from test/tools/record_personality.py before a scenario relies on
their exact text.
"""
from dataclasses import dataclass, field

# Dovecot 2.3 advertises a short list before login and the full list after (LOGIN's
# tagged OK carries the post-login set). mailcore reads both.
DOVECOT_PREAUTH = "IMAP4rev1 SASL-IR LOGIN-REFERRALS ID ENABLE IDLE LITERAL+ AUTH=PLAIN AUTH=LOGIN"
DOVECOT_POSTAUTH = (
    "IMAP4rev1 SASL-IR LOGIN-REFERRALS ID ENABLE IDLE SORT SORT=DISPLAY THREAD=REFERENCES "
    "THREAD=REFS THREAD=ORDEREDSUBJECT MULTIAPPEND URL-PARTIAL CATENATE UNSELECT CHILDREN "
    "NAMESPACE UIDPLUS LIST-EXTENDED I18NLEVEL=1 CONDSTORE QRESYNC ESEARCH ESORT SEARCHRES "
    "WITHIN CONTEXT=SEARCH LIST-STATUS BINARY MOVE SNIPPET=FUZZY PREVIEW=FUZZY PREVIEW "
    "STATUS=SIZE SAVEDATE LITERAL+ NOTIFY SPECIAL-USE"
)

STANDARD_MAILBOXES = [
    ("INBOX", []),
    ("Drafts", ["\\Drafts"]),
    ("Sent", ["\\Sent"]),
    ("Junk", ["\\Junk"]),
    ("Trash", ["\\Trash"]),
    ("Archive", ["\\Archive"]),
]


@dataclass
class Personality:
    name: str
    description: str
    source: str
    preauth_capabilities: str
    postauth_capabilities: str
    greeting: str = "Dovecot ready."
    login_ok_text: str = "Logged in"
    delimiter: str = "/"
    namespace: str = '(("" "/")) NIL NIL'
    id_response: str = '("name" "Dovecot")'
    mailboxes: list = field(default_factory=lambda: list(STANDARD_MAILBOXES))
    # LIST includes SPECIAL-USE attributes without RETURN (SPECIAL-USE); Dovecot does.
    list_special_use: bool = True
    quirks: dict = field(default_factory=dict)   # quirk name -> citation
    gmail: bool = False

    def has(self, quirk: str) -> bool:
        return quirk in self.quirks

    def capability_set(self, authenticated: bool) -> set:
        caps = self.postauth_capabilities if authenticated else self.preauth_capabilities
        return set(caps.split())

    def without(self, *caps: str) -> "Personality":
        """A copy with capabilities removed, e.g. without("CONDSTORE", "QRESYNC") for the
        control run that forces the deep-scan branch."""
        drop = set(caps)
        p = Personality(**self.__dict__)
        p.preauth_capabilities = " ".join(c for c in self.preauth_capabilities.split() if c not in drop)
        p.postauth_capabilities = " ".join(c for c in self.postauth_capabilities.split() if c not in drop)
        p.name = f"{self.name}-without-{'-'.join(sorted(drop)).lower()}"
        return p


PERSONALITIES = {}


def _register(p: Personality) -> Personality:
    PERSONALITIES[p.name] = p
    return p


def personality(name: str) -> Personality:
    if name in PERSONALITIES:
        return PERSONALITIES[name]
    # "dovecot-without-condstore-qresync" style names
    base, _, rest = name.partition("-without-")
    if rest and base in PERSONALITIES:
        return PERSONALITIES[base].without(*[c.upper() for c in rest.split("-")])
    raise KeyError(f"unknown personality {name!r}; known: {sorted(PERSONALITIES)}")


dovecot = _register(Personality(
    name="dovecot",
    description="Dovecot 2.3 with CONDSTORE+QRESYNC, SPECIAL-USE folders. The baseline; "
                "also representative of Fastmail-style hosts built on Dovecot (mailcow, Migadu, Dreamhost).",
    source="Verified against dovecot/dovecot:2.3.21 by test/conformance/",
    preauth_capabilities=DOVECOT_PREAUTH,
    postauth_capabilities=DOVECOT_POSTAUTH,
))

plain = _register(Personality(
    name="plain",
    description="IMAP4rev1 + IDLE + UIDPLUS + MOVE + SPECIAL-USE, no CONDSTORE/QRESYNC. Forces "
                "SyncWorker's deep/shallow-scan branch. Equivalent to Dovecot with imap_capability "
                "overridden, which is how the #140 control run was made.",
    source="Mailspring-Sync PR #140 (control run)",
    preauth_capabilities=DOVECOT_PREAUTH,
    postauth_capabilities=dovecot.without("CONDSTORE", "QRESYNC").postauth_capabilities,
))

proton_bridge = _register(Personality(
    name="proton-bridge",
    description="ProtonMail Bridge: no CONDSTORE/QRESYNC, an \\All 'All Mail' mailbox holding a "
                "second copy of every message, Folders/ and Labels/ containers. NEEDS-RECORDING for "
                "the exact capability string; the folder layout is from user reports.",
    source="Mailspring-Sync PR #137 (Dovecot configured like Bridge); Mailspring-Sync ab5db28; "
           "community.getmailspring.com ProtonMail threads",
    preauth_capabilities="IMAP4rev1 LITERAL+ ID IDLE UNSELECT AUTH=PLAIN",
    postauth_capabilities="IMAP4rev1 LITERAL+ ID IDLE UNSELECT UIDPLUS MOVE CHILDREN NAMESPACE",
    greeting="Proton Mail Bridge ready.",
    id_response='("name" "Proton Mail Bridge")',
    mailboxes=[
        ("INBOX", []),
        ("All Mail", ["\\All"]),
        ("Archive", ["\\Archive"]),
        ("Sent", ["\\Sent"]),
        ("Drafts", ["\\Drafts"]),
        ("Spam", ["\\Junk"]),
        ("Trash", ["\\Trash"]),
        ("Folders", ["\\Noselect"]),
        ("Folders/Receipts", []),
        ("Labels", ["\\Noselect"]),
        ("Labels/Work", []),
    ],
    quirks={
        "all-mail-duplicates": "Every message in a folder is also in All Mail (PR #137)",
        "labels-duplicate": "A labelled message is in its folder and under Labels/<name> (forum reports)",
    },
))

gateway_duplicate_list = _register(Personality(
    name="gateway-duplicate-list",
    description="An IMAP gateway (DavMail, Proton Bridge, Zoho) that lists the same mailbox twice "
                "and exposes both 'INBOX' and 'Inbox'.",
    source="Mailspring-Sync PR #139",
    preauth_capabilities=DOVECOT_PREAUTH,
    postauth_capabilities=DOVECOT_POSTAUTH,
    quirks={
        "duplicate-list-lines": "LIST repeats the Sent mailbox (PR #139: DavMail, Proton Bridge, Zoho)",
        "inbox-case-variant": "LIST returns both INBOX and Inbox; mailcore folds them to one path (PR #139)",
    },
))

netease_coremail = _register(Personality(
    name="netease-coremail",
    description="NetEase (163.com / 126.com / yeah.net), the best-known Coremail deployment: SELECT is "
                "refused with 'Unsafe Login' until the client sends ID; STATUS omits UIDNEXT. The "
                "handling from PR #121 (aixia715) now keys on the Coremail greeting and on the "
                "STATUS reply, so it covers every Coremail host and needs no host alias.",
    source="Mailspring-Sync PR #121; community.getmailspring.com/t/562. Response text as widely "
           "reported by users: 'NO SELECT Unsafe Login. Please contact kefu@188.com for help'. "
           "NEEDS-RECORDING for the capability string.",
    preauth_capabilities="IMAP4rev1 XLIST SPECIAL-USE ID LITERAL+ STARTTLS XAPPLEPUSHSERVICE UIDPLUS X-CM-EXT-1",
    postauth_capabilities="IMAP4rev1 XLIST SPECIAL-USE ID LITERAL+ STARTTLS XAPPLEPUSHSERVICE UIDPLUS X-CM-EXT-1",
    greeting="Coremail System IMap Server Ready(163com[...])",
    id_response='("name" "Coremail")',
    quirks={
        "id-required-before-select": "SELECT before ID -> NO SELECT Unsafe Login (PR #121)",
        "status-omits-uidnext": "STATUS reply carries no UIDNEXT item (PR #121)",
    },
))

courier = _register(Personality(
    name="courier",
    description="Courier IMAP: a message APPENDed on one connection is not visible to a SELECT on "
                "another connection until that connection re-selects or NOOPs.",
    source="TaskProcessor.cpp: 'Courier (and maybe other IMAP servers) won't show us new messages "
           "we've created' (SendDraftTask sent-folder lookup). NEEDS-RECORDING for exact behaviour.",
    preauth_capabilities="IMAP4rev1 UIDPLUS CHILDREN NAMESPACE THREAD=ORDEREDSUBJECT THREAD=REFERENCES SORT QUOTA IDLE AUTH=PLAIN",
    postauth_capabilities="IMAP4rev1 UIDPLUS CHILDREN NAMESPACE THREAD=ORDEREDSUBJECT THREAD=REFERENCES SORT QUOTA IDLE",
    greeting="Courier-IMAP ready. Copyright 1998-2018 Double Precision, Inc.",
    delimiter=".",
    namespace='(("INBOX." ".")) NIL NIL',
    mailboxes=[("INBOX", []), ("INBOX.Drafts", ["\\Drafts"]), ("INBOX.Sent", ["\\Sent"]),
               ("INBOX.Trash", ["\\Trash"]), ("INBOX.Junk", ["\\Junk"])],
    quirks={"append-invisible-until-reselect": "TaskProcessor.cpp SendDraftTask comment"},
))

outlook = _register(Personality(
    name="outlook",
    description="Outlook.com / Office 365 IMAP: a BODY[n] fetch of a part can come back empty when "
                "the message has a text/calendar part. Engine gates the workaround on the hostname "
                "(mailcore MCIMAPSession mOutlookServer), so use imap_host outlook.office365.com.",
    source="MailCore/mailcore2#1621, cherry-picked in Mailspring-Sync 0dcc926 (PR #29). "
           "NEEDS-RECORDING for the capability string and the exact empty-part response.",
    preauth_capabilities="IMAP4rev1 AUTH=PLAIN AUTH=XOAUTH2 SASL-IR UIDPLUS ID UNSELECT CHILDREN IDLE NAMESPACE LITERAL+",
    postauth_capabilities="IMAP4rev1 AUTH=PLAIN AUTH=XOAUTH2 SASL-IR UIDPLUS MOVE ID UNSELECT CHILDREN IDLE NAMESPACE LITERAL+",
    greeting="The Microsoft Exchange IMAP4 service is ready.",
    id_response='("name" "Microsoft Exchange")',
    mailboxes=[("INBOX", []), ("Drafts", ["\\Drafts"]), ("Sent Items", ["\\Sent"]),
               ("Deleted Items", ["\\Trash"]), ("Junk Email", ["\\Junk"]), ("Archive", ["\\Archive"])],
    quirks={
        "empty-part-with-calendar": "BODY[n] returns NIL for a part of a message containing text/calendar (mailcore2#1621)",
        "sent-items-duplicate-copies": "Exchange auto-saves a sent message, racing the client's own APPEND, "
                                       "leaving 2-4 byte-identical copies at adjacent UIDs "
                                       "(observed 2026-09-19, docs/message-placements-plan.md)",
        "search-badcharset": "SEARCH CHARSET utf-8 is refused with NO [BADCHARSET (US-ASCII)] The specified "
                             "charset is not supported. (outlook.office365.com transcript in php-imap#128, "
                             "2016-05-23; UTF8=ACCEPT is still absent from 2026 CAPABILITY captures)",
    },
))

icloud = _register(Personality(
    name="icloud",
    description="iCloud: advertises CONDSTORE+QRESYNC; the engine disables QRESYNC by hostname "
                "(imap.mail.me.com). The malformed-VANISHED behaviour itself is NOT modelled: no "
                "transcript exists. Use this personality to exercise the hostname gate only.",
    source="Mailspring-Sync PR #91 / 65f24b4; developer.apple.com/forums/thread/694251. NEEDS-RECORDING. "
           "XAPPLELITERAL from a live probe (Mailspring-Sync #164 review, 2026-10-25): iCloud advertises it "
           "in place of LITERAL+ and accepts {n+} non-synchronizing literals in SEARCH.",
    preauth_capabilities="IMAP4rev1 XAPPLEPUSHSERVICE SASL-IR ID ENABLE IDLE AUTH=PLAIN AUTH=ATOKEN AUTH=XOAUTH2",
    postauth_capabilities="IMAP4rev1 XAPPLEPUSHSERVICE XAPPLELITERAL SASL-IR ID ENABLE IDLE UIDPLUS NAMESPACE "
                          "CHILDREN CONDSTORE QRESYNC MOVE SPECIAL-USE",
    greeting="[ ... ] iCloud IMAP ready",
    mailboxes=[("INBOX", []), ("Drafts", ["\\Drafts"]), ("Sent Messages", ["\\Sent"]),
               ("Deleted Messages", ["\\Trash"]), ("Junk", ["\\Junk"]), ("Archive", ["\\Archive"])],
    quirks={"same-message-in-multiple-folders": "iCloud exposes the same message in several folders (MailProcessor.cpp folder priority)"},
))

gmail = _register(Personality(
    name="gmail",
    description="Gmail IMAP (X-GM-EXT-1): messages live in [Gmail]/All Mail with X-GM-LABELS; "
                "INBOX and other label folders are views onto it. CONDSTORE but no QRESYNC. "
                "Capability strings and LIST layout are from real Gmail sessions, but should be "
                "confirmed with test/tools/record_personality.py.",
    source="Real Gmail IMAP sessions; MailUtils.cpp roleForFolderViaPath [gmail]/ handling; "
           "SyncWorker.cpp X-GM-LABELS handling",
    preauth_capabilities="IMAP4rev1 UNSELECT IDLE NAMESPACE QUOTA ID XLIST CHILDREN X-GM-EXT-1 XYZZY "
                         "SASL-IR AUTH=XOAUTH2 AUTH=PLAIN AUTH=PLAIN-CLIENTTOKEN AUTH=OAUTHBEARER AUTH=XOAUTH",
    postauth_capabilities="IMAP4rev1 UNSELECT IDLE NAMESPACE QUOTA ID XLIST CHILDREN X-GM-EXT-1 UIDPLUS "
                          "COMPRESS=DEFLATE ENABLE MOVE CONDSTORE ESEARCH UTF8=ACCEPT LIST-EXTENDED "
                          "LIST-STATUS LITERAL- SPECIAL-USE APPENDLIMIT=35651584",
    greeting="Gimap ready for requests from 127.0.0.1 h1mb2",
    login_ok_text="test@gmail.com authenticated (Success)",
    id_response='("name" "GImap" "vendor" "Google, Inc." "support-url" "http://support.google.com/mail" "remote-host" "127.0.0.1")',
    mailboxes=[
        ("INBOX", []),
        ("[Gmail]", ["\\Noselect"]),
        ("[Gmail]/All Mail", ["\\All"]),
        ("[Gmail]/Drafts", ["\\Drafts"]),
        ("[Gmail]/Important", ["\\Important"]),
        ("[Gmail]/Sent Mail", ["\\Sent"]),
        ("[Gmail]/Spam", ["\\Junk"]),
        ("[Gmail]/Starred", ["\\Flagged"]),
        ("[Gmail]/Trash", ["\\Trash"]),
    ],
    gmail=True,
    quirks={"label-views": "INBOX, Sent Mail, Starred, Important and user labels are views of All Mail selected by X-GM-LABELS"},
))

yahoo = _register(Personality(
    name="yahoo",
    description="Yahoo Mail (imap.mail.yahoo.com): UIDPLUS and MOVE but no CONDSTORE, so the "
                "deep-scan branch; a multi-message UID MOVE answers with a COPYUID that does not "
                "pair the UIDs it assigned. COMPRESS=DEFLATE is left out because the fake does "
                "not implement it; the folder layout keeps the harness's standard names.",
    source="Capabilities and greeting from a verbose mailsync log of a Yahoo account, 2026-09-24",
    preauth_capabilities="IMAP4rev1 SASL-IR AUTH=PLAIN AUTH=XOAUTH2 AUTH=OAUTHBEARER ID MOVE NAMESPACE "
                         "XYMHIGHESTMODSEQ UIDPLUS LITERAL+ CHILDREN UNSELECT X-MSG-EXT OBJECTID IDLE ENABLE "
                         "UIDONLY X-UIDONLY LIST-EXTENDED LIST-STATUS SPECIAL-USE PARTIAL APPENDLIMIT=41697280",
    postauth_capabilities="IMAP4rev1 ID MOVE NAMESPACE XYMHIGHESTMODSEQ UIDPLUS LITERAL+ CHILDREN UNSELECT "
                          "X-MSG-EXT OBJECTID IDLE ENABLE UIDONLY X-UIDONLY LIST-EXTENDED LIST-STATUS "
                          "SPECIAL-USE MESSAGELIMIT=1000 PARTIAL APPENDLIMIT=41697280",
    greeting="Welcome! IMAP Server up and ready to accept your request",
    quirks={
        "search-charset-utf8-exact": "UID SEARCH CHARSET utf-8 ... is answered BAD [CLIENTBUG] UID SEARCH "
                                     "Command arguments invalid, and the literal that follows is read as a "
                                     "command of its own; CHARSET UTF-8 is accepted (live probe, "
                                     "Mailspring-Sync #164 review, 2026-10-25)",
        "copyuid-permuted": "COPYUID lists ascending source and destination ranges while the UIDs "
                            "assigned are a permutation of the destination range; 2 of 18 pairs "
                            "correct across 4 multi-message moves, single-message moves correct "
                            "(live Yahoo account, observed 2026-09-24; RFC 4315 §3). "
                            "Modelled as a rotation, which also applies to UID COPY (unverified on Yahoo).",
    },
))

gmx = _register(Personality(
    name="gmx",
    description="GMX / web.de (imap.gmx.net): LITERAL- rather than LITERAL+ (RFC 7888), so "
                "non-synchronizing literals of at most 4096 bytes; no CONDSTORE, so the deep-scan "
                "branch. Post-login capabilities are assumed to be the pre-login list without AUTH=.",
    source="Greeting and CAPABILITY from imap.gmx.net:993, recorded 2026-10-22 (pre-login). "
           "NEEDS-RECORDING: post-login CAPABILITY.",
    preauth_capabilities="IMAP4rev1 CHILDREN ENABLE ID IDLE LIST-EXTENDED LIST-STATUS LITERAL- MOVE NAMESPACE "
                         "SASL-IR SORT SPECIAL-USE THREAD=ORDEREDSUBJECT UIDPLUS UNSELECT WITHIN AUTH=LOGIN AUTH=PLAIN",
    postauth_capabilities="IMAP4rev1 CHILDREN ENABLE ID IDLE LIST-EXTENDED LIST-STATUS LITERAL- MOVE NAMESPACE "
                          "SASL-IR SORT SPECIAL-USE THREAD=ORDEREDSUBJECT UIDPLUS UNSELECT WITHIN",
    greeting="IMAP server ready H migmx109 32.4",
))

cyrus = _register(Personality(
    name="cyrus",
    description="Cyrus IMAP 3.6 with search_engine: xapian, the server and index Fastmail runs "
                "(fastmail.com/blog/email-search-system): SEARCH=FUZZY is advertised, and only a FUZZY "
                "search reads the index while a plain SEARCH scans every message (imapd.conf "
                "search_fuzzy_always). This fake matches a FUZZY key exactly; stemming and the index "
                "are left to the real cyrus: xapian server kind.",
    source="Recorded from the harness's Cyrus 3.6.1-Debian-3.6.1-4+deb12u5 image with search_engine: "
           "xapian on 2026-10-22 (greeting, pre- and post-login CAPABILITY)",
    preauth_capabilities=(
        "IMAP4rev1 LITERAL+ ID ENABLE ACL ANNOTATE-EXPERIMENT-1 BINARY CATENATE CHILDREN CONDSTORE "
        "CREATE-SPECIAL-USE ESEARCH ESORT LIST-EXTENDED LIST-MYRIGHTS LIST-STATUS MAILBOX-REFERRALS "
        "METADATA MOVE MULTIAPPEND NAMESPACE OBJECTID PREVIEW QRESYNC QUOTA RIGHTS=kxten SAVEDATE "
        "SEARCH=FUZZY SORT SORT=DISPLAY SPECIAL-USE STATUS=SIZE THREAD=ORDEREDSUBJECT THREAD=REFERENCES "
        "UIDPLUS UNSELECT URLAUTH URLAUTH=BINARY WITHIN DIGEST=SHA1 LIST-METADATA NO_ATOMIC_RENAME SCAN "
        "SORT=MODSEQ SORT=UID THREAD=REFS X-CREATEDMODSEQ X-REPLICATION X-SIEVE-MAILBOX XLIST XMOVE "
        "AUTH=PLAIN AUTH=LOGIN SASL-IR XCONVERSATIONS COMPRESS=DEFLATE X-QUOTA=STORAGE X-QUOTA=MESSAGE "
        "X-QUOTA=X-ANNOTATION-STORAGE X-QUOTA=X-NUM-FOLDERS IDLE APPENDLIMIT=4294967295"),
    postauth_capabilities=(
        "IMAP4rev1 LITERAL+ ID ENABLE ACL ANNOTATE-EXPERIMENT-1 BINARY CATENATE CHILDREN CONDSTORE "
        "CREATE-SPECIAL-USE ESEARCH ESORT LIST-EXTENDED LIST-MYRIGHTS LIST-STATUS MAILBOX-REFERRALS "
        "METADATA MOVE MULTIAPPEND NAMESPACE OBJECTID PREVIEW QRESYNC QUOTA RIGHTS=kxten SAVEDATE "
        "SEARCH=FUZZY SORT SORT=DISPLAY SPECIAL-USE STATUS=SIZE THREAD=ORDEREDSUBJECT THREAD=REFERENCES "
        "UIDPLUS UNSELECT URLAUTH URLAUTH=BINARY WITHIN DIGEST=SHA1 LIST-METADATA NO_ATOMIC_RENAME SCAN "
        "SORT=MODSEQ SORT=UID THREAD=REFS X-CREATEDMODSEQ X-REPLICATION X-SIEVE-MAILBOX XLIST XMOVE "
        "LOGINDISABLED XCONVERSATIONS COMPRESS=DEFLATE X-QUOTA=STORAGE X-QUOTA=MESSAGE "
        "X-QUOTA=X-ANNOTATION-STORAGE X-QUOTA=X-NUM-FOLDERS IDLE APPENDLIMIT=4294967295"),
    greeting="harness Cyrus IMAP 3.6.1-Debian-3.6.1-4+deb12u5 server ready",
    id_response='("name" "Cyrus")',
))

cyrus_vanished = _register(Personality(
    name="cyrus-vanished",
    description="The Dovecot baseline with one Cyrus behaviour: VANISHED (EARLIER) in reply to "
                "UID FETCH ... (CHANGEDSINCE n VANISHED) only covers the UID set, with `*` resolved "
                "to the highest UID still in the mailbox, so an expunge above it is never reported. "
                "Every other Cyrus difference is left to the real cyrus: server kind.",
    source="cyrus-imapd #6071 (fixed on master in 2957d50, in no release as of 2026-09); "
           "reproduced against a local Cyrus 3.6 on 2026-09-24 (UID FETCH 1:* (CHANGEDSINCE n VANISHED) "
           "reported nothing; 1:4294967295 reported VANISHED (EARLIER) for the removed top UIDs)",
    preauth_capabilities=DOVECOT_PREAUTH,
    postauth_capabilities=DOVECOT_POSTAUTH,
    quirks={
        "vanished-clipped-to-star": "VANISHED (EARLIER) is limited to the UID set with `*` = highest "
                                    "UID present (cyrus-imapd #6071; RFC 7162 §3.2.6)",
    },
))

yahoo_messagelimit = _register(Personality(
    name="yahoo-messagelimit",
    description="The yahoo personality advertising MESSAGELIMIT=50 and enforcing it on UID FETCH: "
                "a set holding more messages is answered for the highest-UID 50 only, with "
                "[MESSAGELIMIT 50 <lowest UID processed>] on the tagged OK. Yahoo advertises 1000 and "
                "is not known to enforce it on clients without UIDONLY; the small limit keeps "
                "scenarios fast.",
    source="RFC 9738 §3 and §4.2 (servers may phase enforcement in); MESSAGELIMIT=1000 in Yahoo's "
           "capability string (see the yahoo personality)",
    preauth_capabilities=yahoo.preauth_capabilities,
    postauth_capabilities=yahoo.postauth_capabilities.replace("MESSAGELIMIT=1000", "MESSAGELIMIT=50"),
    greeting=yahoo.greeting,
    quirks={
        **yahoo.quirks,
        "messagelimit-enforced": "UID FETCH over more than MESSAGELIMIT messages processes only the "
                                 "highest-UID N and says so in the tagged OK (RFC 9738 §3)",
    },
))

inbox_only = _register(Personality(
    name="inbox-only",
    description="The plain personality with no mailbox but INBOX configured and no SPECIAL-USE "
                "capability: every other folder is one a client created, and carries a SPECIAL-USE "
                "attribute only if that client set one at CREATE. The engine must find roles by name, "
                "and names outside ASCII arrive in modified UTF-7.",
    source="Dovecot conf.d/15-mailboxes.conf assigns special_use by exact English name only; RFC 6154 "
           "§3 (CREATE-SPECIAL-USE); RFC 3501 §5.1.3 (modified UTF-7 mailbox names)",
    preauth_capabilities=DOVECOT_PREAUTH,
    postauth_capabilities=plain.postauth_capabilities.replace(" SPECIAL-USE", ""),
    mailboxes=[("INBOX", [])],
))

hmailserver = _register(Personality(
    name="hmailserver",
    description="hMailServer: no CONDSTORE/QRESYNC, UIDPLUS, MOVE or SPECIAL-USE, and STATUS reports "
                "UIDNEXT 0, so new mail cannot be seen from UIDNEXT. NEEDS-RECORDING for the "
                "capability string and greeting.",
    source="Geary src/engine/imap/response/imap-status-data.vala (~104: 'hMailServer and ... home.pl "
           "... sends UIDNEXT 0'). The capability string is a reconstruction",
    preauth_capabilities="IMAP4 IMAP4rev1 CHILDREN IDLE QUOTA SORT ACL NAMESPACE RIGHTS=texk",
    postauth_capabilities="IMAP4 IMAP4rev1 CHILDREN IDLE QUOTA SORT ACL NAMESPACE RIGHTS=texk",
    greeting="hMailServer",
    list_special_use=False,
    quirks={"status-uidnext-zero": "STATUS answers UIDNEXT 0 (Geary imap-status-data.vala)"},
))

o2_pl = _register(Personality(
    name="o2-pl",
    description="o2.pl / wp.pl (Grupa Wirtualna Polska): ENVELOPE omits the space between a NIL "
                "field and a following '(' address list, e.g. `(\"<date>\" NIL((\"name\" NIL "
                "\"user\" \"example.com\")) ...)` on a message without a Subject header. "
                "NEEDS-RECORDING for the exact greeting and capability string.",
    source="community.getmailspring.com/t/14804",
    preauth_capabilities=DOVECOT_PREAUTH,
    postauth_capabilities=plain.postauth_capabilities,
    quirks={
        "envelope-nil-without-space": "ENVELOPE omits SP between NIL and a following '(' address "
                                      "list (community.getmailspring.com/t/14804)",
    },
))
