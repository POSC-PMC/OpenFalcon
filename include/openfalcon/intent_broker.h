// SPDX-License-Identifier: MIT
#pragma once

#include "openfalcon/pkg_manager.h"
#include "openfalcon/platform_config.h"

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace openfalcon {

struct UriGrantRecord {
    std::string token;
    std::string fileName;
    std::string ownerAppId;
    std::string targetAppId;
    std::string realPath;
    bool writable = false;
    bool allowPersist = false;
    bool persisted = false;
    int64_t createdAtMs = 0;
};

struct IntentRequestSpec {
    std::string callerAppId;
    std::string callerWorkspaceDir;
    std::string callerDataDir;
    std::string action = "view";
    std::string uri;
    std::string mimeType;
    std::string extension;
    std::string title;
    std::string targetAppId;
    std::string targetPage;
    std::string extrasJson = "{}";
    bool grantWrite = false;
    bool allowPersist = true;
    bool preferChooser = false;
    bool includeSelf = false;
    bool expectResult = false;
    bool silent = false;
};

struct IntentPayloadSpec {
    std::string requestId;
    std::string callerAppId;
    std::string targetAppId;
    std::string targetPage = "index";
    std::string action = "view";
    std::string uri;
    std::string uriScope = "none"; // "storage" | "grant" | "transient" | "external" | "none"
    std::string fileName;
    std::string mimeType;
    std::string title;
    std::string extrasJson = "{}";
    bool expectResult = false;
    bool writableGrant = false;
    int64_t timestampMs = 0;
};

struct IntentMatchCandidate {
    std::string appId;
    std::string appName;
    std::string iconPath;
    std::string page = "index";
    std::string label;
    int priority = 0;
    bool isDefault = false;
};

struct PendingIntentResultCall {
    std::string requestId;
    int64_t promiseTicket = 0;
    std::string callerAppId;
    std::string targetAppId;
    int64_t createdAtMs = 0;
};

class IntentBroker {
public:
    static IntentBroker &instance();

    static std::string inferMimeType(const std::string &uriOrName);
    static std::string extractExtension(const std::string &uriOrName);
    static std::string extractFileName(const std::string &uriOrName);
    static std::string normalizeAction(const std::string &action);
    static std::string defaultKeyForRequest(const IntentRequestSpec &req);

    // Parses JSON coming from JS `startIntent` / `queryIntentHandlers`
    static bool parseIntentRequestJson(const std::string &callerAppId,
                                       const std::string &callerWorkspaceDir,
                                       const std::string &callerDataDir,
                                       const std::string &reqJson,
                                       IntentRequestSpec &outReq,
                                       std::string &outErr);

    static std::string payloadToJson(const IntentPayloadSpec &payload);
    static std::string candidatesToJson(const std::vector<IntentMatchCandidate> &candidates);

    // Converts outgoing URI into canonical storage:// (public MTP) or scoped grant:// (private sandbox)
    bool prepareOutgoingUri(const IntentRequestSpec &req,
                            const std::string &targetAppId,
                            std::string &outUri,
                            std::string &outScope,
                            std::string &outFileName,
                            std::string &outMimeType,
                            bool &outWritableGrant,
                            std::string &outErr);

    // Converts a callee's finishIntent result URI (e.g. from pickFile) back to a caller-readable URI
    bool prepareResultUriForCaller(const std::string &calleeAppId,
                                   const std::string &calleeWorkspaceDir,
                                   const std::string &calleeDataDir,
                                   const std::string &callerAppId,
                                   const std::string &rawResultJson,
                                   bool grantWrite,
                                   bool allowPersist,
                                   std::string &outFinalResultJson);

    // Resolves grant://<token>/<name> strictly scoped to callerAppId
    std::string resolveGrantUriPath(const std::string &callerAppId,
                                    const std::string &grantUri,
                                    bool *outIsVirtual = nullptr,
                                    bool *outReadOnly = nullptr);

    bool persistUriPermission(const std::string &callerAppId, const std::string &grantUri);
    bool releaseUriPermission(const std::string &callerAppId, const std::string &grantUri);
    std::string getUriGrantInfoJson(const std::string &callerAppId, const std::string &grantUri);

    std::vector<IntentMatchCandidate> queryMatchingHandlers(
        const IntentRequestSpec &req,
        const std::vector<MiniAppInfo> &installedApps,
        std::string *outDefaultAppId = nullptr);

    void setDefaultHandler(const std::string &key, const std::string &appId);
    std::string getDefaultHandler(const std::string &key);
    std::string getIntentDefaultsJson();
    void clearIntentDefaults(const std::string &appId = "");

    void pushPendingIntentForTarget(const std::string &targetAppId, const IntentPayloadSpec &payload);
    bool peekOrConsumePendingIntent(const std::string &appId, bool consume, IntentPayloadSpec &outPayload);

    void registerPendingResultCall(const PendingIntentResultCall &call);
    bool takePendingResultForCallee(const std::string &calleeAppId, PendingIntentResultCall &outCall);
    std::vector<PendingIntentResultCall> takeCanceledResultsForTargetExit(const std::string &calleeAppId);

    void onSessionDestroyed(const std::string &appId);
    void onAppUninstalled(const std::string &appId);

private:
    IntentBroker();
    ~IntentBroker() = default;
    IntentBroker(const IntentBroker &) = delete;
    IntentBroker &operator=(const IntentBroker &) = delete;

    void ensureLoadedLocked();
    void saveGrantsLocked() const;
    void saveDefaultsLocked() const;
    std::string mintRandomTokenLocked() const;

    struct AppDefaultPair {
        std::string key;
        std::string appId;
    };

    mutable std::mutex mMutex;
    bool mLoaded = false;
    std::vector<UriGrantRecord> mGrants;
    std::vector<AppDefaultPair> mDefaults;
    std::vector<IntentPayloadSpec> mPendingIntents;
    std::vector<IntentPayloadSpec> mLastIntents;
    std::vector<PendingIntentResultCall> mPendingResults;
};

} // namespace openfalcon
