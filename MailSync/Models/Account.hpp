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

// The service a DAV request belongs to, which decides its server and login.
enum class DAVService { Contacts, Calendar };

// The DAV server and login the user entered, as one service uses them: all blank when it isn't set
// to use them, and then it has discovery and the IMAP login.
struct EnteredDAVServer {
    string url;        // "" to discover the server
    string username;   // the IMAP username when none was entered; "" without a password
    string password;   // "" to use the IMAP login
};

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

    EnteredDAVServer enteredDAVServer(DAVService service);
};

#endif /* Account_hpp */
