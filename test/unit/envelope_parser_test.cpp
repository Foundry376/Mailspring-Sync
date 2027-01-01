//
//  envelope_parser_test.cpp
//  Unit tests for libetpan IMAP ENVELOPE error-path memory cleanup
//  (community.getmailspring.com/t/14804).
//
//  Build and run (Linux): cmake . && make envelope_parser_test && ./envelope_parser_test
//

#include <iostream>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include <libetpan/libetpan.h>
#include "mailimap_parser.h"
#include "mmapstring.h"

int __real_mmap_string_ref(MMAPString * str);
int __real_mmap_string_unref(char * str);
}

using namespace std;

namespace {

mutex refMtx;
set<const char *> liveRefs;
set<const char *> freedRefs;
size_t doubleUnrefs = 0;

void resetRefTracking() {
    lock_guard<mutex> lck(refMtx);
    liveRefs.clear();
    freedRefs.clear();
    doubleUnrefs = 0;
}

} // namespace

extern "C" int __wrap_mmap_string_ref(MMAPString * str) {
    int r = __real_mmap_string_ref(str);
    if (r == 0 && str != nullptr) {
        lock_guard<mutex> lck(refMtx);
        freedRefs.erase(str->str);
        liveRefs.insert(str->str);
    }
    return r;
}

extern "C" int __wrap_mmap_string_unref(char * str) {
    bool wasFreed = false;
    {
        lock_guard<mutex> lck(refMtx);
        wasFreed = (str != nullptr && liveRefs.count(str) == 0 && freedRefs.count(str) > 0);
    }
    int r = __real_mmap_string_unref(str);
    {
        lock_guard<mutex> lck(refMtx);
        if (r == 0 && str != nullptr) {
            liveRefs.erase(str);
            freedRefs.insert(str);
        } else if (wasFreed) {
            doubleUnrefs++;
        }
    }
    return r;
}

static int failures = 0;

static void expectTrue(bool cond, const string & label) {
    if (!cond) {
        cerr << "FAIL " << label << "\n";
        failures++;
    }
}

static void expectEqual(const string & actual, const string & expected, const string & label) {
    if (actual != expected) {
        cerr << "FAIL " << label << ": expected \"" << expected << "\", got \"" << actual << "\"\n";
        failures++;
    }
}

static int parseFetchEnvelope(const string & envelopeExpr, struct mailimap_response ** outResp) {
    string wire = "* 1 FETCH (UID 1 ENVELOPE " + envelopeExpr + ")\r\nA1 OK Fetch completed.\r\n";
    mailimap * imap = mailimap_new(0, nullptr);
    struct mailimap_parser_context * ctx = mailimap_parser_context_new(imap);
    MMAPString * buf = mmap_string_new(wire.c_str());
    size_t idx = 0;
    int r = mailimap_response_parse(nullptr, buf, ctx, &idx, outResp, 0, nullptr);
    mmap_string_free(buf);
    mailimap_parser_context_free(ctx);
    mailimap_free(imap);
    return r;
}

static struct mailimap_envelope * extractEnvelope(struct mailimap_response * resp) {
    if (!resp || !resp->rsp_cont_req_or_resp_data_list) {
        return nullptr;
    }
    for (clistiter * it = clist_begin(resp->rsp_cont_req_or_resp_data_list); it != nullptr; it = clist_next(it)) {
        auto * item = (struct mailimap_cont_req_or_resp_data *)clist_content(it);
        if (!item || item->rsp_type != MAILIMAP_RESP_RESP_DATA || !item->rsp_data.rsp_resp_data) {
            continue;
        }
        auto * rd = item->rsp_data.rsp_resp_data;
        if (rd->rsp_type != MAILIMAP_RESP_DATA_TYPE_MESSAGE_DATA || !rd->rsp_data.rsp_message_data) {
            continue;
        }
        auto * md = rd->rsp_data.rsp_message_data;
        if (md->mdt_type != MAILIMAP_MESSAGE_DATA_FETCH || !md->mdt_msg_att) {
            continue;
        }
        for (clistiter * ait = clist_begin(md->mdt_msg_att->att_list); ait != nullptr; ait = clist_next(ait)) {
            auto * att = (struct mailimap_msg_att_item *)clist_content(ait);
            if (att->att_type == MAILIMAP_MSG_ATT_ITEM_STATIC &&
                att->att_data.att_static->att_type == MAILIMAP_MSG_ATT_ENVELOPE) {
                return att->att_data.att_static->att_data.att_env;
            }
        }
    }
    return nullptr;
}

static void expectCleanRefs(const string & label) {
    lock_guard<mutex> lck(refMtx);
    if (doubleUnrefs != 0) {
        cerr << "FAIL " << label << ": saw " << doubleUnrefs << " double-unref(s) of freed MMAPString\n";
        failures++;
    }
    if (!liveRefs.empty()) {
        cerr << "FAIL " << label << ": leaked " << liveRefs.size() << " MMAPString ref(s)\n";
        failures++;
    }
}

