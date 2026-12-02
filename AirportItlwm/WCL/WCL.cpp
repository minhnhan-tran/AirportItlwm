//
//  WCL.cpp
//  AirportItlwm
//
//  Created by laobamac on 2026/10/1.
//  Copyright © 2026 laobamac. All rights reserved.
//

#ifdef AIRPORT_WCL
#include "../AirportItlwmV2.hpp"
#include "../AirportItlwmSkywalkInterface.hpp"
#include "../AirportItlwmNoise.hpp"
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <net80211/ieee80211_node.h>
#include <net80211/ieee80211_ioctl.h>
#include <net80211/ieee80211_priv.h>

extern IOCommandGate *_fCommandGate;

struct AirportItlwmSkywalkInterface::CountryUpdate {
    AirportItlwmSkywalkInterface *interface;
    AirportItlwm *controller;
    IOCommandGate *gate;
    IO80211WorkQueue *queue;
    thread_call_t call;
};

void AirportItlwmSkywalkInterface::deferWCLCountryUpdate()
{
    auto queue = instance->getWorkQueue();
    if (wclStopping || !_fCommandGate || !queue)
        return;
    auto update = static_cast<CountryUpdate *>(IOMalloc(sizeof(CountryUpdate)));
    if (!update)
        return;
    update->call = thread_call_allocate(wclCountryUpdateThread, update);
    if (!update->call) {
        IOFree(update, sizeof(*update));
        return;
    }
    update->interface = this;
    update->controller = instance;
    update->gate = _fCommandGate;
    update->queue = queue;
    retain();
    instance->retain();
    update->gate->retain();
    queue->retain();
    thread_call_enter(update->call);
}

void AirportItlwmSkywalkInterface::wclCountryUpdateThread(void *arg, void *)
{
    auto update = static_cast<CountryUpdate *>(arg);
    // Native country notifications synchronously query WCL. Holding the gate
    // is necessary, but executing on the driver's workloop thread is forbidden.
    update->gate->runAction(wclCountryUpdateGated, update);
    thread_call_free(update->call);
    update->interface->release();
    update->controller->release();
    update->gate->release();
    update->queue->release();
    IOFree(update, sizeof(*update));
}

IOReturn AirportItlwmSkywalkInterface::wclCountryUpdateGated(
    OSObject *, void *arg, void *, void *, void *)
{
    auto update = static_cast<CountryUpdate *>(arg);
    if (update->interface->wclStopping)
        return kIOReturnNotReady;
    if (!update->queue->inGate() || update->queue->onThread())
        return kIOReturnNotPermitted;
    update->interface->postMessage(APPLE80211_M_COUNTRY_CODE_CHANGED, nullptr, 0, false);
    return kIOReturnSuccess;
}

bool AirportItlwmSkywalkInterface::initWCL()
{
    joinTimer = IOTimerEventSource::timerEventSource(this, wclJoinTimeout);
    if (!joinTimer) {
#ifdef DEBUG
        IOLog("AirportItlwm: initWCL failed: joinTimer alloc\n");
#endif
        return false;
    }
    IOReturn ret = instance->getWorkQueue()->addEventSource(joinTimer);
#ifdef DEBUG
    if (ret != kIOReturnSuccess)
        IOLog("AirportItlwm: initWCL failed: addEventSource=0x%x\n", ret);
#endif
    return ret == kIOReturnSuccess;
}

void AirportItlwmSkywalkInterface::stopWCL()
{
    // Pending country tasks must observe shutdown under the same gate.
    if (_fCommandGate)
        _fCommandGate->runAction(stopWCLGated, this);
    wclStopping = true;
    if (joinTimer) {
        joinTimer->cancelTimeout();
        if (joinTimer->getWorkLoop())
            joinTimer->getWorkLoop()->removeEventSource(joinTimer);
        OSSafeReleaseNULL(joinTimer);
    }
    if (scanSource)
        scanSource->cancelTimeout();
    scanPending = joinPending = false;
    joinDeferred = scanDeferred = false;
    legacyScanPending = legacyScanOnly = legacyScanStarting = false;
    explicit_bzero(&deferredJoin, sizeof(deferredJoin));
    if (fHalService) {
        ieee80211com *ic = fHalService->get80211Controller();
        ic->ic_wcl_join_requested = false;
        ic->ic_wcl_scan_requested = false;
        explicit_bzero(ic->ic_psk, sizeof(ic->ic_psk));
    }
}

IOReturn AirportItlwmSkywalkInterface::stopWCLGated(
    OSObject *, void *arg, void *, void *, void *)
{
    auto self = static_cast<AirportItlwmSkywalkInterface *>(arg);
    self->portAuthorized = false;
    self->updateWCLLinkQuality(true);
    self->wclStopping = true;
    return kIOReturnSuccess;
}

void AirportItlwmSkywalkInterface::updateWCLLinkQuality(bool force)
{
    if (_fCommandGate)
        _fCommandGate->runAction(updateWCLLinkQualityGated, this,
                                reinterpret_cast<void *>(uintptr_t(force)));
}

IOReturn AirportItlwmSkywalkInterface::updateWCLLinkQualityGated(
    OSObject *, void *arg0, void *arg1, void *, void *)
{
    auto self = static_cast<AirportItlwmSkywalkInterface *>(arg0);
    if (self->wclStopping || !self->fHalService)
        return kIOReturnNotReady;
    auto queue = self->instance->getWorkQueue();
    if (!queue || !queue->inGate())
        return kIOReturnNotPermitted;
    auto interface = self->mExpansionData ? self->getBSDInterface() : nullptr;
    if (!interface) {
        self->wclLinkQualityInterface = nullptr;
        self->wclReportedLinkQuality = -2;
        return kIOReturnNotReady;
    }
    auto ic = self->fHalService->get80211Controller();
    int quality = -2;
    if (self->portAuthorized && self->linkState() == kIO80211NetworkLinkUp &&
        (ifnet_flags(interface) & (IFF_UP | IFF_RUNNING)) == (IFF_UP | IFF_RUNNING) &&
        ic && ic->ic_state == IEEE80211_S_RUN && ic->ic_bss &&
        IEEE80211_ADDR_EQ(ic->ic_bss->ni_bssid, self->joinBSSID)) {
        int rssi = IWM_MIN_DBM + ic->ic_bss->ni_rssi;
        quality = rssi >= -70 ? 100 : (rssi >= -85 ? 50 : 20);
    }
    if (arg1 || quality != self->wclReportedLinkQuality ||
        interface != self->wclLinkQualityInterface) {
        self->setLQM(static_cast<unsigned long long>(static_cast<long long>(quality)));
        self->wclReportedLinkQuality = quality;
        self->wclLinkQualityInterface = interface;
    }
    return kIOReturnSuccess;
}

void AirportItlwmSkywalkInterface::free()
{
    if (joinTimer)
        stopWCL();
    clearWCLScanResults();
    IO80211InfraProtocol::free();
}

IOReturn AirportItlwmSkywalkInterface::wclCommand(OSObject *, void *a0, void *a1, void *a2, void *)
{
    auto self = static_cast<AirportItlwmSkywalkInterface *>(a0);
    if (self->wclStopping)
        return kIOReturnNotReady;
    switch (uintptr_t(a1)) {
        case 13: return self->copyWCLChannels(a2);
        case 14: return self->copyWCLTrafficCounters(a2);
        case 15: {
            uint32_t awayMs = AirportWCL::read32(static_cast<const uint8_t *>(a2));
            /* IOLog (not XYLog/kprintf) so it shows up in `log show`. Diagnostic:
             * confirms whether macOS ever requests a short away time. */
            IOLog("AirportItlwm: scan home/away time set to %u ms\n", awayMs);
            return self->fHalService->setScanHomeAwayTime(awayMs);
        }
        case 12:
            self->handleWCLEvent(int(uintptr_t(a2)), nullptr);
            return kIOReturnSuccess;
        case 11: self->clearWCLPMKSA(); return kIOReturnSuccess;
        case 8: return self->installWCLKey(static_cast<apple80211_key *>(a2));
        case 9: return self->accessWCLRSN(static_cast<apple80211_rsn_ie_data *>(a2), true);
        case 10: return self->accessWCLRSN(static_cast<apple80211_rsn_ie_data *>(a2), false);
        case 0: return self->beginWCLScan(static_cast<apple80211ScanRequest *>(a2));
        case 1: return self->beginWCLJoin(static_cast<apple80211AssocCandidates *>(a2));
        case 2: return self->abortWCLJoin();
        case 3: return self->leaveWCLNetwork();
        case 6: return self->copyWCLExtendedBss(a2);
        case 7:
            if (!a2 || !self->wclBssValid || !self->wclAssociatedBeacons)
                return kIOReturnNotReady;
            memcpy(a2, self->wclBeaconInfo, sizeof(self->wclBeaconInfo));
            return kIOReturnSuccess;
        case 5:
            if (!a2 || !self->wclBssValid)
                return kIOReturnNotReady;
            memcpy(a2, self->wclBssInfo, sizeof(self->wclBssInfo));
            return kIOReturnSuccess;
        case 4:
            self->finishWCLScan(kIOReturnAborted);
            return kIOReturnSuccess;
    }
#ifdef DEBUG
    IOLog("AirportItlwm: wclCommand unsupported op=%lu arg=%p\n",
          (unsigned long)uintptr_t(a1), a2);
#endif
    return kIOReturnUnsupported;
}

