//
//  ServerConfig.cpp
//  ScreenSaver
//
//  Created by Guillaume Louel on 30/07/2024.
//

#include "ServerConfig.h"
#include "Log.h"
#include "Networking.h"
#include "PlatformUtils.h"
#include "Settings.h" // Include for g_Settings()

#include <boost/algorithm/string/predicate.hpp>

namespace ServerConfig {

ServerConfigManager::ServerConfigManager() {
    // A bare host means TLS. "http://" has to be asked for explicitly, and only counts on
    // an isolated test run: it exists so the client can use a local mock server (client#733),
    // and a stray setting must not switch an everyday install to plaintext.
    std::string server = g_Settings()->Get("settings.content.server", std::string(DEFAULT_DREAM_SERVER));
    while (!server.empty() && server.back() == '/')
        server.pop_back();

    constexpr std::string_view kHttp = "http://";
    constexpr std::string_view kHttps = "https://";
    std::string host = server;
    if (boost::algorithm::istarts_with(server, kHttp)) {
        m_isPlaintext = !PlatformUtils::GetDataDirOverride().empty();
        host = server.substr(kHttp.size());
        if (!m_isPlaintext) {
            g_Log->Warning("Ignoring http:// in settings.content.server without "
                           "INFINIDREAM_DATA_DIR; using https://%s", host.c_str());
        }
    } else if (boost::algorithm::istarts_with(server, kHttps)) {
        host = server.substr(kHttps.size());
    }

    Network::AllowPlainHttp(m_isPlaintext);
    m_dreamServer = (m_isPlaintext ? "http://" : "https://") + host;
    m_websocketServer = (m_isPlaintext ? "ws://" : "wss://") + host;
    initializeEndpoints();

    if (m_isPlaintext) {
        g_Log->Warning("Server connection is UNENCRYPTED (%s). Stored logins are not sent; "
                       "only INFINIDREAM_API_KEY is used.", m_dreamServer.c_str());
    }
}

void ServerConfigManager::initializeEndpoints() {
    std::string apiVersionV1(API_VERSION_V1);
    std::string apiVersionV2(API_VERSION_V2);
    
    m_endpoints = {
        {Endpoint::HELLO, m_dreamServer + apiVersionV1 + "/client/hello"},
        {Endpoint::GETPLAYLIST, m_dreamServer + apiVersionV1 + "/client/playlist"},
        {Endpoint::GETDEFAULTPLAYLIST, m_dreamServer + apiVersionV1 + "/client/playlist/default"},
        {Endpoint::GETDREAM, m_dreamServer + apiVersionV1 + "/client/dream"},
        {Endpoint::GETDISLIKES, m_dreamServer + apiVersionV1 + "/client/user/dislikes"},
        {Endpoint::TELEMETRY, m_dreamServer + apiVersionV1 + "/client/telemetry"},
        {Endpoint::QUOTA, m_dreamServer + apiVersionV1 + "/client/quota"},
        // New V2 endpoints
        {Endpoint::LOGIN_MAGIC, m_dreamServer + apiVersionV2 + "/auth/magic"},
        {Endpoint::LOGIN_AUTHENTICATE, m_dreamServer + apiVersionV2 + "/auth/authenticate"},
        {Endpoint::LOGIN_REFRESH, m_dreamServer + apiVersionV2 + "/auth/refresh"},
        {Endpoint::LOGOUT, m_dreamServer + apiVersionV2 + "/auth/logout"}

    };
}

std::string ServerConfigManager::getDreamServer() const {
    return m_dreamServer;
}

std::string ServerConfigManager::getWebsocketServer() const {
    return m_websocketServer;
}

std::string ServerConfigManager::getEndpoint(Endpoint endpoint) const {
    auto it = m_endpoints.find(endpoint);
    if (it != m_endpoints.end()) {
        return it->second;
    }
    return "";
}

} // namespace ServerConfig
