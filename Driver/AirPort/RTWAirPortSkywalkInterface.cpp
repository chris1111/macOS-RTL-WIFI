/* SPDX-License-Identifier: GPL-2.0-only */
/* Adapted from laobamac/itlwm AirportItlwmSkywalkInterface.cpp & WCL.cpp (GPL-2.0). */
#ifdef AIRPORT_WCL
#include "RTWAirPortSkywalkInterface.hpp"
#include "RTWUSBController.hpp"
#include "RTWNet80211Globals.hpp"
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSMetaClass.h>
#include <net80211/ieee80211_ioctl.h>
#include <net80211/ieee80211_node.h>
#include <net80211/ieee80211_priv.h>

#define super IO80211InfraProtocol
OSDefineMetaClassAndStructors(RTWAirPortSkywalkInterface, IO80211InfraProtocol)

struct RTWAirPortSkywalkInterface::CountryUpdate {
    RTWAirPortSkywalkInterface *interface;
    RTWUSBController *controller;
    IOCommandGate *gate;
    IO80211WorkQueue *queue;
    thread_call_t call;
};

static int rtwIeeeChanFlag2AppleScan(int flags) {
    int ret = 0;
    if (flags & IEEE80211_CHAN_2GHZ) ret |= APPLE80211_C_FLAG_2GHZ;
    if (flags & IEEE80211_CHAN_5GHZ) ret |= APPLE80211_C_FLAG_5GHZ;
    ret |= (APPLE80211_C_FLAG_ACTIVE | APPLE80211_C_FLAG_20MHZ);
    return ret;
}

static int rtwIeeeChanFlag2Apple(int flags, int bw) {
    int ret = 0;
    if (flags & IEEE80211_CHAN_2GHZ) ret |= APPLE80211_C_FLAG_2GHZ;
    if (flags & IEEE80211_CHAN_5GHZ) ret |= APPLE80211_C_FLAG_5GHZ;
    if (!(flags & IEEE80211_CHAN_PASSIVE)) ret |= APPLE80211_C_FLAG_ACTIVE;
    if (flags & IEEE80211_CHAN_DFS) ret |= APPLE80211_C_FLAG_DFS;
    if (bw == -1) {
        if (flags & IEEE80211_CHAN_VHT) {
            if ((flags & IEEE80211_CHAN_VHT160) || (flags & IEEE80211_CHAN_VHT80_80))
                ret |= APPLE80211_C_FLAG_160MHZ;
            if (flags & IEEE80211_CHAN_VHT80)
                ret |= APPLE80211_C_FLAG_80MHZ;
        } else if ((flags & IEEE80211_CHAN_HT40) && (flags & IEEE80211_CHAN_HT)) {
            ret |= APPLE80211_C_FLAG_40MHZ;
            if (flags & IEEE80211_CHAN_HT40U) ret |= APPLE80211_C_FLAG_EXT_ABV;
        } else if (flags & IEEE80211_CHAN_HT20) {
            ret |= APPLE80211_C_FLAG_20MHZ;
        } else if ((flags & IEEE80211_CHAN_CCK) || (flags & IEEE80211_CHAN_OFDM)) {
            ret |= APPLE80211_C_FLAG_10MHZ;
        }
    } else {
        switch (bw) {
        case IEEE80211_CHAN_WIDTH_80P80:
        case IEEE80211_CHAN_WIDTH_160: ret |= APPLE80211_C_FLAG_160MHZ; break;
        case IEEE80211_CHAN_WIDTH_80:  ret |= APPLE80211_C_FLAG_80MHZ;  break;
        case IEEE80211_CHAN_WIDTH_40:
            ret |= APPLE80211_C_FLAG_40MHZ;
            if (flags & IEEE80211_CHAN_HT40U) ret |= APPLE80211_C_FLAG_EXT_ABV;
            break;
        case IEEE80211_CHAN_WIDTH_20:  ret |= APPLE80211_C_FLAG_20MHZ;  break;
        default:
            if (flags & IEEE80211_CHAN_HT20) ret |= APPLE80211_C_FLAG_20MHZ;
            else if ((flags & IEEE80211_CHAN_CCK) || (flags & IEEE80211_CHAN_OFDM))
                ret |= APPLE80211_C_FLAG_10MHZ;
            break;
        }
    }
    return ret;
}

bool RTWAirPortSkywalkInterface::init(IOService *provider) {
    if (!IO80211InfraInterface::init())
        return false;
    controller_ = OSDynamicCast(RTWUSBController, provider);
    if (!controller_)
        return false;
    scanSource_ = controller_->scanDoneTimer();
    IOEthernetAddress address{};
    if (controller_->getHardwareAddress(&address) != kIOReturnSuccess)
        return false;
    memcpy(permanentMAC_, address.bytes, sizeof(permanentMAC_));
    if (!IO80211SkywalkInterface::init(provider, reinterpret_cast<ether_addr *>(&address)))
        return false;
    return initWCL();
}

void RTWAirPortSkywalkInterface::syncPermanentMAC(const uint8_t *mac) {
    if (mac) memcpy(permanentMAC_, mac, sizeof(permanentMAC_));
}

bool RTWAirPortSkywalkInterface::initWCL() {
    auto *queue = controller_->getWorkQueue();
    if (!queue) return false;
    joinTimer_ = IOTimerEventSource::timerEventSource(this, wclJoinTimeout);
    if (!joinTimer_) return false;
    if (queue->addEventSource(joinTimer_) != kIOReturnSuccess) {
        OSSafeReleaseNULL(joinTimer_);
        return false;
    }
    return true;
}

IOReturn RTWAirPortSkywalkInterface::stopWCLGated(
    OSObject *, void *arg0, void *arg1, void *, void *) {
    auto *self = static_cast<RTWAirPortSkywalkInterface *>(arg0);
    self->portAuthorized_ = false;
    if (!arg1)
        self->updateWCLLinkQuality(true);
    self->wclStopping_ = true;
    return kIOReturnSuccess;
}

void RTWAirPortSkywalkInterface::stopWCL(bool forShutdown) {
    if (RTWNet80211CommandGate)
        RTWNet80211CommandGate->runAction(stopWCLGated, this,
                                          reinterpret_cast<void *>(uintptr_t(forShutdown)));
    wclStopping_ = true;
    if (joinTimer_) {
        joinTimer_->cancelTimeout();
        if (joinTimer_->getWorkLoop())
            joinTimer_->getWorkLoop()->removeEventSource(joinTimer_);
        OSSafeReleaseNULL(joinTimer_);
    }
    if (scanSource_) {
        scanSource_->cancelTimeout();
        scanSource_ = nullptr;
    }
    scanPending_ = joinPending_ = joinDeferred_ = false;
    explicit_bzero(&deferredJoin_, sizeof(deferredJoin_));
    if (controller_) {
        ieee80211com *ic = controller_->ieee80211Controller();
        ic->ic_wcl_join_requested = false;
        ic->ic_wcl_scan_requested = false;
        explicit_bzero(ic->ic_psk, sizeof(ic->ic_psk));
    }
}

void RTWAirPortSkywalkInterface::free() {
    if (joinTimer_)
        stopWCL();
    super::free();
}

void RTWAirPortSkywalkInterface::deferWCLCountryUpdate() {
    auto *queue = controller_ ? controller_->getWorkQueue() : nullptr;
    if (wclStopping_ || !RTWNet80211CommandGate || !queue) return;
    auto *update = static_cast<CountryUpdate *>(IOMalloc(sizeof(CountryUpdate)));
    if (!update) return;
    update->call = thread_call_allocate(wclCountryUpdateThread, update);
    if (!update->call) {
        IOFree(update, sizeof(*update));
        return;
    }
    update->interface = this;
    update->controller = controller_;
    update->gate = RTWNet80211CommandGate;
    update->queue = queue;
    retain();
    controller_->retain();
    update->gate->retain();
    queue->retain();
    thread_call_enter(update->call);
}

void RTWAirPortSkywalkInterface::wclCountryUpdateThread(void *arg, void *) {
    auto *update = static_cast<CountryUpdate *>(arg);
    update->gate->runAction(wclCountryUpdateGated, update);
    thread_call_free(update->call);
    update->interface->release();
    update->controller->release();
    update->gate->release();
    update->queue->release();
    IOFree(update, sizeof(*update));
}

IOReturn RTWAirPortSkywalkInterface::wclCountryUpdateGated(
    OSObject *, void *arg, void *, void *, void *) {
    auto *update = static_cast<CountryUpdate *>(arg);
    if (update->interface->wclStopping_)
        return kIOReturnNotReady;
    if (!update->queue->inGate() || update->queue->onThread())
        return kIOReturnNotPermitted;
    update->interface->postMessage(APPLE80211_M_COUNTRY_CODE_CHANGED, nullptr, 0, false);
    return kIOReturnSuccess;
}

void RTWAirPortSkywalkInterface::updateWCLLinkQuality(bool force) {
    if (RTWNet80211CommandGate)
        RTWNet80211CommandGate->runAction(updateWCLLinkQualityGated, this,
                                          reinterpret_cast<void *>(uintptr_t(force)));
}

