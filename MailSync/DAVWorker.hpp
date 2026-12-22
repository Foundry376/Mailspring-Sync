//
//  MetadataWorker.hpp
//  MailSync
//
//  Created by Ben Gotow on 7/31/17.
//  Copyright © 2017 Foundry 376. All rights reserved.
//
//  Use of this file is subject to the terms and conditions defined
//  in 'LICENSE.md', which is part of the Mailspring-Sync package.
//

#ifndef DAVWorker_hpp
#define DAVWorker_hpp

#include "Account.hpp"
#include "Identity.hpp"
#include "ContactBook.hpp"
#include "MailStore.hpp"
#include "DavXML.hpp"
#include "Event.hpp"
#include "Calendar.hpp"

#include <stdio.h>

#include <iostream>
#include <string>
#include <vector>

#include "spdlog/spdlog.h"

using namespace std;

typedef string ETAG;

// The service a request belongs to. It decides the login: see getAuthorizationHeader().
enum class DAVService { Contacts, Calendar };

class DAVWorker {
    MailStore * store;
    shared_ptr<spdlog::logger> logger;

    string calHost;
    string calPrincipal;

    // In-memory discovery cache for CardDAV
    // Persists for lifetime of worker (days), reset on process restart
    bool contactsDiscoveryComplete = false;
    shared_ptr<ContactBook> cachedAddressBook = nullptr;
    int contactsValidationFailures = 0;
    // What the address book server's hrefs lack compared with the URLs it answers at.
    string cardPathPrefix = "";

    // In-memory discovery cache for CalDAV
    bool calendarsDiscoveryComplete = false;
    string cachedCalendarHomeURL = "";
    // The DAV:href of this account's own principal, retained from discovery so that
    // runCalendars() can compare it against each calendar's DAV:owner. Empty when the
    // server named no principal, which leaves ownership unknown rather than wrong.
    string cachedCalPrincipalPath = "";
    // What the server's hrefs lack compared with the URLs it answers at. See unreportedPathPrefix.
    string calPathPrefix = "";

    string homeSetURLOnEnteredServer(DAVService service, const string & url, string & missing, shared_ptr<DavXML> * principalAnswer);
    string homeSetURLOnHost(DAVService service, const string & host, bool nothingAtEnteredAddress, string & missing, shared_ptr<DavXML> * principalAnswer);
    string homeSetURLFromRoot(DAVService service, const string & root, bool rootIsGuess, string & missing, shared_ptr<DavXML> * principalAnswer);
    bool validateCachedAddressBook();
    void removeContactsInBook(shared_ptr<ContactBook> ab);
    bool removeCalendarsHeld();
    bool removeAddressBookHeld();
    shared_ptr<ContactBook> addressBookForWrite();

    // Rate limiting state (shared for CalDAV and CardDAV)
    // Implements RFC 6585 (429) and RFC 7231 (Retry-After) compliance
    int backoffMs = 0;                      // Current backoff delay in milliseconds
    int consecutiveSuccesses = 0;           // Used to gradually reduce backoff
    time_t rateLimitedUntil = 0;            // Blocked until this time (from Retry-After)

    void applyRateLimitDelay();
    void recordRequestSuccess();
    void recordRateLimitResponse(int httpCode, const string& retryAfter);

public:
    shared_ptr<Account> account;

    DAVWorker(shared_ptr<Account> account);
    
    shared_ptr<ContactBook> resolveAddressBook();
    string resolveHomeSetURL(DAVService service, shared_ptr<DavXML> * principalAnswer = nullptr);
    // Removes the calendars or contacts held when the account's settings for them have changed; see the .cpp.
    bool forgetDataOfAnotherServer(DAVService service);

    // The URL to request for an absolute path the calendar server gave in an href.
    string calendarURLForPath(const string & baseURL, const string & path);

    // Returns the full https:// URL for a calendar collection path.
    // For Gmail, prepends calHost. For all other accounts, resolves
    // against the discovered cachedCalendarHomeURL.
    string resolvedCalendarURL(const string & calPath);
    
    void writeAndResyncContact(shared_ptr<Contact> contact);
    void deleteContact(shared_ptr<Contact> contact);
    
    void runContacts();
    void runForAddressBook(shared_ptr<ContactBook> ab);
    bool runForAddressBookWithSyncToken(shared_ptr<ContactBook> ab, int retryCount = 0);

    void ingestContactDeletions(shared_ptr<ContactBook> ab, vector<ETAG> deleted);
    shared_ptr<Contact> ingestAddressDataNode(shared_ptr<DavXML> doc, xmlNodePtr node, bool & isGroup);
    void rebuildContactGroup(shared_ptr<Contact> contact);

    void runCalendars();
    void runForCalendar(string id, string name, string path);
    bool runForCalendarWithSyncToken(string calendarId, string url, shared_ptr<Calendar> calendar, int retryCount = 0);

    bool storeServerCopy(const string & calendarId, const string & calendarUrl, const string & href);
    bool answerHiddenInvitation(shared_ptr<Calendar> calendar, shared_ptr<Event> event, const string & icsData, const set<string> & ownAddresses);
    void writeAndResyncEvent(shared_ptr<Event> event, const string & icsData, const string & baseEtag, const set<string> & ownAddresses);
    void deleteEvent(shared_ptr<Event> event);

    // Which login a request uses: the entered one, for the services set to use it, or the mail login.
    const string getAuthorizationHeader(DAVService service);

    shared_ptr<DavXML> performXMLRequest(DAVService service, string path, string method, string payload = "", string depth = "1");
    string performVCardRequest(string _url, string method, string vcard = "", ETAG existingEtag = "");
    string performICSRequest(string url, string method, string icsData, ETAG existingEtag = "");
    
};

#endif /* DAVWorker_hpp */
