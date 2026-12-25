#import <Foundation/Foundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/serial/IOSerialKeys.h>

#include "platform/serial_port.hpp"

namespace etvr::serial {

namespace {

// The value of a registry entry, released by the autorelease pool
id property(io_registry_entry_t entry, NSString* key) {
    const CFTypeRef value = IORegistryEntryCreateCFProperty(entry, (__bridge CFStringRef)key, kCFAllocatorDefault, 0);
    return value ? CFBridgingRelease(value) : nil;
}

// The nearest entry of this class at or above the service, to be released; 0 when there is none
io_registry_entry_t parent_of_class(io_registry_entry_t service, const char* class_name) {
    IOObjectRetain(service);
    io_registry_entry_t entry = service;
    while (!IOObjectConformsTo(entry, class_name)) {
        io_registry_entry_t parent = 0;
        const kern_return_t result = IORegistryEntryGetParentEntry(entry, kIOServicePlane, &parent);
        IOObjectRelease(entry);
        if (result != KERN_SUCCESS) return 0;
        entry = parent;
    }
    return entry;
}

std::optional<int> number(id value) {
    return [value isKindOfClass:NSNumber.class] ? std::optional([static_cast<NSNumber*>(value) intValue] & 0xFFFF) : std::nullopt;
}

}  // namespace

std::vector<PortInfo> list_ports() {
    std::vector<PortInfo> ports;
    @autoreleasepool {
        io_iterator_t services = 0;
        // MACH_PORT_NULL: the default port, whose constant has two names depending on the SDK
        if (IOServiceGetMatchingServices(MACH_PORT_NULL, IOServiceMatching(kIOSerialBSDServiceValue), &services) != KERN_SUCCESS)
            return ports;
        while (const io_object_t service = IOIteratorNext(services)) {
            NSString* device = property(service, @kIOCalloutDeviceKey);
            if ([device isKindOfClass:NSString.class] && device.length) {
                PortInfo info;
                info.device = device.UTF8String;
                info.description = "n/a";
                if (const io_registry_entry_t usb = parent_of_class(service, "IOUSBHostDevice")) {
                    info.vid = number(property(usb, @"idVendor"));
                    info.pid = number(property(usb, @"idProduct"));
                    // A USB device's entry is named after its product
                    io_name_t name{};
                    if (IORegistryEntryGetName(usb, name) == KERN_SUCCESS && name[0]) info.description = name;
                    IOObjectRelease(usb);
                }
                ports.push_back(std::move(info));
            }
            IOObjectRelease(service);
        }
        IOObjectRelease(services);
    }
    return ports;
}

}  // namespace etvr::serial
