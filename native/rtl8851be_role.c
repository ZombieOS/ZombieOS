/* SPDX-License-Identifier: BSD-3-Clause
 * RTL8851B AX station firmware protocol based on Realtek rtw89 v6.15
 * fw.[ch], cam.[ch] and phy.c. Copyright 2019-2023 Realtek Corporation.
 * See native/licenses/rtw88.txt.
 */
#include "rtl8851be_role.h"
#include <string.h>

enum {
    MAC = 1, OUTSRC = 2, FRAME_EXCHANGE = 5, ADDR_CAM = 6, MEDIA = 8,
    OFFLOAD = 9, RA = 1, CMAC_UPDATE = 2, ROLE_MAINTAIN = 4, MACID_PAUSE = 8
};
static const uint8_t no_bssid[6];

static bool unicast(const uint8_t *address) {
    return address && !(address[0] & 1) && memcmp(address,no_bssid,6);
}

/* AX uses little-endian dwords. Commands are always issued on the x86 host. */
static bool issue(struct rtl8851be_role *r, unsigned cat, unsigned cls, unsigned func,
                  const uint32_t *words, size_t bytes, bool done, bool received) {
    uint32_t packet[2 + 17];
    uint32_t seq = r->sequence++;
    packet[0] = cat | cls << 2 | func << 8 | seq << 24;
    packet[1] = (uint32_t)(bytes+8) | ((received || !(seq%4)) ? 1u<<14 : 0) |
                (done ? 1u<<15 : 0);
    memcpy(packet+2,words,bytes);
    if (r->command(r->context,packet,bytes+8,done)) return true;
    r->valid = false;
    r->associated = false;
    return false;
}

static bool media(struct rtl8851be_role *r, bool associated) {
    /* CLIENT, station role, no link or INFRA, and disconnection operation. */
    uint32_t info = 1u<<26 | (associated ? 2u<<24 : 1u<<8);
    return issue(r,MAC,MEDIA,0,&info,sizeof info,true,false);
}

static uint8_t address_hash(const uint8_t addr[6]) {
    return addr[0]^addr[1]^addr[2]^addr[3]^addr[4]^addr[5];
}

static bool address_cam(struct rtl8851be_role *r, const uint8_t peer[6], unsigned aid) {
    uint32_t cam[15] = {0};
    uint8_t *raw = (uint8_t *)cam;
    cam[1] = 0x40u<<16; /* AX long address entry, slot 0, full update */
    cam[2] = 1u | (aid ? 2u<<1 : 0) | (uint32_t)address_hash(r->local)<<16 |
             (uint32_t)address_hash(peer)<<24;
    memcpy(raw+16,r->local,6);
    memcpy(raw+22,peer,6);
    cam[9] = aid | 2u<<16; /* normal security table mode, no hardware keys */
    cam[12] = 8u<<16; /* BSSID slot 0, full entry */
    cam[13] = 1u | 0x3fu<<2;
    memcpy(raw+54,peer,6);
    return issue(r,MAC,ADDR_CAM,0,cam,sizeof cam,true,false);
}

/* A CMAC command has one operation word, eight data words and eight write
 * masks. Leave unrelated MACID fields untouched on every update. */
static bool cmac(struct rtl8851be_role *r, bool associated, unsigned lowest) {
    uint32_t table[17] = {0x80};
    if (associated) {
        table[1] = table[9] = 3u<<25; /* firmware controls RTS/data fallback */
        table[2] = lowest<<28;
        table[10] = 0xf0000800u; /* RTS retry rate and retry limit selection */
        table[11] = 1u<<6;
        table[13] = 7; /* multiport 0 */
        table[14] = 1u<<13; /* legacy BSR format */
        table[7] = 1u<<17; /* uplink */
        table[15] = 0xc0f20000u; /* zero PHY packet padding for all widths */
        table[16] = 3u<<28;
    } else {
        table[13] = 7u<<9; /* TX power mode default */
        table[6] = 1u<<16; /* single RF path A */
        table[14] = 0xffff0000u; /* one path, normal mapping, default antennas */
        table[15] = 0x0f0c0000u; /* default TX power tolerance and Doppler */
    }
    return issue(r,MAC,FRAME_EXCHANGE,CMAC_UPDATE,table,sizeof table,true,false);
}

bool rtl8851be_role_start(struct rtl8851be_role *r, void *ctx,
                         rtl8851be_role_command cmd, const uint8_t local[6]) {
    if (!r || r->command || !cmd || !unicast(local)) return false;
    r->command = cmd;
    r->context = ctx;
    memcpy(r->local,local,6);
    uint32_t unpause[8] = {0};
    unpause[4] = 1; /* clear only MACID 0's scheduler pause */
    uint32_t create = 1u<<13; /* create station role, self=CLIENT */
    r->valid = issue(r,MAC,OFFLOAD,MACID_PAUSE,unpause,sizeof unpause,false,true) &&
               issue(r,MAC,MEDIA,ROLE_MAINTAIN,&create,sizeof create,true,false) &&
               media(r,false) && address_cam(r,no_bssid,0) && cmac(r,false,0);
    return r->valid;
}

bool rtl8851be_role_target(struct rtl8851be_role *r, const uint8_t bssid[6]) {
    if (!r || !r->valid || !unicast(bssid) || !memcmp(r->local,bssid,6)) return false;
    if (!memcmp(r->bssid,bssid,6)) return true;
    if (r->associated || !address_cam(r,bssid,0)) return false;
    memcpy(r->bssid,bssid,6);
    return true;
}

bool rtl8851be_role_join(struct rtl8851be_role *r, unsigned aid,
                        unsigned rates, unsigned channel) {
    if (!r || !r->valid || r->associated || !unicast(r->bssid) ||
        !aid || aid>2007 || !rates || rates>0xfff || !channel || channel>177 ||
        (channel>14 && (rates&15)) || (channel==14 && (rates&0xff0))) return false;
    /* AX numbering puts 11 Mbps before 6/9 Mbps. */
    static const uint8_t ascending[12] = {0,1,2,4,5,3,6,7,8,9,10,11};
    unsigned i = 0;
    while (!(rates & (1u<<ascending[i]))) ++i;
    unsigned lowest = ascending[i];
    unsigned mode = ((rates&15) ? 1u : 0) | ((rates&0xff0) ? 2u : 0);
    uint32_t config[4] = {1u<<20 | mode<<1,rates,0,0}; /* all, one stream, 20 MHz */
    /* Non-WMM station uses only AC_BE. Long slots and no TXOP are
     * compatible with mixed legacy BSSes. Use CWmin=31 for CCK-only. */
    uint32_t edca[3] = {0, (10u<<12) | ((mode==1 ? 5u : 4u)<<8) | 70u, 0};
    if (!cmac(r,true,lowest) || !media(r,true) || !address_cam(r,r->bssid,aid) ||
        !issue(r,MAC,OFFLOAD,0x0f,edca,sizeof edca,true,false) ||
        !issue(r,OUTSRC,RA,0,config,sizeof config,false,false)) return false;
    r->associated = true;
    return true;
}

bool rtl8851be_role_leave(struct rtl8851be_role *r) {
    if (!r || !r->valid) return false;
    if (!unicast(r->bssid)) return true;
    if (!media(r,false) || !address_cam(r,no_bssid,0)) return false;
    memcpy(r->bssid,no_bssid,6);
    r->associated = false;
    return true;
}
