/* SPDX-License-Identifier: GPL-2.0-only */
/* Native macOS 26 (Tahoe) IO80211Controller WCL methods for RTWUSBController.
 * Adapted from laobamac/itlwm AirportItlwmV2.cpp (GPL-2.0). */
#ifdef AIRPORT_WCL

#define RTW_LOWER32(x)  ((uint64_t)(x) & 0xffffffffULL)
#define RTW_HIGHER32(x) ((uint64_t)(x) >> 32)

bool RTWUSBController::init(OSDictionary *properties) {
    if (!super::init(properties))
        return false;
    power_state_ = 0;
    currentStatus_ = 0;
    disassocIsVoluntary_ = false;
    memset(geo_location_cc_, 0, sizeof(geo_location_cc_));
    return true;
}

bool RTWUSBController::initCCLogs() {
    CCPipeOptions opts{};
    opts.pipe_type = 0;
    opts.log_data_type = 1;
    opts.pipe_size = 0x200000;
    opts.min_log_size_notify = 0xccccc;
    opts.notify_threshold = 1000;
    strlcpy(opts.file_name, "RTWWiFi_Logs", sizeof(opts.file_name));
    snprintf(opts.name, sizeof(opts.name), "wlan%d", 0);
    strlcpy(opts.directory_name, "WiFi", sizeof(opts.directory_name));
    opts.pad9 = 0x1000000;
    opts.pad10 = 2;
    driverLogPipe_ = CCPipe::withOwnerNameCapacity(
        this, "com.rtlwifi.macos.driver", "DriverLogs", &opts);
    if (!driverLogPipe_ || !getWorkLoop())
        return false;
    driverLogPipeStarted_ = driverLogPipe_->CCPipe::startPipe();
    if (!driverLogPipeStarted_)
        return false;

    CCStreamOptions loggerOpts{};
    CCStream *logger = CCStream::withPipeAndName(driverLogPipe_, "RTWAirPort", &loggerOpts);
    driverLogger_ = OSDynamicCast(CCLogStream, logger);
    if (!driverLogger_) {
        OSSafeReleaseNULL(logger);
        return false;
    }

    bzero(&opts, sizeof(opts));
    opts.pipe_type = 0;
    opts.log_data_type = 0;
    opts.pipe_size = 0x200000;
    opts.min_log_size_notify = 0xccccc;
    opts.notify_threshold = 1000;
    strlcpy(opts.file_name, "AppleBCMWLAN_Datapath", sizeof(opts.file_name));
    strlcpy(opts.directory_name, "WiFi", sizeof(opts.directory_name));
    opts.pad9 = RTW_HIGHER32(0x202800000ULL);
    opts.pad10 = RTW_LOWER32(0x202800000ULL);
    driverDataPathPipe_ = CCPipe::withOwnerNameCapacity(
        this, "com.rtlwifi.macos.driver", "DatapathEvents", &opts);
    if (!driverDataPathPipe_)
        return false;
    driverDataPathPipeStarted_ = driverDataPathPipe_->CCPipe::startPipe();
    if (!driverDataPathPipeStarted_)
        return false;

    bzero(&opts, sizeof(opts));
    opts.pipe_type = 0x200000001ULL;
    opts.log_data_type = 2;
    strlcpy(opts.file_name, "StateSnapshots", sizeof(opts.file_name));
    strlcpy(opts.name, "0", sizeof(opts.name));
    strlcpy(opts.directory_name, "WiFi", sizeof(opts.directory_name));
    opts.pipe_size = 128;
    driverSnapshotsPipe_ = CCPipe::withOwnerNameCapacity(
        this, "com.rtlwifi.macos.driver", "StateSnapshots", &opts);
    if (!driverSnapshotsPipe_)
        return false;
    driverSnapshotsPipeStarted_ = driverSnapshotsPipe_->CCPipe::startPipe();
    if (!driverSnapshotsPipeStarted_)
        return false;

    CCStreamOptions faultOpts{};
    faultOpts.stream_type = 1;
    faultOpts.console_level = 0xFFFFFFFFFFFFFFFFULL;
    driverFaultStream_ = CCStream::withPipeAndName(
        driverSnapshotsPipe_, "FaultReporter", &faultOpts);
    CCDataStream *dataStream = OSDynamicCast(CCDataStream, driverFaultStream_);
    if (!dataStream || !workQueue_)
        return false;
    driverCoreFaultReporter_ = CCFaultReporter::withStreamWorkloop(dataStream, workQueue_);
    if (!driverCoreFaultReporter_)
        return false;
    driverFaultReporter_ = IO80211FaultReporter::allocWithParams(driverCoreFaultReporter_);
    if (!OSDynamicCast(CommonFaultReporter, driverFaultReporter_))
        return false;
    return true;
}

