#ifndef MAILCORE_MCIMAPSESSION_H

#define MAILCORE_MCIMAPSESSION_H

#include <MailCore/MCBaseTypes.h>
#include <MailCore/MCMessageConstants.h>
#include <MailCore/MCIMAPMessage.h>
#include <libetpan/libetpan.h>

#ifdef __cplusplus

namespace mailcore {
    
    extern String * IMAPNamespacePersonal;
    extern String * IMAPNamespaceOther;
    extern String * IMAPNamespaceShared;
    
    class IMAPNamespace;
    class IMAPSearchExpression;
    class IMAPFolder;
    class IMAPProgressCallback;
    class IMAPSyncResult;
    class IMAPFolderStatus;
    class IMAPIdentity;
    
    class MAILCORE_EXPORT IMAPSession : public Object {
    public:
        IMAPSession();
        virtual ~IMAPSession();
        
        virtual void setHostname(String * hostname);
        virtual String * hostname();
        
        virtual void setPort(unsigned int port);
        virtual unsigned int port();
        
        virtual void setUsername(String * username);
        virtual String * username();
        
        virtual void setPassword(String * password);
        virtual String * password();
        
        // To authenticate using OAuth2, username and oauth2token should be set.
        // auth type to use is AuthTypeOAuth2.
        virtual void setOAuth2Token(String * token);
        virtual String * OAuth2Token();
        
        virtual void setAuthType(AuthType authType);
        virtual AuthType authType();
        
        virtual void setConnectionType(ConnectionType connectionType);
        virtual ConnectionType connectionType();
        
        virtual void setTimeout(time_t timeout);
        virtual time_t timeout();
        
        virtual void setCheckCertificateEnabled(bool enabled);
        virtual bool isCheckCertificateEnabled();

        // When enabled, a TLS handshake that fails at every safer setting is
        // retried with OpenSSL's security level 0, which permits SHA-1 signed
        // certificates and undersized RSA/DH parameters. Off by default.
        virtual void setObsoleteTLSAllowed(bool allowed);
        virtual bool isObsoleteTLSAllowed();

        // Reason reported by the TLS backend for the most recent rejected
        // handshake, e.g. "dh key too small". This stays set when a later
        // compatibility level went on to succeed, so it explains why the
        // fallback happened; pair it with the connect error to decide whether
        // the connection actually failed. NULL when no handshake was rejected.
        virtual String * lastTLSErrorDescription();

        // SHA-256 (lowercase hex) of a certificate the user accepted for this server. A
        // certificate that fails validation is still used when it is exactly this one.
        virtual void setAcceptedCertificateSHA256(String * sha256);
        virtual String * acceptedCertificateSHA256();

        // Certificates the server presented on the last TLS connection, leaf first, as DER
        // Data. Kept after a certificate rejection so the caller can show it to the user.
        virtual Array * lastCertificateChain();

        // Compatibility level the last connect() settled on. See
        // MAILSTREAM_SSL_COMPAT_* in libetpan's mailstream_ssl.h.
        virtual int tlsCompatibilityLevel();

        virtual void setVoIPEnabled(bool enabled);
        virtual bool isVoIPEnabled();
        
        // Needed for fetchSubscribedFolders() and fetchAllFolders().
        virtual void setDefaultNamespace(IMAPNamespace * ns);
        virtual IMAPNamespace * defaultNamespace();
        
        virtual IMAPIdentity * serverIdentity();
        virtual IMAPIdentity * clientIdentity();
        virtual void setClientIdentity(IMAPIdentity * identity);

        virtual void select(String * folder, ErrorCode * pError);
        virtual IMAPFolderStatus * folderStatus(String * folder, ErrorCode * pError);
        
        virtual Array * /* IMAPFolder */ fetchSubscribedFolders(ErrorCode * pError);
        virtual Array * /* IMAPFolder */ fetchAllFolders(ErrorCode * pError); // will use xlist if available
        
        virtual void renameFolder(String * folder, String * otherName, ErrorCode * pError);
        virtual void deleteFolder(String * folder, ErrorCode * pError);
        virtual void createFolder(String * folder, ErrorCode * pError);
        
