/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef RTWAirport26_h
#define RTWAirport26_h

/* Umbrella header for macOS 26 (Tahoe) native WCL / Skywalk IO80211 ABI.
 * Explicitly includes macOS26/ variants instead of top-level legacy headers. */
#ifndef __IO80211_TARGET
#define __IO80211_TARGET __MAC_26_0
#endif

#include <net/ethernet.h>
#include "apple_private_spi.h"
#include "apple80211_var.h"
#include "apple80211_ioctl.h"
#include "debug.h"
#include "IO80211WorkLoop.h"
#include "macOS26/IO80211WorkQueue.h"
#include "macOS26/IOSkywalkInterface.h"
#include "macOS26/IOSkywalkNetworkInterface.h"
#include "macOS26/IOSkywalkEthernetInterface.h"
#include "macOS26/IO80211SkywalkInterface.h"
#include "macOS26/IO80211ControllerV2.h"
#include "macOS26/IO80211InfraInterface.h"
#include "macOS26/IO80211InfraProtocol.h"
#include "macOS26/FaultReporter.h"

#endif /* RTWAirport26_h */