void RTWUSBController::releaseCCLogs() {
    OSSafeReleaseNULL(driverFaultReporter_);
    OSSafeReleaseNULL(driverCoreFaultReporter_);
    OSSafeReleaseNULL(driverFaultStream_);
    OSSafeReleaseNULL(driverLogger_);
    if (driverSnapshotsPipeStarted_ && driverSnapshotsPipe_) {
        driverSnapshotsPipe_->CCPipe::stopPipe();
        driverSnapshotsPipeStarted_ = false;
    }
    if (driverDataPathPipeStarted_ && driverDataPathPipe_) {
        driverDataPathPipe_->CCPipe::stopPipe();
        driverDataPathPipeStarted_ = false;
    }
    if (driverLogPipeStarted_ && driverLogPipe_) {
        driverLogPipe_->CCPipe::stopPipe();
        driverLogPipeStarted_ = false;
    }
    OSSafeReleaseNULL(driverLogPipe_);
    OSSafeReleaseNULL(driverDataPathPipe_);
    OSSafeReleaseNULL(driverSnapshotsPipe_);
}

bool RTWUSBController::createWorkQueue() {
    return workQueue_ != nullptr;
}

IO80211WorkQueue *RTWUSBController::getWorkQueue() const {
    return workQueue_;
}

bool RTWUSBController::getLogPipes(CCPipe **logPipe, CCPipe **eventPipe, CCPipe **snapshotsPipe) {
    bool ret = false;
    if (logPipe)       { *logPipe = driverLogPipe_; ret = true; }
    if (eventPipe)     { *eventPipe = driverDataPathPipe_; ret = true; }
    if (snapshotsPipe) { *snapshotsPipe = driverSnapshotsPipe_; ret = true; }
    return ret;
}

CommonFaultReporter *RTWUSBController::getFaultReporterFromDriver() {
    return driverFaultReporter_;
}

const OSString *RTWUSBController::newVendorString() const {
    return OSString::withCString("Realtek");
}

const OSString *RTWUSBController::newModelString() const {
    return OSString::withCString(rtw_usb_wifi_family_name(family_));
}

SInt32 RTWUSBController::enableFeature(IO80211FeatureCode code, void *) {
    return (code == kIO80211Feature80211n) ? 0 : 102;
}

IONetworkInterface *RTWUSBController::createInterface() {
    auto *netif = new RTWAirPortEthernetInterface;
    if (!netif) return nullptr;
    if (!netif->initWithSkywalkInterfaceAndProvider(this, airPortIf_)) {
        netif->release();
        return nullptr;
    }
    return netif;
}

IOReturn RTWUSBController::enable(IO80211SkywalkInterface *netif) {
    super::enable(netif);
    if (gate_) gate_->enable();
    if (power_state_) {
        IOWorkLoop *lease = nullptr;
        if (IOCommandGate *gate = copyGate(&lease)) {
            gate->runAction(gated, (void *)Enable);
            gate->release();
            lease->release();
        }
    }
    return kIOReturnSuccess;
}

IOReturn RTWUSBController::disable(IO80211SkywalkInterface *netif) {
    super::disable(netif);
    setLinkStatus(kIONetworkLinkValid);
    return kIOReturnSuccess;
}

IOReturn RTWUSBController::outputStart(IONetworkInterface *, IOOptionBits) {
    /* Push model (IOGatedOutputQueue + outputPacket) is active. */
    return kIOReturnUnsupported;
}

IOReturn RTWUSBController::networkInterfaceNotification(
    IONetworkInterface *, uint32_t, void *) {
    return kIOReturnSuccess;
}

void RTWUSBController::airPortEventHandler(ieee80211com *ic, int msgCode, void *data) {
    if (!ic) return;
    auto *self = OSDynamicCast(RTWUSBController, ic->ic_if.controller);
    if (!self || !self->airPortIf_) return;
    self->airPortIf_->handleWCLEvent(msgCode, data);
}

