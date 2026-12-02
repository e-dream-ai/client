//
//  NetworkConfig.h
//  e-dream
//
//  Created by Guillaume Louel on 01/11/2024.
//

#ifndef NetworkConfig_h
#define NetworkConfig_h

#include <string>
#include "PlatformUtils.h"
#include "ClientIdentity.h"

namespace Network {

// Network request headers configuration
struct NetworkHeaders {
    static std::string getClientType() {
        return "Edream-Client-Type: " + PlatformUtils::GetPlatformName();
    }
    
    static std::string getClientVersion() {
        return "Edream-Client-Version: " + PlatformUtils::GetAppVersion();
    }
    
    // Helper method to add all standard headers to a request. The install ID (#910)
    // and mode (#907) are left out until startup has set them.
    template<typename T>
    static void addStandardHeaders(T& downloader) {
        downloader->AppendHeader(getClientType());
        downloader->AppendHeader(getClientVersion());
        const std::string id = ClientIdentity::Id();
        if (!id.empty())
            downloader->AppendHeader("Edream-Client-Id: " + id);
        const std::string mode = ClientIdentity::Mode();
        if (!mode.empty())
            downloader->AppendHeader("Edream-Client-Mode: " + mode);
    }
};

} // namespace Network

#endif /* NetworkConfig_h */