        virtual void subscribeFolder(String * folder, ErrorCode * pError);
        virtual void unsubscribeFolder(String * folder, ErrorCode * pError);
        
        virtual void appendMessage(String * folder, Data * messageData, MessageFlag flags,
                                   IMAPProgressCallback * progressCallback, uint32_t * createdUID, ErrorCode * pError);
        virtual void appendMessageWithCustomFlags(String * folder, Data * messageData, MessageFlag flags, Array * customFlags,
                                   IMAPProgressCallback * progressCallback, uint32_t * createdUID, ErrorCode * pError);
        virtual void appendMessageWithCustomFlagsAndDate(String * folder, Data * messageData, MessageFlag flags, Array * customFlags, time_t date,
                                                         IMAPProgressCallback * progressCallback, uint32_t * createdUID, ErrorCode * pError);
        virtual void appendMessageWithCustomFlagsAndDate(String * folder, String * messagePath, MessageFlag flags, Array * customFlags, time_t date,
                                                         IMAPProgressCallback * progressCallback, uint32_t * createdUID, ErrorCode * pError);

        virtual void copyMessages(String * folder, IndexSet * uidSet, String * destFolder,
                                  HashMap ** pUidMapping, ErrorCode * pError);
        
        virtual void moveMessages(String * folder, IndexSet * uidSet, String * destFolder,
                                  HashMap ** pUidMapping, ErrorCode * pError);

        virtual void findUIDsOfRecentHeaderMessageID(String * folder, String * headerMessageID, IndexSet * uids);

        virtual void expungeUIDs(String * folder, IndexSet * uidSet, ErrorCode *pError);
        
        virtual void expunge(String * folder, ErrorCode * pError);
        
        virtual Array * /* IMAPMessage */ fetchMessagesByUID(String * folder, IMAPMessagesRequestKind requestKind,
                                                             IndexSet * uids, IMAPProgressCallback * progressCallback,
                                                             ErrorCode * pError);
        virtual Array * /* IMAPMessage */ fetchMessagesByUIDWithExtraHeaders(String * folder,
                                                                             IMAPMessagesRequestKind requestKind,
                                                                             IndexSet * uids,
                                                                             IMAPProgressCallback * progressCallback,
                                                                             Array * extraHeaders, ErrorCode * pError);
        virtual Array * /* IMAPMessage */ fetchMessagesByNumber(String * folder, IMAPMessagesRequestKind requestKind,
                                                                IndexSet * numbers, IMAPProgressCallback * progressCallback,
                                                                ErrorCode * pError);
        virtual Array * /* IMAPMessage */ fetchMessagesByNumberWithExtraHeaders(String * folder,
                                                                                IMAPMessagesRequestKind requestKind,
                                                                                IndexSet * numbers,
                                                                                IMAPProgressCallback * progressCallback,
                                                                                Array * extraHeaders, ErrorCode * pError);
        virtual String * customCommand(String * command, ErrorCode * pError);

        virtual Data * fetchMessageByUID(String * folder, uint32_t uid,
                                         IMAPProgressCallback * progressCallback, ErrorCode * pError);
        // One UID FETCH (BODY.PEEK[]) for the whole set. The result maps each UID the server
        // answered for (Value, unsigned int) to the message's raw RFC 822 bytes (Data); a UID
        // the server left out, typically one expunged since the caller's last scan, has no entry.
        virtual HashMap * /* Value(uid) -> Data */ fetchMessagesRawByUID(String * folder, IndexSet * uids,
                                                                        IMAPProgressCallback * progressCallback, ErrorCode * pError);
        virtual Data * fetchMessageByNumber(String * folder, uint32_t number,
                                            IMAPProgressCallback * progressCallback, ErrorCode * pError);
        virtual Data * fetchMessageAttachmentByUID(String * folder, uint32_t uid, String * partID,
                                                   Encoding encoding, IMAPProgressCallback * progressCallback, ErrorCode * pError);

        virtual void fetchMessageAttachmentToFileByChunksByUID(String * folder, uint32_t uid, String * partID,
                                                       uint32_t estimatedSize, Encoding encoding,
                                                       String * outputFile, uint32_t chunkSize,
                                                       IMAPProgressCallback * progressCallback, ErrorCode * pError);
        virtual void fetchMessageAttachmentToFileByUID(String * folder, uint32_t uid, String * partID,
                                                       Encoding encoding, String * outputFile,
                                                       IMAPProgressCallback * progressCallback, ErrorCode * pError);