IOReturn AirportItlwmSkywalkInterface::setWCL_SCAN_REQ(apple80211ScanRequest *request)
{
    return _fCommandGate->runAction(wclCommand, this, nullptr, request);
}

IOReturn AirportItlwmSkywalkInterface::setWCL_SCAN_ABORT(void *)
{
    return _fCommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(4));
}

IOReturn AirportItlwmSkywalkInterface::setWCL_ASSOCIATE(apple80211AssocCandidates *request)
{
    return _fCommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(1), request);
}

#if __IO80211_TARGET == __MAC_15_2
IOReturn AirportItlwmSkywalkInterface::setWCL_JOIN_ABORT(void *)
#else
IOReturn AirportItlwmSkywalkInterface::setWCL_JOIN_ABORT(apple80211_wcl_abort_join *)
#endif
{
    return _fCommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(2));
}

IOReturn AirportItlwmSkywalkInterface::setWCL_LEAVE_NETWORK(apple80211_leave_network *)
{
    return _fCommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(3));
}

IOReturn AirportItlwmSkywalkInterface::beginWCLScan(apple80211ScanRequest *request)
{
    AirportWCL::ScanRequest scan;
    if (!AirportWCL::decodeScan(request, 0x1550, scan)) {
        IOLog("AirportItlwm: WCL scan rejected (undecodable request)\n");
        return kIOReturnBadArgument;
    }
    {
        // Every scan, so the hotspot join's entry point and channels show up.
        // IOLog, not XYLog: kprintf output never reaches `log show`.
        const uint8_t *raw = reinterpret_cast<const uint8_t *>(request);
        char ssid[33] = {};
        char channels[96];
        memcpy(ssid, scan.ssid, scan.ssidLength);
        AirportWCL::formatChannels(scan.channels, channels, sizeof(channels));
        // Requested channels the driver map marks passive / DFS (probe decisions).
        uint8_t passiveMap[32] = {}, dfsMap[32] = {};
        const ieee80211com *lic = fHalService->get80211Controller();
        for (unsigned ch = 1; ch < 256 && ch <= IEEE80211_CHAN_MAX; ++ch) {
            if (!(scan.channels[ch / 8] & (1U << (ch % 8))))
                continue;
            if (lic->ic_channels[ch].ic_flags & IEEE80211_CHAN_PASSIVE)
                passiveMap[ch / 8] |= 1U << (ch % 8);
            if (lic->ic_channels[ch].ic_flags & IEEE80211_CHAN_DFS)
                dfsMap[ch / 8] |= 1U << (ch % 8);
        }
        char passive[96], dfs[96];
        AirportWCL::formatChannels(passiveMap, passive, sizeof(passive));
        AirportWCL::formatChannels(dfsMap, dfs, sizeof(dfs));
        const uint8_t *t = raw + 0x1318;
        IOLog("AirportItlwm: WCL scan id=%u type=%u ssid_len=%u@0x%x ssid=%s channels=%u [%s] passive=[%s] dfs=[%s] "
              "@1318: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
              scan.identifier, scan.type, scan.ssidLength, scan.ssidOffset, ssid, scan.channelCount, channels, passive, dfs,
              AirportWCL::read32(t), AirportWCL::read32(t + 4), AirportWCL::read32(t + 8),
              AirportWCL::read32(t + 12), AirportWCL::read32(t + 16), AirportWCL::read32(t + 20),
              AirportWCL::read32(t + 24), AirportWCL::read32(t + 28), AirportWCL::read32(t + 32),
              AirportWCL::read32(t + 36), AirportWCL::read32(t + 40), AirportWCL::read32(t + 44));
    }
    ieee80211com *ic = fHalService->get80211Controller();
    /*
     * The firmware restarts after wake and again to apply a private MAC
     * address; the system's first auto-join scans arrive during that and
     * would fail, so its next try comes ~18 s later. Hold the request and
     * start it when the driver is ready (resumeWCLScan).
     */
    if ((ic->ic_if.if_flags & IFF_UP) && !scanPending && !joinPending &&
        (ic->ic_wcl_mac_reconfig || !(ic->ic_if.if_flags & IFF_RUNNING) ||
         ic->ic_state == IEEE80211_S_INIT)) {
#ifdef DEBUG
        IOLog("AirportItlwm: WCL scan deferred (reconfig=%d if_flags=0x%x state=%d)\n",
              ic->ic_wcl_mac_reconfig, (unsigned int)ic->ic_if.if_flags, ic->ic_state);
#endif
        deferredScan = scan;
        scanDeferred = scanPending = true;
        scanCompleted = scanSkipCompletion = false;
        scanSource->setTimeoutMS(20000);
        clearWCLScanResults();
        return kIOReturnSuccess;
    }
    IOReturn ret = startWCLScan(scan);
    if (ret == kIOReturnSuccess) {
        deferredScan = scan;
        clearWCLScanResults();
    }
    return ret;
}

IOReturn AirportItlwmSkywalkInterface::startWCLScan(AirportWCL::ScanRequest &scan)
{
    ieee80211com *ic = fHalService->get80211Controller();
    if (!(ic->ic_if.if_flags & IFF_RUNNING)) {
#ifdef DEBUG
        IOLog("AirportItlwm: startWCLScan rejected: not ready (if_flags=0x%x)\n",
              (unsigned int)ic->ic_if.if_flags);
#endif
        return kIOReturnNotReady;
    }
    if (scanPending || joinPending || (ic->ic_flags & IEEE80211_F_BGSCAN)) {
#ifdef DEBUG
        IOLog("AirportItlwm: startWCLScan busy (scanPending=%d joinPending=%d bgscan=%d)\n",
              scanPending, joinPending, (ic->ic_flags & IEEE80211_F_BGSCAN) != 0);
#endif
        return kIOReturnBusy;
    }
    if (ic->ic_state == IEEE80211_S_AUTH || ic->ic_state == IEEE80211_S_ASSOC) {
#ifdef DEBUG
        IOLog("AirportItlwm: startWCLScan busy (state=%d)\n", ic->ic_state);
#endif
        return kIOReturnBusy;
    }
    if (scan.channelCount) {
        bool usable = false;
        for (unsigned channel = 1; channel <= IEEE80211_CHAN_MAX; ++channel)
            if (ic->ic_channels[channel].ic_flags &&
                AirportWCL::scanChannelSelected(scan.channels, true, channel))
                usable = true;
        if (!usable) {
#ifdef DEBUG
            IOLog("AirportItlwm: WCL scan unsupported: no usable channels (count=%u)\n", scan.channelCount);
#endif
            return kIOReturnUnsupported;
        }
    }
    scanPending = true;
    scanCompleted = false;
    scanSkipCompletion = ic->ic_state == IEEE80211_S_SCAN &&
        ((scan.type != 2 && scan.ssidLength != 0) ||
         ic->ic_wcl_scan_ssid_length != 0 || ic->ic_des_esslen != 0);
    ic->ic_wcl_scan_requested = true;
    ic->ic_wcl_scan_active = scan.type != 2;
    ic->ic_wcl_scan_ssid_length = scan.type == 2 ? 0 : scan.ssidLength;
    memcpy(ic->ic_wcl_scan_ssid, scan.ssid, sizeof(scan.ssid));
    ic->ic_wcl_scan_restricted = scan.channelCount != 0;
    memcpy(ic->ic_wcl_scan_channels, scan.channels, sizeof(scan.channels));
    scanSource->setTimeoutMS(20000);
    if (ic->ic_state == IEEE80211_S_RUN) {
        ieee80211_begin_cache_bgscan(&ic->ic_if);
        if (!(ic->ic_flags & IEEE80211_F_BGSCAN)) {
            /*
             * net80211 declined to start a background scan (it is already
             * running one, the mgmt timer is pending, or the RSN port is not
             * valid yet).  Do not fail the request: reporting an error here
             * makes userland keep whatever stale list it already had, which
             * is what made the network list collapse to a couple of entries
             * while associated.  Complete the scan immediately instead so the
             * caller re-reads the node cache we already have.
             */
            finishWCLScan(kIOReturnSuccess);
            return kIOReturnSuccess;
        }
    } else if (ic->ic_state == IEEE80211_S_SCAN) {
        /*
         * The driver's own scan is running and may already be past the
         * requested channels, and the system keeps only the results that
         * arrive while its request is pending. Where the HAL supports it,
         * restart the scan with the requested channels (see
         * ic_scan_restart); its end completes this request. Otherwise the
         * end of the scan in progress does.
         */
        if (ic->ic_scan_restart_supported) {
            scanSkipCompletion = false;
            ic->ic_scan_restart = true;
            ic->ic_newstate(ic, IEEE80211_S_SCAN, -1);
        }
    } else {
        int error = ic->ic_newstate(ic, IEEE80211_S_SCAN, -1);
        if (error) {
#ifdef DEBUG
            IOLog("AirportItlwm: WCL scan ic_newstate(SCAN) failed: %d (state=%d)\n", error, ic->ic_state);
#endif
            scanPending = false;
            ic->ic_wcl_scan_requested = false;
            scanSource->cancelTimeout();
            return kIOReturnError;
        }
    }
    return kIOReturnSuccess;
}

