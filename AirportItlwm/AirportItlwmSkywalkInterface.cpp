//
//  AirportItlwmSkywalkInterface.cpp
//  AirportItlwm-Sonoma
//
//  Created by qcwap on 2023/6/27.
//  Copyright © 2023 钟先耀. All rights reserved.
//
#include "AirportItlwmV2.hpp"
#include "AirportItlwmSkywalkInterface.hpp"
#include "AirportItlwmLocale.hpp"
#include "AirportItlwmNoise.hpp"
#include <sys/CTimeout.hpp>
#include <libkern/c++/OSMetaClass.h>
#include <crypto/sha1.h>
#include <net80211/ieee80211_node.h>
#include <net80211/ieee80211_ioctl.h>
#include <net80211/ieee80211_priv.h>

#ifdef AIRPORT_WCL
extern IOCommandGate *_fCommandGate;
#endif

#define super IO80211InfraProtocol
OSDefineMetaClassAndStructors(AirportItlwmSkywalkInterface, IO80211InfraProtocol);

// Wi-Fi ranging (Apple Watch Auto Unlock) experiment, debug.itlwm.ranging:
//   0 = unsupported, no logs (old behaviour); 1 = log only, still unsupported;
//   2 = log and accept the ENABLE/START/AUTHENTICATE sets so airportd/nearbyd go on
//       (no measurement is produced yet, so Auto Unlock still ends in a ranging timeout);
//   3 = 2 plus an Intel FTM range request to the START peer (AWDL MAC at +0x32, channel at
//       +0x38); the firmware's reply is only logged ("AirportItlwm: ftm ..."), not given to macOS.
// The request structs are opaque, so ENABLE/START are hex-dumped to learn them. The dump never
// crosses the end of the page holding the first byte, which is mapped, so a short request
// can't fault. AUTHENTICATE carries the ranging key and is never dumped; START carries key
// material at +0x40..+0x7f, so those rows are printed as <redacted>.
extern int itlwm_ranging;
extern void itlwm_ftm_ranging_start(const uint8_t *req);   // ItlIwx.cpp: Intel FTM request to the START peer

static void rangingDump(const char *what, const void *data, size_t want,
                        size_t redactLo = 0, size_t redactHi = 0)
{
    static const char hx[] = "0123456789abcdef";
    if (data == NULL) {
        IOLog("AirportItlwm: ranging %s data=NULL\n", what);
        return;
    }
    uintptr_t p = (uintptr_t)data;
    size_t room = PAGE_SIZE - (p & (PAGE_SIZE - 1));
    size_t n = want < room ? want : room;
    const uint8_t *b = (const uint8_t *)data;
    IOLog("AirportItlwm: ranging %s dump %lu bytes%s\n", what, (unsigned long)n, n < want ? " (cut at page end)" : "");
    for (size_t off = 0; off < n; off += 32) {
        char line[32 * 2 + 1];
        size_t m = n - off < 32 ? n - off : 32;
        if (off < redactHi && off + m > redactLo) {
            IOLog("AirportItlwm: ranging %s +%03lx <redacted>\n", what, (unsigned long)off);
            continue;
        }
        for (size_t i = 0; i < m; i++) {
            line[i * 2] = hx[b[off + i] >> 4];
            line[i * 2 + 1] = hx[b[off + i] & 0xf];
        }
        line[m * 2] = '\0';
        IOLog("AirportItlwm: ranging %s +%03lx %s\n", what, (unsigned long)off, line);
    }
}

static IOReturn rangingSetResult(const char *what)
{
    IOReturn ret = itlwm_ranging >= 2 ? kIOReturnSuccess : kIOReturnUnsupported;
    if (itlwm_ranging > 0)
        IOLog("AirportItlwm: ranging set %s -> 0x%x\n", what, ret);
    return ret;
}

IOReturn AirportItlwmSkywalkInterface::
getRANGING_ENABLE(apple80211_ranging_enable_request_t *)
{
    if (itlwm_ranging > 0)
        IOLog("AirportItlwm: ranging get ENABLE -> unsupported\n");
    return kIOReturnUnsupported;
}

IOReturn AirportItlwmSkywalkInterface::
getRANGING_START(apple80211_ranging_start_request_t *)
{
    if (itlwm_ranging > 0)
        IOLog("AirportItlwm: ranging get START -> unsupported\n");
    return kIOReturnUnsupported;
}

IOReturn AirportItlwmSkywalkInterface::
getRANGING_CAPS(apple80211_ranging_capabilities_t *)
{
    if (itlwm_ranging > 0)
        IOLog("AirportItlwm: ranging get CAPS -> unsupported\n");
    return kIOReturnUnsupported;
}

IOReturn AirportItlwmSkywalkInterface::
setRANGING_ENABLE(apple80211_ranging_enable_request_t *data)
{
    if (itlwm_ranging > 0)
        rangingDump("ENABLE", data, 256);
    return rangingSetResult("ENABLE");
}

IOReturn AirportItlwmSkywalkInterface::
setRANGING_START(apple80211_ranging_start_request_t *data)
{
    if (itlwm_ranging > 0)
        rangingDump("START", data, 512, 0x40, 0x80);
    // Experiment: ask the Intel firmware to measure the peer itself (needs ranging >= 3).
    if (itlwm_ranging >= 3 && data)
        itlwm_ftm_ranging_start((const uint8_t *)data);
    return rangingSetResult("START");
}

IOReturn AirportItlwmSkywalkInterface::
setRANGING_AUTHENTICATE(apple80211_ranging_authenticate_request_t *data)
{
    // Holds the ranging key: log the call only, never its bytes.
    if (itlwm_ranging > 0)
        IOLog("AirportItlwm: ranging AUTHENTICATE called (data %s, contents not logged)\n", data ? "set" : "NULL");
    return rangingSetResult("AUTHENTICATE");
}

const char* hexdump(uint8_t *buf, size_t len) {
    ssize_t str_len = len * 3 + 1;
    char *str = (char*)IOMalloc(str_len);
    if (!str)
        return nullptr;
    for (size_t i = 0; i < len; i++)
    snprintf(str + 3 * i, (len - i) * 3, "%02x ", buf[i]);
    str[MAX(str_len - 2, 0)] = 0;
    return str;
}

static int ieeeChanFlag2appleScanFlagVentura(int flags)
{
    int ret = 0;
    if (flags & IEEE80211_CHAN_2GHZ)
        ret |= APPLE80211_C_FLAG_2GHZ;
    if (flags & IEEE80211_CHAN_5GHZ)
        ret |= APPLE80211_C_FLAG_5GHZ;
    ret |= (APPLE80211_C_FLAG_ACTIVE | APPLE80211_C_FLAG_20MHZ);
    return ret;
}

static int ieeeChanFlag2apple(int flags, int bw)
{
    int ret = 0;
    if (flags & IEEE80211_CHAN_2GHZ)
        ret |= APPLE80211_C_FLAG_2GHZ;
    if (flags & IEEE80211_CHAN_5GHZ)
        ret |= APPLE80211_C_FLAG_5GHZ;
    if (!(flags & IEEE80211_CHAN_PASSIVE))
        ret |= APPLE80211_C_FLAG_ACTIVE;
    if (flags & IEEE80211_CHAN_DFS)
        ret |= APPLE80211_C_FLAG_DFS;
    if (bw == -1) {
        if (flags & IEEE80211_CHAN_VHT) {
            if ((flags & IEEE80211_CHAN_VHT160) || (flags & IEEE80211_CHAN_VHT80_80))
                ret |= APPLE80211_C_FLAG_160MHZ;
            if (flags & IEEE80211_CHAN_VHT80)
                ret |= APPLE80211_C_FLAG_80MHZ;
        } else if ((flags & IEEE80211_CHAN_HT40) && (flags & IEEE80211_CHAN_HT)) {
            ret |= APPLE80211_C_FLAG_40MHZ;
            if (flags & IEEE80211_CHAN_HT40U)
                ret |= APPLE80211_C_FLAG_EXT_ABV;
        } else if (flags & IEEE80211_CHAN_HT20)
            ret |= APPLE80211_C_FLAG_20MHZ;
        else if ((flags & IEEE80211_CHAN_CCK) || (flags & IEEE80211_CHAN_OFDM))
            ret |= APPLE80211_C_FLAG_10MHZ;
    } else {
        switch (bw) {
            case IEEE80211_CHAN_WIDTH_80P80:
            case IEEE80211_CHAN_WIDTH_160:
                ret |= APPLE80211_C_FLAG_160MHZ;
                break;
            case IEEE80211_CHAN_WIDTH_80:
                ret |= APPLE80211_C_FLAG_80MHZ;
                break;
            case IEEE80211_CHAN_WIDTH_40:
                ret |= APPLE80211_C_FLAG_40MHZ;
                if (flags & IEEE80211_CHAN_HT40U)
                    ret |= APPLE80211_C_FLAG_EXT_ABV;
                break;
            case IEEE80211_CHAN_WIDTH_20:
                ret |= APPLE80211_C_FLAG_20MHZ;
                break;
            default:
                if (flags & IEEE80211_CHAN_HT20)
                    ret |= APPLE80211_C_FLAG_20MHZ;
                else if ((flags & IEEE80211_CHAN_CCK) || (flags & IEEE80211_CHAN_OFDM))
                    ret |= APPLE80211_C_FLAG_10MHZ;
                break;
        }
    }
    return ret;
}

