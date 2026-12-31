/* SPDX-License-Identifier: BSD-3-Clause
 * RTL8851B AX power units and tables from Realtek's rtw89, Linux v6.15,
 * phy.c, rtw8851b.c, rtw8851b_table.c and regd.c.
 * Copyright 2019-2023 Realtek Corporation. See native/licenses/rtw88.txt.
 */
#include "rtl8851be_power.h"

enum {
    CMAC_FUNCTION = 0xc000, POWER_RATE = 0xd200, RATE_OFFSET = 0xd204,
    BY_RATE = 0xd2c0, LIMIT = 0xd2ec, RU_LIMIT = 0xd33c,
    BB_TXFIR = 0x12300, BB_SHAPE = 0x14494, BB_OFDM_REF = 0x15804, BB_CCK_REF = 0x15808
};

/* MAC units are half-dBm. Vendor RF rates use quarter-dBm. Only RFE=2 has
 * its own power table, although the antenna switch topology also groups RFE 5. */
static const uint32_t rates[2][7] = {
    {0x28282828,0x2c2c2c2c,0x2426282a,0x2a2c2c2c,0x22242628,0x1a1c1e20,0x2c2c2c2c},
    {0x28282828,0x2a2c2c2c,0x22242628,0x282a2c2c,0x20222426,0x181a1c1e,0x2c2c2c2c}
};
static const uint32_t filter[2][8] = {
    {0x023d23ff,0x0029b354,0x000fc1c8,0x00fdb053,0x00f86f9a,0x06faef92,0x00fe5fcc,0x00ffdff5},
    {0x023d83ff,0x002c636a,0x0013f204,0x00008090,0x00f87fb0,0x06f99f83,0x00fdbfba,0x00003ff5}
};

static bool write_field(const struct rtl8851be_io *io, unsigned addr,
                        uint32_t mask, uint32_t bits) {
    if (mask != UINT32_MAX) {
        uint32_t previous = io->r32(io->base,addr);
        if (!rtl8851be_valid_reg(previous)) return false;
        bits = (previous & ~mask) | (bits & mask);
    }
    io->w32(io->base,addr,bits);
    uint32_t readback = io->r32(io->base,addr);
    return rtl8851be_valid_reg(readback) && ((readback^bits)&mask)==0;
}
static bool write_word(const struct rtl8851be_io *io, unsigned addr, uint32_t bits) {
    return write_field(io,addr,UINT32_MAX,bits);
}
static bool sharp_mask(const uint8_t country[2]) {
    /* Flat mask on domains for which rtw89 publishes non-FCC/IC settings.
     * Unknown/wildcard country codes take the narrower FCC/IC filter. */
    static const char flat[] =
        "ADAEAFAIALAMAOAQARATAUAZBABDBEBFBGBHBIBJBNBTBVBWBYCCCDCFCGCHCICKCLCM"
        "CNCUCVCXCYCZDEDJDKDZEEEGEHERESETFIFKFOFRGAGBGEGFGGGHGIGLGMGNGPGQGRGS"
        "GWHKHMHRHUIDIEILIMINIOIQIRISITJEJOJPKEKGKHKIKMKRKWKZLALBLILKLRLSLTLU"
        "LVLYMAMCMDMEMGMKMLMMMNMOMQMRMSMTMUMVMWMXMYMZNANCNENFNGNLNONPNRNUNZOM"
        "PFPGPHPKPLPMPSPTQARERORSRURWSASBSDSESGSHSISJSKSLSMSNSOSTSYSZTCTDTFTG"
        "THTJTKTMTNTOTRTVTZUAUGUZVAVNVUWFXKYEYTZAZMZW";
    for (unsigned i=0;i+1<sizeof flat-1;i+=2)
        if ((uint8_t)flat[i]==country[0] && (uint8_t)flat[i+1]==country[1]) return false;
    return true;
}

bool rtl8851be_power_capable(const struct rtl8851be_board *b) {
    return b && b->cut==1 && b->rfe>=1 && b->rfe<=6;
}

static int capped(int value, int ceiling) { return value < ceiling ? value : ceiling; }

static uint32_t rate_cap(uint32_t word, int ceiling) {
    uint32_t limited = 0;
    for (unsigned shift=0;shift<32;shift+=8)
        limited |= (uint32_t)(uint8_t)capped((word>>shift)&255,ceiling)<<shift;
    return limited;
}

bool rtl8851be_power_channel(const struct rtl8851be_io *io, const struct rtl8851be_board *b,
                            unsigned ch, int cap_dbm) {
    if (!io || !io->r32 || !io->w32 || !rtl8851be_power_capable(b) || !ch || ch>11)
        return false;
    /* Realtek's RTL8851BE integration manual specifies at most 3.4 dBi
     * at 2.4 GHz for stock antennas. Round up and allow another 2 dB for
     * TSSI tolerance. Never round an unrepresentable constraint upwards. */
    if (cap_dbm < -26 || cap_dbm > 127) return false;
    int ceiling = cap_dbm==127 ? 63 : capped((cap_dbm-6)*2,63);
    uint32_t function = io->r32(io->base,CMAC_FUNCTION);
    if (!rtl8851be_valid_reg(function) || (function&0x60000000u)!=0x40000000u) return false;
    unsigned type2 = b->rfe==2;
    bool sharp = sharp_mask(b->cal.country);
    /* RF reference is 0 dBm; power CW 0x27*8, TSSI CW 0x12c-16*8. */
    uint32_t reference = (0x12cu-128u)<<18 | (0x27u*8)<<9;
    /* PHY initialization has already set the power unit, coex controls, and
     * MACID offsets. Preserve coexistence policy across channel changes. */
    if (!write_field(io,POWER_RATE,0x0ffffe00,0) || !write_field(io,RATE_OFFSET,0xfffff,0) ||
        !write_field(io,BB_OFDM_REF,0x7ffffff,reference) ||
        !write_field(io,BB_CCK_REF,0x7ffffff,reference)) return false;
    for (unsigned i=0;i<7;++i)
        if (!write_word(io,BY_RATE+4*i,rate_cap(rates[type2][i],ceiling))) return false;
    for (unsigned i=0;i<8;++i)
        if (!write_word(io,BB_TXFIR+4*i,filter[sharp][i])) return false;
    if (!write_field(io,BB_SHAPE,3u<<24,sharp ? 3u<<24 : 0)) return false;

    /* WW is the minimum of the published regional limits on channels 1–11
     * for both board families. Unused BF/BW/RU entries are zero in rtw89.
     * An AP constraint applies to those entries too if below zero. */
    unsigned cck20 = type2 ? 28 : 29;
    unsigned cck40 = ch<3 ? 0 : ch==11 ? (type2 ? 21 : 25) : cck20;
    uint32_t limits[10] = {cck20 | cck40<<16, (ch==1 ? 29u : 30u) | (type2 ? 29u : 30u)<<16};
    const uint32_t ru[6] = {15,0,21,0,27,0};
    for (unsigned i=0;i<10;++i)
        if (!write_word(io,LIMIT+4*i,rate_cap(limits[i],ceiling))) return false;
    for (unsigned i=0;i<6;++i)
        if (!write_word(io,RU_LIMIT+4*i,rate_cap(ru[i],ceiling))) return false;
    return true;
}