void AirportItlwmSkywalkInterface::resumeWCLScan()
{
    if (!scanDeferred || wclStopping)
        return;
    if (joinPending) {
        finishWCLScan(kIOReturnAborted);
        return;
    }
    AirportWCL::ScanRequest scan = deferredScan;
    scanDeferred = scanPending = false;
    IOReturn ret = startWCLScan(scan);
    if (ret != kIOReturnSuccess) {
        scanPending = true;
        finishWCLScan(ret);
    }
}

void AirportItlwmSkywalkInterface::finishWCLScan(IOReturn status)
{
    if (!scanPending)
        return;
    bool notifyWCL = !legacyScanOnly;
#ifdef DEBUG
    IOLog("AirportItlwm: finishWCLScan status=0x%x results=%u notifyWCL=%d legacy=%d\n",
          status, status == kIOReturnSuccess ? wclScanResultCount : 0, notifyWCL, legacyScanPending);
#endif
    legacyScanOnly = false;
    scanDeferred = false;
    scanPending = false;
    scanCompleted = false;
    scanSource->cancelTimeout();
    ieee80211com *ic = fHalService->get80211Controller();
    ic->ic_wcl_scan_requested = false;
    if (status != kIOReturnSuccess) {
        ic->ic_wcl_scan_active = false;
        ic->ic_flags &= ~(IEEE80211_F_BGSCAN | IEEE80211_F_ASCAN);
    }
    /*
     * Each result was posted when its beacon arrived, and the system dates
     * results by arrival. When it asks for a long scan with a short maximum
     * age (the rest of the channels in an auto-join round, ~0.7 s against a
     * ~3.5 s scan), it discards everything heard before the last ~0.7 s,
     * often the network it is looking for. Post the latest result per BSS
     * again now, so all of them are current when the scan completes.
     */
    if (status == kIOReturnSuccess)
        for (unsigned i = 0; i < wclScanResultCount; i++)
            instance->postMessage(this, AirportWCL::ScanResult, wclScanResults[i].data,
                                  wclScanResults[i].size, true);
    clearWCLScanResults();
    if (notifyWCL)
        instance->postMessage(this, AirportWCL::ScanDone, &status, sizeof(status), true);
    if (legacyScanPending) {
        if (legacyScanStarting) {
            // Still inside the SCAN_REQ ioctl: answer once Apple80211Scan waits.
            scanSource->setTimeoutMS(100);
            scanSource->enable();
        } else
            finishLegacyScan();
    }
}

void AirportItlwmSkywalkInterface::completeWCLScan()
{
    if (wclStopping)
        return;
    if (!scanPending) {
        // A legacy request answered from the node cache (no scan was started).
        if (legacyScanPending)
            finishLegacyScan();
        return;
    }
    finishWCLScan(scanCompleted ? kIOReturnSuccess : kIOReturnTimeout);
}

/*
 * SCAN_REQ from IO80211.framework's Apple80211Scan (airportd's Instant Hotspot
 * join, among others). Run it as a WCL scan, directed at its SSID on its
 * channels, and answer with the legacy scan-done event that Apple80211Scan
 * waits for before reading SCAN_RESULT (the node cache).
 */
IOReturn AirportItlwmSkywalkInterface::beginLegacyScan(const void *request)
{
    AirportWCL::ScanRequest scan;
    AirportWCL::decodeLegacyScan(request, scan);
    char ssid[33] = {};
    char channels[96];
    memcpy(ssid, scan.ssid, scan.ssidLength);
    AirportWCL::formatChannels(scan.channels, channels, sizeof(channels));
    IOLog("AirportItlwm: legacy scan type=%u ssid_len=%u ssid=%s channels=%u [%s] wcl_pending=%d legacy_pending=%d\n",
          scan.type, scan.ssidLength, ssid, scan.channelCount, channels, scanPending, legacyScanPending);
    if (wclStopping)
        return kIOReturnNotReady;
    if (legacyScanPending)
        return kIOReturnSuccess;    // The pending answer covers this request too.
    legacyScanPending = true;
    if (scanPending)
        return kIOReturnSuccess;    // The end of the scan in progress answers it.
    if (scan.type != APPLE80211_SCAN_TYPE_FAST) {
        legacyScanOnly = true;
        legacyScanStarting = true;
        IOReturn ret = startWCLScan(scan);
        legacyScanStarting = false;
        if (ret == kIOReturnSuccess) {
            deferredScan = scan;
            clearWCLScanResults();
            return kIOReturnSuccess;
        }
        legacyScanOnly = false;
        IOLog("AirportItlwm: legacy scan not started (0x%x), answering from the cache\n", ret);
    }
    // Answer after 100 ms, once Apple80211Scan is waiting for the event.
    scanSource->setTimeoutMS(100);
    scanSource->enable();
    return kIOReturnSuccess;
}

void AirportItlwmSkywalkInterface::finishLegacyScan()
{
    legacyScanPending = false;
    UInt32 msg = 0;
    instance->postMessage(this, APPLE80211_M_SCAN_DONE, &msg, sizeof(msg), true);
}

void AirportItlwmSkywalkInterface::publishWCLBeacon(const ieee80211_node *node, const uint8_t *ies, size_t length)
{
    if (!node || node->ni_esslen > 32 || !AirportWCL::validIEs(ies, length))
        return;
    ieee80211com *ic = fHalService->get80211Controller();
    if (!node->ni_chan || node->ni_chan == IEEE80211_CHAN_ANYC)
        return;
    unsigned channel = ieee80211_chan2ieee(ic, node->ni_chan);
    if (!channel || channel > 196)
        return;
    size_t size = sizeof(AirportWCL::BeaconMetadata) + length;
    auto metadata = static_cast<AirportWCL::BeaconMetadata *>(IOMalloc(size));
    if (!metadata)
        return;
    *metadata = {};
    metadata->ieLength = uint32_t(length);
    metadata->channelSpec = uint16_t(channel | (IEEE80211_IS_CHAN_5GHZ(node->ni_chan) ? 0xd000 : 0x1000));
    metadata->channel = channel;
    metadata->ssidLength = node->ni_esslen;
    memcpy(metadata->ssid, node->ni_essid, node->ni_esslen);
    memcpy(metadata->bssid, node->ni_bssid, 6);
    metadata->rssi = IWM_MIN_DBM + node->ni_rssi;
    /* Noise is only measured on the home channel; use it (or a typical
     * floor) for every BSS rather than 0, which reads as SNR 0. */
    metadata->noise = AirportNoise::floorDbm(fHalService->getDriverInfo()->getBSSNoise());
    metadata->snr = AirportNoise::snrDb(metadata->rssi, metadata->noise);
    metadata->interval = node->ni_intval;
    metadata->capability = node->ni_capinfo;
    metadata->flags = AirportWCL::SSIDPresent | AirportWCL::RSSIValid;
    memcpy(metadata + 1, ies, length);
    metadata->ieLength = uint32_t(AirportWCL::selectWPA2TransitionMode(
        reinterpret_cast<uint8_t *>(metadata + 1), length));
    size_t messageSize = sizeof(*metadata) + metadata->ieLength;
    if (assocNotified && IEEE80211_ADDR_EQ(node->ni_bssid, joinBSSID)) {
        wclBssValid = messageSize <= sizeof(wclBssInfo);
        if (wclBssValid) {
            bzero(wclBssInfo, sizeof(wclBssInfo));
            memcpy(wclBssInfo, metadata, messageSize);
        }
    }
    if (scanPending && AirportWCL::scanChannelSelected(deferredScan.channels, deferredScan.channelCount != 0, channel))
        keepWCLScanResult(metadata, messageSize);
    instance->postMessage(this, AirportWCL::ScanResult, metadata, messageSize, true);
    IOFree(metadata, size);
}