void RTWUSBController::wclScanDoneAction(OSObject *owner, IOTimerEventSource *) {
    auto *self = OSDynamicCast(RTWUSBController, owner);
    if (self && self->airPortIf_)
        self->airPortIf_->completeWCLScan();
}

IOReturn RTWUSBController::setLinkStateWCLGated(
    OSObject *target, void *arg0, void *, void *, void *) {
    auto *self = OSDynamicCast(RTWUSBController, target);
    if (!self || !self->airPortIf_) return kIOReturnNotReady;
    const auto state = static_cast<IO80211LinkState>(reinterpret_cast<uintptr_t>(arg0));
    if (self->bsdInterface_)
        self->bsdInterface_->setLinkState(state);
    self->airPortIf_->handleWCLLink(state == kIO80211NetworkLinkUp);
    return kIOReturnSuccess;
}

bool RTWUSBController::isStationReady() const {
    return attached_ && present_ && !sleeping_ &&
        usbError_ == kIOReturnSuccess && !core_.core_error;
}

uint8_t RTWUSBController::getTxNSS() const {
    switch (family_) {
    case RTW_WIFI_RTL8188EU:
    case RTW_WIFI_RTL8710BU:
    case RTW_WIFI_RTL8723BU:
        return 1;
    default:
        return core_.ntxchains > 0 ? core_.ntxchains : 1;
    }
}

int RTWUSBController::getRSSIdBm(const ieee80211_node *ni) const {
    if (!ni) return -100;
    if (ni == core_.sc_ic.ic_bss && core_.sc_ic.ic_state == IEEE80211_S_RUN) {
        unsigned ch = (ni->ni_chan && ni->ni_chan != IEEE80211_CHAN_ANYC)
            ? ieee80211_chan2ieee(const_cast<ieee80211com *>(&core_.sc_ic), ni->ni_chan) : 0;
        const int live = rtw_signal_value(&signal_, ni->ni_bssid, uint16_t(ch), nowMS());
        if (rtw_signal_valid_dbm(live))
            return live;
    }
    return ni->ni_rssi ? (-100 + int(ni->ni_rssi)) : -100;
}

void RTWUSBController::markWCLJoinRequested(bool active, bool voluntaryDisassoc) {
    disassocIsVoluntary_ = voluntaryDisassoc;
    if (active) {
        if (!joinRequested_) firstJoinRequestedMS_ = nowMS();
        joinRequested_ = true;
        lastJoinRequestedMS_ = nowMS();
        wpaStandDown_ = false;
        for (auto &v : joinStateMS_) v = 0;
    } else {
        joinRequested_ = false;
    }
}

IOReturn RTWUSBController::ensureStationEnabled() {
    IOReturn err = enableStation();
    if (err == kIOReturnSuccess)
        wclNotifyDriverState(IEEE80211_EVT_DRIVER_READY);
    return err;
}

IOReturn RTWUSBController::wclScanStart() {
    if (!isStationReady()) return kIOReturnNotReady;
    if (!running_) {
        IOReturn en = enableStation();
        if (en != kIOReturnSuccess) return en;
    }
    if (core_.sc_ic.ic_state == IEEE80211_S_SCAN) {
        ieee80211_begin_scan(&core_.sc_ic.ic_if);
        return rtwn_io_error(&core_) ? kIOReturnIOError : kIOReturnSuccess;
    }
    int error = stateTransition(&core_.sc_ic, IEEE80211_S_SCAN, -1);
    return error ? fromErrno(error) : kIOReturnSuccess;
}

