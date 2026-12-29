/* SPDX-License-Identifier: GPL-2.0-only */
/* Adapted from laobamac/itlwm AirportItlwmEthernetInterface.cpp (GPL-2.0). */
#ifdef AIRPORT_WCL
#include "RTWAirPortEthernetInterface.hpp"
#include "RTWNet80211Globals.hpp"
#include <sys/_if_ether.h>
#include <net80211/ieee80211_var.h>

#define super IOEthernetInterface
OSDefineMetaClassAndStructors(RTWAirPortEthernetInterface, IOEthernetInterface)

extern "C" bool rtw_setInterfaceSubType(IONetworkInterface *, uint32_t)
    __asm__("__ZN18IONetworkInterface19setInterfaceSubTypeEj");

bool RTWAirPortEthernetInterface::initWithSkywalkInterfaceAndProvider(
    IONetworkController *controller, IO80211SkywalkInterface *interface) {
    if (!super::init(controller))
        return false;
    interface_ = interface;
    attached_ = false;
    return true;
}

IOReturn RTWAirPortEthernetInterface::prepareBSDGated(
    OSObject *, void *arg0, void *, void *, void *) {
    auto *self = static_cast<RTWAirPortEthernetInterface *>(arg0);
    auto *controller = OSDynamicCast(IO80211Controller, self->getController());
    auto *queue = controller ? controller->getWorkQueue() : nullptr;
    if (!queue || !queue->inGate() || queue->onThread())
        return kIOReturnNotPermitted;
    return self->interface_->prepareBSDInterface(self->getIfnet(), 0);
}

IOReturn RTWAirPortEthernetInterface::attachToDataLinkLayer(
    IOOptionBits options, void *parameter) {
    if (!rtw_setInterfaceSubType(this, 3))
        return kIOReturnNotReady;
    IOReturn ret = super::attachToDataLinkLayer(options, parameter);
    if (ret == kIOReturnSuccess && interface_) {
        char infName[IFNAMSIZ]{};
        UInt8 builtIn = 0;
        if (OSData *bi = OSData::withBytes(&builtIn, sizeof(builtIn))) {
            interface_->setProperty("built-in", bi);
            bi->release();
        }
        if (ifnet_t ifp = getIfnet()) {
            snprintf(infName, sizeof(infName), "%s%u", ifnet_name(ifp), ifnet_unit(ifp));
            if (OSString *s = OSString::withCString(infName)) {
                interface_->setProperty("IOInterfaceName", s);
                s->release();
            }
            if (OSNumber *u = OSNumber::withNumber(ifnet_unit(ifp), 8)) {
                interface_->setProperty(kIOInterfaceUnit, u);
                u->release();
            }
            if (OSString *p = OSString::withCString(ifnet_name(ifp))) {
                interface_->setProperty(kIOInterfaceNamePrefix, p);
                p->release();
            }
        }
        IOEthernetAddress addr{};
        if (auto *ctrl = OSDynamicCast(IOEthernetController, getController())) {
            if (ctrl->getHardwareAddress(&addr) == kIOReturnSuccess)
                setProperty(kIOMACAddress, &addr, kIOEthernetAddressSize);
        }
        ret = RTWNet80211CommandGate
            ? RTWNet80211CommandGate->runAction(prepareBSDGated, this)
            : kIOReturnNotReady;
        if (ret != kIOReturnSuccess) {
            super::detachFromDataLinkLayer(options, parameter);
            attached_ = false;
            return ret;
        }
        attached_ = true;
        interface_->registerService();
    }
    attached_ = (ret == kIOReturnSuccess);
    return ret;
}

void RTWAirPortEthernetInterface::detachFromDataLinkLayer(
    IOOptionBits options, void *parameter) {
    super::detachFromDataLinkLayer(options, parameter);
    attached_ = false;
}

/* Report the Skywalk interface as provider once attached so IOSkywalkFamily
 * casts succeed without panicking. */
IOService *RTWAirPortEthernetInterface::getProvider() const {
    return attached_ ? interface_ : super::getProvider();
}

bool RTWAirPortEthernetInterface::setLinkState(IO80211LinkState state) {
    ifnet_t ifp = getIfnet();
    if (!ifp) return false;
    if (state == kIO80211NetworkLinkUp)
        ifnet_set_flags(ifp, ifnet_flags(ifp) | (IFF_UP | IFF_RUNNING), IFF_UP | IFF_RUNNING);
    else
        ifnet_set_flags(ifp, ifnet_flags(ifp) & ~(IFF_UP | IFF_RUNNING), 0);
    return true;
}

static mbuf_t normalizeInputPacket(mbuf_t packet, UInt32 length) {
    const size_t packetLength = length ? length : mbuf_pkthdr_len(packet);
    if (!(mbuf_flags(packet) & MBUF_PKTHDR) || packetLength < ETHER_HDR_LEN) {
        mbuf_freem(packet);
        return nullptr;
    }
    if (!mbuf_next(packet) && mbuf_len(packet) >= packetLength)
        return packet;
    unsigned int maxChunks = 1;
    mbuf_t linear = nullptr;
    if (mbuf_allocpacket(MBUF_DONTWAIT, packetLength + ETHER_ALIGN, &maxChunks, &linear)) {
        mbuf_freem(packet);
        return nullptr;
    }
    UInt8 *data = static_cast<UInt8 *>(mbuf_data(linear)) + ETHER_ALIGN;
    if (mbuf_copydata(packet, 0, packetLength, data) ||
        mbuf_copy_pkthdr(linear, packet) ||
        mbuf_setdata(linear, data, packetLength)) {
        mbuf_freem(linear);
        mbuf_freem(packet);
        return nullptr;
    }
    mbuf_pkthdr_setlen(linear, packetLength);
    mbuf_pkthdr_setheader(linear, nullptr);
    mbuf_freem(packet);
    return linear;
}

UInt32 RTWAirPortEthernetInterface::inputPacket(
    mbuf_t packet, UInt32 length, IOOptionBits options, void *param) {
    if (!packet) return 0;
    if (!getIfnet()) {
        mbuf_freem(packet);
        return 0;
    }
    const bool directInput = (param == packet);
    packet = normalizeInputPacket(packet, length);
    if (!packet) {
        IONetworkData *data = getParameter(kIONetworkStatsKey);
        IONetworkStats *stats = data
            ? const_cast<IONetworkStats *>(static_cast<const IONetworkStats *>(data->getBuffer()))
            : nullptr;
        if (stats) stats->inputErrors++;
        return 0;
    }
    if (directInput) param = packet;
    return IOEthernetInterface::inputPacket(packet, length, options, param);
}
#endif