        virtual Data * fetchMessageAttachmentByNumber(String * folder, uint32_t number, String * partID,
                                                      Encoding encoding, IMAPProgressCallback * progressCallback, ErrorCode * pError);
        virtual HashMap * fetchMessageNumberUIDMapping(String * folder, uint32_t fromUID, uint32_t toUID,
                                                       ErrorCode * pError);
        
        /* When CONDSTORE or QRESYNC is available */
        virtual IMAPSyncResult * syncMessagesByUID(String * folder, IMAPMessagesRequestKind requestKind,
                                                   IndexSet * uids, uint64_t modseq,
                                                   IMAPProgressCallback * progressCallback, ErrorCode * pError);
        /* Same as syncMessagesByUID, allows for extra headers */
        virtual IMAPSyncResult * syncMessagesByUIDWithExtraHeaders(String * folder, IMAPMessagesRequestKind requestKind,
                                                                   IndexSet * uids, uint64_t modseq,
                                                                   IMAPProgressCallback * progressCallback,
                                                                   Array * extraHeaders, ErrorCode * pError);
        
        virtual void storeFlagsByUID(String * folder, IndexSet * uids, IMAPStoreFlagsRequestKind kind, MessageFlag flags, ErrorCode * pError);
        virtual void storeFlagsAndCustomFlagsByUID(String * folder, IndexSet * uids, IMAPStoreFlagsRequestKind kind, MessageFlag flags, Array * customFlags, ErrorCode * pError);
        virtual void storeFlagsByNumber(String * folder, IndexSet * numbers, IMAPStoreFlagsRequestKind kind, MessageFlag flags, ErrorCode * pError);
        virtual void storeFlagsAndCustomFlagsByNumber(String * folder, IndexSet * numbers, IMAPStoreFlagsRequestKind kind, MessageFlag flags, Array * customFlags, ErrorCode * pError);
        
        virtual void storeLabelsByUID(String * folder, IndexSet * uids, IMAPStoreFlagsRequestKind kind, Array * labels, ErrorCode * pError);
        virtual void storeLabelsByNumber(String * folder, IndexSet * numbers, IMAPStoreFlagsRequestKind kind, Array * labels, ErrorCode * pError);
        
        virtual IndexSet * search(String * folder, IMAPSearchKind kind, String * searchString, ErrorCode * pError);
        virtual IndexSet * search(String * folder, IMAPSearchExpression * expression, ErrorCode * pError);
        // Whether search() can send a non-ASCII term: as a non-synchronizing literal (RFC 7888).
        virtual bool acceptsNonSynchronizingLiterals();
        // Whether the server advertises SEARCH=FUZZY (RFC 6203).
        virtual bool supportsFuzzySearch();
        virtual void getQuota(uint32_t *usage, uint32_t *limit, ErrorCode * pError);
        
        virtual bool setupIdle();
        virtual void idle(String * folder, uint32_t lastKnownUID, ErrorCode * pError);
        virtual void interruptIdle();
        virtual void unsetupIdle();
        
        virtual void connect(ErrorCode * pError);
        virtual void disconnect();
        
        virtual void noop(ErrorCode * pError);

        /** The folder this connection has SELECTed, or NULL when none is (the folder is
            released on disconnect and on a failed select). Spelled as it was passed to select(). */
        virtual String * currentFolder();
        
        virtual HashMap * fetchNamespace(ErrorCode * pError);
        
        virtual void login(ErrorCode * pError);
        
        virtual IMAPIdentity * identity(IMAPIdentity * clientIdentity, ErrorCode * pError);
        
        virtual IndexSet * capability(ErrorCode * pError);
        
        virtual void enableCompression(ErrorCode * pError);
        
        virtual uint32_t uidValidity();
        virtual uint32_t uidNext();
        virtual uint64_t modSequenceValue();
        virtual unsigned int lastFolderMessageCount();
        virtual uint32_t firstUnseenUid();
        