void RTWUSBController::wclLeaveNetwork() {
    if (stopping_) return;
    if (attached_ && present_ && !sleeping_ && running_ &&
        usbError_ == kIOReturnSuccess && !core_.core_error &&
        core_.sc_newstate && core_.sc_ic.ic_bss) {
        const int st = core_.sc_ic.ic_state;
        if (st == IEEE80211_S_RUN || st == IEEE80211_S_ASSOC || st == IEEE80211_S_AUTH)
            (void)core_.sc_newstate(&core_.sc_ic, IEEE80211_S_INIT, IEEE80211_REASON_ASSOC_LEAVE);
    }
    cancelWpaRecovery();
    resetRateControl();
    if (auto *queue = getOutputQueue()) queue->flush();
    setLinkStatus(kIONetworkLinkValid);
    if (attached_) {
        ifq_flush(&core_.sc_ic.ic_if.if_snd);
        if (running_ && present_ && !sleeping_ && usbError_ == kIOReturnSuccess && !core_.core_error)
            (void)stateTransition(&core_.sc_ic, IEEE80211_S_SCAN, -1);
    }
    resetDFSStation(true);
    eraseProfile();
    linkActivePosted_ = false;
    core_.sc_ic.ic_if.if_link_state = LINK_STATE_DOWN;
}

void RTWUSBController::wclNotifyDriverState(int evt) {
    if (airPortIf_)
        airPortIf_->handleWCLEvent(evt, nullptr);
}

IOReturn RTWUSBController::getDRIVER_VERSION(OSObject *, apple80211_version_data *hv) {
    if (!hv) return kIOReturnError;
    hv->version = APPLE80211_VERSION;
    snprintf(hv->string, sizeof(hv->string), "macOS-RTL-WIFI: 1.1.3-airPort (%s)",
             rtw_usb_wifi_family_name(family_));
    hv->string_len = uint32_t(strlen(hv->string));
    return kIOReturnSuccess;
}

IOReturn RTWUSBController::getHARDWARE_VERSION(OSObject *, apple80211_version_data *hv) {
    if (!hv) return kIOReturnError;
    hv->version = APPLE80211_VERSION;
    strlcpy(hv->string, rtw_usb_wifi_family_name(family_), sizeof(hv->string));
    hv->string_len = uint32_t(strlen(hv->string));
    return kIOReturnSuccess;
}

IOReturn RTWUSBController::getCARD_CAPABILITIES(OSObject *, apple80211_capability_data *cd) {
    if (!cd) return kIOReturnBadArgument;
    const uint32_t caps = core_.sc_ic.ic_caps;
    bzero(cd, sizeof(*cd));
    cd->version = APPLE80211_VERSION;
    cd->capabilities[0] = (caps & IEEE80211_C_RSN)
        ? uint8_t((1U << APPLE80211_CAP_AES_CCM) | (1U << APPLE80211_CAP_TKIP)) : 0;
    if (caps & IEEE80211_C_WEP)
        cd->capabilities[0] |= uint8_t(1U << APPLE80211_CAP_WEP);
    if (caps & IEEE80211_C_SHSLOT)
        cd->capabilities[1] |= uint8_t(1U << (APPLE80211_CAP_SHSLOT - 8));
    if (caps & IEEE80211_C_SHPREAMBLE)
        cd->capabilities[1] |= uint8_t(1U << (APPLE80211_CAP_SHPREAMBLE - 8));
    if (caps & IEEE80211_C_RSN)
        cd->capabilities[1] |= uint8_t((1U << (APPLE80211_CAP_WPA2 - 8)) | (1U << (APPLE80211_CAP_TKIPMIC - 8)));
    cd->capabilities[2] = uint8_t((1U << (APPLE80211_CAP_WME - 16)) |
                                  (1U << (APPLE80211_CAP_SHORT_GI_20MHZ - 16)));
    if (family_ != RTW_WIFI_RTL8188EU)
        cd->capabilities[2] |= uint8_t(1U << (APPLE80211_CAP_SHORT_GI_40MHZ - 16));
    cd->capabilities[5] = 0x40; /* Scan completion events */
    return kIOReturnSuccess;
}

IOReturn RTWUSBController::getCOUNTRY_CODE(OSObject *, apple80211_country_code_data *cd) {
    if (!cd) return kIOReturnError;
    cd->version = APPLE80211_VERSION;
    if (geo_location_cc_[0])
        memcpy(cd->cc, geo_location_cc_, sizeof(cd->cc));
    else
        memcpy(cd->cc, "US", 3);
    return kIOReturnSuccess;
}

