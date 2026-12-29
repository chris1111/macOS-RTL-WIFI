/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef RTWUSBWrapper_hpp
#define RTWUSBWrapper_hpp

#include <IOKit/IOService.h>
#include <IOKit/usb/IOUSBHostInterface.h>
#include "RTWAirport26.h"

class RTWUSBWrapper : public IOService {
    OSDeclareDefaultStructors(RTWUSBWrapper)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOWorkLoop *getWorkLoop() const override;
    IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;

    IOUSBHostInterface *usbInterface() const { return usb_; }
    IO80211WorkQueue *workQueue() const { return workQueue_; }
private:
    IOUSBHostInterface *usb_ = nullptr;
    IO80211WorkQueue *workQueue_ = nullptr;
    bool powerManaged_ = false;
};

#endif /* RTWUSBWrapper_hpp */