        virtual bool isIdleEnabled();
        virtual bool isXListEnabled();
        virtual bool isCondstoreEnabled();
        virtual bool isQResyncEnabled();
        virtual void setQResyncEnabled(bool enabled);

        /** Returns - and clears - the UIDs reported VANISHED for `folder` on this connection
            since the last call, or NULL if there were none. A QRESYNC server tells a given
            connection about an expunge exactly once, and the untagged VANISHED can ride along
            with any command, so callers must drain this before advancing HIGHESTMODSEQ.
            `folder` is matched exactly, so spell it as it was passed to select(). */
        virtual IndexSet * takeVanishedMessages(String * folder);
        virtual bool isIdentityEnabled();
        virtual bool isXOAuthEnabled();
        virtual bool isNamespaceEnabled();
        virtual bool isCompressionEnabled();
        virtual bool allowsNewPermanentFlags();
      
        virtual String * gmailUserDisplayName() DEPRECATED_ATTRIBUTE;
        
        virtual void setConnectionLogger(ConnectionLogger * logger);
        virtual ConnectionLogger * connectionLogger();
        
        /** HTML rendering of the body of the message to be displayed in a web view.*/
        virtual String * htmlRendering(IMAPMessage * message, String * folder, ErrorCode * pError);
        
        /** HTML rendering of the body of the message.*/
        virtual String * htmlBodyRendering(IMAPMessage * message, String * folder, ErrorCode * pError);
        
        /** Text rendering of the message.*/
        virtual String * plainTextRendering(IMAPMessage * message, String * folder, ErrorCode * pError);
        
        /** Text rendering of the body of the message. All end of line will be removed and white spaces cleaned up if requested.
         This method can be used to generate the summary of the message.*/
        virtual String * plainTextBodyRendering(IMAPMessage * message, String * folder, bool stripWhitespace, ErrorCode * pError);
        
        /** Enable automatic query of the capabilities of the IMAP server when set to true. */
        virtual void setAutomaticConfigurationEnabled(bool enabled);
        
        /** Check if the automatic query of the capabilities of the IMAP server is enabled. */
        virtual bool isAutomaticConfigurationEnabled();

        virtual String * loginResponse();
        // The response code (RFC 5530) of the reply that last refused a login, in upper case, or NULL.
        virtual String * loginResponseCode();
        /** Filled by unparsed protocol data in case of ParseError (only for login for now). */
        virtual Data * unparsedResponseData();
        
    public: // private
        virtual void loginIfNeeded(ErrorCode * pError);
        virtual void connectIfNeeded(ErrorCode * pError);
        virtual void selectIfNeeded(String * folder, ErrorCode * pError);
        virtual bool isDisconnected();
        virtual bool isAutomaticConfigurationDone();
        virtual void resetAutomaticConfigurationDone();
        virtual void applyCapabilities(IndexSet * capabilities);
        virtual IndexSet * storedCapabilities();
        // RFC 9738: N from a MESSAGELIMIT=N capability, or 0 when it is not advertised.
        virtual uint32_t messageLimit();
        // RFC 9738 §3: the last command's reply carried [MESSAGELIMIT ...], so the server
        // processed only the highest-UID messages of the set.
        virtual bool lastResponseHitMessageLimit();
        virtual void lockConnectionLogger();
        virtual void unlockConnectionLogger();
        virtual ConnectionLogger * connectionLoggerNoLock();

        // Read by the TLS handshake callback, which is a plain C callback.
        int mTLSCompatibilityLevel;

    private:
        String * mHostname;
        unsigned int mPort;
        String * mUsername;
        String * mPassword;
        String * mOAuth2Token;
        AuthType mAuthType;
        ConnectionType mConnectionType;
        bool mCheckCertificateEnabled;
        bool mObsoleteTLSAllowed;
        String * mLastTLSErrorDescription;
        String * mAcceptedCertificateSHA256;
        Array * mLastCertificateChain;
        bool mVoIPEnabled;
        char mDelimiter;
        IMAPNamespace * mDefaultNamespace;
        IMAPIdentity * mServerIdentity;
        IMAPIdentity * mClientIdentity;
        time_t mTimeout;
        