void AirportItlwmSkywalkInterface::keepWCLScanResult(const AirportWCL::BeaconMetadata *metadata, size_t size)
{
    unsigned i;
    for (i = 0; i < wclScanResultCount; i++)
        if (wclScanResults[i].channel == metadata->channel &&
            !memcmp(wclScanResults[i].bssid, metadata->bssid, 6))
            break;
    if (i == kWCLScanResultCopies)
        return;
    void *data = IOMalloc(size);
    if (!data)
        return;
    memcpy(data, metadata, size);
    if (i < wclScanResultCount)
        IOFree(wclScanResults[i].data, wclScanResults[i].size);
    else
        wclScanResultCount++;
    memcpy(wclScanResults[i].bssid, metadata->bssid, 6);
    wclScanResults[i].channel = uint8_t(metadata->channel);
    wclScanResults[i].size = uint32_t(size);
    wclScanResults[i].data = data;
}

void AirportItlwmSkywalkInterface::clearWCLScanResults()
{
    for (unsigned i = 0; i < wclScanResultCount; i++)
        IOFree(wclScanResults[i].data, wclScanResults[i].size);
    bzero(wclScanResults, sizeof(wclScanResults));
    wclScanResultCount = 0;
}

void AirportItlwmSkywalkInterface::clearWCLPMKSA()
{
    auto ic = fHalService->get80211Controller();
    ieee80211_pmk *pmk;
    while ((pmk = TAILQ_FIRST(&ic->ic_pmksa))) {
        TAILQ_REMOVE(&ic->ic_pmksa, pmk, pmk_next);
        explicit_bzero(pmk, sizeof(*pmk));
        ::free(pmk);
    }
}

IOReturn AirportItlwmSkywalkInterface::setCLEAR_PMKSA_CACHE(void *)
{
    return _fCommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(11));
}

IOReturn AirportItlwmSkywalkInterface::installWCLKey(apple80211_key *key)
{
    static_assert(sizeof(apple80211_key) == 0x94, "WCL cipher key layout");
    if (!key || !AirportWCL::validCipherKey(key->key_cipher_type, key->key_len,
            key->key_flags, key->key_index, key->key_rsc_len)) {
#ifdef DEBUG
        IOLog("AirportItlwm: installWCLKey bad arg key=%p cipher=%u len=%u flags=0x%x idx=%u rsc=%u\n",
              key, key ? key->key_cipher_type : 0, key ? key->key_len : 0,
              key ? key->key_flags : 0, key ? key->key_index : 0, key ? key->key_rsc_len : 0);
#endif
        return kIOReturnBadArgument;
    }
    auto ic = fHalService->get80211Controller();
    auto ni = ic->ic_bss;
    if (!ic->ic_wcl_enterprise || !ni || ic->ic_state != IEEE80211_S_RUN) {
#ifdef DEBUG
        IOLog("AirportItlwm: installWCLKey not ready ent=%d bss=%p state=%d\n",
              ic->ic_wcl_enterprise, ni, ic->ic_state);
#endif
        return kIOReturnNotReady;
    }
    if (key->key_cipher_type == APPLE80211_CIPHER_PMK ||
        key->key_cipher_type == APPLE80211_CIPHER_PMKSA ||
        key->key_cipher_type == APPLE80211_CIPHER_MSK) {
        // WCL's native user-client rejects PTK/GTK, and delivers a PMK/MSK
        // instead. Use the existing net80211 four-way/group-key handshake.
        if (!ieee80211_is_8021x_akm((enum ieee80211_akm)ni->ni_rsnakms)) {
#ifdef DEBUG
            IOLog("AirportItlwm: installWCLKey non-802.1X akms=0x%x\n", ni->ni_rsnakms);
#endif
            return kIOReturnBadArgument;
        }
        uint8_t any = 0;
        for (auto byte : key->key_ea.octet) any |= byte;
        if (any && !IEEE80211_ADDR_EQ(key->key_ea.octet, ni->ni_bssid)) {
#ifdef DEBUG
            IOLog("AirportItlwm: installWCLKey bssid mismatch\n");
#endif
            return kIOReturnBadArgument;
        }
        auto pmk = ieee80211_pmksa_add(ic, (enum ieee80211_akm)ni->ni_rsnakms,
                                     ni->ni_macaddr, key->key, 0);
        IOReturn result = pmk ? kIOReturnSuccess : kIOReturnNoMemory;
        return result;
    }
#ifdef DEBUG
    IOLog("AirportItlwm: installWCLKey unsupported cipher=%u len=%u\n",
          key->key_cipher_type, key->key_len);
#endif
    return kIOReturnUnsupported;
}