IOReturn RTWAirPortSkywalkInterface::updateWCLLinkQualityGated(
    OSObject *, void *arg0, void *arg1, void *, void *) {
    auto *self = static_cast<RTWAirPortSkywalkInterface *>(arg0);
    if (self->wclStopping_ || !self->controller_)
        return kIOReturnNotReady;
    auto *queue = self->controller_->getWorkQueue();
    if (!queue || !queue->inGate())
        return kIOReturnNotPermitted;
    auto *interface = self->mExpansionData ? self->getBSDInterface() : nullptr;
    if (!interface) {
        self->wclLinkQualityInterface_ = nullptr;
        self->wclReportedLinkQuality_ = -2;
        return kIOReturnNotReady;
    }
    auto *ic = self->controller_->ieee80211Controller();
    int quality = -2;
    if (self->portAuthorized_ && self->linkState() == kIO80211NetworkLinkUp &&
        (ifnet_flags(interface) & (IFF_UP | IFF_RUNNING)) == (IFF_UP | IFF_RUNNING) &&
        ic && ic->ic_state == IEEE80211_S_RUN && ic->ic_bss &&
        IEEE80211_ADDR_EQ(ic->ic_bss->ni_bssid, self->joinBSSID_)) {
        const int rssi = self->controller_->getRSSIdBm(ic->ic_bss);
        quality = rssi >= -70 ? 100 : (rssi >= -85 ? 50 : 20);
    }
    if (arg1 || quality != self->wclReportedLinkQuality_ ||
        interface != self->wclLinkQualityInterface_) {
        self->setLQM(static_cast<unsigned long long>(static_cast<long long>(quality)));
        self->wclReportedLinkQuality_ = quality;
        self->wclLinkQualityInterface_ = interface;
    }
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::wclCommand(
    OSObject *, void *a0, void *a1, void *a2, void *) {
    auto *self = static_cast<RTWAirPortSkywalkInterface *>(a0);
    if (self->wclStopping_ || !self->controller_)
        return kIOReturnNotReady;
    switch (uintptr_t(a1)) {
    case 0:  return self->beginWCLScan(static_cast<apple80211ScanRequest *>(a2));
    case 1:  return self->beginWCLJoin(static_cast<apple80211AssocCandidates *>(a2));
    case 2:  return self->abortWCLJoin();
    case 3:  return self->leaveWCLNetwork();
    case 4:  self->finishWCLScan(kIOReturnAborted); return kIOReturnSuccess;
    case 5:
        if (!a2 || !self->wclBssValid_) return kIOReturnNotReady;
        memcpy(a2, self->wclBssInfo_, sizeof(self->wclBssInfo_));
        return kIOReturnSuccess;
    case 6:  return self->copyWCLExtendedBss(a2);
    case 7:
        if (!a2 || !self->wclBssValid_ || !self->wclAssociatedBeacons_)
            return kIOReturnNotReady;
        memcpy(a2, self->wclBeaconInfo_, sizeof(self->wclBeaconInfo_));
        return kIOReturnSuccess;
    case 8:  return self->installWCLKey(static_cast<apple80211_key *>(a2));
    case 9:  return self->accessWCLRSN(static_cast<apple80211_rsn_ie_data *>(a2), true);
    case 10: return self->accessWCLRSN(static_cast<apple80211_rsn_ie_data *>(a2), false);
    case 11: self->clearWCLPMKSA(); return kIOReturnSuccess;
    case 12: self->handleWCLEvent(int(uintptr_t(a2)), nullptr); return kIOReturnSuccess;
    case 13: return self->copyWCLChannels(a2);
    case 14: return self->copyWCLTrafficCounters(a2);
    case 15:
        if (a2) {
            self->controller_->ieee80211Controller()->ic_wcl_scan_away_time_ms =
                RTWWCL::read32(static_cast<const uint8_t *>(a2));
        }
        return kIOReturnSuccess;
    default:
        return kIOReturnUnsupported;
    }
}

IOReturn RTWAirPortSkywalkInterface::setWCL_SCAN_REQ(apple80211ScanRequest *request) {
    return RTWNet80211CommandGate
        ? RTWNet80211CommandGate->runAction(wclCommand, this, nullptr, request)
        : kIOReturnNotReady;
}

IOReturn RTWAirPortSkywalkInterface::setWCL_SCAN_ABORT(void *) {
    return RTWNet80211CommandGate
        ? RTWNet80211CommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(4))
        : kIOReturnNotReady;
}

IOReturn RTWAirPortSkywalkInterface::setWCL_ASSOCIATE(apple80211AssocCandidates *request) {
    return RTWNet80211CommandGate
        ? RTWNet80211CommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(1), request)
        : kIOReturnNotReady;
}

IOReturn RTWAirPortSkywalkInterface::setWCL_JOIN_ABORT(apple80211_wcl_abort_join *) {
    return RTWNet80211CommandGate
        ? RTWNet80211CommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(2))
        : kIOReturnNotReady;
}

IOReturn RTWAirPortSkywalkInterface::setWCL_LEAVE_NETWORK(apple80211_leave_network *) {
    return RTWNet80211CommandGate
        ? RTWNet80211CommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(3))
        : kIOReturnNotReady;
}

IOReturn RTWAirPortSkywalkInterface::setCLEAR_PMKSA_CACHE(void *) {
    return RTWNet80211CommandGate
        ? RTWNet80211CommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(11))
        : kIOReturnNotReady;
}

IOReturn RTWAirPortSkywalkInterface::setCIPHER_KEY(apple80211_key *key) {
    return RTWNet80211CommandGate
        ? RTWNet80211CommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(8), key)
        : kIOReturnNotReady;
}

IOReturn RTWAirPortSkywalkInterface::setRSN_IE(apple80211_rsn_ie_data *data) {
    return RTWNet80211CommandGate
        ? RTWNet80211CommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(9), data)
        : kIOReturnNotReady;
}

IOReturn RTWAirPortSkywalkInterface::getRSN_IE(apple80211_rsn_ie_data *data) {
    return RTWNet80211CommandGate
        ? RTWNet80211CommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(10), data)
        : kIOReturnNotReady;
}

IOReturn RTWAirPortSkywalkInterface::getWCL_BSS_INFO(apple80211_beacon_msg *data) {
    if (!data) return kIOReturnBadArgument;
    return RTWNet80211CommandGate
        ? RTWNet80211CommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(5), data)
        : kIOReturnNotReady;
}

IOReturn RTWAirPortSkywalkInterface::getWCL_EXTENDED_BSS_INFO(apple80211_extended_bss_info *data) {
    if (!data) return kIOReturnBadArgument;
    return RTWNet80211CommandGate
        ? RTWNet80211CommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(6), data)
        : kIOReturnNotReady;
}

IOReturn RTWAirPortSkywalkInterface::getBEACON_INFO(apple80211_beacon_info_t *data) {
    if (!data || !RTWNet80211CommandGate) return kIOReturnNotReady;
    return RTWNet80211CommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(7), data);
}

IOReturn RTWAirPortSkywalkInterface::getCHANNELS_INFO(apple80211_channels_info *data) {
    if (!data) return kIOReturnBadArgument;
    if (!RTWNet80211CommandGate) return kIOReturnNotReady;
    return RTWNet80211CommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(13), data);
}

IOReturn RTWAirPortSkywalkInterface::getWCL_TRAFFIC_COUNTERS(apple80211_wcl_traffic_counters *data) {
    if (!data) return kIOReturnBadArgument;
    if (!RTWNet80211CommandGate) return kIOReturnNotReady;
    return RTWNet80211CommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(14), data);
}

IOReturn RTWAirPortSkywalkInterface::setWCL_SET_SCAN_HOME_AWAY_TIME(scanHomeAndAwayTime *data) {
    if (!data) return kIOReturnBadArgument;
    if (!RTWNet80211CommandGate) return kIOReturnNotReady;
    return RTWNet80211CommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(15), data);
}