void AirportItlwmSkywalkInterface::associateSSID(uint8_t *ssid, uint32_t ssid_len, const struct ether_addr &bssid, uint32_t authtype_lower, uint32_t authtype_upper, uint8_t *key, uint32_t key_len, int key_index)
{
    struct ieee80211com *ic = fHalService->get80211Controller();
    
    ieee80211_disable_rsn(ic);
    ieee80211_disable_wep(ic);
    
    struct ieee80211_wpaparams     wpa;
    struct ieee80211_nwkey         nwkey;
    bzero(&wpa, sizeof(wpa));
    bzero(&nwkey, sizeof(nwkey));
    
    memset(ic->ic_des_essid, 0, IEEE80211_NWID_LEN);
    memcpy(ic->ic_des_essid, ssid, ssid_len);
    ic->ic_des_esslen = ssid_len;
    
    bool is_zero = true;
    for (int i = 0; i < IEEE80211_ADDR_LEN; i++)
    is_zero &= bssid.octet[i] == 0;
    
    if (!is_zero) {
        IEEE80211_ADDR_COPY(ic->ic_des_bssid, bssid.octet);
        ic->ic_flags |= IEEE80211_F_DESBSSID;
    }
    else {
        memset(ic->ic_des_bssid, 0, IEEE80211_ADDR_LEN);
        ic->ic_flags &= ~IEEE80211_F_DESBSSID;
    }

#ifndef AIRPORT_WCL
    // AUTHTYPE_WPA3_SAE AUTHTYPE_WPA3_FT_SAE
    // we don't really support WPA3, but we have announced we support WPA3 in card capability function. so we fake it as WPA2 to support some WPA2/WPA3 mix wifi connection.
    if (authtype_upper == APPLE80211_AUTHTYPE_WPA3_SAE || authtype_upper == APPLE80211_AUTHTYPE_WPA3_FT_SAE) {
        wpa.i_protos |= IEEE80211_WPA_PROTO_WPA2;
        authtype_upper |= APPLE80211_AUTHTYPE_WPA2_PSK;// hack
    }
    // AUTHTYPE_WPA3_ENTERPRISE AUTHTYPE_WPA3_FT_ENTERPRISE
    if (authtype_upper == APPLE80211_AUTHTYPE_WPA3_ENTERPRISE || authtype_upper == APPLE80211_AUTHTYPE_WPA3_FT_ENTERPRISE) {
        wpa.i_protos |= IEEE80211_WPA_PROTO_WPA2;
        authtype_upper |= APPLE80211_AUTHTYPE_WPA2;// hack
    }
    
#endif
    if (authtype_upper & (APPLE80211_AUTHTYPE_WPA | APPLE80211_AUTHTYPE_WPA_PSK | APPLE80211_AUTHTYPE_WPA2 | APPLE80211_AUTHTYPE_WPA2_PSK | APPLE80211_AUTHTYPE_SHA256_PSK | APPLE80211_AUTHTYPE_SHA256_8021X)) {
        XYLog("%s %d\n", __FUNCTION__, __LINE__);
        wpa.i_protos = IEEE80211_WPA_PROTO_WPA1 | IEEE80211_WPA_PROTO_WPA2;
    }
    
    if (authtype_upper & (APPLE80211_AUTHTYPE_WPA_PSK | APPLE80211_AUTHTYPE_WPA2_PSK | APPLE80211_AUTHTYPE_SHA256_PSK)) {
        XYLog("%s %d\n", __FUNCTION__, __LINE__);
        wpa.i_akms |= IEEE80211_WPA_AKM_PSK | IEEE80211_WPA_AKM_SHA256_PSK;
        wpa.i_enabled = 1;
        memcpy(ic->ic_psk, key, sizeof(ic->ic_psk));
        ic->ic_flags |= IEEE80211_F_PSK;
        ieee80211_ioctl_setwpaparms(ic, &wpa);
    }
    if (authtype_upper & (APPLE80211_AUTHTYPE_WPA | APPLE80211_AUTHTYPE_WPA2 | APPLE80211_AUTHTYPE_SHA256_8021X)) {
        XYLog("%s %d\n", __FUNCTION__, __LINE__);
        wpa.i_akms |= IEEE80211_WPA_AKM_8021X | IEEE80211_WPA_AKM_SHA256_8021X;
        wpa.i_enabled = 1;
        ieee80211_ioctl_setwpaparms(ic, &wpa);
    }
    
    if (authtype_lower == APPLE80211_AUTHTYPE_SHARED) {
        XYLog("shared key authentication is not supported!\n");
        return;
    }
    
    if (authtype_upper == APPLE80211_AUTHTYPE_NONE && authtype_lower == APPLE80211_AUTHTYPE_OPEN) { // Open or WEP Open System
        if (key_len > 0) {
            XYLog("%s %d\n", __FUNCTION__, __LINE__);
            nwkey.i_wepon = IEEE80211_NWKEY_WEP;
            nwkey.i_defkid = key_index + 1;
            nwkey.i_key[key_index].i_keylen = (int)key_len;
            nwkey.i_key[key_index].i_keydat = key;
            ieee80211_ioctl_setnwkeys(ic, &nwkey);
        }
    }
}

void AirportItlwmSkywalkInterface::setPTK(const u_int8_t *key, size_t key_len) {
    struct ieee80211com *ic = fHalService->get80211Controller();
    struct ieee80211_node    * ni = ic->ic_bss;
    struct ieee80211_key *k;
    int keylen;
    
    ni->ni_rsn_supp_state = RNSA_SUPP_PTKDONE;
    
    if (ni->ni_rsncipher != IEEE80211_CIPHER_USEGROUP) {
        u_int64_t prsc;
        
        /* check that key length matches that of pairwise cipher */
        keylen = ieee80211_cipher_keylen(ni->ni_rsncipher);
        if (key_len != keylen) {
            XYLog("PTK length mismatch. expected %d, got %zu\n", keylen, key_len);
            return;
        }
        prsc = /*(gtk == NULL) ? LE_READ_6(key->rsc) :*/ 0;
        
        /* map PTK to 802.11 key */
        k = &ni->ni_pairwise_key;
        memset(k, 0, sizeof(*k));
        k->k_cipher = ni->ni_rsncipher;
        k->k_rsc[0] = prsc;
        k->k_len = keylen;
        memcpy(k->k_key, key, k->k_len);
        /* install the PTK */
        if ((*ic->ic_set_key)(ic, ni, k) != 0) {
            XYLog("setting PTK failed\n");
            return;
        }
        else
            XYLog("setting PTK successfully\n");
        ni->ni_flags &= ~IEEE80211_NODE_RSN_NEW_PTK;
        ni->ni_flags &= ~IEEE80211_NODE_TXRXPROT;
        ni->ni_flags |= IEEE80211_NODE_RXPROT;
    } else if (ni->ni_rsncipher != IEEE80211_CIPHER_USEGROUP)
        XYLog("%s: unexpected pairwise key update received from %s\n",
              ic->ic_if.if_xname, ether_sprintf(ni->ni_macaddr));
}

void AirportItlwmSkywalkInterface::setGTK(const u_int8_t *gtk, size_t key_len, u_int8_t kid, u_int8_t *rsc) {
    struct ieee80211com *ic = fHalService->get80211Controller();
    struct ieee80211_node    * ni = ic->ic_bss;
    struct ieee80211_key *k;
    int keylen;
    
    if (gtk != NULL) {
        /* check that key length matches that of group cipher */
        keylen = ieee80211_cipher_keylen(ni->ni_rsngroupcipher);
        if (key_len != keylen) {
            XYLog("GTK length mismatch. expected %d, got %zu\n", keylen, key_len);
            return;
        }
        /* map GTK to 802.11 key */
        k = &ic->ic_nw_keys[kid];
        if (k->k_cipher == IEEE80211_CIPHER_NONE || k->k_len != keylen || memcmp(k->k_key, gtk, keylen) != 0) {
            memset(k, 0, sizeof(*k));
            k->k_id = kid;    /* 0-3 */
            k->k_cipher = ni->ni_rsngroupcipher;
            k->k_flags = IEEE80211_KEY_GROUP;
            //if (gtk[6] & (1 << 2))
            //  k->k_flags |= IEEE80211_KEY_TX;
            k->k_rsc[0] = LE_READ_6(rsc);
            k->k_len = keylen;
            memcpy(k->k_key, gtk, k->k_len);
            /* install the GTK */
            if ((*ic->ic_set_key)(ic, ni, k) != 0) {
                XYLog("setting GTK failed\n");
                return;
            }
            else
                XYLog("setting GTK successfully\n");
        }
    }
    
    if (true) {
        ni->ni_flags |= IEEE80211_NODE_TXRXPROT;
#ifndef IEEE80211_STA_ONLY
        if (ic->ic_opmode != IEEE80211_M_IBSS ||
            ++ni->ni_key_count == 2)
#endif
        {
            XYLog("marking port %s valid\n",
                  ether_sprintf(ni->ni_macaddr));
            ni->ni_port_valid = 1;
            ieee80211_set_link_state(ic, LINK_STATE_UP);
            ni->ni_assoc_fail = 0;
            if (ic->ic_opmode == IEEE80211_M_STA)
                ic->ic_rsngroupcipher = ni->ni_rsngroupcipher;
        }
    }
}

bool AirportItlwmSkywalkInterface::
init(IOService *provider)
{
    bool ret = IO80211InfraInterface::init();
    if (!ret) {
        XYLog("%s IO80211InfraInterface init failed\n", __PRETTY_FUNCTION__);
        return false;
    }
    instance = OSDynamicCast(AirportItlwm, provider);
    if (!instance)
        return false;
    this->fHalService = instance->fHalService;
    this->scanSource = instance->scanSource;
#ifdef AIRPORT_WCL
    IOEthernetAddress address;
    if (instance->getHardwareAddress(&address) != kIOReturnSuccess)
        return false;
    memcpy(wclPermanentMAC, &address, sizeof(wclPermanentMAC));
    if (!IO80211SkywalkInterface::init(provider, reinterpret_cast<ether_addr *>(&address)))
        return false;
    if (!initWCL())
        return false;
#endif
    return ret;
}