IOReturn RTWUSBController::setCOUNTRY_CODE(OSObject *, apple80211_country_code_data *data) {
    if (!data) return kIOReturnBadArgument;
    if (data->cc[0] != 'x' && data->cc[0] != 'X' &&
        memcmp(geo_location_cc_, data->cc, sizeof(geo_location_cc_)) != 0) {
        memcpy(geo_location_cc_, data->cc, sizeof(geo_location_cc_));
        wclNotifyDriverState(IEEE80211_EVT_COUNTRY_CODE_UPDATE);
    }
    return kIOReturnSuccess;
}

IOReturn RTWUSBController::getPOWER(OSObject *, apple80211_power_data *pd) {
    if (!pd) return kIOReturnError;
    pd->version = APPLE80211_VERSION;
    pd->num_radios = 4;
    for (unsigned i = 0; i < 4; ++i)
        pd->power_state[i] = power_state_;
    return kIOReturnSuccess;
}

IOReturn RTWUSBController::setPowerWCLGated(
    OSObject *target, void *arg0, void *, void *, void *) {
    auto *self = OSDynamicCast(RTWUSBController, target);
    if (!self) return kIOReturnNotReady;
    const bool on = (reinterpret_cast<uintptr_t>(arg0) != 0);
    if (!on) {
        self->core_.sc_ic.ic_wcl_mac_reconfig = false;
        self->bootRescueArmed_ = false;
        if (self->rescueTimer_) self->rescueTimer_->cancelTimeout();
        self->wclNotifyDriverState(IEEE80211_EVT_DRIVER_RESET_BEGIN);
        self->quiesce(true);
        self->power_state_ = 0;
        self->wclNotifyDriverState(IEEE80211_EVT_DRIVER_STOPPED);
        return kIOReturnSuccess;
    }
    self->power_state_ = 1;
    IOReturn err = self->enableStation();
    if (err == kIOReturnSuccess) {
        if (!self->bootAttachCompleteMS_) self->bootAttachCompleteMS_ = nowMS();
        self->bootRescueArmed_ = true;
        if (self->rescueTimer_) self->rescueTimer_->setTimeoutMS(15000);
        self->wclNotifyDriverState(IEEE80211_EVT_DRIVER_READY);
    } else {
        self->power_state_ = 0;
        self->wclNotifyDriverState(IEEE80211_EVT_DRIVER_STOPPED);
    }
    return err;
}

IOReturn RTWUSBController::setPOWER(OSObject *, apple80211_power_data *pd) {
    if (!pd) return kIOReturnError;
    if (pd->num_radios > 0) {
        const bool on = (pd->power_state[0] != 0);
        IOLog("RTWAirPort: setPOWER %s\n", on ? "ON" : "OFF");
        IOWorkLoop *lease = nullptr;
        if (IOCommandGate *gate = copyGate(&lease)) {
            IOReturn err = gate->runAction(setPowerWCLGated, (void *)(uintptr_t)(on ? 1 : 0));
            gate->release();
            lease->release();
            return err;
        }
        return kIOReturnNotReady;
    }
    return kIOReturnSuccess;
}

IOReturn RTWUSBController::setHardwareAddrWCLGated(
    OSObject *target, void *arg0, void *arg1, void *, void *) {
    auto *self = OSDynamicCast(RTWUSBController, target);
    if (!self || !arg0) return kIOReturnNotReady;
    const auto *addr = static_cast<const UInt8 *>(arg0);
    const UInt32 len = static_cast<UInt32>(reinterpret_cast<uintptr_t>(arg1));
    auto &ic = self->core_.sc_ic;
    const bool initializing = ((ic.ic_if.if_flags & IFF_UP) && !(ic.ic_if.if_flags & IFF_RUNNING));
    const auto plan = RTWWCL::planMacUpdate(ic.ic_myaddr, addr, len, initializing);
    if (plan == RTWWCL::MacUpdate::Invalid) return kIOReturnBadArgument;
    if (plan == RTWWCL::MacUpdate::Busy) return kIOReturnBusy;
    if (!self->bsdInterface_ || !self->bsdInterface_->getIfnet()) return kIOReturnNotReady;
    if (ifnet_set_lladdr(self->bsdInterface_->getIfnet(), addr, len))
        return kIOReturnError;
    self->bsdInterface_->setProperty(kIOMACAddress, const_cast<UInt8 *>(addr), len);
    if (plan == RTWWCL::MacUpdate::Unchanged)
        return kIOReturnSuccess;
    memcpy(self->mac_.bytes, addr, 6);
    memcpy(ic.ic_myaddr, addr, 6);
    if_setlladdr(&ic.ic_if, addr);
    self->setProperty(kIOMACAddress, const_cast<UInt8 *>(addr), len);
    IOLog("RTWAirPort: setHardwareAddress %02x:%02x:%02x:%02x:%02x:%02x (running=%d)\n",
          addr[0], addr[1], addr[2], addr[3], addr[4], addr[5], self->running_ ? 1 : 0);
    if (self->running_) {
        ic.ic_wcl_mac_reconfig = true;
        self->quiesce(false);
        IOReturn err = self->enableStation();
        self->wclNotifyDriverState(err == kIOReturnSuccess
            ? IEEE80211_EVT_DRIVER_READY : IEEE80211_EVT_DRIVER_STOPPED);
        return err;
    }
    return kIOReturnSuccess;
}

