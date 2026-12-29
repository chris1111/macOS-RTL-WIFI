/* SPDX-License-Identifier: GPL-2.0-only */
#ifdef AIRPORT_WCL
#include "RTWUSBWrapper.hpp"
#include <IOKit/IOLib.h>
#include <IOKit/pwr_mgt/IOPM.h>

#define super IOService
OSDefineMetaClassAndStructors(RTWUSBWrapper, IOService)

static IOPMPowerState gRTWWrapperPowerStates[2] = {
    {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0}
};

IOWorkLoop *RTWUSBWrapper::getWorkLoop() const {
    return workQueue_;
}

bool RTWUSBWrapper::start(IOService *provider) {
    usb_ = OSDynamicCast(IOUSBHostInterface, provider);
    if (!usb_)
        return false;
    workQueue_ = IO80211WorkQueue::workQueue();
    if (!workQueue_)
        return false;
    if (!super::start(provider)) {
        workQueue_->release();
        workQueue_ = nullptr;
        usb_ = nullptr;
        return false;
    }
    usb_->retain();
    UInt8 builtIn = 0;
    if (OSData *data = OSData::withBytes(&builtIn, sizeof(builtIn))) {
        setProperty("built-in", data);
        data->release();
    }
    PMinit();
    powerManaged_ = true;
    registerPowerDriver(this, gRTWWrapperPowerStates, 2);
    provider->joinPMtree(this);
    registerService();
    return true;
}

void RTWUSBWrapper::stop(IOService *provider) {
    if (powerManaged_) {
        PMstop();
        powerManaged_ = false;
    }
    super::stop(provider);
}

void RTWUSBWrapper::free() {
    if (usb_) {
        usb_->release();
        usb_ = nullptr;
    }
    if (workQueue_) {
        workQueue_->release();
        workQueue_ = nullptr;
    }
    super::free();
}

IOReturn RTWUSBWrapper::setPowerState(unsigned long, IOService *) {
    return IOPMAckImplied;
}
#endif