//ifnet_t AirportItlwmSkywalkInterface::
//getBSDInterface()
//{
//    if (instance->bsdInterface)
//        return instance->bsdInterface->getIfnet();
//    return NULL;
//}

IOReturn AirportItlwmSkywalkInterface::
getSSID(struct apple80211_ssid_data *sd)
{
    struct ieee80211com * ic = fHalService->get80211Controller();
    if (ic->ic_state == IEEE80211_S_RUN) {
        memset(sd, 0, sizeof(*sd));
        sd->version = APPLE80211_VERSION;
#ifdef AIRPORT_WCL
        sd->ssid_len = MIN(ic->ic_bss->ni_esslen, sizeof(sd->ssid_bytes));
        memcpy(sd->ssid_bytes, ic->ic_bss->ni_essid, sd->ssid_len);
#else
        memcpy(sd->ssid_bytes, ic->ic_des_essid, strlen((const char*)ic->ic_des_essid));
        sd->ssid_len = (uint32_t)strlen((const char*)ic->ic_des_essid);
#endif
        return kIOReturnSuccess;
    }
    return 6;
}

IOReturn AirportItlwmSkywalkInterface::
getAUTH_TYPE(struct apple80211_authtype_data *ad)
{
    ad->version = APPLE80211_VERSION;
    ad->authtype_lower = current_authtype_lower;
    ad->authtype_upper = current_authtype_upper;
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::
setAUTH_TYPE(struct apple80211_authtype_data *ad)
{
    current_authtype_lower = ad->authtype_lower;
    current_authtype_upper = ad->authtype_upper;
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::
setCIPHER_KEY(struct apple80211_key *key)
{
#ifdef AIRPORT_WCL
    return _fCommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(8), key);
#else

    XYLog("%s\n", __FUNCTION__);
    const char* keydump = hexdump(key->key, key->key_len);
    const char* rscdump = hexdump(key->key_rsc, key->key_rsc_len);
    const char* eadump = hexdump(key->key_ea.octet, APPLE80211_ADDR_LEN);
    static_assert(__offsetof(struct apple80211_key, key_ea) == 92, "struct corrupted");
    static_assert(__offsetof(struct apple80211_key, key_rsc_len) == 80, "struct corrupted");
    static_assert(__offsetof(struct apple80211_key, wowl_kck_len) == 100, "struct corrupted");
    static_assert(__offsetof(struct apple80211_key, wowl_kek_len) == 120, "struct corrupted");
    static_assert(__offsetof(struct apple80211_key, wowl_kck_key) == 104, "struct corrupted");
    if (keydump && rscdump && eadump)
        XYLog("Set key request: len=%d cipher_type=%d flags=%d index=%d key=%s rsc_len=%d rsc=%s ea=%s\n",
              key->key_len, key->key_cipher_type, key->key_flags, key->key_index, keydump, key->key_rsc_len, rscdump, eadump);
    else
        XYLog("Set key request, but failed to allocate memory for hexdump\n");
    
    if (keydump)
        IOFree((void*)keydump, 3 * key->key_len + 1);
    if (rscdump)
        IOFree((void*)rscdump, 3 * key->key_rsc_len + 1);
    if (eadump)
        IOFree((void*)eadump, 3 * APPLE80211_ADDR_LEN + 1);
    
    switch (key->key_cipher_type) {
        case APPLE80211_CIPHER_NONE:
            // clear existing key
//            XYLog("Setting NONE key is not supported\n");
            break;
        case APPLE80211_CIPHER_WEP_40:
        case APPLE80211_CIPHER_WEP_104:
            XYLog("Setting WEP key %d is not supported\n", key->key_index);
#ifdef DEBUG
            IOLog("AirportItlwm: setCIPHER_KEY unsupported WEP cipher=%u idx=%d\n",
                  key->key_cipher_type, key->key_index);
#endif
            break;
        case APPLE80211_CIPHER_TKIP:
        case APPLE80211_CIPHER_AES_OCB:
        case APPLE80211_CIPHER_AES_CCM:
#ifdef DEBUG
            IOLog("AirportItlwm: setCIPHER_KEY cipher=%u flags=0x%x idx=%d len=%u\n",
                  key->key_cipher_type, key->key_flags, key->key_index, key->key_len);
#endif
            switch (key->key_flags) {
                case 4: // PTK
                    setPTK(key->key, key->key_len);
                    break;
                case 0: // GTK
                    setGTK(key->key, key->key_len, key->key_index, key->key_rsc);
                    break;
            }
            break;
        case APPLE80211_CIPHER_PMK:
            XYLog("Setting WPA PMK is not supported\n");
#ifdef DEBUG
            IOLog("AirportItlwm: setCIPHER_KEY unsupported PMK\n");
#endif
            break;
        case APPLE80211_CIPHER_MSK:
            XYLog("Setting MSK\n");
#ifdef DEBUG
            IOLog("AirportItlwm: setCIPHER_KEY MSK len=%u\n", key->key_len);
#endif
            ieee80211_pmksa_add(fHalService->get80211Controller(), IEEE80211_AKM_8021X,
                                fHalService->get80211Controller()->ic_bss->ni_macaddr, key->key, 0);
            break;
        case APPLE80211_CIPHER_PMKSA:
            XYLog("Setting WPA PMKSA\n");
#ifdef DEBUG
            IOLog("AirportItlwm: setCIPHER_KEY PMKSA len=%u\n", key->key_len);
#endif
            ieee80211_pmksa_add(fHalService->get80211Controller(), IEEE80211_AKM_8021X,
                                fHalService->get80211Controller()->ic_bss->ni_macaddr, key->key, 0);
            break;
    }
    //fInterface->postMessage(APPLE80211_M_CIPHER_KEY_CHANGED);
    return kIOReturnSuccess;
#endif
}

IOReturn AirportItlwmSkywalkInterface::
getPHY_MODE(struct apple80211_phymode_data *pd)
{
    struct ieee80211com *ic = fHalService->get80211Controller();
    
    pd->version = APPLE80211_VERSION;
    pd->phy_mode = APPLE80211_MODE_11A
    | APPLE80211_MODE_11B
    | APPLE80211_MODE_11G
    | APPLE80211_MODE_11N;
    
    if (ic->ic_flags & IEEE80211_F_VHTON)
        pd->phy_mode |= APPLE80211_MODE_11AC;
    
    if (ic->ic_flags & IEEE80211_F_HEON)
        pd->phy_mode |= APPLE80211_MODE_11AX;
    
    switch (fHalService->get80211Controller()->ic_curmode) {
        case IEEE80211_MODE_AUTO:
            pd->active_phy_mode = APPLE80211_MODE_AUTO;
            break;
        case IEEE80211_MODE_11A:
            pd->active_phy_mode = APPLE80211_MODE_11A;
            break;
        case IEEE80211_MODE_11B:
            pd->active_phy_mode = APPLE80211_MODE_11B;
            break;
        case IEEE80211_MODE_11G:
            pd->active_phy_mode = APPLE80211_MODE_11G;
            break;
        case IEEE80211_MODE_11N:
            pd->active_phy_mode = APPLE80211_MODE_11N;
            break;
        case IEEE80211_MODE_11AC:
            pd->active_phy_mode = APPLE80211_MODE_11AC;
            break;
        case IEEE80211_MODE_11AX:
            pd->active_phy_mode = ic->ic_state == IEEE80211_S_RUN && ic->ic_bss &&
                (ic->ic_bss->ni_flags & IEEE80211_NODE_HE) ? APPLE80211_MODE_11AX : APPLE80211_MODE_AUTO;
            break;
            
        default:
            pd->active_phy_mode = APPLE80211_MODE_AUTO;
            break;
    }
    
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::
getCHANNEL(struct apple80211_channel_data *cd)
{
    struct ieee80211com * ic = fHalService->get80211Controller();
    if (ic->ic_state == IEEE80211_S_RUN) {
        memset(cd, 0, sizeof(apple80211_channel_data));
        cd->version = APPLE80211_VERSION;
        cd->channel.version = APPLE80211_VERSION;
        cd->channel.channel = ieee80211_chan2ieee(ic, ic->ic_bss->ni_chan);
        cd->channel.flags = ieeeChanFlag2apple(ic->ic_bss->ni_chan->ic_flags, ic->ic_bss->ni_chw);
        return kIOReturnSuccess;
    }
    return 6;
}

IOReturn AirportItlwmSkywalkInterface::
getSTATE(struct apple80211_state_data *sd)
{
    memset(sd, 0, sizeof(*sd));
    sd->version = APPLE80211_VERSION;
    sd->state = fHalService->get80211Controller()->ic_state;
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::
getMCS_INDEX_SET(struct apple80211_mcs_index_set_data *ad)
{
    struct ieee80211com *ic = fHalService->get80211Controller();
    if (ic->ic_state == IEEE80211_S_RUN) {
        memset(ad, 0, sizeof(*ad));
        ad->version = APPLE80211_VERSION;
        size_t size = min(ARRAY_SIZE(ic->ic_bss->ni_rxmcs), ARRAY_SIZE(ad->mcs_set_map));
        for (int i = 0; i < size; i++)
            ad->mcs_set_map[i] = ic->ic_bss->ni_rxmcs[i];
        return kIOReturnSuccess;
    }
    return 6;
}

IOReturn AirportItlwmSkywalkInterface::
getVHT_MCS_INDEX_SET(struct apple80211_vht_mcs_index_set_data *data)
{
    struct ieee80211com *ic = fHalService->get80211Controller();
    if (ic->ic_bss == NULL || ic->ic_curmode != IEEE80211_MODE_11AC) {
        return kIOReturnError;
    }
    memset(data, 0, sizeof(struct apple80211_vht_mcs_index_set_data));
    data->version = APPLE80211_VERSION;
    data->mcs_map = ic->ic_bss->ni_vht_mcsinfo.tx_mcs_map;
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::
getMCS_VHT(struct apple80211_mcs_vht_data *data)
{
    struct ieee80211com *ic = fHalService->get80211Controller();
    if (ic->ic_bss == NULL || ic->ic_curmode != IEEE80211_MODE_11AC) {
        return kIOReturnError;
    }
    memset(data, 0, sizeof(struct apple80211_mcs_vht_data));
    data->version = APPLE80211_VERSION;
    data->guard_interval = (ieee80211_node_supports_vht_sgi80(ic->ic_bss) || ieee80211_node_supports_vht_sgi160(ic->ic_bss)) ? APPLE80211_GI_SHORT : APPLE80211_GI_LONG;
    data->index = ic->ic_bss->ni_txmcs;
    data->nss = fHalService->getDriverInfo()->getTxNSS();
    switch (ic->ic_bss->ni_chw) {
        case IEEE80211_CHAN_WIDTH_40:
            data->bw = 40;
            break;
        case IEEE80211_CHAN_WIDTH_80:
            data->bw = 80;
            break;
        case IEEE80211_CHAN_WIDTH_80P80:
        case IEEE80211_CHAN_WIDTH_160:
            data->bw = 160;
            break;
            
        default:
            data->bw = 20;
            break;
    }
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::
getRATE_SET(struct apple80211_rate_set_data *ad)
{
    struct ieee80211com *ic = fHalService->get80211Controller();
    if (ic->ic_state == IEEE80211_S_RUN) {
        memset(ad, 0, sizeof(*ad));
        ad->version = APPLE80211_VERSION;
        ad->num_rates = ic->ic_bss->ni_rates.rs_nrates;
        size_t size = min(ic->ic_bss->ni_rates.rs_nrates, ARRAY_SIZE(ad->rates));
        for (int i=0; i < size; i++) {
#ifdef AIRPORT_WCL
            struct apple80211_rate &apple_rate = ad->rates[i];
#else
            struct apple80211_rate apple_rate = ad->rates[i];
#endif
            apple_rate.version = APPLE80211_VERSION;
            apple_rate.rate = ic->ic_bss->ni_rates.rs_rates[i];
            apple_rate.flags = 0;
        }
        return kIOReturnSuccess;
    }
    return 6;
}

IOReturn AirportItlwmSkywalkInterface::
getOP_MODE(struct apple80211_opmode_data *od)
{
    od->version = APPLE80211_VERSION;
    od->op_mode = APPLE80211_M_STA;
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::
getTXPOWER(struct apple80211_txpower_data *txd)
{
    struct ieee80211com *ic = fHalService->get80211Controller();
    if (ic->ic_state == IEEE80211_S_RUN) {
        memset(txd, 0, sizeof(*txd));
        txd->version = APPLE80211_VERSION;
        txd->txpower = ic->ic_txpower;
        txd->txpower_unit = APPLE80211_UNIT_PERCENT;
        return kIOReturnSuccess;
    }
    return 6;
}

IOReturn AirportItlwmSkywalkInterface::
getRATE(struct apple80211_rate_data *rd)
{
    struct ieee80211com *ic = fHalService->get80211Controller();
    if (ic->ic_bss == NULL)
        return 6;
    int nss;
    int sgi;
    int index = 0;
    if (ic->ic_state == IEEE80211_S_RUN) {
        memset(rd, 0, sizeof(*rd));
        rd->version = APPLE80211_VERSION;
        rd->num_radios = 1;
        sgi = ieee80211_node_supports_sgi(ic->ic_bss);
        if (ic->ic_bss->ni_flags & IEEE80211_NODE_HE) {
            rd->rate[0] = ic->ic_bss->ni_he_txrate_kbps / 1000;
        } else if (ic->ic_curmode == IEEE80211_MODE_11AC) {
            if (sgi)
                index += 1;
            nss = fHalService->getDriverInfo()->getTxNSS();
            switch (ic->ic_bss->ni_chw) {
                case IEEE80211_CHAN_WIDTH_40:
                    index += 4;
                    break;
                case IEEE80211_CHAN_WIDTH_80:
                    index += 8;
                    break;
                case IEEE80211_CHAN_WIDTH_80P80:
                case IEEE80211_CHAN_WIDTH_160:
                    index += 12;
                    break;

                default:
                    break;
            }
            index += 2 * (nss - 1);
            const struct ieee80211_vht_rateset *rs = &ieee80211_std_ratesets_11ac[index];
            rd->rate[0] = rs->rates[ic->ic_bss->ni_txmcs % rs->nrates] / 2;
        } else if (ic->ic_curmode == IEEE80211_MODE_11N) {
            int is_40mhz = ic->ic_bss->ni_chw == IEEE80211_CHAN_WIDTH_40;
            if (sgi)
                index += 1;
            if (is_40mhz)
                index += (IEEE80211_HT_RATESET_MIMO4_SGI + 1);
            index += (ic->ic_bss->ni_txmcs / 16);
            nss = ic->ic_bss->ni_txmcs / 8 + 1;
            index += 2 * (nss - 1);
            rd->rate[0] = ieee80211_std_ratesets_11n[index].rates[ic->ic_bss->ni_txmcs % 8] / 2;
        } else
            rd->rate[0] = ic->ic_bss->ni_rates.rs_rates[ic->ic_bss->ni_txrate];
        return kIOReturnSuccess;
    }
    return 6;
}

IOReturn AirportItlwmSkywalkInterface::
getBSSID(struct apple80211_bssid_data *bd)
{
    struct ieee80211com *ic = fHalService->get80211Controller();
    if (ic->ic_state == IEEE80211_S_RUN) {
        memset(bd, 0, sizeof(*bd));
        bd->version = APPLE80211_VERSION;
        memcpy(bd->bssid.octet, ic->ic_bss->ni_bssid, APPLE80211_ADDR_LEN);
        return kIOReturnSuccess;
    }
    return 6;
}

IOReturn AirportItlwmSkywalkInterface::
getRSSI(struct apple80211_rssi_data *rd)
{
    struct ieee80211com *ic = fHalService->get80211Controller();
    if (ic->ic_state == IEEE80211_S_RUN) {
        memset(rd, 0, sizeof(*rd));
        rd->num_radios = 1;
        rd->rssi_unit = APPLE80211_UNIT_DBM;
        rd->rssi[0] = rd->aggregate_rssi
        = rd->rssi_ext[0]
        = rd->aggregate_rssi_ext
        = -(0 - IWM_MIN_DBM - ic->ic_bss->ni_rssi);
        return kIOReturnSuccess;
    }
    return 6;
}

IOReturn AirportItlwmSkywalkInterface::
getRSN_IE(struct apple80211_rsn_ie_data *data)
{
#ifdef AIRPORT_WCL
    return _fCommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(10), data);
#elif defined(USE_APPLE_SUPPLICANT)
    struct ieee80211com *ic = fHalService->get80211Controller();
    if (ic->ic_bss == NULL || ic->ic_bss->ni_rsnie == NULL) {
        return kIOReturnError;
    }
    data->version = APPLE80211_VERSION;
    if (ic->ic_rsn_ie_override[1] > 0) {
        data->len = 2 + ic->ic_rsn_ie_override[1];
        memcpy(data->ie, ic->ic_rsn_ie_override, data->len);
    }
    else {
        data->len = 2 + ic->ic_bss->ni_rsnie[1];
        memcpy(data->ie, ic->ic_bss->ni_rsnie, data->len);
    }
    return kIOReturnSuccess;
#else
    return kIOReturnUnsupported;
#endif
}

IOReturn AirportItlwmSkywalkInterface::
setRSN_IE(struct apple80211_rsn_ie_data *data)
{
#ifdef AIRPORT_WCL
    return _fCommandGate->runAction(wclCommand, this, reinterpret_cast<void *>(9), data);
#elif defined(USE_APPLE_SUPPLICANT)
    struct ieee80211com *ic = fHalService->get80211Controller();
    if (!data)
        return kIOReturnError;
    static_assert(sizeof(ic->ic_rsn_ie_override) == APPLE80211_MAX_RSN_IE_LEN, "Max RSN IE length mismatch");
    memcpy(ic->ic_rsn_ie_override, data->ie, APPLE80211_MAX_RSN_IE_LEN);
    if (ic->ic_state == IEEE80211_S_RUN && ic->ic_bss != nullptr)
        ieee80211_save_ie(data->ie, &ic->ic_bss->ni_rsnie);
    return kIOReturnSuccess;
#else
    return kIOReturnUnsupported;
#endif
}

IOReturn AirportItlwmSkywalkInterface::
getAP_IE_LIST(struct apple80211_ap_ie_data *data)
{
    struct ieee80211com *ic = fHalService->get80211Controller();
    if (!data)
        return kIOReturnError;
    if (ic->ic_bss == NULL || ic->ic_bss->ni_rsnie_tlv == NULL || ic->ic_bss->ni_rsnie_tlv_len == 0 || ic->ic_bss->ni_rsnie_tlv_len > data->len || ic->ic_bss->ni_rsnie_tlv_len > 1024)
        return kIOReturnError;
    data->version = APPLE80211_VERSION;
    data->len = ic->ic_bss->ni_rsnie_tlv_len;
    memcpy(data->ie_data, ic->ic_bss->ni_rsnie_tlv, data->len);
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::
getNOISE(struct apple80211_noise_data *nd)
{
    struct ieee80211com *ic = fHalService->get80211Controller();
    if (ic->ic_state == IEEE80211_S_RUN) {
        memset(nd, 0, sizeof(*nd));
        nd->version = APPLE80211_VERSION;
        nd->num_radios = 1;
        nd->noise[0]
        = nd->aggregate_noise = AirportNoise::floorDbm(fHalService->getDriverInfo()->getBSSNoise());
        nd->noise_unit = APPLE80211_UNIT_DBM;
        return kIOReturnSuccess;
    }
    return 6;
}

IOReturn AirportItlwmSkywalkInterface::
getPOWERSAVE(struct apple80211_powersave_data *pd)
{
    pd->version = APPLE80211_VERSION;
    pd->powersave_level = APPLE80211_POWERSAVE_MODE_DISABLED;
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::
getNSS(struct apple80211_nss_data *data)
{
    memset(data, 0, sizeof(*data));
    data->version = APPLE80211_VERSION;
    data->nss = fHalService->getDriverInfo()->getTxNSS();
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::
setASSOCIATE(struct apple80211_assoc_data *ad)
{
    XYLog("%s [%s] mode=%d ad_auth_lower=%d ad_auth_upper=%d rsn_ie_len=%d%s%s%s%s%s%s%s\n", __FUNCTION__, ad->ad_ssid, ad->ad_mode, ad->ad_auth_lower, ad->ad_auth_upper, ad->ad_rsn_ie_len,
          (ad->ad_flags & 2) ? ", Instant Hotspot" : "",
          (ad->ad_flags & 4) ? ", Auto Instant Hotspot" : "",
          (ad->ad_rsn_ie[APPLE80211_MAX_RSN_IE_LEN] & 1) ? ", don't disassociate" : "",
          (ad->ad_rsn_ie[APPLE80211_MAX_RSN_IE_LEN] & 2) ? ", don't blacklist" : "",
          (ad->ad_rsn_ie[APPLE80211_MAX_RSN_IE_LEN] & 4) ? ", closed Network" : "",
          (ad->ad_rsn_ie[APPLE80211_MAX_RSN_IE_LEN] & 8) ? ", 802.1X" : "",
          (ad->ad_rsn_ie[APPLE80211_MAX_RSN_IE_LEN] & 0x20) ? ", force BSSID" : "");
    
    struct apple80211_rsn_ie_data rsn_ie_data;
    struct apple80211_authtype_data auth_type_data;
    struct ieee80211com *ic = fHalService->get80211Controller();

    if (!ad) {
#ifdef DEBUG
        IOLog("AirportItlwm: setASSOCIATE failed: null data\n");
#endif
        return kIOReturnError;
    }
#ifdef DEBUG
    IOLog("AirportItlwm: setASSOCIATE mode=%u bssid=%02x:%02x:%02x:%02x:%02x:%02x auth=(0x%x,0x%x) state=%d\n",
          ad->ad_mode,
          ad->ad_bssid.octet[0], ad->ad_bssid.octet[1], ad->ad_bssid.octet[2],
          ad->ad_bssid.octet[3], ad->ad_bssid.octet[4], ad->ad_bssid.octet[5],
          ad->ad_auth_lower, ad->ad_auth_upper, ic->ic_state);
#endif
    
    if (ic->ic_state < IEEE80211_S_SCAN) {
#ifdef DEBUG
        IOLog("AirportItlwm: setASSOCIATE skipped: state=%d < SCAN\n", ic->ic_state);
#endif
        return kIOReturnSuccess;
    }
    
    if (ic->ic_state == IEEE80211_S_ASSOC || ic->ic_state == IEEE80211_S_AUTH) {
#ifdef DEBUG
        IOLog("AirportItlwm: setASSOCIATE skipped: already connecting state=%d\n", ic->ic_state);
#endif
        return kIOReturnSuccess;
    }

    if (ad->ad_mode != APPLE80211_AP_MODE_IBSS) {
        disassocIsVoluntary = false;
        auth_type_data.version = APPLE80211_VERSION;
        auth_type_data.authtype_upper = ad->ad_auth_upper;
        auth_type_data.authtype_lower = ad->ad_auth_lower;
        setAUTH_TYPE(&auth_type_data);
        rsn_ie_data.version = APPLE80211_VERSION;
        rsn_ie_data.len = ad->ad_rsn_ie[1] + 2;
        memcpy(rsn_ie_data.ie, ad->ad_rsn_ie, rsn_ie_data.len);
        setRSN_IE(&rsn_ie_data);

        associateSSID(ad->ad_ssid, ad->ad_ssid_len, ad->ad_bssid, ad->ad_auth_lower, ad->ad_auth_upper, ad->ad_key.key, ad->ad_key.key_len, ad->ad_key.key_index);
        /*
         * net80211 joins at the end of the scan in progress, up to a full
         * scan (3-4 s) later, which can exceed the system's ~4 s association
         * timeout. Ask the driver to end the scan now and choose the BSS
         * from the node table filled by the scan that preceded this request.
         */
        if (ic->ic_state == IEEE80211_S_SCAN && ic->ic_scan_restart_supported) {
            ic->ic_join_now = true;
            ic->ic_newstate(ic, IEEE80211_S_SCAN, -1);
        }
    }
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::
setDISASSOCIATE(struct apple80211_disassoc_data *ad)
{
    XYLog("%s\n", __FUNCTION__);
    struct ieee80211com *ic = fHalService->get80211Controller();
#ifdef DEBUG
    IOLog("AirportItlwm: setDISASSOCIATE state=%d\n", ic->ic_state);
#endif

    if (ic->ic_state < IEEE80211_S_SCAN) {
#ifdef DEBUG
        IOLog("AirportItlwm: setDISASSOCIATE skipped: state=%d < SCAN\n", ic->ic_state);
#endif
        return kIOReturnSuccess;
    }
    
    if (ic->ic_state > IEEE80211_S_AUTH && ic->ic_bss != NULL)
        IEEE80211_SEND_MGMT(ic, ic->ic_bss, IEEE80211_FC0_SUBTYPE_DEAUTH, IEEE80211_REASON_AUTH_LEAVE);
    
    if (ic->ic_state == IEEE80211_S_ASSOC || ic->ic_state == IEEE80211_S_AUTH) {
#ifdef DEBUG
        IOLog("AirportItlwm: setDISASSOCIATE skipped: state=%d\n", ic->ic_state);
#endif
        return kIOReturnSuccess;
    }
    
    disassocIsVoluntary = true;

    ieee80211_del_ess(ic, nullptr, 0, 1);
    ieee80211_deselect_ess(ic);
#ifdef USE_APPLE_SUPPLICANT
    ic->ic_rsn_ie_override[1] = 0;
#endif
    ic->ic_assoc_status = APPLE80211_STATUS_UNAVAILABLE;
    ic->ic_deauth_reason = APPLE80211_REASON_ASSOC_LEAVING;
    ieee80211_new_state(ic, IEEE80211_S_SCAN, -1);
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::
getSUPPORTED_CHANNELS(struct apple80211_sup_channel_data *ad)
{
    if (!ad)
        return kIOReturnError;
    ad->version = APPLE80211_VERSION;
    ad->num_channels = 0;
    struct ieee80211com *ic = fHalService->get80211Controller();
    for (int i = 0; i < IEEE80211_CHAN_MAX; i++) {
        if (ic->ic_channels[i].ic_freq != 0) {
            ad->supported_channels[ad->num_channels].channel = ieee80211_chan2ieee(ic, &ic->ic_channels[i]);
            ad->supported_channels[ad->num_channels].flags = ieeeChanFlag2appleScanFlagVentura(ic->ic_channels[i].ic_flags);
            ad->num_channels++;
        }
    }
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::
getLOCALE(struct apple80211_locale_data *ld)
{
    if (!ld)
        return kIOReturnError;
    ld->version = APPLE80211_VERSION;
    struct apple80211_country_code_data cd;
    memset(&cd, 0, sizeof(cd));
    ld->locale = (instance && instance->getCOUNTRY_CODE((OSObject *)this, &cd) == kIOReturnSuccess) ?
        airportLocaleForCountry((const char *)cd.cc) : APPLE80211_LOCALE_UNKNOWN;
    
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::
getDEAUTH(struct apple80211_deauth_data *da)
{
    if (!da)
        return kIOReturnError;
    da->version = APPLE80211_VERSION;
    struct ieee80211com *ic = fHalService->get80211Controller();
    da->deauth_reason = ic->ic_deauth_reason;
//    XYLog("%s, %d\n", __FUNCTION__, da->deauth_reason);
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::
getASSOCIATION_STATUS(struct apple80211_assoc_status_data *hv)
{
    struct ieee80211com *ic = fHalService->get80211Controller();
    
    if (!hv)
        return kIOReturnError;
    memset(hv, 0, sizeof(*hv));
    hv->version = APPLE80211_VERSION;
    if (ic->ic_state == IEEE80211_S_RUN)
        hv->status = APPLE80211_STATUS_SUCCESS;
    else
        hv->status = APPLE80211_STATUS_UNAVAILABLE;
//    XYLog("%s, %d\n", __FUNCTION__, hv->status);
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::
setSCANCACHE_CLEAR(void *req)
{
    XYLog("%s\n", __FUNCTION__);
    struct ieee80211com *ic = fHalService->get80211Controller();
    //if doing background or active scan, don't free nodes.
    if ((ic->ic_flags & IEEE80211_F_BGSCAN) || (ic->ic_flags & IEEE80211_F_ASCAN))
        return kIOReturnSuccess;
    ieee80211_free_allnodes(ic, 0);
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::
setDEAUTH(struct apple80211_deauth_data *da)
{
    XYLog("%s\n", __FUNCTION__);
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::
getMCS(struct apple80211_mcs_data* md)
{
    struct ieee80211com *ic = fHalService->get80211Controller();
    if (ic->ic_state != IEEE80211_S_RUN ||  ic->ic_bss == NULL || !md)
        return 6;
    md->version = APPLE80211_VERSION;
    md->index = ic->ic_bss->ni_txmcs;
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::
getLINK_CHANGED_EVENT_DATA(struct apple80211_link_changed_event_data *ed)
{
    if (ed == nullptr)
        return 16;
    
    struct ieee80211com *ic = fHalService->get80211Controller();
    
    bzero(ed, sizeof(apple80211_link_changed_event_data));
    ed->isLinkDown = !(instance->currentStatus & kIONetworkLinkActive);
    if (ed->isLinkDown) {
        ed->voluntary = disassocIsVoluntary;
        ed->reason = APPLE80211_LINK_DOWN_REASON_DEAUTH;
    } else
        ed->rssi = -(0 - IWM_MIN_DBM - ic->ic_bss->ni_rssi);
    XYLog("Link %s, reason: %d, voluntary: %d\n", ed->isLinkDown ? "down" : "up", ed->reason, ed->voluntary);
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::
setSCAN_REQ(struct apple80211_scan_data *sd)
{
#if defined(AIRPORT_WCL) && __IO80211_TARGET != __MAC_15_2
    if (!sd || fScanResultWrapping) {
#ifdef DEBUG
        IOLog("AirportItlwm: setSCAN_REQ failed: sd=%p wrapping=%d\n", sd, fScanResultWrapping);
#endif
        return 22;
    }
    return beginLegacyScan(sd);
#else
    struct ieee80211com *ic = fHalService->get80211Controller();
#if 0
    XYLog("%s Type: %u BSS Type: %u PHY Mode: %u Dwell time: %u Rest time: %u Num channels: %u SSID: %s BSSID: %s\n",
          __FUNCTION__,
          sd->scan_type,
          sd->bss_type,
          sd->phy_mode,
          sd->dwell_time,
          sd->rest_time,
          sd->num_channels,
          sd->ssid,
          ether_sprintf(sd->bssid.octet));
#endif
    if (fScanResultWrapping) {
#ifdef DEBUG
        IOLog("AirportItlwm: setSCAN_REQ rejected: fScanResultWrapping=1\n");
#endif
        return 22;
    }
    if (ic->ic_state <= IEEE80211_S_INIT) {
#ifdef DEBUG
        IOLog("AirportItlwm: setSCAN_REQ rejected: state=%d <= INIT\n", ic->ic_state);
#endif
        return 22;
    }
#ifdef DEBUG
    IOLog("AirportItlwm: setSCAN_REQ type=%u ch=%u ssid_len=%u state=%d\n",
          sd->scan_type, sd->num_channels, sd->ssid_len, ic->ic_state);
#endif
    if (sd->scan_type == APPLE80211_SCAN_TYPE_FAST || sd->scan_type == APPLE80211_SCAN_TYPE_PASSIVE) {
        if (scanSource) {
            scanSource->setTimeoutMS(100);
            scanSource->enable();
        }
        return kIOReturnSuccess;
    }
    ieee80211_begin_cache_bgscan(&ic->ic_ac.ac_if);
    if (scanSource) {
        scanSource->setTimeoutMS(100);
        scanSource->enable();
    }
    return kIOReturnSuccess;
#endif
}

extern OSDictionary *convertScanToDictionary(apple80211_scan_result *a1);

static int convertNodeToScanResult(ItlHalService *fHalService, struct ieee80211_node *fNextNodeToSend, apple80211_scan_result *result)
{
    bzero(result, sizeof(*result));
    result->version = APPLE80211_VERSION;
    if (fNextNodeToSend->ni_rsnie_tlv && fNextNodeToSend->ni_rsnie_tlv_len > 0) {
        result->asr_ie_len = fNextNodeToSend->ni_rsnie_tlv_len;
        memcpy(result->asr_ie_data, fNextNodeToSend->ni_rsnie_tlv, MIN(result->asr_ie_len, sizeof(result->asr_ie_data)));
    } else {
        result->asr_ie_len = 0;
    }
    result->asr_beacon_int = fNextNodeToSend->ni_intval;
    for (int i = 0; i < result->asr_nrates; i++ )
        result->asr_rates[i] = fNextNodeToSend->ni_rates.rs_rates[i];
    result->asr_nrates = fNextNodeToSend->ni_rates.rs_nrates;
    result->asr_age = airportNodeAgeMs(fNextNodeToSend->ni_age_ts);
    result->asr_cap = fNextNodeToSend->ni_capinfo;
    result->asr_channel.version = APPLE80211_VERSION;
    result->asr_channel.channel = ieee80211_chan2ieee(fHalService->get80211Controller(), fNextNodeToSend->ni_chan);
    result->asr_channel.flags = ieeeChanFlag2appleScanFlagVentura(fNextNodeToSend->ni_chan->ic_flags);
    result->asr_noise = AirportNoise::floorDbm(fHalService->getDriverInfo()->getBSSNoise());
    result->asr_rssi = -(0 - IWM_MIN_DBM - fNextNodeToSend->ni_rssi);
    memcpy(result->asr_bssid, fNextNodeToSend->ni_bssid, IEEE80211_ADDR_LEN);
    result->asr_ssid_len = fNextNodeToSend->ni_esslen;
    if (result->asr_ssid_len != 0)
        memcpy(&result->asr_ssid, fNextNodeToSend->ni_essid, result->asr_ssid_len);
    return 0;
}

// IO80211PeerManager::getHtCapabilityIE asks for this through the station
// interface when AWDL comes up and copies the 28 bytes after version; its
// buildEnhDataRateTlv puts everything after hc_id / hc_len into TLV 7 of
// our PSF and MI frames. Without it peers see "HTorVHT:0" and never cache
// us for data (seen in iOS logs). Only with -itlawdl, so stock boots are
// unchanged.
IOReturn AirportItlwmSkywalkInterface::
getHT_CAPABILITY(apple80211_ht_capability *d)
{
    static int awdl = -1;
    if (awdl < 0) {
        int v;
        awdl = PE_parse_boot_argn("-itlawdl", &v, sizeof(v)) ? 1 : 0;
    }
    struct ieee80211com *ic = fHalService ? fHalService->get80211Controller() : NULL;
    if (awdl != 1 || !d || !ic)
        return kIOReturnUnsupported;
    memset(d, 0, sizeof(*d));
    d->version = APPLE80211_VERSION;
    d->hc_id = IEEE80211_ELEMID_HTCAPS;
    d->hc_len = 26;
    d->hc_cap = ic->ic_htcaps;
    d->hc_param = ic->ic_ampdu_params;
    memcpy(d->hc_mcsset, ic->ic_sup_mcs, sizeof(d->hc_mcsset) < sizeof(ic->ic_sup_mcs) ?
           sizeof(d->hc_mcsset) : sizeof(ic->ic_sup_mcs));
    if (!d->hc_mcsset[0])
        d->hc_mcsset[0] = 0xff;     /* MCS 0-7 */
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::
getVHT_CAPABILITY(apple80211_vht_capability *d)
{
    static int awdl = -1;
    if (awdl < 0) {
        int v;
        awdl = PE_parse_boot_argn("-itlawdl", &v, sizeof(v)) ? 1 : 0;
    }
    struct ieee80211com *ic = fHalService ? fHalService->get80211Controller() : NULL;
    if (awdl != 1 || !d || !ic || !(ic->ic_modecaps & (1 << IEEE80211_MODE_11A)))
        return kIOReturnUnsupported;
    memset(d, 0, sizeof(*d));
    d->version = APPLE80211_VERSION;
    /* 191 (VHT Capabilities Element ID) | (12 << 8) = 3263: IE header + 12-byte body. */
    d->cap = 191 | (12 << 8);
    d->unk1 = ic->ic_vhtcaps ? ic->ic_vhtcaps : 0x038001b2;
    d->unk2 = ic->ic_vht_rx_mcs_map ? ic->ic_vht_rx_mcs_map : 0xfffa;
    d->unk3 = ic->ic_vht_rx_highest;
    d->unk4 = ic->ic_vht_tx_mcs_map ? ic->ic_vht_tx_mcs_map : 0xfffa;
    d->unk5 = ic->ic_vht_tx_highest;
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::
getCURRENT_NETWORK(apple80211_scan_result *sr)
{
    if (fHalService->get80211Controller()->ic_state != IEEE80211_S_RUN || fHalService->get80211Controller()->ic_bss == NULL)
        return kIOReturnError;
    convertNodeToScanResult(fHalService, fHalService->get80211Controller()->ic_bss, sr);
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::
getCOLOCATED_NETWORK_SCOPE_ID(apple80211_colocated_network_scope_id *as)
{
    if (!as)
        return kIOReturnBadArgument;
    as->version = APPLE80211_VERSION;
    return kIOReturnSuccess;
}

IOReturn AirportItlwmSkywalkInterface::
getSCAN_RESULT(struct apple80211_scan_result *sr)
{
    if (fNextNodeToSend == NULL) {
        if (fScanResultWrapping) {
            fScanResultWrapping = false;
            return 5;
        } else {
            fNextNodeToSend = RB_MIN(ieee80211_tree, &fHalService->get80211Controller()->ic_tree);
            if (fNextNodeToSend == NULL) {
                return 5;
            }
        }
    }
//    XYLog("%s ni_bssid=%s ni_essid=%s channel=%d flags=%d asr_cap=%d asr_nrates=%d asr_ssid_len=%d asr_ie_len=%d asr_rssi=%d\n", __FUNCTION__, ether_sprintf(fNextNodeToSend->ni_bssid), fNextNodeToSend->ni_essid, ieee80211_chan2ieee(ic, fNextNodeToSend->ni_chan), ieeeChanFlag2apple(fNextNodeToSend->ni_chan->ic_flags, -1), fNextNodeToSend->ni_capinfo, fNextNodeToSend->ni_rates.rs_nrates, fNextNodeToSend->ni_esslen, fNextNodeToSend->ni_rsnie_tlv == NULL ? 0 : fNextNodeToSend->ni_rsnie_tlv_len, fNextNodeToSend->ni_rssi);
    convertNodeToScanResult(fHalService, fNextNodeToSend, sr);
    
    fNextNodeToSend = RB_NEXT(ieee80211_tree, &HalService->get80211Controller()->ic_tree, fNextNodeToSend);
    if (fNextNodeToSend == NULL)
        fScanResultWrapping = true;

    return kIOReturnSuccess;
}

#ifdef AIRPORT_WCL
IOReturn AirportItlwmSkywalkInterface::getHW_ADDR(apple80211_hw_mac_address *data)
{
    if (!data) return kIOReturnBadArgument;
    AirportWCL::HardwareAddress value;
    if (!AirportWCL::copyHardwareAddress(wclPermanentMAC, value)) return kIOReturnNotReady;
    memcpy(data, &value, sizeof(value));
    return kIOReturnSuccess;
}

#if __IO80211_TARGET == __MAC_15_2
IOReturn AirportItlwmSkywalkInterface::setMacAddress(ether_addr &address)
{
    return instance->setHardwareAddress(&address, IEEE80211_ADDR_LEN);
}
#else
IOReturn AirportItlwmSkywalkInterface::setMacAddress(mloAddrArray &addresses)
{
    return instance->setHardwareAddress(&addresses, IEEE80211_ADDR_LEN);
}
#endif

#endif

#if __IO80211_TARGET >= __MAC_27_0
#include <libkern/OSAtomic.h>
#include <libkern/version.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOUserClient.h>

// macOS 27.2.1 IO80211.framework passes req_len = 0x8e8 (2280 bytes) for
// APPLE80211_IOC_SCAN_RESULT (11), whereas IO80211Family (1200.13.1) still
// validates req_len == 0x8e0 (2272 bytes) in getSCAN_RESULT before dispatching
// to WCL and otherwise rejects the call with EINVAL (22). Clamp 0x8e8 -> 0x8e0
// at the IO80211APIUserClient::externalMethod boundary and zero the 8 trailing
// output bytes on success.
namespace {
constexpr uint32_t kIOUC_SelRunDriver       = 0;
constexpr uint32_t kIOUC_SelRunLargeBuffer  = 6;
constexpr IOByteCount kIOUC_SmallBufSize    = 0x3c30;
constexpr IOByteCount kIOUC_SmallTypeOff    = 0x3c18;
constexpr IOByteCount kIOUC_SmallLenOff     = 0x3c20;
constexpr IOByteCount kIOUC_LargeBufSize    = 0x3c030;
constexpr IOByteCount kIOUC_LargeTypeOff    = 0x3c018;
constexpr IOByteCount kIOUC_LargeLenOff     = 0x3c020;
constexpr uint32_t kScanResultOldSize       = 0x8e0;
constexpr uint32_t kScanResultNewSize       = 0x8e8;
constexpr uint32_t kAssocDataOldSize        = 0x290;
constexpr uint32_t kAssocDataNewSize        = 0x38c;
constexpr IOByteCount kIOUC_InlineDataOff   = 8;
constexpr size_t   kPatchedUCVtableSlots    = 320;

using UCExternalMethodFn = IOReturn (*)(IOUserClient *, uint32_t, IOExternalMethodArguments *,
                                        IOExternalMethodDispatch *, OSObject *, void *);

static void *sPatchedUCVtable[kPatchedUCVtableSlots];
static void **sOrigUCVtable = nullptr;
static UCExternalMethodFn sOrigUCExternalMethod = nullptr;
static volatile SInt32 sUCVtableState = 0; // 0=uninit, 1=initializing, 2=ready
#ifdef DEBUG
static volatile SInt32 sUCLogCount = 0;
#endif

static bool isApple80211ReqMagic(uint32_t magic)
{
    return magic == 0xc02869c9 || magic == 0x802869c8 || magic == 0x802069c8 ||
           magic == 0xc02869c8 || magic == 0xc02069c8;
}

static void zeroScanResultTail(IOExternalMethodArguments *arguments)
{
    static const uint8_t zeros[kScanResultNewSize - kScanResultOldSize] = {};
    IOMemoryDescriptor *outDesc = arguments->structureOutputDescriptor;
    if (outDesc != nullptr && outDesc->getLength() >= kScanResultNewSize) {
        if (outDesc->prepare() == kIOReturnSuccess) {
            outDesc->writeBytes(kScanResultOldSize, zeros, sizeof(zeros));
            outDesc->complete();
        }
    } else if (arguments->structureOutput != nullptr &&
               arguments->structureOutputSize >= kScanResultNewSize) {
        memset((uint8_t *)arguments->structureOutput + kScanResultOldSize, 0, sizeof(zeros));
    }
}

static void buildAssocData27(const uint8_t *orig, uint8_t *translated)
{
    memset(translated, 0, kAssocDataNewSize);
    memcpy(translated + 0x000, orig + 0x000, 0x1fc);
    // Everything from 0x1fc..0x27b moves up by 4 bytes; copy it as one block so no
    // field between private_mac and the trailing flags is silently zeroed.
    memcpy(translated + 0x200, orig + 0x1fc, 0x80);
}

static IOReturn handleAssocTranslate(IOUserClient *self,
                                     uint32_t selector,
                                     IOExternalMethodArguments *arguments,
                                     IOExternalMethodDispatch *dispatch,
                                     OSObject *target,
                                     void *reference,
                                     IOMemoryDescriptor *inDesc,
                                     IOByteCount minSize,
                                     IOByteCount lenOff,
                                     uint32_t hdrLen,
                                     uint32_t reqLen)
{
    // orig holds the caller's full 0x38c-byte window so it can be restored byte-for-byte.
    const size_t bufSize = (size_t)kAssocDataNewSize * 2;
    uint8_t *buf = static_cast<uint8_t *>(IOMalloc(bufSize));
    if (!buf) {
        inDesc->complete();
        return sOrigUCExternalMethod(self, selector, arguments, dispatch, target, reference);
    }
    uint8_t *orig = buf;
    uint8_t *translated = buf + kAssocDataNewSize;

    if (inDesc->readBytes(kIOUC_InlineDataOff, orig, kAssocDataNewSize) != kAssocDataNewSize) {
        IOFree(buf, bufSize);
        inDesc->complete();
        return sOrigUCExternalMethod(self, selector, arguments, dispatch, target, reference);
    }

    buildAssocData27(orig, translated);
    uint32_t oldLen = kAssocDataOldSize;
    uint32_t newLen = kAssocDataNewSize;
    const bool patchHdr = (hdrLen == kAssocDataOldSize);
    const bool patchReq = (reqLen == kAssocDataOldSize);

    bool wroteData = (inDesc->writeBytes(kIOUC_InlineDataOff, translated, kAssocDataNewSize) == kAssocDataNewSize);
    bool wroteHdr  = !patchHdr || (inDesc->writeBytes(4, &newLen, sizeof(newLen)) == sizeof(newLen));
    bool wroteReq  = !patchReq || (inDesc->writeBytes(lenOff, &newLen, sizeof(newLen)) == sizeof(newLen));
    if (wroteData && wroteHdr && wroteReq) {
        IOReturn rc = sOrigUCExternalMethod(self, selector, arguments, dispatch, target, reference);
        inDesc->writeBytes(kIOUC_InlineDataOff, orig, kAssocDataNewSize);
        if (patchHdr)
            inDesc->writeBytes(4, &oldLen, sizeof(oldLen));
        if (patchReq)
            inDesc->writeBytes(lenOff, &oldLen, sizeof(oldLen));
        inDesc->complete();
        IOFree(buf, bufSize);
#ifdef DEBUG
        if (sUCLogCount < 256) {
            OSIncrementAtomic(&sUCLogCount);
            IOLog("AirportItlwm: UC assoc(direct) sel=%u hdr=0x%x req=0x%x 0x290->0x38c rc=0x%x\n",
                  selector, hdrLen, reqLen, rc);
        }
#endif
        return rc;
    }

    // Restore partial in-place writes before copy fallback.
    if (wroteData)
        inDesc->writeBytes(kIOUC_InlineDataOff, orig, kAssocDataNewSize);
    if (patchHdr && wroteHdr)
        inDesc->writeBytes(4, &oldLen, sizeof(oldLen));

    IOByteCount copyLen = inDesc->getLength();
    if (copyLen >= minSize) {
        IOBufferMemoryDescriptor *tmpDesc = IOBufferMemoryDescriptor::withCapacity(copyLen, kIODirectionOut);
        if (tmpDesc) {
            void *tmpBytes = tmpDesc->getBytesNoCopy();
            if (tmpBytes && inDesc->readBytes(0, tmpBytes, copyLen) == copyLen) {
                memcpy(static_cast<uint8_t *>(tmpBytes) + kIOUC_InlineDataOff, translated, kAssocDataNewSize);
                if (patchHdr)
                    memcpy(static_cast<uint8_t *>(tmpBytes) + 4, &newLen, sizeof(newLen));
                if (patchReq)
                    memcpy(static_cast<uint8_t *>(tmpBytes) + lenOff, &newLen, sizeof(newLen));
                IOExternalMethodArguments argsCopy = *arguments;
                argsCopy.structureInputDescriptor = tmpDesc;
                inDesc->complete();
                IOFree(buf, bufSize);
                IOReturn rc = sOrigUCExternalMethod(self, selector, &argsCopy, dispatch, target, reference);
                tmpDesc->release();
#ifdef DEBUG
                if (sUCLogCount < 256) {
                    OSIncrementAtomic(&sUCLogCount);
                    IOLog("AirportItlwm: UC assoc(copy) sel=%u hdr=0x%x req=0x%x 0x290->0x38c rc=0x%x\n",
                          selector, hdrLen, reqLen, rc);
                }
#endif
                return rc;
            }
            tmpDesc->release();
        }
    }

    IOFree(buf, bufSize);
    inDesc->complete();
    return sOrigUCExternalMethod(self, selector, arguments, dispatch, target, reference);
}

static IOReturn hookedUCExternalMethod(IOUserClient *self,
                                       uint32_t selector,
                                       IOExternalMethodArguments *arguments,
                                       IOExternalMethodDispatch *dispatch,
                                       OSObject *target,
                                       void *reference)
{
    if (!sOrigUCExternalMethod)
        return kIOReturnError;

    if ((selector == kIOUC_SelRunDriver || selector == kIOUC_SelRunLargeBuffer) &&
        arguments != nullptr && arguments->structureInputDescriptor != nullptr) {
        const IOByteCount minSize = (selector == kIOUC_SelRunLargeBuffer) ? kIOUC_LargeBufSize : kIOUC_SmallBufSize;
        const IOByteCount typeOff = (selector == kIOUC_SelRunLargeBuffer) ? kIOUC_LargeTypeOff : kIOUC_SmallTypeOff;
        const IOByteCount lenOff  = (selector == kIOUC_SelRunLargeBuffer) ? kIOUC_LargeLenOff  : kIOUC_SmallLenOff;

        IOMemoryDescriptor *inDesc = arguments->structureInputDescriptor;
        if (inDesc->getLength() >= minSize && inDesc->prepare() == kIOReturnSuccess) {
            uint32_t magic = 0, hdrLen = 0, reqType = 0, reqLen = 0;
            bool needClamp = false;
            bool needAssoc = false;
            bool haveHeader =
                (inDesc->readBytes(0, &magic, sizeof(magic)) == sizeof(magic) &&
                 inDesc->readBytes(4, &hdrLen, sizeof(hdrLen)) == sizeof(hdrLen) &&
                 inDesc->readBytes(typeOff, &reqType, sizeof(reqType)) == sizeof(reqType) &&
                 inDesc->readBytes(lenOff, &reqLen, sizeof(reqLen)) == sizeof(reqLen));
            if (haveHeader && isApple80211ReqMagic(magic)) {
                if ((reqType == APPLE80211_IOC_SCAN_RESULT || reqType == APPLE80211_IOC_CURRENT_NETWORK) &&
                    (reqLen == kScanResultNewSize ||
                     (magic == 0xc02869c9 && arguments->structureOutputSize == kScanResultNewSize))) {
                    needClamp = true;
                } else if (reqType == APPLE80211_IOC_ASSOCIATE &&
                           (reqLen == kAssocDataOldSize || hdrLen == kAssocDataOldSize) &&
                           inDesc->getLength() >= kIOUC_InlineDataOff + kAssocDataNewSize) {
                    needAssoc = true;
                }
            }

            if (needAssoc) {
                return handleAssocTranslate(self, selector, arguments, dispatch, target, reference,
                                            inDesc, minSize, lenOff, hdrLen, reqLen);
            }

            if (needClamp) {
                uint32_t patchedLen = kScanResultOldSize;
                IOExternalMethodArguments argsCopy = *arguments;
                if (arguments->structureOutput != nullptr &&
                    arguments->structureOutputSize == kScanResultNewSize) {
                    argsCopy.structureOutputSize = kScanResultOldSize;
                }

                bool wroteDesc = false;
                if (reqLen == kScanResultNewSize) {
                    wroteDesc = (inDesc->writeBytes(lenOff, &patchedLen, sizeof(patchedLen)) == sizeof(patchedLen));
                    if (!wroteDesc) {
                        IOByteCount copyLen = inDesc->getLength();
                        if (copyLen == minSize) {
                            IOBufferMemoryDescriptor *tmpDesc = IOBufferMemoryDescriptor::withCapacity(copyLen, kIODirectionOut);
                            if (tmpDesc) {
                                void *tmpBytes = tmpDesc->getBytesNoCopy();
                                if (tmpBytes && inDesc->readBytes(0, tmpBytes, copyLen) == copyLen) {
                                    memcpy((uint8_t *)tmpBytes + lenOff, &patchedLen, sizeof(patchedLen));
                                    argsCopy.structureInputDescriptor = tmpDesc;
                                    inDesc->complete();
                                    IOReturn rc = sOrigUCExternalMethod(self, selector, &argsCopy, dispatch, target, reference);
                                    if (rc == kIOReturnSuccess)
                                        zeroScanResultTail(arguments);
                                    tmpDesc->release();
#ifdef DEBUG
                                    if (sUCLogCount < 64) {
                                        OSIncrementAtomic(&sUCLogCount);
                                        IOLog("AirportItlwm: UC clamped(copy) sel=%u type=%u rc=0x%x\n",
                                              selector, reqType, rc);
                                    }
#endif
                                    return rc;
                                }
                                tmpDesc->release();
                            }
                        }
                        inDesc->complete();
                        return sOrigUCExternalMethod(self, selector, arguments, dispatch, target, reference);
                    }
                }

                IOReturn rc = sOrigUCExternalMethod(self, selector, &argsCopy, dispatch, target, reference);
                if (wroteDesc)
                    inDesc->writeBytes(lenOff, &reqLen, sizeof(reqLen));
                inDesc->complete();
                if (rc == kIOReturnSuccess)
                    zeroScanResultTail(arguments);
#ifdef DEBUG
                if (sUCLogCount < 64) {
                    OSIncrementAtomic(&sUCLogCount);
                    IOLog("AirportItlwm: UC clamped sel=%u type=%u reqLen=0x%x outSz=%u->%u rc=0x%x\n",
                          selector, reqType, reqLen, arguments->structureOutputSize,
                          argsCopy.structureOutputSize, rc);
                }
#endif
                return rc;
            }
            inDesc->complete();
#ifdef DEBUG
            IOReturn rc = sOrigUCExternalMethod(self, selector, arguments, dispatch, target, reference);
            if (haveHeader && sUCLogCount < 256 &&
                (reqType == APPLE80211_IOC_ASSOCIATE ||
                 reqType == APPLE80211_IOC_ASSOCIATE_RESULT ||
                 reqType == APPLE80211_IOC_CIPHER_KEY ||
                 reqType == APPLE80211_IOC_AUTH_TYPE ||
                 reqType == APPLE80211_IOC_PRIVATE_MAC ||
                 (rc != kIOReturnSuccess &&
                  reqType != APPLE80211_IOC_SCAN_RESULT &&
                  reqType != APPLE80211_IOC_SSID &&
                  reqType != APPLE80211_IOC_BSSID &&
                  reqType != APPLE80211_IOC_CHANNEL &&
                  reqType != APPLE80211_IOC_AP_IE_LIST &&
                  reqType != APPLE80211_IOC_WOW_ENABLED &&
                  reqType != APPLE80211_IOC_VIRTUAL_IF_ROLE))) {
                OSIncrementAtomic(&sUCLogCount);
                IOLog("AirportItlwm: UC sel=%u magic=0x%x type=%u len=0x%x outSz=%u rc=0x%x\n",
                      selector, magic, reqType, reqLen, arguments->structureOutputSize, rc);
            }
            return rc;
#endif
        }
    }

    return sOrigUCExternalMethod(self, selector, arguments, dispatch, target, reference);
}
} // namespace

IOReturn AirportItlwmSkywalkInterface::newUserClient(task_t owningTask,
                                                     void *securityID,
                                                     UInt32 type,
                                                     OSDictionary *properties,
                                                     IOUserClient **handler)
{
    IOReturn ret = super::newUserClient(owningTask, securityID, type, properties, handler);
    if (ret != kIOReturnSuccess || !handler || !*handler)
        return ret;
    if (version_major < 27)
        return ret;

    IOUserClient *uc = *handler;
    if (uc->metaCast("IO80211APIUserClient") == nullptr)
        return ret;

    IOReturn (IOUserClient::*pmf)(uint32_t, IOExternalMethodArguments *,
                                   IOExternalMethodDispatch *, OSObject *, void *) =
        &IOUserClient::externalMethod;
    uintptr_t rawPmf[2];
    memcpy(rawPmf, &pmf, sizeof(rawPmf));
    if ((rawPmf[0] & 1) == 0)
        return ret;
    const size_t extSlot = (rawPmf[0] - 1) / sizeof(void *);
    if (extSlot >= kPatchedUCVtableSlots)
        return ret;

    void **ucVtable = *(void ***)uc;
    if (OSCompareAndSwap(0, 1, &sUCVtableState)) {
        // IO80211APIUserClient's vtable has ~303 slots in IO80211Family (1200.13.1).
        // Copy the whole fixed-size table: over-reading past the real end is harmless
        // (same __DATA mapping), while a short copy would leave NULL slots to be called.
        memcpy(sPatchedUCVtable, ucVtable, sizeof(sPatchedUCVtable));
        sOrigUCExternalMethod = (UCExternalMethodFn)ucVtable[extSlot];
        sPatchedUCVtable[extSlot] = (void *)&hookedUCExternalMethod;
        sOrigUCVtable = ucVtable;
        __sync_synchronize();
        OSCompareAndSwap(1, 2, &sUCVtableState);
        setProperty("ItlwmUCHooked", true);
        setProperty("ItlwmUCExtSlot", (uint32_t)extSlot, 32);
#ifdef DEBUG
        IOLog("AirportItlwm: hooked IO80211APIUserClient::externalMethod slot=%zu orig=%p\n",
              extSlot, (void *)sOrigUCExternalMethod);
#endif
    } else {
        while (sUCVtableState == 1)
            IOSleep(1);
    }

    if (sUCVtableState == 2 && ucVtable == sOrigUCVtable)
        *(void ***)uc = sPatchedUCVtable;

    return ret;
}
#endif

#ifndef AIRPORT_WCL
IOReturn AirportItlwmSkywalkInterface::getHW_ADDR(apple80211_hw_mac_address *)
{
    return kIOReturnUnsupported;
}
#endif
