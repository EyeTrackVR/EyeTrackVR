#import <Foundation/Foundation.h>
#import <SystemConfiguration/SystemConfiguration.h>

#include "platform/http_proxy.hpp"

namespace etvr::http {

ProxySettings system_proxies() {
    @autoreleasepool {
        ProxySettings settings;
        const CFDictionaryRef copied = SCDynamicStoreCopyProxies(nullptr);
        if (!copied) return settings;
        NSDictionary* values = (__bridge NSDictionary*)copied;
        const auto proxy = [&](CFStringRef enabled, CFStringRef host, CFStringRef port) -> std::string {
            NSString* name = values[(__bridge NSString*)host];
            if (![values[(__bridge NSString*)enabled] boolValue] || !name.length) return "";
            std::string address = std::string("http://") + name.UTF8String;
            if (NSNumber* number = values[(__bridge NSString*)port]) address += ":" + std::to_string(number.intValue);
            return address;
        };
        settings.http = proxy(kSCPropNetProxiesHTTPEnable, kSCPropNetProxiesHTTPProxy, kSCPropNetProxiesHTTPPort);
        settings.https = proxy(kSCPropNetProxiesHTTPSEnable, kSCPropNetProxiesHTTPSProxy, kSCPropNetProxiesHTTPSPort);
        settings.bypass_simple_names = [values[(__bridge NSString*)kSCPropNetProxiesExcludeSimpleHostnames] boolValue];
        for (NSString* entry in values[(__bridge NSString*)kSCPropNetProxiesExceptionsList])
            if (entry.length) settings.bypass.emplace_back(entry.UTF8String);
        CFRelease(copied);
        return settings;
    }
}

}  // namespace etvr::http