IOReturn AirportItlwmSkywalkInterface::accessWCLRSN(apple80211_rsn_ie_data *data, bool write)
{
    if (!data) return kIOReturnBadArgument;
    auto ic = fHalService->get80211Controller();
    if (write) {
        if (!AirportWCL::validRSNOverride(data->ie, data->len)) {
#ifdef DEBUG
            IOLog("AirportItlwm: accessWCLRSN write bad arg len=%u\n", data->len);
#endif
            return kIOReturnBadArgument;
        }
        // net80211 constructs negotiated IEs for its own key handshake.
#ifdef DEBUG
        IOLog("AirportItlwm: accessWCLRSN write unsupported len=%u\n", data->len);
#endif
        return kIOReturnUnsupported;

    }
    const uint8_t *ie = ic->ic_bss ? ic->ic_bss->ni_rsnie : nullptr;
    if (!ie) return kIOReturnNotReady;
    size_t length = size_t(ie[1]) + 2;
    if (length > sizeof(data->ie)) {
#ifdef DEBUG
        IOLog("AirportItlwm: accessWCLRSN read ie too large (%zu > %zu)\n", length, sizeof(data->ie));
#endif
        return kIOReturnBadArgument;
    }
    bzero(data, sizeof(*data));
    data->version = APPLE80211_VERSION;
    data->len = length;
    memcpy(data->ie, ie, length);
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::beginWCLJoin(apple80211AssocCandidates *request)
{
    AirportWCL::JoinRequest join;
    if (!AirportWCL::decodeJoin(request, 0x2cc, join)) {
#ifdef DEBUG
        IOLog("AirportItlwm: WCL join rejected (decodeJoin failed, req=%p)\n", request);
#endif
        return kIOReturnBadArgument;
    }
    return startWCLJoin(join);
}

IOReturn AirportItlwmSkywalkInterface::startWCLJoin(AirportWCL::JoinRequest &join)
{
    auto auth = AirportWCL::classifyLegacyAuth(join);
    bool personal = auth == AirportWCL::LegacyAuth::Personal;
    bool enterprise = auth == AirportWCL::LegacyAuth::Enterprise;
    bool supported = auth != AirportWCL::LegacyAuth::Invalid;
    ieee80211com *ic = fHalService->get80211Controller();
    // Applying a private MAC restarts firmware asynchronously. WCL can issue
    // the association before that restart has completed; keep one request
    // until the HAL reports READY rather than making the user retry it.
    // Also while the firmware loads after wake: the driver is reported
    // available at firmware start (IEEE80211_EVT_DRIVER_RESET_BEGIN).
    if (supported && !joinPending && (ic->ic_if.if_flags & IFF_UP) &&
        (ic->ic_wcl_mac_reconfig || !(ic->ic_if.if_flags & IFF_RUNNING) ||
         ic->ic_state == IEEE80211_S_INIT)) {
#ifdef DEBUG
        IOLog("AirportItlwm: WCL join deferred bssid=%02x:%02x:%02x:%02x:%02x:%02x (reconfig=%d if_flags=0x%x state=%d)\n",
              join.bssid[0], join.bssid[1], join.bssid[2],
              join.bssid[3], join.bssid[4], join.bssid[5],
              ic->ic_wcl_mac_reconfig, (unsigned int)ic->ic_if.if_flags, ic->ic_state);
#endif
        deferredJoin = join;
        memcpy(joinBSSID, join.bssid, sizeof(joinBSSID));
        explicit_bzero(&join, sizeof(join));
        joinDeferred = joinPending = true;
        joinTimer->setTimeoutMS(30000);
        return kIOReturnSuccess;
    }
    if (!supported || !(ic->ic_if.if_flags & IFF_RUNNING) || joinPending || scanPending) {
#ifdef DEBUG
        IOLog("AirportItlwm: WCL join rejected supported=%d flags=0x%x joinPending=%d scanPending=%d auth=(0x%x,0x%x) keyLen=%u\n",
              supported, ic->ic_if.if_flags, joinPending, scanPending,
              join.lowerAuth, join.upperAuth, join.keyLength);
#endif
        explicit_bzero(&join, sizeof(join));
        return !supported ? kIOReturnUnsupported : kIOReturnBusy;
    }
    if (ic->ic_state == IEEE80211_S_RUN || ic->ic_state == IEEE80211_S_AUTH || ic->ic_state == IEEE80211_S_ASSOC)
        leaveWCLNetwork();
    ieee80211_disable_rsn(ic);
    ieee80211_disable_wep(ic);
    explicit_bzero(ic->ic_psk, sizeof(ic->ic_psk));
    clearWCLPMKSA();
    ic->ic_flags &= ~(IEEE80211_F_AUTO_JOIN | IEEE80211_F_PSK);
    ic->ic_wcl_enterprise = enterprise;

    if (personal || enterprise) {
        ieee80211_wpaparams wpa = {};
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
            wpa.i_akms |= IEEE80211_WPA_AKM_SHA256_PSK;
            wpa.i_akms |= IEEE80211_WPA_AKM_PSK;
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
#ifdef DEBUG
            IOLog("AirportItlwm: WCL join setwpaparms failed: %d\n", error);
#endif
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
    } else if (auth == AirportWCL::LegacyAuth::Wep) {
        ieee80211_nwkey keys = {};
        keys.i_wepon = IEEE80211_NWKEY_WEP;
        keys.i_defkid = join.keyIndex + 1;
        keys.i_key[join.keyIndex].i_keylen = join.keyLength;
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
    memcpy(joinBSSID, join.bssid, 6);
    ic->ic_flags |= IEEE80211_F_DESBSSID;
    ic->ic_wcl_join_requested = true;
    ic->ic_wcl_scan_requested = false;
    current_authtype_lower = join.lowerAuth;
    current_authtype_upper = join.upperAuth;
    /*
     * The join request names the BSS channel (chanspec, channel number in
     * the low byte). The node table is often empty here (e.g. after the
     * firmware restart that applies a new MAC address), and a full scan
     * takes nearly the system's ~4 s association timeout; scan only this
     * channel first.
     */
    {
        unsigned channel = join.channelSpec & 0xff;
        ic->ic_join_chan = (channel > 0 && channel <= IEEE80211_CHAN_MAX &&
                            ic->ic_channels[channel].ic_flags) ? channel : 0;
        ic->ic_join_chan_retries = 0;
    }
    explicit_bzero(&join, sizeof(join));
    wclBssValid = false;
    joinPending = true;
    assocNotified = firstBeaconNotified = portAuthorized = false;
    wclFirstBeaconHeld = false;
    wclAssociatedBeacons = 0;
    bzero(wclBeaconInfo, sizeof(wclBeaconInfo));
    disassocIsVoluntary = false;
    joinTimer->setTimeoutMS(30000);
    /*
     * Already scanning: end that scan now and choose from the node table
     * instead of waiting for it to finish (see ic_join_now).
     */
    if (ic->ic_state == IEEE80211_S_SCAN && ic->ic_scan_restart_supported) {
        ic->ic_join_now = true;
        ic->ic_newstate(ic, IEEE80211_S_SCAN, -1);
    }
    if (ic->ic_state != IEEE80211_S_SCAN && ic->ic_newstate(ic, IEEE80211_S_SCAN, -1)) {
#ifdef DEBUG
        IOLog("AirportItlwm: startWCLJoin failed: ic_newstate(SCAN) from state=%d\n", ic->ic_state);
#endif
        joinPending = false;
        joinTimer->cancelTimeout();
        ic->ic_wcl_join_requested = false;
        clearWCLPMKSA();
        ic->ic_wcl_enterprise = false;
        explicit_bzero(ic->ic_psk, sizeof(ic->ic_psk));
        return kIOReturnError;
    }
#ifdef DEBUG
    IOLog("AirportItlwm: startWCLJoin started bssid=%02x:%02x:%02x:%02x:%02x:%02x auth=(0x%x,0x%x) personal=%d enterprise=%d\n",
          joinBSSID[0], joinBSSID[1], joinBSSID[2],
          joinBSSID[3], joinBSSID[4], joinBSSID[5],
          join.lowerAuth, join.upperAuth, personal, enterprise);
#endif
    return kIOReturnSuccess;
}

void AirportItlwmSkywalkInterface::resumeWCLJoin()
{
    if (!joinDeferred || wclStopping)
        return;
    // A join outranks a held scan, which would make startWCLJoin() busy.
    if (scanDeferred)
        finishWCLScan(kIOReturnAborted);
    AirportWCL::JoinRequest join = deferredJoin;
    explicit_bzero(&deferredJoin, sizeof(deferredJoin));
    joinDeferred = joinPending = false;
    joinTimer->cancelTimeout();
    IOReturn status = startWCLJoin(join);
    explicit_bzero(&join, sizeof(join));
    if (status != kIOReturnSuccess) {
        joinPending = true;
        finishWCLJoin(1, 0, status);
    }
}

void AirportItlwmSkywalkInterface::finishWCLJoin(uint16_t status, uint16_t reason, IOReturn driverStatus)
{
    if (!joinPending)
        return;
#ifdef DEBUG
    IOLog("AirportItlwm: finishWCLJoin status=%u reason=%u driverStatus=0x%x bssid=%02x:%02x:%02x:%02x:%02x:%02x\n",
          status, reason, driverStatus,
          joinBSSID[0], joinBSSID[1], joinBSSID[2],
          joinBSSID[3], joinBSSID[4], joinBSSID[5]);
#endif
    AirportWCL::ConnectionEvent event = {};
    event.status = status;
    event.reason = reason;
    memcpy(event.peers[0].bssid, joinBSSID, 6);
    event.peers[0].driverStatus = driverStatus;
    joinPending = false;
    joinDeferred = false;
    explicit_bzero(&deferredJoin, sizeof(deferredJoin));
    joinTimer->cancelTimeout();
    instance->postMessage(this, AirportWCL::ConnectComplete, &event, sizeof(event), true);
    if (status) {
        portAuthorized = false;
        updateWCLLinkQuality(true);
        ieee80211com *ic = fHalService->get80211Controller();
        ic->ic_wcl_join_requested = false;
        clearWCLPMKSA();
        ic->ic_wcl_enterprise = false;
        explicit_bzero(ic->ic_psk, sizeof(ic->ic_psk));
    }
}

void AirportItlwmSkywalkInterface::wclJoinTimeout(OSObject *owner, IOTimerEventSource *)
{
    auto self = OSDynamicCast(AirportItlwmSkywalkInterface, owner);
    if (self && !self->wclStopping) {
#ifdef DEBUG
        IOLog("AirportItlwm: wclJoinTimeout bssid=%02x:%02x:%02x:%02x:%02x:%02x\n",
              self->joinBSSID[0], self->joinBSSID[1], self->joinBSSID[2],
              self->joinBSSID[3], self->joinBSSID[4], self->joinBSSID[5]);
#endif
        self->finishWCLJoin(1, 1004, kIOReturnTimeout);
        self->leaveWCLNetwork();
    }
}

IOReturn AirportItlwmSkywalkInterface::leaveWCLNetwork()
{
    ieee80211com *ic = fHalService->get80211Controller();
#ifdef DEBUG
    IOLog("AirportItlwm: leaveWCLNetwork state=%d joinPending=%d portAuthorized=%d\n",
          ic->ic_state, joinPending, portAuthorized);
#endif
    portAuthorized = false;
    updateWCLLinkQuality(true);
    joinPending = false;
    joinDeferred = false;
    explicit_bzero(&deferredJoin, sizeof(deferredJoin));
    joinTimer->cancelTimeout();
    ic->ic_wcl_join_requested = false;
    wclAssociatedBeacons = 0;
    wclBssValid = false;
    disassocIsVoluntary = true;
    ic->ic_deauth_reason = IEEE80211_REASON_AUTH_LEAVE;
    /*
     * Tell the AP we're leaving. RUN -> SCAN is net80211's beacon-miss path
     * and sends nothing, so the AP kept our session (Wi-Fi off, sleep, MAC
     * change) and answered the next authentication with a disassoc
     * (reason 8), costing ~4 s per join. As setDISASSOCIATE does.
     */
    if (ic->ic_state > IEEE80211_S_AUTH && ic->ic_bss != NULL) {
        ic->ic_deauth_tx_pending = 1;
        IEEE80211_SEND_MGMT(ic, ic->ic_bss, IEEE80211_FC0_SUBTYPE_DEAUTH, IEEE80211_REASON_AUTH_LEAVE);
        waitWCLDeauthTx();
    }
    if (ic->ic_state > IEEE80211_S_SCAN)
        ieee80211_new_state(ic, IEEE80211_S_SCAN, -1);
    ieee80211_disable_rsn(ic);
    ieee80211_disable_wep(ic);
    explicit_bzero(ic->ic_psk, sizeof(ic->ic_psk));
    clearWCLPMKSA();
    ic->ic_wcl_enterprise = false;
    ic->ic_flags &= ~(IEEE80211_F_PSK | IEEE80211_F_DESBSSID | IEEE80211_F_BGSCAN);
    ic->ic_des_esslen = 0;
    bzero(ic->ic_des_essid, sizeof(ic->ic_des_essid));
    return kIOReturnSuccess;
}

/*
 * Wait (up to 150 ms) until the leave deauth has been transmitted. Leaving
 * RUN flushes the Tx path and the system may stop the card right after; the
 * deauth needs ~1-4 ms and was lost when either came first. During a
 * background scan the radio is away for ~120 ms per channel and the frame
 * waits for it to return.
 */
void AirportItlwmSkywalkInterface::waitWCLDeauthTx()
{
    ieee80211com *ic = fHalService->get80211Controller();
    IOCommandGate *gate = _fCommandGate;
    if (!gate)
        return;
    gate->runAction([](OSObject *, void *a0, void *a1, void *, void *) -> IOReturn {
        ieee80211com *ic = static_cast<ieee80211com *>(a0);
        IOCommandGate *gate = static_cast<IOCommandGate *>(a1);
        AbsoluteTime deadline;
        clock_interval_to_deadline(150, kMillisecondScale, reinterpret_cast<uint64_t *>(&deadline));
        while (ic->ic_deauth_tx_pending)
            if (gate->commandSleep(&ic->ic_deauth_tx_pending, deadline, THREAD_UNINT) != THREAD_AWAKENED)
                break;
        ic->ic_deauth_tx_pending = 0;
        return kIOReturnSuccess;
    }, ic, gate);
}

IOReturn AirportItlwmSkywalkInterface::abortWCLJoin()
{
    leaveWCLNetwork();
    instance->postMessage(this, AirportWCL::JoinAbortComplete, nullptr, 0, true);
    return kIOReturnSuccess;
}

void AirportItlwmSkywalkInterface::postWCLLinkUp()
{
#ifdef DEBUG
    IOLog("AirportItlwm: postWCLLinkUp bssid=%02x:%02x:%02x:%02x:%02x:%02x\n",
          joinBSSID[0], joinBSSID[1], joinBSSID[2],
          joinBSSID[3], joinBSSID[4], joinBSSID[5]);
#endif
    AirportWCL::FirstBeaconEvent event = {};
    memcpy(event.peer.bssid, joinBSSID, 6);
    firstBeaconNotified = true;
    wclFirstBeaconHeld = false;
    AirportWCL::LinkStatusEvent link = {};
    memcpy(link.bssid, joinBSSID, sizeof(link.bssid));
    link.up = 1;
    link.reason = 255;
    wclLinkIndicated = true;
    instance->postMessage(this, AirportWCL::LinkStatus, &link, sizeof(link), true);
    instance->postMessage(this, AirportWCL::FirstBeacon, &event, sizeof(event), true);
}

void AirportItlwmSkywalkInterface::handleWCLLink(bool up)
{
    if (wclStopping)
        return;
#ifdef DEBUG
    IOLog("AirportItlwm: handleWCLLink up=%d joinPending=%d assoc=%d firstBeacon=%d held=%d valid=%d\n",
          up, joinPending, assocNotified, firstBeaconNotified, wclFirstBeaconHeld, wclBssValid);
#endif
    portAuthorized = up;
    if (!up && wclLinkIndicated) {
        AirportWCL::LinkStatusEvent event = {};
        memcpy(event.bssid, joinBSSID, sizeof(event.bssid));
        event.reason = 255;
        wclLinkIndicated = false;
        wclBssValid = false;
        instance->postMessage(this, AirportWCL::LinkStatus, &event, sizeof(event), true);
    }
    if (up && joinPending && assocNotified && wclFirstBeaconHeld && !firstBeaconNotified && wclBssValid)
        postWCLLinkUp();
    if (up && joinPending && firstBeaconNotified)
        finishWCLJoin(0, 0, kIOReturnSuccess);
    updateWCLLinkQuality(true);
}

void AirportItlwmSkywalkInterface::handleWCLEvent(int code, void *data)
{
    if (wclStopping)
        return;
    // Firmware initialization runs on systq, outside the native PostOffice gate.
    // Serialize only lifecycle notifications; never run synchronous WCL ioctls here.
    if ((code == IEEE80211_EVT_DRIVER_RESET_BEGIN || code == IEEE80211_EVT_DRIVER_READY ||
         code == IEEE80211_EVT_DRIVER_STOPPED) && !instance->getWorkQueue()->inGate()) {
        _fCommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(12),
                                reinterpret_cast<void *>(uintptr_t(code)));
        return;
    }
    ieee80211com *ic = fHalService->get80211Controller();
    switch (code) {
        case IEEE80211_EVT_COUNTRY_CODE_UPDATE:
            deferWCLCountryUpdate();
            break;
        case IEEE80211_EVT_DRIVER_RESET_BEGIN: {
#ifdef DEBUG
            IOLog("AirportItlwm: WCL event DRIVER_RESET_BEGIN (mac_reconfig=%d)\n", ic->ic_wcl_mac_reconfig);
#endif
            portAuthorized = false;
            updateWCLLinkQuality(true);
            if (ic->ic_wcl_mac_reconfig) {
                break;
            }
            uint32_t reset = 0; // Native resetInterfacesBegin.
            instance->postMessage(this, AirportWCL::ResetInterface, &reset, sizeof(reset), true);
            /*
             * The system marks the driver unavailable at sleep and refuses
             * scans itself until we say otherwise, which we used to do only
             * when the firmware was ready (~0.2 s after wake). Say it now:
             * scans that arrive while the firmware loads reach beginWCLScan(),
             * which holds them until DRIVER_READY. A failed start still ends
             * with DRIVER_STOPPED (unavailable).
             */
            AirportWCL::DriverAvailability event = {};
            event.version = 3;
            event.available = 1;
            event.reason = 0xe0821803;
            instance->postMessage(this, AirportWCL::DriverAvailable, &event, sizeof(event), true);
            break;
        }
        case IEEE80211_EVT_DRIVER_READY:
        case IEEE80211_EVT_DRIVER_STOPPED: {
            bool ready = code == IEEE80211_EVT_DRIVER_READY;
#ifdef DEBUG
            IOLog("AirportItlwm: WCL event %s (mac_reconfig=%d scanPending=%d joinPending=%d)\n",
                  ready ? "DRIVER_READY" : "DRIVER_STOPPED",
                  ic->ic_wcl_mac_reconfig, scanPending, joinPending);
#endif
            if (!ready) {
                // Hold a pending scan across the restart that applies a MAC address.
                if (ic->ic_wcl_mac_reconfig && scanPending && !wclStopping) {
                    scanDeferred = true;
                    scanCompleted = false;
                } else
                    finishWCLScan(ic->ic_wcl_mac_reconfig ? kIOReturnAborted : kIOReturnOffline);
                finishWCLJoin(1, 0, kIOReturnOffline);
                portAuthorized = false;
                updateWCLLinkQuality(true);
                ic->ic_wcl_join_requested = false;
                clearWCLPMKSA();
                ic->ic_wcl_enterprise = false;
                explicit_bzero(ic->ic_psk, sizeof(ic->ic_psk));
            }
            // An address application is requested by WCL itself, not a new
            // adapter reset. Replaying firmware-load events here rotates the
            // scan MAC again and recursively restarts the card.
            if (AirportWCL::consumeMacReconfiguration(ic->ic_wcl_mac_reconfig, ready)) {
                if (ready) {
                    resumeWCLJoin();
                    resumeWCLScan();
                }
                break;
            }
            if (ready) {
                uint32_t reset = 1; // Native resetInterfacesComplete, only after HAL success.
                instance->postMessage(this, AirportWCL::ResetInterface, &reset, sizeof(reset), true);
            }
            AirportWCL::DriverAvailability event = {};
            event.version = 3;
            event.available = ready;
            event.reason = ready ? 0xe0821803 : 0xe0821804;
            instance->postMessage(this, AirportWCL::DriverAvailable, &event, sizeof(event), true);
            if (ready) {
                resumeWCLJoin();
                resumeWCLScan();
            }
            break;
        }
        case IEEE80211_EVT_BEACON: {
            auto beacon = static_cast<ieee80211_beacon_event *>(data);
            if (!beacon)
                break;
            // Retain the actual associated beacon, including its advancing TSF.
            // WCL polls BEACON_INFO to distinguish fresh reception from a stale BSS.
            if (assocNotified && (joinPending || portAuthorized) &&
                IEEE80211_ADDR_EQ(beacon->node->ni_bssid, joinBSSID) &&
                beacon->frame && beacon->frame_length >= 36 &&
                beacon->frame_length <= 0x800 &&
                (beacon->frame[0] & 0xfc) == IEEE80211_FC0_SUBTYPE_BEACON) {
                uint32_t length = uint32_t(beacon->frame_length);
                bzero(wclBeaconInfo, sizeof(wclBeaconInfo));
                memcpy(wclBeaconInfo, &length, sizeof(length));
                memcpy(wclBeaconInfo + 4, beacon->frame, length);
                ++wclAssociatedBeacons;
                ++wclLqmBeacons;
                // WCL has no legacy LQMData instance at createLQMData().
                // Send the snapshot consumed by WCL instead of legacy 227/229.
                if (portAuthorized && (wclLqmBeacons == 1 || (wclLqmBeacons % 2 == 0))) {
#if __IO80211_TARGET == __MAC_15_2
                    apple80211_rssi_data rssi = {};
                    if (getRSSI(&rssi) == kIOReturnSuccess) {
                        AirportWCL::SequoiaLqmUpdate update = {};
                        update.rssiValid = 1;
                        update.rssi = rssi.aggregate_rssi;
                        instance->postMessage(this, AirportWCL::LqmUpdate,
                            &update, sizeof(update), true);
                    }
#else
                    AirportWCL::LqmBeaconUpdate update;
                    if (AirportWCL::makeBeaconUpdate(
                            wclLqmBeacons - wclLqmReportedBeacons, update)) {
                        instance->postMessage(this, AirportWCL::LqmUpdate,
                            &update, sizeof(update), true);
                        wclLqmReportedBeacons = wclLqmBeacons;
                    }
#endif
                    updateWCLLinkQuality();
                }
            }
            if (scanPending || joinPending || ic->ic_state == IEEE80211_S_SCAN ||
                (portAuthorized && IEEE80211_ADDR_EQ(beacon->node->ni_bssid, joinBSSID)))
                publishWCLBeacon(beacon->node, beacon->ies, beacon->length);
            if (joinPending && assocNotified && !firstBeaconNotified &&
                IEEE80211_ADDR_EQ(beacon->node->ni_bssid, joinBSSID)) {
                if (!wclBssValid)
                    break;
                /*
                 * Link up before the port is authorized (4-way handshake not
                 * done) can make the system drop the link at once
                 * (WCL_LEAVE_NETWORK 0.2 ms later) and the join then times
                 * out after 10 s. Hold it; handleWCLLink() posts it when the
                 * port is authorized.
                 */
                if (!portAuthorized) {
                    wclFirstBeaconHeld = true;
                    break;
                }
                postWCLLinkUp();
                finishWCLJoin(0, 0, kIOReturnSuccess);
            }
            break;
        }
        case IEEE80211_EVT_SCAN_DONE:
            /*
             * The end of a scan being replaced (ic_scan_restart), or of one
             * from before the reset that a held request waits through.
             */
            if (scanPending && (scanDeferred || ic->ic_scan_restart))
                break;
            if (scanPending) {
                if (scanSkipCompletion)
                    scanSkipCompletion = false;
                else {
                    scanCompleted = true;
                    scanSource->setTimeoutMS(0);
                }
            }
            break;
        case IEEE80211_EVT_STA_ASSOC_DONE:
#ifdef DEBUG
            IOLog("AirportItlwm: WCL event STA_ASSOC_DONE status=%d joinPending=%d assocNotified=%d\n",
                  ic->ic_assoc_status, joinPending, assocNotified);
#endif
            if (joinPending && !assocNotified) {
                AirportWCL::AssociationEvent event = {};
                event.status = ic->ic_assoc_status;
                memcpy(event.bssid, joinBSSID, 6);
                event.driverStatus = event.status ? kIOReturnError : kIOReturnSuccess;
                assocNotified = !event.status;
                instance->postMessage(this, AirportWCL::AssocComplete, &event, sizeof(event), true);
                if (event.status)
                    finishWCLJoin(event.status, 0, kIOReturnError);
            }
            break;
        case IEEE80211_EVT_STA_DEAUTH: {
#ifdef DEBUG
            IOLog("AirportItlwm: WCL event STA_DEAUTH reason=%d joinPending=%d\n",
                  ic->ic_deauth_reason, joinPending);
#endif
            portAuthorized = false;
            updateWCLLinkQuality(true);
            AirportWCL::DeauthEvent event = {};
            event.reason = ic->ic_deauth_reason;
            if (ic->ic_bss)
                memcpy(event.bssid, ic->ic_bss->ni_bssid, 6);
            instance->postMessage(this, AirportWCL::Deauth, &event, sizeof(event), true);
            finishWCLJoin(1, event.reason, kIOReturnOffline);
            break;
        }
        default: break;
    }
}

IOReturn AirportItlwmSkywalkInterface::getWCL_VALID_CHANNEL_COUNT(unsigned long *count)
{
    if (!count)
        return kIOReturnBadArgument;
    *count = 0;
    ieee80211com *ic = fHalService->get80211Controller();
    for (unsigned i = 1; i < IEEE80211_CHAN_MAX; ++i)
        if (isset(ic->ic_chan_active, i))
            ++*count;
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::setWCL_LINK_STATE_UPDATE(apple80211_wcl_update_link_state *data)
{
    if (!data)
        return kIOReturnBadArgument;
#if __IO80211_TARGET == __MAC_15_2
    const auto bytes = reinterpret_cast<const uint8_t *>(data);
    if (bytes[6]) {
        if (bytes[8])
            setCurrentApAddress(reinterpret_cast<ether_addr *>(data));
        if (bytes[7])
            setLinkState(kIO80211NetworkLinkUp, 0, false, 0);
    } else {
        uint32_t debounce = AirportWCL::read32(bytes + 12);
        setCurrentApAddress(nullptr);
        setLinkState(kIO80211NetworkLinkDown, 0, debounce != 0, debounce);
    }
    IOReturn status = kIOReturnSuccess;
#else
    IOReturn status = IO80211InfraInterface::setWCL_LINK_STATE_UPDATE(data);
#endif
    if (status == kIOReturnSuccess)
        updateWCLLinkQuality(true);
    return status;
}

IOReturn AirportItlwmSkywalkInterface::getWCL_BSS_INFO(apple80211_beacon_msg *data)
{
    if (!data)
        return kIOReturnBadArgument;
    return _fCommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(5), data);
}

IOReturn AirportItlwmSkywalkInterface::getWCL_EXTENDED_BSS_INFO(apple80211_extended_bss_info *data)
{
    if (!data)
        return kIOReturnBadArgument;
    return _fCommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(6), data);
}