IOReturn RTWAirPortSkywalkInterface::setWCL_UPDATE_FAST_LANE(apple80211_fastlane *data) {
    if (!data) return kIOReturnBadArgument;
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::getWCL_LOW_LATENCY_INFO(apple80211_low_latency_info *data) {
    if (!data) return kIOReturnBadArgument;
    bzero(data, 4);
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::setWCL_LINK_STATE_UPDATE(apple80211_wcl_update_link_state *data) {
    if (!data) return kIOReturnBadArgument;
    IOReturn status = IO80211InfraInterface::setWCL_LINK_STATE_UPDATE(data);
    if (status == kIOReturnSuccess)
        updateWCLLinkQuality(true);
    return status;
}

IOReturn RTWAirPortSkywalkInterface::beginWCLScan(apple80211ScanRequest *request) {
    RTWWCL::ScanRequest scan;
    if (!RTWWCL::decodeScan(request, 0x1550, scan))
        return kIOReturnBadArgument;
    if (!controller_->isStationReady())
        return kIOReturnNotReady;
    if (scanPending_ || joinPending_)
        return kIOReturnBusy;
    ieee80211com *ic = controller_->ieee80211Controller();
    if (!controller_->isStationRunning()) {
        IOReturn en = controller_->ensureStationEnabled();
        if (en != kIOReturnSuccess)
            return en;
    }
    if (ic->ic_state == IEEE80211_S_AUTH || ic->ic_state == IEEE80211_S_ASSOC)
        return kIOReturnBusy;
    if (scan.channelCount) {
        bool usable = false;
        for (unsigned ch = 1; ch <= IEEE80211_CHAN_MAX; ++ch) {
            if (ic->ic_channels[ch].ic_flags &&
                RTWWCL::scanChannelSelected(scan.channels, true, ch)) {
                usable = true;
                break;
            }
        }
        if (!usable)
            return kIOReturnUnsupported;
    }

    scanPending_ = true;
    scanCompleted_ = false;
    scanSkipCompletion_ = false;
    ic->ic_wcl_scan_requested = true;
    ic->ic_wcl_scan_active = (scan.type != 2);
    ic->ic_wcl_scan_ssid_length = (scan.type == 2) ? 0 : (uint8_t)scan.ssidLength;
    memcpy(ic->ic_wcl_scan_ssid, scan.ssid, sizeof(scan.ssid));
    ic->ic_wcl_scan_restricted = (scan.channelCount != 0);
    memcpy(ic->ic_wcl_scan_channels, scan.channels, sizeof(scan.channels));

    /* rtwn / Realtek USB backends lack off-channel background scanning.
     * When associated in RUN, serve the cached BSS tree without tearing down
     * the live connection (mirrors macOS-RTL-WIFI round-12 link protection). */
    if (ic->ic_state == IEEE80211_S_RUN) {
        unsigned visited = 0;
        for (ieee80211_node *ni = RB_MIN(ieee80211_tree, &ic->ic_tree);
             ni && visited++ < 256;
             ni = RB_NEXT(ieee80211_tree, &ic->ic_tree, ni)) {
            if (ni->ni_rsnie_tlv && ni->ni_rsnie_tlv_len > 0)
                publishWCLBeacon(ni, ni->ni_rsnie_tlv, ni->ni_rsnie_tlv_len);
        }
        if (ic->ic_bss && ic->ic_bss->ni_rsnie_tlv && ic->ic_bss->ni_rsnie_tlv_len > 0)
            publishWCLBeacon(ic->ic_bss, ic->ic_bss->ni_rsnie_tlv, ic->ic_bss->ni_rsnie_tlv_len);
        scanCompleted_ = true;
        if (scanSource_) {
            scanSource_->setTimeoutMS(50);
            scanSource_->enable();
        }
        return kIOReturnSuccess;
    }

    scanSkipCompletion_ = (ic->ic_state == IEEE80211_S_SCAN) &&
        ((scan.type != 2 && scan.ssidLength != 0) ||
         ic->ic_wcl_scan_ssid_length != 0 || ic->ic_des_esslen != 0);
    if (scanSource_) {
        scanSource_->setTimeoutMS(20000);
        scanSource_->enable();
    }
    IOReturn err = controller_->wclScanStart();
    if (err != kIOReturnSuccess) {
        scanPending_ = false;
        ic->ic_wcl_scan_requested = false;
        if (scanSource_) scanSource_->cancelTimeout();
        return err;
    }
    return kIOReturnSuccess;
}

void RTWAirPortSkywalkInterface::finishWCLScan(IOReturn status) {
    if (!scanPending_) return;
    scanPending_ = false;
    scanCompleted_ = false;
    if (scanSource_) scanSource_->cancelTimeout();
    controller_->ieee80211Controller()->ic_wcl_scan_requested = false;
    controller_->postMessage(this, RTWWCL::ScanDone, &status, sizeof(status), true);
}

void RTWAirPortSkywalkInterface::completeWCLScan() {
    if (!wclStopping_)
        finishWCLScan(scanCompleted_ ? kIOReturnSuccess : kIOReturnTimeout);
}

void RTWAirPortSkywalkInterface::publishWCLBeacon(
    const ieee80211_node *node, const uint8_t *ies, size_t length) {
    if (!node || node->ni_esslen > 32 || !RTWWCL::validIEs(ies, length))
        return;
    ieee80211com *ic = controller_->ieee80211Controller();
    if (!node->ni_chan || node->ni_chan == IEEE80211_CHAN_ANYC)
        return;
    unsigned channel = ieee80211_chan2ieee(ic, node->ni_chan);
    if (!channel || channel > 196)
        return;
    const size_t size = sizeof(RTWWCL::BeaconMetadata) + length;
    auto *metadata = static_cast<RTWWCL::BeaconMetadata *>(IOMalloc(size));
    if (!metadata) return;
    *metadata = {};
    metadata->ieLength = uint32_t(length);
    metadata->channelSpec = uint16_t(channel | (IEEE80211_IS_CHAN_5GHZ(node->ni_chan) ? 0xd000 : 0x1000));
    metadata->channel = uint8_t(channel);
    metadata->ssidLength = node->ni_esslen;
    memcpy(metadata->ssid, node->ni_essid, node->ni_esslen);
    memcpy(metadata->bssid, node->ni_bssid, 6);
    metadata->rssi = controller_->getRSSIdBm(node);
    metadata->noise = int16_t(controller_->getNoiseFloor());
    metadata->interval = node->ni_intval;
    metadata->capability = node->ni_capinfo;
    metadata->flags = RTWWCL::SSIDPresent | RTWWCL::RSSIValid;
    memcpy(metadata + 1, ies, length);
    metadata->ieLength = uint32_t(RTWWCL::selectWPA2TransitionMode(
        reinterpret_cast<uint8_t *>(metadata + 1), length));
    const size_t messageSize = sizeof(*metadata) + metadata->ieLength;
    if (assocNotified_ && IEEE80211_ADDR_EQ(node->ni_bssid, joinBSSID_)) {
        wclBssValid_ = (messageSize <= sizeof(wclBssInfo_));
        if (wclBssValid_) {
            bzero(wclBssInfo_, sizeof(wclBssInfo_));
            memcpy(wclBssInfo_, metadata, messageSize);
        }
    }
    controller_->postMessage(this, RTWWCL::ScanResult, metadata, messageSize, true);
    IOFree(metadata, size);
}

void RTWAirPortSkywalkInterface::clearWCLPMKSA() {
    auto *ic = controller_->ieee80211Controller();
    ieee80211_pmk *pmk;
    while ((pmk = TAILQ_FIRST(&ic->ic_pmksa))) {
        TAILQ_REMOVE(&ic->ic_pmksa, pmk, pmk_next);
        explicit_bzero(pmk, sizeof(*pmk));
        ::free(pmk);
    }
}

IOReturn RTWAirPortSkywalkInterface::installWCLKey(apple80211_key *key) {
    static_assert(sizeof(apple80211_key) == 0x94, "WCL cipher key layout");
    if (!key || !RTWWCL::validCipherKey(key->key_cipher_type, key->key_len,
            key->key_flags, key->key_index, key->key_rsc_len))
        return kIOReturnBadArgument;
    auto *ic = controller_->ieee80211Controller();
    auto *ni = ic->ic_bss;
    if (!ic->ic_wcl_enterprise || !ni || ic->ic_state != IEEE80211_S_RUN)
        return kIOReturnNotReady;
    if (key->key_cipher_type == APPLE80211_CIPHER_PMK ||
        key->key_cipher_type == APPLE80211_CIPHER_PMKSA ||
        key->key_cipher_type == APPLE80211_CIPHER_MSK) {
        if (!ieee80211_is_8021x_akm((enum ieee80211_akm)ni->ni_rsnakms))
            return kIOReturnBadArgument;
        uint8_t any = 0;
        for (auto byte : key->key_ea.octet) any |= byte;
        if (any && !IEEE80211_ADDR_EQ(key->key_ea.octet, ni->ni_bssid))
            return kIOReturnBadArgument;
        auto *pmk = ieee80211_pmksa_add(ic, (enum ieee80211_akm)ni->ni_rsnakms,
                                        ni->ni_macaddr, key->key, 0);
        return pmk ? kIOReturnSuccess : kIOReturnNoMemory;
    }
    return kIOReturnUnsupported;
}

IOReturn RTWAirPortSkywalkInterface::accessWCLRSN(apple80211_rsn_ie_data *data, bool write) {
    if (!data) return kIOReturnBadArgument;
    auto *ic = controller_->ieee80211Controller();
    if (write) {
        if (!RTWWCL::validRSNOverride(data->ie, data->len))
            return kIOReturnBadArgument;
        return kIOReturnUnsupported;
    }
    const uint8_t *ie = ic->ic_bss ? ic->ic_bss->ni_rsnie : nullptr;
    if (!ie) return kIOReturnNotReady;
    const size_t length = size_t(ie[1]) + 2;
    if (length > sizeof(data->ie)) return kIOReturnBadArgument;
    bzero(data, sizeof(*data));
    data->version = APPLE80211_VERSION;
    data->len = uint32_t(length);
    memcpy(data->ie, ie, length);
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::beginWCLJoin(apple80211AssocCandidates *request) {
    RTWWCL::JoinRequest join;
    if (!RTWWCL::decodeJoin(request, 0x2cc, join))
        return kIOReturnBadArgument;
    return startWCLJoin(join);
}

IOReturn RTWAirPortSkywalkInterface::startWCLJoin(RTWWCL::JoinRequest &join) {
    auto auth = RTWWCL::classifyLegacyAuth(join);
    const bool personal = (auth == RTWWCL::LegacyAuth::Personal);
    const bool enterprise = (auth == RTWWCL::LegacyAuth::Enterprise);
    const bool supported = (auth != RTWWCL::LegacyAuth::Invalid);
    ieee80211com *ic = controller_->ieee80211Controller();

    if (supported && !joinPending_ && ic->ic_wcl_mac_reconfig &&
        (ic->ic_if.if_flags & IFF_UP)) {
        deferredJoin_ = join;
        memcpy(joinBSSID_, join.bssid, sizeof(joinBSSID_));
        explicit_bzero(&join, sizeof(join));
        joinDeferred_ = joinPending_ = true;
        if (joinTimer_) joinTimer_->setTimeoutMS(35000);
        return kIOReturnSuccess;
    }
    if (!supported || !controller_->isStationReady() || joinPending_ || scanPending_) {
        explicit_bzero(&join, sizeof(join));
        return !supported ? kIOReturnUnsupported : kIOReturnBusy;
    }
    if (!controller_->isStationRunning()) {
        IOReturn en = controller_->ensureStationEnabled();
        if (en != kIOReturnSuccess) {
            explicit_bzero(&join, sizeof(join));
            return en;
        }
    }
    if (ic->ic_state == IEEE80211_S_RUN || ic->ic_state == IEEE80211_S_AUTH ||
        ic->ic_state == IEEE80211_S_ASSOC) {
        leaveWCLNetwork();
    }

    /* Hint target channel from survey cache before touching state. */
    unsigned hintChannel = 0;
    unsigned visited = 0;
    for (ieee80211_node *hn = RB_MIN(ieee80211_tree, &ic->ic_tree);
         hn && visited++ < 1024;
         hn = RB_NEXT(ieee80211_tree, &ic->ic_tree, hn)) {
        if (IEEE80211_ADDR_EQ(hn->ni_bssid, join.bssid) &&
            hn->ni_chan && hn->ni_chan != IEEE80211_CHAN_ANYC) {
            hintChannel = ieee80211_chan2ieee(ic, hn->ni_chan);
            break;
        }
    }
    if (!hintChannel && (join.channelSpec & 0xffU))
        hintChannel = join.channelSpec & 0xffU;

    ieee80211_disable_rsn(ic);
    ieee80211_disable_wep(ic);
    explicit_bzero(ic->ic_psk, sizeof(ic->ic_psk));
    clearWCLPMKSA();
    ic->ic_flags &= ~(IEEE80211_F_AUTO_JOIN | IEEE80211_F_PSK);
    ic->ic_wcl_enterprise = enterprise;

    if (personal || enterprise) {
        ieee80211_wpaparams wpa{};
        wpa.i_enabled = 1;
        if (join.upperAuth & (APPLE80211_AUTHTYPE_WPA | APPLE80211_AUTHTYPE_WPA_PSK))
            wpa.i_protos |= IEEE80211_WPA_PROTO_WPA1;
        if (join.upperAuth & (APPLE80211_AUTHTYPE_WPA2 | APPLE80211_AUTHTYPE_WPA2_PSK |
                              APPLE80211_AUTHTYPE_SHA256_PSK | APPLE80211_AUTHTYPE_SHA256_8021X))
            wpa.i_protos |= IEEE80211_WPA_PROTO_WPA2;
        if (join.upperAuth & (APPLE80211_AUTHTYPE_WPA_PSK | APPLE80211_AUTHTYPE_WPA2_PSK))
            wpa.i_akms |= IEEE80211_WPA_AKM_PSK;
        if (join.upperAuth & (APPLE80211_AUTHTYPE_WPA | APPLE80211_AUTHTYPE_WPA2))
            wpa.i_akms |= IEEE80211_WPA_AKM_8021X;
        if (join.upperAuth & APPLE80211_AUTHTYPE_SHA256_PSK) {
            wpa.i_akms |= IEEE80211_WPA_AKM_SHA256_PSK | IEEE80211_WPA_AKM_PSK;
        }
        if (join.upperAuth & APPLE80211_AUTHTYPE_SHA256_8021X)
            wpa.i_akms |= IEEE80211_WPA_AKM_SHA256_8021X;
        wpa.i_ciphers = IEEE80211_WPA_CIPHER_CCMP | IEEE80211_WPA_CIPHER_TKIP;
        if (join.rsnLength >= 8 && join.rsn[0] == IEEE80211_ELEMID_RSN &&
            join.rsn[4] == 0 && join.rsn[5] == 0x0f && join.rsn[6] == 0xac) {
            if (join.rsn[7] == 2) wpa.i_groupcipher = IEEE80211_WPA_CIPHER_TKIP;
            if (join.rsn[7] == 4) wpa.i_groupcipher = IEEE80211_WPA_CIPHER_CCMP;
        }
        int error = ieee80211_ioctl_setwpaparms(ic, &wpa);
        if (error && error != ENETRESET) {
            explicit_bzero(&join, sizeof(join));
            return kIOReturnBadArgument;
        }
        if (personal) {
            memcpy(ic->ic_psk, join.key, sizeof(ic->ic_psk));
            ic->ic_flags |= IEEE80211_F_PSK;
        } else if (join.keyLength == IEEE80211_PMK_LEN) {
            bool cached = true;
            if (join.upperAuth & (APPLE80211_AUTHTYPE_WPA | APPLE80211_AUTHTYPE_WPA2))
                cached = ieee80211_pmksa_add(ic, IEEE80211_AKM_8021X, join.bssid, join.key, 0) != nullptr;
            if (cached && (join.upperAuth & APPLE80211_AUTHTYPE_SHA256_8021X))
                cached = ieee80211_pmksa_add(ic, IEEE80211_AKM_SHA256_8021X, join.bssid, join.key, 0) != nullptr;
            if (!cached) {
                clearWCLPMKSA();
                explicit_bzero(&join, sizeof(join));
                return kIOReturnNoMemory;
            }
        }
    } else if (auth == RTWWCL::LegacyAuth::Wep) {
        ieee80211_nwkey keys{};
        keys.i_wepon = IEEE80211_NWKEY_WEP;
        keys.i_defkid = join.keyIndex + 1;
        keys.i_key[join.keyIndex].i_keylen = int(join.keyLength);
        keys.i_key[join.keyIndex].i_keydat = join.key;
        int error = ieee80211_ioctl_setnwkeys(ic, &keys);
        if (error && error != ENETRESET) {
            explicit_bzero(&join, sizeof(join));
            return kIOReturnBadArgument;
        }
    }

    ic->ic_des_esslen = join.ssidLength;
    memcpy(ic->ic_des_essid, join.ssid, sizeof(ic->ic_des_essid));
    memcpy(ic->ic_des_bssid, join.bssid, 6);
    memcpy(joinBSSID_, join.bssid, 6);
    ic->ic_flags |= IEEE80211_F_DESBSSID;
    ic->ic_join_chan_hint = uint8_t(hintChannel);
    ic->ic_wcl_join_requested = true;
    ic->ic_wcl_scan_requested = false;
    currentAuthLower_ = join.lowerAuth;
    currentAuthUpper_ = join.upperAuth;
    explicit_bzero(&join, sizeof(join));

    controller_->markWCLJoinRequested(true, false);
    wclBssValid_ = false;
    joinPending_ = true;
    assocNotified_ = firstBeaconNotified_ = portAuthorized_ = false;
    wclAssociatedBeacons_ = 0;
    bzero(wclBeaconInfo_, sizeof(wclBeaconInfo_));
    disassocIsVoluntary_ = false;
    if (joinTimer_) joinTimer_->setTimeoutMS(35000);

    if (ic->ic_state != IEEE80211_S_SCAN) {
        IOReturn err = controller_->wclScanStart();
        if (err != kIOReturnSuccess) {
            joinPending_ = false;
            if (joinTimer_) joinTimer_->cancelTimeout();
            ic->ic_wcl_join_requested = false;
            controller_->markWCLJoinRequested(false, false);
            clearWCLPMKSA();
            ic->ic_wcl_enterprise = false;
            explicit_bzero(ic->ic_psk, sizeof(ic->ic_psk));
            return err;
        }
    }
    return kIOReturnSuccess;
}

void RTWAirPortSkywalkInterface::resumeWCLJoin() {
    if (!joinDeferred_ || wclStopping_) return;
    RTWWCL::JoinRequest join = deferredJoin_;
    explicit_bzero(&deferredJoin_, sizeof(deferredJoin_));
    joinDeferred_ = joinPending_ = false;
    if (joinTimer_) joinTimer_->cancelTimeout();
    IOReturn status = startWCLJoin(join);
    explicit_bzero(&join, sizeof(join));
    if (status != kIOReturnSuccess) {
        joinPending_ = true;
        finishWCLJoin(1, 0, status);
    }
}

void RTWAirPortSkywalkInterface::finishWCLJoin(
    uint16_t status, uint16_t reason, IOReturn driverStatus) {
    if (!joinPending_) return;
    RTWWCL::ConnectionEvent event{};
    event.status = status;
    event.reason = reason;
    memcpy(event.peers[0].bssid, joinBSSID_, 6);
    event.peers[0].driverStatus = driverStatus;
    joinPending_ = false;
    joinDeferred_ = false;
    explicit_bzero(&deferredJoin_, sizeof(deferredJoin_));
    if (joinTimer_) joinTimer_->cancelTimeout();
    controller_->postMessage(this, RTWWCL::ConnectComplete, &event, sizeof(event), true);
    IOLog("RTWAirPort: ConnectComplete status=%u reason=%u driver=0x%08x\n",
          (unsigned)status, (unsigned)reason, (unsigned)driverStatus);
    if (status) {
        portAuthorized_ = false;
        updateWCLLinkQuality(true);
        ieee80211com *ic = controller_->ieee80211Controller();
        ic->ic_wcl_join_requested = false;
        controller_->markWCLJoinRequested(false, disassocIsVoluntary_);
        clearWCLPMKSA();
        ic->ic_wcl_enterprise = false;
        explicit_bzero(ic->ic_psk, sizeof(ic->ic_psk));
    }
}

void RTWAirPortSkywalkInterface::wclJoinTimeout(OSObject *owner, IOTimerEventSource *) {
    auto *self = OSDynamicCast(RTWAirPortSkywalkInterface, owner);
    if (self && !self->wclStopping_) {
        self->finishWCLJoin(1, 1004, kIOReturnTimeout);
        self->leaveWCLNetwork();
    }
}

IOReturn RTWAirPortSkywalkInterface::leaveWCLNetwork() {
    ieee80211com *ic = controller_->ieee80211Controller();
    portAuthorized_ = false;
    updateWCLLinkQuality(true);
    joinPending_ = false;
    joinDeferred_ = false;
    explicit_bzero(&deferredJoin_, sizeof(deferredJoin_));
    if (joinTimer_) joinTimer_->cancelTimeout();
    ic->ic_wcl_join_requested = false;
    wclAssociatedBeacons_ = 0;
    wclBssValid_ = false;
    disassocIsVoluntary_ = true;
    ic->ic_deauth_reason = IEEE80211_REASON_AUTH_LEAVE;
    controller_->wclLeaveNetwork();
    ieee80211_disable_rsn(ic);
    ieee80211_disable_wep(ic);
    explicit_bzero(ic->ic_psk, sizeof(ic->ic_psk));
    clearWCLPMKSA();
    ic->ic_wcl_enterprise = false;
    ic->ic_flags &= ~(IEEE80211_F_PSK | IEEE80211_F_DESBSSID);
    ic->ic_des_esslen = 0;
    bzero(ic->ic_des_essid, sizeof(ic->ic_des_essid));
    controller_->markWCLJoinRequested(false, true);
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::abortWCLJoin() {
    leaveWCLNetwork();
    controller_->postMessage(this, RTWWCL::JoinAbortComplete, nullptr, 0, true);
    return kIOReturnSuccess;
}

void RTWAirPortSkywalkInterface::handleWCLLink(bool up) {
    if (wclStopping_) return;
    portAuthorized_ = up;
    if (!up && wclLinkIndicated_) {
        RTWWCL::LinkStatusEvent event{};
        memcpy(event.bssid, joinBSSID_, sizeof(event.bssid));
        event.reason = 255;
        wclLinkIndicated_ = false;
        wclBssValid_ = false;
        IOLog("RTWAirPort: LinkStatus(DOWN)\n");
        controller_->postMessage(this, RTWWCL::LinkStatus, &event, sizeof(event), true);
    }
    if (up && joinPending_ && firstBeaconNotified_)
        finishWCLJoin(0, 0, kIOReturnSuccess);
    updateWCLLinkQuality(true);
}

void RTWAirPortSkywalkInterface::handleWCLEvent(int code, void *data) {
    if (wclStopping_ || !controller_) return;
    auto *queue = controller_->getWorkQueue();
    if ((code == IEEE80211_EVT_DRIVER_RESET_BEGIN ||
         code == IEEE80211_EVT_DRIVER_READY ||
         code == IEEE80211_EVT_DRIVER_STOPPED) && queue && !queue->inGate()) {
        if (RTWNet80211CommandGate) {
            RTWNet80211CommandGate->runAction(wclCommand, this,
                reinterpret_cast<void *>(12), reinterpret_cast<void *>(uintptr_t(code)));
        }
        return;
    }
    ieee80211com *ic = controller_->ieee80211Controller();
    switch (code) {
    case IEEE80211_EVT_COUNTRY_CODE_UPDATE:
        deferWCLCountryUpdate();
        break;
    case IEEE80211_EVT_DRIVER_RESET_BEGIN: {
        portAuthorized_ = false;
        updateWCLLinkQuality(true);
        if (ic->ic_wcl_mac_reconfig) break;
        uint32_t reset = 0;
        controller_->postMessage(this, RTWWCL::ResetInterface, &reset, sizeof(reset), true);
        break;
    }
    case IEEE80211_EVT_DRIVER_READY:
    case IEEE80211_EVT_DRIVER_STOPPED: {
        const bool ready = (code == IEEE80211_EVT_DRIVER_READY);
        if (!ready) {
            finishWCLScan(ic->ic_wcl_mac_reconfig ? kIOReturnAborted : kIOReturnOffline);
            finishWCLJoin(1, 0, kIOReturnOffline);
            portAuthorized_ = false;
            updateWCLLinkQuality(true);
            ic->ic_wcl_join_requested = false;
            controller_->markWCLJoinRequested(false, disassocIsVoluntary_);
            clearWCLPMKSA();
            ic->ic_wcl_enterprise = false;
            explicit_bzero(ic->ic_psk, sizeof(ic->ic_psk));
        }
        if (RTWWCL::consumeMacReconfiguration(ic->ic_wcl_mac_reconfig, ready)) {
            if (ready) resumeWCLJoin();
            break;
        }
        if (ready) {
            uint32_t reset = 1;
            controller_->postMessage(this, RTWWCL::ResetInterface, &reset, sizeof(reset), true);
        }
        RTWWCL::DriverAvailability event{};
        event.version = 3;
        event.available = ready ? 1U : 0U;
        event.reason = ready ? 0xe0821803U : 0xe0821804U;
        controller_->postMessage(this, RTWWCL::DriverAvailable, &event, sizeof(event), true);
        if (ready) resumeWCLJoin();
        break;
    }
    case IEEE80211_EVT_BEACON: {
        auto *beacon = static_cast<ieee80211_beacon_event *>(data);
        if (!beacon || !beacon->node) break;
        if (assocNotified_ && (joinPending_ || portAuthorized_) &&
            IEEE80211_ADDR_EQ(beacon->node->ni_bssid, joinBSSID_) &&
            beacon->frame && beacon->frame_length >= 36 &&
            beacon->frame_length <= 0x800 &&
            (beacon->frame[0] & 0xfc) == IEEE80211_FC0_SUBTYPE_BEACON) {
            uint32_t length = uint32_t(beacon->frame_length);
            bzero(wclBeaconInfo_, sizeof(wclBeaconInfo_));
            memcpy(wclBeaconInfo_, &length, sizeof(length));
            memcpy(wclBeaconInfo_ + 4, beacon->frame, length);
            ++wclAssociatedBeacons_;
            ++wclLqmBeacons_;
            if (portAuthorized_ && (wclLqmBeacons_ % 8 == 0)) {
                RTWWCL::LqmBeaconUpdate update;
                if (RTWWCL::makeBeaconUpdate(uint32_t(wclLqmBeacons_ - wclLqmReportedBeacons_), update)) {
                    controller_->postMessage(this, RTWWCL::LqmUpdate, &update, sizeof(update), true);
                    wclLqmReportedBeacons_ = wclLqmBeacons_;
                }
                updateWCLLinkQuality();
            }
        }
        if (scanPending_ || joinPending_ || ic->ic_state == IEEE80211_S_SCAN ||
            (portAuthorized_ && IEEE80211_ADDR_EQ(beacon->node->ni_bssid, joinBSSID_))) {
            publishWCLBeacon(beacon->node, beacon->ies, beacon->length);
        }
        if (joinPending_ && assocNotified_ && !firstBeaconNotified_ &&
            IEEE80211_ADDR_EQ(beacon->node->ni_bssid, joinBSSID_)) {
            if (!wclBssValid_) break;
            RTWWCL::FirstBeaconEvent event{};
            memcpy(event.peer.bssid, joinBSSID_, 6);
            firstBeaconNotified_ = true;
            RTWWCL::LinkStatusEvent link{};
            memcpy(link.bssid, joinBSSID_, sizeof(link.bssid));
            link.up = 1;
            link.reason = 255;
            wclLinkIndicated_ = true;
            controller_->postMessage(this, RTWWCL::LinkStatus, &link, sizeof(link), true);
            controller_->postMessage(this, RTWWCL::FirstBeacon, &event, sizeof(event), true);
            IOLog("RTWAirPort: FirstBeacon + LinkStatus(UP) portAuth=%d\n", portAuthorized_ ? 1 : 0);
            if (portAuthorized_)
                finishWCLJoin(0, 0, kIOReturnSuccess);
        }
        break;
    }
    case IEEE80211_EVT_SCAN_DONE:
        if (scanPending_) {
            if (scanSkipCompletion_) {
                scanSkipCompletion_ = false;
            } else {
                scanCompleted_ = true;
                if (scanSource_) {
                    scanSource_->setTimeoutMS(0);
                    scanSource_->enable();
                }
            }
        }
        break;
    case IEEE80211_EVT_STA_ASSOC_DONE:
        if (joinPending_ && !assocNotified_) {
            RTWWCL::AssociationEvent event{};
            event.status = ic->ic_assoc_status;
            memcpy(event.bssid, joinBSSID_, 6);
            event.driverStatus = event.status ? kIOReturnError : kIOReturnSuccess;
            assocNotified_ = !event.status;
            controller_->postMessage(this, RTWWCL::AssocComplete, &event, sizeof(event), true);
            IOLog("RTWAirPort: AssocComplete status=%u\n", (unsigned)event.status);
            if (event.status)
                finishWCLJoin(event.status, 0, kIOReturnError);
        }
        break;
    case IEEE80211_EVT_STA_DEAUTH: {
        portAuthorized_ = false;
        updateWCLLinkQuality(true);
        RTWWCL::DeauthEvent event{};
        event.reason = ic->ic_deauth_reason;
        if (ic->ic_bss) memcpy(event.bssid, ic->ic_bss->ni_bssid, 6);
        IOLog("RTWAirPort: Deauth/Disassoc reason=%u state=%d portValid=%d joinPending=%d\n",
              (unsigned)event.reason, (int)ic->ic_state,
              ic->ic_bss ? ic->ic_bss->ni_port_valid : -1, joinPending_ ? 1 : 0);
        controller_->postMessage(this, RTWWCL::Deauth, &event, sizeof(event), true);
        finishWCLJoin(1, event.reason, kIOReturnOffline);
        break;
    }
    default:
        break;
    }
}

IOReturn RTWAirPortSkywalkInterface::getWCL_VALID_CHANNEL_COUNT(unsigned long *count) {
    if (!count) return kIOReturnBadArgument;
    *count = 0;
    ieee80211com *ic = controller_->ieee80211Controller();
    for (unsigned i = 1; i < IEEE80211_CHAN_MAX; ++i)
        if (isset(ic->ic_chan_active, i)) ++*count;
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::getWCL_CHANNELS_INFO(apple80211ChannelInfo *data) {
    if (!data) return kIOReturnBadArgument;
    auto *info = reinterpret_cast<RTWWCL::ChannelInfo *>(data);
    bzero(info, sizeof(*info));
    ieee80211com *ic = controller_->ieee80211Controller();
    for (unsigned i = 1; i < IEEE80211_CHAN_MAX && info->count < 400; ++i) {
        if (!isset(ic->ic_chan_active, i)) continue;
        const ieee80211_channel *channel = &ic->ic_channels[i];
        auto &entry = info->channels[info->count++];
        entry.channel = uint8_t(i);
        entry.channelSpec = uint16_t(i | (IEEE80211_IS_CHAN_5GHZ(channel) ? 0xd000 : 0x1000));
        if (channel->ic_flags & IEEE80211_CHAN_DFS) entry.flags |= 2;
        if (channel->ic_flags & IEEE80211_CHAN_PASSIVE) entry.flags |= 4;
    }
    apple80211_country_code_data country{};
    if (controller_->getCOUNTRY_CODE(static_cast<OSObject *>(this), &country) == kIOReturnSuccess)
        memcpy(info->country, country.cc, 3);
    return info->count ? kIOReturnSuccess : kIOReturnNotReady;
}

IOReturn RTWAirPortSkywalkInterface::copyWCLChannels(void *data) {
    auto *info = static_cast<RTWWCL::NativeChannelInfo *>(data);
    bzero(info, sizeof(*info));
    ieee80211com *ic = controller_->ieee80211Controller();
    for (unsigned i = 1; i <= IEEE80211_CHAN_MAX; ++i) {
        const ieee80211_channel *channel = &ic->ic_channels[i];
        if (!isset(ic->ic_chan_active, i) || !channel->ic_freq) continue;
        RTWWCL::appendChannel(*info, i, IEEE80211_IS_CHAN_5GHZ(channel),
            (channel->ic_flags & IEEE80211_CHAN_DFS) != 0,
            (channel->ic_flags & IEEE80211_CHAN_PASSIVE) != 0,
            IEEE80211_IS_CHAN_HT40(channel) || IEEE80211_IS_CHAN_VHT40(channel),
            IEEE80211_IS_CHAN_VHT80(channel));
    }
    apple80211_country_code_data country{};
    if (controller_->getCOUNTRY_CODE(static_cast<OSObject *>(this), &country) == kIOReturnSuccess)
        memcpy(info->country, country.cc, sizeof(country.cc));
    return info->count ? kIOReturnSuccess : kIOReturnNotReady;
}

IOReturn RTWAirPortSkywalkInterface::copyWCLTrafficCounters(void *data) {
    ieee80211com *ic = controller_->ieee80211Controller();
    uint64_t timestamp = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &timestamp);
    const auto counters = RTWWCL::makeTrafficCounters(
        ic->ic_wcl_tx_packets, ic->ic_wcl_rx_packets, timestamp);
    memcpy(data, &counters, sizeof(counters));
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::copyWCLExtendedBss(void *data) {
    ieee80211com *ic = controller_->ieee80211Controller();
    if (!data || !ic->ic_bss || ic->ic_state != IEEE80211_S_RUN)
        return kIOReturnNotReady;
    static_assert(sizeof(apple80211_rate_set_data) == 0xbc, "Extended BSS rates size");
    static_assert(sizeof(apple80211_mcs_index_set_data) == 0x10, "Extended BSS MCS size");
    auto *bytes = static_cast<uint8_t *>(data);
    bzero(bytes, 0x214);
    IOReturn status = getRATE_SET(reinterpret_cast<apple80211_rate_set_data *>(bytes));
    if (status) return status;
    status = getMCS_INDEX_SET(reinterpret_cast<apple80211_mcs_index_set_data *>(bytes + 0xbc));
    if (status) return status;
    apple80211_vht_mcs_index_set_data vht{};
    vht.version = APPLE80211_VERSION;
    vht.mcs_map = 0xffff;
    if (ic->ic_bss->ni_flags & IEEE80211_NODE_VHT)
        vht.mcs_map = ic->ic_bss->ni_vht_mcsinfo.tx_mcs_map;
    memcpy(bytes + 0xcc, &vht, sizeof(vht));
    uint32_t heVersion = APPLE80211_VERSION;
    uint16_t heMap = 0xffff;
    memcpy(bytes + 0xd4, &heVersion, sizeof(heVersion));
    memcpy(bytes + 0xd8, &heMap, sizeof(heMap));
    if (ic->ic_flags & IEEE80211_F_RSNON)
        ieee80211_add_rsn(bytes + 0x113, ic, ic->ic_bss);
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::getSSID(apple80211_ssid_data *sd) {
    if (!sd) return kIOReturnBadArgument;
    ieee80211com *ic = controller_->ieee80211Controller();
    if (ic->ic_state == IEEE80211_S_RUN && ic->ic_bss) {
        bzero(sd, sizeof(*sd));
        sd->version = APPLE80211_VERSION;
        sd->ssid_len = uint32_t(MIN(ic->ic_bss->ni_esslen, sizeof(sd->ssid_bytes)));
        memcpy(sd->ssid_bytes, ic->ic_bss->ni_essid, sd->ssid_len);
        return kIOReturnSuccess;
    }
    return 6;
}

IOReturn RTWAirPortSkywalkInterface::getAUTH_TYPE(apple80211_authtype_data *ad) {
    if (!ad) return kIOReturnBadArgument;
    ad->version = APPLE80211_VERSION;
    ad->authtype_lower = currentAuthLower_;
    ad->authtype_upper = currentAuthUpper_;
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::setAUTH_TYPE(apple80211_authtype_data *ad) {
    if (!ad) return kIOReturnBadArgument;
    currentAuthLower_ = ad->authtype_lower;
    currentAuthUpper_ = ad->authtype_upper;
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::getPHY_MODE(apple80211_phymode_data *pd) {
    if (!pd) return kIOReturnBadArgument;
    ieee80211com *ic = controller_->ieee80211Controller();
    pd->version = APPLE80211_VERSION;
    pd->phy_mode = APPLE80211_MODE_11B | APPLE80211_MODE_11G | APPLE80211_MODE_11N;
    bool has5G = false;
    for (unsigned ch = 36; ch <= IEEE80211_CHAN_MAX; ++ch) {
        if (ic->ic_channels[ch].ic_flags & IEEE80211_CHAN_5GHZ) {
            has5G = true;
            break;
        }
    }
    if (has5G) pd->phy_mode |= APPLE80211_MODE_11A;
    if (ic->ic_flags & IEEE80211_F_VHTON) pd->phy_mode |= APPLE80211_MODE_11AC;
    switch (ic->ic_curmode) {
    case IEEE80211_MODE_11A:  pd->active_phy_mode = APPLE80211_MODE_11A;  break;
    case IEEE80211_MODE_11B:  pd->active_phy_mode = APPLE80211_MODE_11B;  break;
    case IEEE80211_MODE_11G:  pd->active_phy_mode = APPLE80211_MODE_11G;  break;
    case IEEE80211_MODE_11N:  pd->active_phy_mode = APPLE80211_MODE_11N;  break;
    case IEEE80211_MODE_11AC: pd->active_phy_mode = APPLE80211_MODE_11AC; break;
    default:                  pd->active_phy_mode = APPLE80211_MODE_AUTO; break;
    }
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::getCHANNEL(apple80211_channel_data *cd) {
    if (!cd) return kIOReturnBadArgument;
    ieee80211com *ic = controller_->ieee80211Controller();
    if (ic->ic_state == IEEE80211_S_RUN && ic->ic_bss &&
        ic->ic_bss->ni_chan && ic->ic_bss->ni_chan != IEEE80211_CHAN_ANYC) {
        bzero(cd, sizeof(*cd));
        cd->version = APPLE80211_VERSION;
        cd->channel.version = APPLE80211_VERSION;
        cd->channel.channel = ieee80211_chan2ieee(ic, ic->ic_bss->ni_chan);
        cd->channel.flags = rtwIeeeChanFlag2Apple(ic->ic_bss->ni_chan->ic_flags, ic->ic_bss->ni_chw);
        return kIOReturnSuccess;
    }
    return 6;
}

IOReturn RTWAirPortSkywalkInterface::getSTATE(apple80211_state_data *sd) {
    if (!sd) return kIOReturnBadArgument;
    bzero(sd, sizeof(*sd));
    sd->version = APPLE80211_VERSION;
    sd->state = controller_->ieee80211Controller()->ic_state;
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::getMCS_INDEX_SET(apple80211_mcs_index_set_data *ad) {
    if (!ad) return kIOReturnBadArgument;
    ieee80211com *ic = controller_->ieee80211Controller();
    if (ic->ic_state == IEEE80211_S_RUN && ic->ic_bss) {
        bzero(ad, sizeof(*ad));
        ad->version = APPLE80211_VERSION;
        const size_t n = MIN(sizeof(ic->ic_bss->ni_rxmcs), sizeof(ad->mcs_set_map));
        memcpy(ad->mcs_set_map, ic->ic_bss->ni_rxmcs, n);
        return kIOReturnSuccess;
    }
    return 6;
}

IOReturn RTWAirPortSkywalkInterface::getVHT_MCS_INDEX_SET(apple80211_vht_mcs_index_set_data *data) {
    if (!data) return kIOReturnBadArgument;
    ieee80211com *ic = controller_->ieee80211Controller();
    if (!ic->ic_bss || ic->ic_curmode != IEEE80211_MODE_11AC) return kIOReturnError;
    bzero(data, sizeof(*data));
    data->version = APPLE80211_VERSION;
    data->mcs_map = ic->ic_bss->ni_vht_mcsinfo.tx_mcs_map;
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::getMCS_VHT(apple80211_mcs_vht_data *data) {
    if (!data) return kIOReturnBadArgument;
    ieee80211com *ic = controller_->ieee80211Controller();
    if (!ic->ic_bss || ic->ic_curmode != IEEE80211_MODE_11AC) return kIOReturnError;
    bzero(data, sizeof(*data));
    data->version = APPLE80211_VERSION;
    data->guard_interval = (ieee80211_node_supports_vht_sgi80(ic->ic_bss) ||
                            ieee80211_node_supports_vht_sgi160(ic->ic_bss))
        ? APPLE80211_GI_SHORT : APPLE80211_GI_LONG;
    data->index = uint32_t(ic->ic_bss->ni_txmcs);
    data->nss = controller_->getTxNSS();
    switch (ic->ic_bss->ni_chw) {
    case IEEE80211_CHAN_WIDTH_40:    data->bw = 40;  break;
    case IEEE80211_CHAN_WIDTH_80:    data->bw = 80;  break;
    case IEEE80211_CHAN_WIDTH_80P80:
    case IEEE80211_CHAN_WIDTH_160:   data->bw = 160; break;
    default:                         data->bw = 20;  break;
    }
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::getRATE_SET(apple80211_rate_set_data *ad) {
    if (!ad) return kIOReturnBadArgument;
    ieee80211com *ic = controller_->ieee80211Controller();
    if (ic->ic_state == IEEE80211_S_RUN && ic->ic_bss) {
        bzero(ad, sizeof(*ad));
        ad->version = APPLE80211_VERSION;
        const size_t maxRates = sizeof(ad->rates) / sizeof(ad->rates[0]);
        const size_t n = MIN(size_t(ic->ic_bss->ni_rates.rs_nrates), maxRates);
        ad->num_rates = uint32_t(n);
        for (size_t i = 0; i < n; ++i) {
            ad->rates[i].version = APPLE80211_VERSION;
            ad->rates[i].rate = ic->ic_bss->ni_rates.rs_rates[i];
            ad->rates[i].flags = 0;
        }
        return kIOReturnSuccess;
    }
    return 6;
}

IOReturn RTWAirPortSkywalkInterface::getOP_MODE(apple80211_opmode_data *od) {
    if (!od) return kIOReturnBadArgument;
    od->version = APPLE80211_VERSION;
    od->op_mode = APPLE80211_M_STA;
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::getTXPOWER(apple80211_txpower_data *txd) {
    if (!txd) return kIOReturnBadArgument;
    ieee80211com *ic = controller_->ieee80211Controller();
    if (ic->ic_state == IEEE80211_S_RUN) {
        bzero(txd, sizeof(*txd));
        txd->version = APPLE80211_VERSION;
        txd->txpower = ic->ic_txpower;
        txd->txpower_unit = APPLE80211_UNIT_PERCENT;
        return kIOReturnSuccess;
    }
    return 6;
}

IOReturn RTWAirPortSkywalkInterface::getRATE(apple80211_rate_data *rd) {
    if (!rd) return kIOReturnBadArgument;
    ieee80211com *ic = controller_->ieee80211Controller();
    if (!ic->ic_bss || ic->ic_state != IEEE80211_S_RUN) return 6;
    bzero(rd, sizeof(*rd));
    rd->version = APPLE80211_VERSION;
    rd->num_radios = 1;
    int sgi = ieee80211_node_supports_sgi(ic->ic_bss);
    int nss = controller_->getTxNSS();
    if (ic->ic_curmode == IEEE80211_MODE_11AC && (ic->ic_bss->ni_flags & IEEE80211_NODE_VHT)) {
        int index = sgi ? 1 : 0;
        switch (ic->ic_bss->ni_chw) {
        case IEEE80211_CHAN_WIDTH_40:    index += 4;  break;
        case IEEE80211_CHAN_WIDTH_80:    index += 8;  break;
        case IEEE80211_CHAN_WIDTH_80P80:
        case IEEE80211_CHAN_WIDTH_160:   index += 12; break;
        default: break;
        }
        index += 2 * (nss > 0 ? nss - 1 : 0);
        const struct ieee80211_vht_rateset *rs = &ieee80211_std_ratesets_11ac[index];
        rd->rate[0] = rs->rates[ic->ic_bss->ni_txmcs % rs->nrates] / 2;
    } else if (ic->ic_bss->ni_flags & IEEE80211_NODE_HT) {
        int is40 = (ic->ic_bss->ni_chw == IEEE80211_CHAN_WIDTH_40);
        int mcs = ic->ic_bss->ni_txmcs;
        int index = sgi ? 1 : 0;
        if (is40) index += (IEEE80211_HT_RATESET_MIMO4_SGI + 1);
        index += 2 * (mcs / 8);
        rd->rate[0] = ieee80211_std_ratesets_11n[index].rates[mcs % 8] / 2;
    } else if (ic->ic_bss->ni_txrate < ic->ic_bss->ni_rates.rs_nrates) {
        rd->rate[0] = (ic->ic_bss->ni_rates.rs_rates[ic->ic_bss->ni_txrate] & IEEE80211_RATE_VAL) / 2;
    }
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::getBSSID(apple80211_bssid_data *bd) {
    if (!bd) return kIOReturnBadArgument;
    ieee80211com *ic = controller_->ieee80211Controller();
    if (ic->ic_state == IEEE80211_S_RUN && ic->ic_bss) {
        bzero(bd, sizeof(*bd));
        bd->version = APPLE80211_VERSION;
        memcpy(bd->bssid.octet, ic->ic_bss->ni_bssid, APPLE80211_ADDR_LEN);
        return kIOReturnSuccess;
    }
    return 6;
}

IOReturn RTWAirPortSkywalkInterface::getRSSI(apple80211_rssi_data *rd) {
    if (!rd) return kIOReturnBadArgument;
    ieee80211com *ic = controller_->ieee80211Controller();
    if (ic->ic_state == IEEE80211_S_RUN && ic->ic_bss) {
        bzero(rd, sizeof(*rd));
        rd->num_radios = 1;
        rd->rssi_unit = APPLE80211_UNIT_DBM;
        const int rssi = controller_->getRSSIdBm(ic->ic_bss);
        rd->rssi[0] = rd->aggregate_rssi = rd->rssi_ext[0] = rd->aggregate_rssi_ext = rssi;
        return kIOReturnSuccess;
    }
    return 6;
}

IOReturn RTWAirPortSkywalkInterface::getNOISE(apple80211_noise_data *nd) {
    if (!nd) return kIOReturnBadArgument;
    ieee80211com *ic = controller_->ieee80211Controller();
    if (ic->ic_state == IEEE80211_S_RUN) {
        bzero(nd, sizeof(*nd));
        nd->version = APPLE80211_VERSION;
        nd->num_radios = 1;
        nd->noise[0] = nd->aggregate_noise = controller_->getNoiseFloor();
        nd->noise_unit = APPLE80211_UNIT_DBM;
        return kIOReturnSuccess;
    }
    return 6;
}

IOReturn RTWAirPortSkywalkInterface::getPOWERSAVE(apple80211_powersave_data *pd) {
    if (!pd) return kIOReturnBadArgument;
    pd->version = APPLE80211_VERSION;
    pd->powersave_level = APPLE80211_POWERSAVE_MODE_DISABLED;
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::getNSS(apple80211_nss_data *data) {
    if (!data) return kIOReturnBadArgument;
    bzero(data, sizeof(*data));
    data->version = APPLE80211_VERSION;
    data->nss = controller_->getTxNSS();
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::getAP_IE_LIST(apple80211_ap_ie_data *data) {
    if (!data) return kIOReturnError;
    ieee80211com *ic = controller_->ieee80211Controller();
    if (!ic->ic_bss || !ic->ic_bss->ni_rsnie_tlv || !ic->ic_bss->ni_rsnie_tlv_len ||
        ic->ic_bss->ni_rsnie_tlv_len > data->len || ic->ic_bss->ni_rsnie_tlv_len > 1024)
        return kIOReturnError;
    data->version = APPLE80211_VERSION;
    data->len = ic->ic_bss->ni_rsnie_tlv_len;
    memcpy(data->ie_data, ic->ic_bss->ni_rsnie_tlv, data->len);
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::getSUPPORTED_CHANNELS(apple80211_sup_channel_data *ad) {
    if (!ad) return kIOReturnError;
    ad->version = APPLE80211_VERSION;
    ad->num_channels = 0;
    ieee80211com *ic = controller_->ieee80211Controller();
    const unsigned maxCh = sizeof(ad->supported_channels) / sizeof(ad->supported_channels[0]);
    for (int i = 0; i < IEEE80211_CHAN_MAX && ad->num_channels < maxCh; ++i) {
        if (ic->ic_channels[i].ic_freq != 0) {
            ad->supported_channels[ad->num_channels].channel = ieee80211_chan2ieee(ic, &ic->ic_channels[i]);
            ad->supported_channels[ad->num_channels].flags = rtwIeeeChanFlag2AppleScan(ic->ic_channels[i].ic_flags);
            ad->num_channels++;
        }
    }
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::getLOCALE(apple80211_locale_data *ld) {
    if (!ld) return kIOReturnError;
    ld->version = APPLE80211_VERSION;
    ld->locale = APPLE80211_LOCALE_FCC;
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::getDEAUTH(apple80211_deauth_data *da) {
    if (!da) return kIOReturnError;
    da->version = APPLE80211_VERSION;
    da->deauth_reason = controller_->ieee80211Controller()->ic_deauth_reason;
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::getASSOCIATION_STATUS(apple80211_assoc_status_data *hv) {
    if (!hv) return kIOReturnError;
    bzero(hv, sizeof(*hv));
    hv->version = APPLE80211_VERSION;
    hv->status = (controller_->ieee80211Controller()->ic_state == IEEE80211_S_RUN)
        ? APPLE80211_STATUS_SUCCESS : APPLE80211_STATUS_UNAVAILABLE;
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::getMCS(apple80211_mcs_data *md) {
    ieee80211com *ic = controller_->ieee80211Controller();
    if (ic->ic_state != IEEE80211_S_RUN || !ic->ic_bss || !md) return 6;
    md->version = APPLE80211_VERSION;
    md->index = uint32_t(ic->ic_bss->ni_txmcs);
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::getLINK_CHANGED_EVENT_DATA(apple80211_link_changed_event_data *ed) {
    if (!ed) return 16;
    ieee80211com *ic = controller_->ieee80211Controller();
    bzero(ed, sizeof(*ed));
    ed->isLinkDown = !(controller_->currentLinkStatus() & kIONetworkLinkActive);
    if (ed->isLinkDown) {
        ed->voluntary = disassocIsVoluntary_;
        ed->reason = APPLE80211_LINK_DOWN_REASON_DEAUTH;
    } else if (ic->ic_bss) {
        ed->rssi = controller_->getRSSIdBm(ic->ic_bss);
    }
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::setSCANCACHE_CLEAR(void *) {
    ieee80211com *ic = controller_->ieee80211Controller();
    if ((ic->ic_flags & IEEE80211_F_BGSCAN) || (ic->ic_flags & IEEE80211_F_ASCAN))
        return kIOReturnSuccess;
    ieee80211_free_allnodes(ic, 0);
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::setDEAUTH(apple80211_deauth_data *) {
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::setSCAN_REQ(apple80211_scan_data *) {
    if (scanResultWrapping_) return 22;
    if (scanSource_) {
        scanSource_->setTimeoutMS(100);
        scanSource_->enable();
    }
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::setASSOCIATE(apple80211_assoc_data *) {
    return kIOReturnUnsupported;
}

IOReturn RTWAirPortSkywalkInterface::setDISASSOCIATE(apple80211_disassoc_data *) {
    return leaveWCLNetwork();
}

int RTWAirPortSkywalkInterface::convertNodeToScanResult(
    ieee80211_node *node, apple80211_scan_result *result) {
    bzero(result, sizeof(*result));
    result->version = APPLE80211_VERSION;
    if (node->ni_rsnie_tlv && node->ni_rsnie_tlv_len > 0) {
        result->asr_ie_len = node->ni_rsnie_tlv_len;
        memcpy(result->asr_ie_data, node->ni_rsnie_tlv,
               MIN(result->asr_ie_len, sizeof(result->asr_ie_data)));
    }
    result->asr_beacon_int = node->ni_intval;
    result->asr_nrates = MIN(node->ni_rates.rs_nrates, uint8_t(sizeof(result->asr_rates)));
    for (int i = 0; i < result->asr_nrates; ++i)
        result->asr_rates[i] = node->ni_rates.rs_rates[i];
    result->asr_age = uint32_t(airport_up_time() - node->ni_age_ts);
    result->asr_cap = node->ni_capinfo;
    result->asr_channel.version = APPLE80211_VERSION;
    if (node->ni_chan && node->ni_chan != IEEE80211_CHAN_ANYC) {
        result->asr_channel.channel = ieee80211_chan2ieee(controller_->ieee80211Controller(), node->ni_chan);
        result->asr_channel.flags = rtwIeeeChanFlag2AppleScan(node->ni_chan->ic_flags);
    }
    result->asr_noise = controller_->getNoiseFloor();
    result->asr_rssi = controller_->getRSSIdBm(node);
    memcpy(result->asr_bssid, node->ni_bssid, IEEE80211_ADDR_LEN);
    result->asr_ssid_len = node->ni_esslen;
    if (result->asr_ssid_len)
        memcpy(result->asr_ssid, node->ni_essid, MIN(result->asr_ssid_len, sizeof(result->asr_ssid)));
    return 0;
}

IOReturn RTWAirPortSkywalkInterface::getCURRENT_NETWORK(apple80211_scan_result *sr) {
    ieee80211com *ic = controller_->ieee80211Controller();
    if (!sr || ic->ic_state != IEEE80211_S_RUN || !ic->ic_bss)
        return kIOReturnError;
    convertNodeToScanResult(ic->ic_bss, sr);
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::getCOLOCATED_NETWORK_SCOPE_ID(apple80211_colocated_network_scope_id *as) {
    if (!as) return kIOReturnBadArgument;
    as->version = APPLE80211_VERSION;
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::getSCAN_RESULT(apple80211_scan_result *sr) {
    if (!sr) return kIOReturnBadArgument;
    ieee80211com *ic = controller_->ieee80211Controller();
    if (!nextNodeToSend_) {
        if (scanResultWrapping_) {
            scanResultWrapping_ = false;
            return 5;
        }
        nextNodeToSend_ = RB_MIN(ieee80211_tree, &ic->ic_tree);
        if (!nextNodeToSend_) return 5;
    }
    convertNodeToScanResult(nextNodeToSend_, sr);
    nextNodeToSend_ = RB_NEXT(ieee80211_tree, &ic->ic_tree, nextNodeToSend_);
    if (!nextNodeToSend_) scanResultWrapping_ = true;
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::getHW_ADDR(apple80211_hw_mac_address *data) {
    if (!data) return kIOReturnBadArgument;
    RTWWCL::HardwareAddress value;
    if (!RTWWCL::copyHardwareAddress(permanentMAC_, value))
        return kIOReturnNotReady;
    memcpy(data, &value, sizeof(value));
    return kIOReturnSuccess;
}

IOReturn RTWAirPortSkywalkInterface::setMacAddress(mloAddrArray &addresses) {
    return controller_->setHardwareAddress(&addresses, IEEE80211_ADDR_LEN);
}
#endif
