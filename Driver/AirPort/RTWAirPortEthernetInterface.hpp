/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef RTWAirPortEthernetInterface_hpp
#define RTWAirPortEthernetInterface_hpp

extern "C" {
#include <net/bpf.h>
}
#include "RTWAirport26.h"
#include <IOKit/IOLib.h>
#include <IOKit/network/IOEthernetInterface.h>

class RTWAirPortEthernetInterface : public IOEthernetInterface {
    OSDeclareDefaultStructors(RTWAirPortEthernetInterface)
public:
    bool initWithSkywalkInterfaceAndProvider(IONetworkController *controller,
                                             IO80211SkywalkInterface *interface);
    IOReturn attachToDataLinkLayer(IOOptionBits options, void *parameter) override;
    void detachFromDataLinkLayer(IOOptionBits options, void *parameter) override;
    IOService *getProvider() const override;
    UInt32 inputPacket(mbuf_t packet, UInt32 length = 0,
                       IOOptionBits options = 0, void *param = 0) override;
    bool setLinkState(IO80211LinkState state);
private:
    static IOReturn prepareBSDGated(OSObject *, void *, void *, void *, void *);
    IO80211SkywalkInterface *interface_ = nullptr;
    bool attached_ = false;
};

#endif /* RTWAirPortEthernetInterface_hpp */
