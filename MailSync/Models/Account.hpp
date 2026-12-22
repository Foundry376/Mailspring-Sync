//
//  Account.hpp
//  MailSync
//
//  Created by Ben Gotow on 6/17/17.
//  Copyright © 2017 Foundry 376. All rights reserved.
//
//  Use of this file is subject to the terms and conditions defined
//  in 'LICENSE.md', which is part of the Mailspring-Sync package.
//

#ifndef Account_hpp
#define Account_hpp

#include <stdio.h>
#include <string>
#include "json.hpp"
#include "spdlog/spdlog.h"

#include "MailModel.hpp"

using namespace nlohmann;
using namespace std;
using namespace mailcore;

class Account : public MailModel {
    
public:
    static string TABLE_NAME;

    Account(json json);
    Account(SQLite::Statement & query);

    int startDelay();
    
    string valid();

    string refreshToken();
    void setRefreshToken(string value);

    string refreshClientId();
    string provider();
    string emailAddress();

    unsigned int IMAPPort();
    string IMAPHost();
    string IMAPUsername();
    string IMAPPassword();
    string IMAPSecurity();
    bool IMAPAllowInsecureSSL();
    string IMAPCertificateSHA256();

    bool isICloud();
    bool isMicrosoft();

    unsigned int SMTPPort();
    string SMTPHost();
    string SMTPUsername();
    string SMTPPassword();
    string SMTPSecurity();
    bool SMTPAllowInsecureSSL();
    string SMTPCertificateSHA256();
    string SMTPVerification();
    bool createHelperFolders();
    bool sendsViaGraph();
    bool syncsCalendarsViaGraph();
    bool syncsContactsViaGraph();

    string tableName();
    string constructorName();

    vector<string> columnsForQuery();
    void bindToQuery(SQLite::Statement * query);
    
    string containerFolder();

    // The DAV server the user entered, or "" to discover one.
    string DAVURL();

    // A login of its own for that server, or "" to use the IMAP login. An empty username with
    // a password set means the IMAP username.
    string DAVUsername();
    string DAVPassword();

    // Whether calendars and contacts use the server and login above, rather than discovery and
    // the IMAP login.
    bool DAVCalendar();
    bool DAVContacts();
};

#endif /* Account_hpp */