IOReturn AirportItlwmSkywalkInterface::copyWCLExtendedBss(void *data)
{
    ieee80211com *ic = fHalService->get80211Controller();
    if (!data || !ic->ic_bss || ic->ic_state != IEEE80211_S_RUN)
        return kIOReturnNotReady;
    static_assert(sizeof(apple80211_rate_set_data) == 0xbc, "Extended BSS rates size");
    static_assert(sizeof(apple80211_mcs_index_set_data) == 0x10, "Extended BSS MCS size");
    auto bytes = static_cast<uint8_t *>(data);
#if __IO80211_TARGET == __MAC_15_2
    bzero(bytes, 0x1e0);
#else
    bzero(bytes, 0x214);
#endif
    IOReturn status = getRATE_SET(reinterpret_cast<apple80211_rate_set_data *>(bytes));
    if (status)
        return status;
    status = getMCS_INDEX_SET(reinterpret_cast<apple80211_mcs_index_set_data *>(bytes + 0xbc));
    if (status)
        return status;
    apple80211_vht_mcs_index_set_data vht = {};
    vht.version = APPLE80211_VERSION;
    vht.mcs_map = 0xffff;
    if (ic->ic_bss->ni_flags & IEEE80211_NODE_VHT)
        vht.mcs_map = ic->ic_bss->ni_vht_mcsinfo.tx_mcs_map;
    memcpy(bytes + 0xcc, &vht, sizeof(vht));
    // Native updateMCSSet uses version + a 16-bit HE MCS/NSS map (8 bytes).
    uint32_t heVersion = APPLE80211_VERSION;
    uint16_t heMap = 0xffff;
    if (ic->ic_bss->ni_flags & IEEE80211_NODE_HE) {
        bool wide = ic->ic_bss->ni_chw == IEEE80211_CHAN_WIDTH_160;
        heMap = htole16(ieee80211_he_mcs_intersection(
            le16toh(wide ? ic->ic_he_mcs_nss_supp.rx_mcs_160 : ic->ic_he_mcs_nss_supp.rx_mcs_80),
            le16toh(wide ? ic->ic_bss->ni_he_mcs_nss_supp.tx_mcs_160 : ic->ic_bss->ni_he_mcs_nss_supp.tx_mcs_80)));
    }
    memcpy(bytes + 0xd4, &heVersion, sizeof(heVersion));
    memcpy(bytes + 0xd8, &heMap, sizeof(heMap));
    if (ic->ic_flags & IEEE80211_F_RSNON)
#if __IO80211_TARGET == __MAC_15_2
        ieee80211_add_rsn(bytes + 0xdd, ic, ic->ic_bss);
#else
        ieee80211_add_rsn(bytes + 0x113, ic, ic->ic_bss);
#endif
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::setWCL_UPDATE_FAST_LANE(apple80211_fastlane *data)
{
    if (!data)
        return kIOReturnBadArgument;
    /*
     * Cisco/Apple Fast Lane: macOS asks the driver to enable it right after
     * the association completes when the AP advertises it (e.g. Aironet 3800).
     * This adapter has no Fast Lane QoS marking, but returning an error here
     * makes WCL treat it as "Update Bss fail" and tear the link down ~0.4 s
     * after LINK_STATE_IS_UP. Accept the request and ignore it.
     */
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::getWCL_LOW_LATENCY_INFO(apple80211_low_latency_info *data)
{
    if (!data)
        return kIOReturnBadArgument;
    // No low-latency or P2P session is implemented by this adapter.
    bzero(data, 4);
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::getWCL_CHANNELS_INFO(apple80211ChannelInfo *data)
{
    if (!data)
        return kIOReturnBadArgument;
    auto info = reinterpret_cast<AirportWCL::ChannelInfo *>(data);
    bzero(info, sizeof(*info));
    ieee80211com *ic = fHalService->get80211Controller();
    for (unsigned i = 1; i < IEEE80211_CHAN_MAX && info->count < 400; ++i) {
        if (!isset(ic->ic_chan_active, i))
            continue;
        const ieee80211_channel *channel = &ic->ic_channels[i];
        auto &entry = info->channels[info->count++];
        entry.channel = i;
        entry.channelSpec = uint16_t(i | (IEEE80211_IS_CHAN_5GHZ(channel) ? 0xd000 : 0x1000));
        if (channel->ic_flags & IEEE80211_CHAN_DFS)
            entry.flags |= 2;
        if (channel->ic_flags & IEEE80211_CHAN_PASSIVE)
            entry.flags |= 4;
    }
    apple80211_country_code_data country = {};
    if (instance->getCOUNTRY_CODE(static_cast<OSObject *>(this), &country) == kIOReturnSuccess)
        memcpy(info->country, country.cc, 3);
    return info->count ? kIOReturnSuccess : kIOReturnNotReady;
}

IOReturn AirportItlwmSkywalkInterface::getCHANNELS_INFO(apple80211_channels_info *data)
{
    if (!data)
        return kIOReturnBadArgument;
    if (!_fCommandGate)
        return kIOReturnNotReady;
    return _fCommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(13), data);
}

IOReturn AirportItlwmSkywalkInterface::copyWCLChannels(void *data)
{
    auto info = static_cast<AirportWCL::NativeChannelInfo *>(data);
    bzero(info, sizeof(*info));
    ieee80211com *ic = fHalService->get80211Controller();
    for (unsigned i = 1; i <= IEEE80211_CHAN_MAX; ++i) {
        const ieee80211_channel *channel = &ic->ic_channels[i];
        if (!isset(ic->ic_chan_active, i) || !channel->ic_freq)
            continue;
        AirportWCL::appendChannel(*info, i, IEEE80211_IS_CHAN_5GHZ(channel),
            channel->ic_flags & IEEE80211_CHAN_DFS,
            channel->ic_flags & IEEE80211_CHAN_PASSIVE,
            IEEE80211_IS_CHAN_HT40(channel) || IEEE80211_IS_CHAN_VHT40(channel),
            IEEE80211_IS_CHAN_VHT80(channel));
    }
    apple80211_country_code_data country = {};
    if (instance->getCOUNTRY_CODE(static_cast<OSObject *>(this), &country) == kIOReturnSuccess)
        memcpy(info->country, country.cc, sizeof(country.cc));
    return info->count ? kIOReturnSuccess : kIOReturnNotReady;
}

IOReturn AirportItlwmSkywalkInterface::getWCL_TRAFFIC_COUNTERS(apple80211_wcl_traffic_counters *data)
{
    if (!data)
        return kIOReturnBadArgument;
    if (!_fCommandGate)
        return kIOReturnNotReady;
    return _fCommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(14), data);
}

IOReturn AirportItlwmSkywalkInterface::copyWCLTrafficCounters(void *data)
{
    ieee80211com *ic = fHalService->get80211Controller();
    uint64_t timestamp;
    absolutetime_to_nanoseconds(mach_absolute_time(), &timestamp);
    const auto counters = AirportWCL::makeTrafficCounters(
        ic->ic_wcl_tx_packets, ic->ic_wcl_rx_packets, timestamp);
    memcpy(data, &counters, sizeof(counters));
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::setWCL_SET_SCAN_HOME_AWAY_TIME(scanHomeAndAwayTime *data)
{
    if (!data)
        return kIOReturnBadArgument;
    if (!_fCommandGate)
        return kIOReturnNotReady;
    return _fCommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(15), data);
}
#endif

#ifdef AIRPORT_WCL
IOReturn AirportItlwmSkywalkInterface::getBEACON_INFO(apple80211_beacon_info_t *data)
{
    if (!_fCommandGate || !data)
        return kIOReturnNotReady;
    return _fCommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(7), data);
}
#endif