        bool mBodyProgressEnabled;
        bool mIdleEnabled;
        bool mXListEnabled;
        bool mCondstoreEnabled;
        bool mQResyncEnabled;
        bool mQResyncForceDisabled;
        bool mXYMHighestModseqEnabled;
        bool mIdentityEnabled;
        bool mXOauth2Enabled;
        bool mNamespaceEnabled;
        bool mCompressionEnabled;
        bool mIsGmail;
        bool mAllowsNewPermanentFlags;
        String * mWelcomeString;
        bool mNeedsMboxMailWorkaround;
        uint32_t mUIDValidity;
        uint32_t mUIDNext;
        uint64_t mModSequenceValue;
        unsigned int mFolderMsgCount;
        uint32_t mFirstUnseenUid;
        bool mCoremailServer;
        bool mRamblerRuServer;
        bool mHermesServer;
        bool mQipServer;
        bool mOutlookServer;

        HashMap * mVanishedMessages; // folder path (String) -> IndexSet of vanished UIDs
        unsigned int mLastFetchedSequenceNumber;
        String * mCurrentFolder;
        pthread_mutex_t mIdleLock;
        int mState;
        mailimap * mImap;
        IMAPProgressCallback * mProgressCallback;
        unsigned int mProgressItemsCount;
        ConnectionLogger * mConnectionLogger;
        pthread_mutex_t mConnectionLoggerLock;
        bool mAutomaticConfigurationEnabled;
        bool mAutomaticConfigurationDone;
        bool mShouldDisconnect;
        
        String * mLoginResponse;
        String * mLoginResponseCode;
        String * mGmailUserDisplayName;
        Data * mUnparsedResponseData;
        
        void init();
        void collectVanishedFromLastResponse();
        void bodyProgress(unsigned int current, unsigned int maximum);
        void itemsProgress(unsigned int current, unsigned int maximum);
        bool checkCertificate();
        static void body_progress(size_t current, size_t maximum, void * context);
        static void items_progress(size_t current, size_t maximum, void * context);
        void setup();
        void unsetup();
        void connectWithCurrentCompatibilityLevel(ErrorCode * pError);
        char fetchDelimiterIfNeeded(char defaultDelimiter, ErrorCode * pError);
        IMAPSyncResult * fetchMessages(String * folder, IMAPMessagesRequestKind requestKind,
                                       bool fetchByUID, struct mailimap_set * imapset,
                                       IndexSet * uidsFilter, IndexSet * numbersFilter,
                                       uint64_t modseq,
                                       HashMap * mapping, IMAPProgressCallback * progressCallback,
                                       Array * extraHeaders, ErrorCode * pError);
        void capabilitySetWithSessionState(IndexSet * capabilities);
        bool enableFeature(String * feature);
        void enableFeatures();
        bool shouldSendClientIdentity();
        Data * fetchMessage(String * folder, bool identifier_is_uid, uint32_t identifier,
                            IMAPProgressCallback * progressCallback, ErrorCode * pError);
        void storeFlagsAndCustomFlags(String * folder, bool identifier_is_uid, IndexSet * identifiers,
                                      IMAPStoreFlagsRequestKind kind, MessageFlag flags, Array * customFlags, ErrorCode * pError);
        Data * fetchMessageAttachment(String * folder, bool identifier_is_uid,
                                      uint32_t identifier, String * partID,
                                      Encoding encoding, IMAPProgressCallback * progressCallback, ErrorCode * pError);
        // in case of wholePart is false, receives range [offset, length]
        Data * fetchNonDecodedMessageAttachment(String * folder, bool identifier_is_uid,
                                      uint32_t identifier, String * partID,
                                      bool wholePart, uint32_t offset, uint32_t length,
                                      Encoding encoding, IMAPProgressCallback * progressCallback, ErrorCode * pError);
        void storeLabels(String * folder, bool identifier_is_uid, IndexSet * identifiers, IMAPStoreFlagsRequestKind kind, Array * labels, ErrorCode * pError);
        int fetch_imap(struct ::mailimap * imap, bool identifier_is_uid, uint32_t identifier,
                       struct ::mailimap_fetch_type * fetch_type, char ** result, size_t * result_len);
        int fetch_rfc822(struct mailimap * session, bool identifier_is_uid,
                         uint32_t identifier, char ** result, size_t * result_len);
    };

}

#endif

#endif