int main() {
    // 1. Valid standard RFC 3501 ENVELOPE parses and releases all MMAPStrings cleanly.
    {
        resetRefTracking();
        struct mailimap_response * resp = nullptr;
        int r = parseFetchEnvelope(
            "(\"Thu, 31 Dec 2026 12:00:00 +0000\" \"Hello\" "
            "((\"Alice\" NIL \"alice\" \"example.org\")) "
            "NIL NIL ((\"Bob\" NIL \"bob\" \"example.net\")) "
            "NIL NIL NIL \"<1@example.org>\")",
            &resp);
        expectEqual(to_string(r), to_string(MAILIMAP_NO_ERROR), "valid ENVELOPE parses");
        struct mailimap_envelope * env = extractEnvelope(resp);
        expectTrue(env != nullptr, "extracted valid envelope");
        if (env) {
            expectEqual(env->env_subject ? env->env_subject : "", "Hello", "valid ENVELOPE subject");
            expectEqual(env->env_message_id ? env->env_message_id : "", "<1@example.org>", "valid ENVELOPE message-id");
        }
        if (resp) {
            mailimap_response_free(resp);
        }
        expectCleanRefs("valid ENVELOPE");
    }

    // 2. Malformed ENVELOPE failures at every stage after subject must free subject once,
    //    free date once, unref nstrings via mailimap_nstring_free, and never double-unref
    //    date or leak MMAPStrings.
    const vector<pair<string, string>> malformedCases = {
        {"unescaped-quote-in-from",
         "(\"Thu, 31 Dec 2026 12:00:00 +0000\" \"Subject A\" ((\"Alice\" NIL \"\"alice\" \"example.org\")) "
         "NIL NIL NIL NIL NIL NIL \"<a@example.org>\")"},
        {"truncated-after-subject",
         "(\"Thu, 31 Dec 2026 12:00:00 +0000\" \"Subject B\" @invalid)"},
        {"truncated-after-from",
         "(\"Thu, 31 Dec 2026 12:00:00 +0000\" \"Subject C\" ((\"Alice\" NIL \"alice\" \"example.org\")) @invalid)"},
        {"truncated-after-to",
         "(\"Thu, 31 Dec 2026 12:00:00 +0000\" \"Subject D\" ((\"Alice\" NIL \"alice\" \"example.org\")) "
         "NIL NIL ((\"Bob\" NIL \"bob\" \"example.net\")) @invalid)"},
        {"qq-workaround-trailing-garbage",
         "(\"Thu, 31 Dec 2026 12:00:00 +0000\" \"Subject E\" ((\"Alice\" NIL \"alice\" \"example.org\")) "
         "\"<irt@example.org>\" \"<mid@example.org>\" EXTRA)"},
        {"message-id-workaround-missing-closing-quote",
         "(\"Thu, 31 Dec 2026 12:00:00 +0000\" \"Subject F\" ((\"Alice\" NIL \"alice\" \"example.org\")) "
         "NIL NIL NIL NIL NIL NIL \"<\"mid@example.org>X)"},
    };

    for (const auto & tc : malformedCases) {
        resetRefTracking();
        struct mailimap_response * resp = nullptr;
        int r = parseFetchEnvelope(tc.second, &resp);
        expectEqual(to_string(r), to_string(MAILIMAP_ERROR_PARSE), tc.first + " returns MAILIMAP_ERROR_PARSE");
        if (resp) {
            mailimap_response_free(resp);
        }
        expectCleanRefs(tc.first);
    }

    // 3. Concurrent ENVELOPE parse failures across threads sharing libetpan's global
    //    mmapstring_hashtable (foreground, background, and search workers in mailsync).
    {
        resetRefTracking();
        vector<thread> workers;
        for (int t = 0; t < 4; t++) {
            workers.emplace_back([t]() {
                for (int i = 0; i < 100; i++) {
                    struct mailimap_response * resp = nullptr;
                    if ((i + t) % 2 == 0) {
                        parseFetchEnvelope(
                            "(\"Thu, 31 Dec 2026 12:00:00 +0000\" \"Thread Subject\" "
                            "((\"Alice\" NIL \"\"alice\" \"example.org\")) NIL NIL NIL NIL NIL NIL \"<x@y>\")",
                            &resp);
                    } else {
                        parseFetchEnvelope(
                            "(\"Thu, 31 Dec 2026 12:00:00 +0000\" \"Healthy Subject\" "
                            "((\"Alice\" NIL \"alice\" \"example.org\")) "
                            "NIL NIL NIL NIL NIL NIL \"<ok@y>\")",
                            &resp);
                    }
                    if (resp) {
                        mailimap_response_free(resp);
                    }
                }
            });
        }
        for (auto & th : workers) {
            th.join();
        }
        expectCleanRefs("concurrent ENVELOPE parse stress");
    }

    if (failures) {
        cerr << failures << " failure(s)\n";
        return 1;
    }
    cout << "envelope_parser_test: all passed\n";
    return 0;
}