IOReturn RTWUSBController::setHardwareAddress(const void *addr, UInt32 addrBytes) {
    if (!airPortIf_ || !addr) return kIOReturnError;
    IOWorkLoop *lease = nullptr;
    if (IOCommandGate *gate = copyGate(&lease)) {
        IOReturn err = gate->runAction(setHardwareAddrWCLGated,
            const_cast<void *>(addr), (void *)(uintptr_t)addrBytes);
        gate->release();
        lease->release();
        return err;
    }
    return kIOReturnNotReady;
}

IOReturn RTWUSBController::registerWithPolicyMaker(IOService *policyMaker) {
    static IOPMPowerState states[2] = {
        {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0}
    };
    pmPolicyMaker_ = policyMaker;
    return policyMaker ? policyMaker->registerPowerDriver(this, states, 2) : kIOReturnBadArgument;
}

void RTWUSBController::powerDownWCLHardware() {
    if (!present_ || !usbOpened_ || usbError_ != kIOReturnSuccess || sleeping_)
        return;
    if (family_ == RTW_WIFI_RTL8188EU) {
        (void)rtw88e_power_off(&core_);
    } else {
        write1(this, R92C_RF_CTRL, 0);
        uint16_t control = read2(this, R92C_CR);
        write2(this, R92C_CR, control & ~(R92C_CR_MACTXEN | R92C_CR_MACRXEN));
    }
}

void RTWUSBController::systemWillShutdown(IOOptionBits specifier) {
    if (specifier == kIOMessageSystemWillPowerOff ||
        specifier == kIOMessageSystemWillRestart) {
        if (reenumCall_)
            thread_call_cancel(reenumCall_);
        if (airPortIf_) {
            airPortIf_->stopWCL(true);
            airPortIf_->detach(this);
        }
        IOWorkLoop *lease = nullptr;
        IOCommandGate *gate = copyGate(&lease);
        if (gate) {
            gate->runAction(gated, (void *)SystemShutdown);
        } else {
            closing_ = true;
            running_ = false;
        }
        /* Run synchronous USB aborts and vendor power-off outside the
         * IO80211WorkQueue gate to avoid deadlocking against IOUSBHost. */
        if (rxPipe_)
            rxPipe_->abort(IOUSBHostIOSource::kAbortSynchronous);
        for (auto *p : txPipes_)
            if (p) p->abort(IOUSBHostIOSource::kAbortSynchronous);
        powerDownWCLHardware();
        if (gate) {
            gate->runAction(gated, (void *)SystemShutdownDrain);
            gate->release();
            lease->release();
        } else {
            sleeping_ = true;
            present_ = false;
        }
        if (rxPipe_) {
            rxPipe_->release();
            rxPipe_ = nullptr;
        }
        for (auto *&p : txPipes_) {
            if (p) {
                p->release();
                p = nullptr;
            }
        }
        closeUSBProvider();
        close8192DUProviders();
        releaseCCLogs();
        /* Do not forward to IO80211Controller::systemWillShutdown(): on macOS
         * 26.7.5 Tahoe it hangs shutdown and restart even after the Skywalk
         * interface is detached, USB pipes are drained/closed, and CCLogs are
         * stopped. IOPMrootDomain notifies RTWUSBWrapper, the USB device, and
         * all other IOPowerPlane members independently leaf-to-root. */
        return;
    }
    super::systemWillShutdown(specifier);
}

#endif /* AIRPORT_WCL */
