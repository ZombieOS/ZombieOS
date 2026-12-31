/* SPDX-License-Identifier: BSD-3-Clause */
#include "rtl8851be_device.h"
#include "rtl8851be_pci.h"
#include "rtl8851be_mac.h"
#include "rtl8851be_fw.h"
#include "rtl8851be_phy.h"
#include "rtl8851be_role.h"
#include "rtl8851be_power.h"
#include "wlan_radio.h"
#include "network.h"
#include <string.h>

enum attach_stage {
    BOARD, NO_DMA, IMAGE, RINGS, DMA_START, BOOT_ROM, FIRMWARE,
    BASEBAND, RECEIVE_MAC, RF_SETUP, RX_QUEUES, LISTENING, DMA_STOP, STATION
};
static struct {
    struct rtl8851be_pci pci;
    struct rtl8851be_phy phy;
    struct rtl8851be_role role;
    struct rtl8851be_board *board;
    uintptr_t physical;
    void *memory;
    bool (*master)(bool);
    enum attach_stage stage;
    unsigned detail;
    uint64_t track_at;
    uint16_t peer_rates, interval;
    uint8_t channel, rate;
    bool enabled, quarantined, tx;
} device;

unsigned rtl8851be_progress(void) { return device.stage; }
unsigned rtl8851be_detail(void) { return device.detail; }
bool rtl8851be_reusable(void) { return !device.quarantined; }
bool rtl8851be_listening(void) { return device.stage == LISTENING; }
void rtl8851be_no_dma(void) { device.stage = NO_DMA; device.detail = 0; }

static void halt_dma(void) {
    if (!device.enabled) return;
    if (device.tx) rtl8851be_mac_quiet(device.pci.io);
    device.tx = false;
    rtl8851be_phy_stop(&device.phy);
    bool idle = rtl8851be_pci_stop(&device.pci);
    bool drained = device.master(false);
    if (!idle || !drained) {
        device.stage = DMA_STOP;
        device.quarantined = true;
    }
    device.enabled = false;
}
static bool station_failure(unsigned detail) {
    device.stage = STATION;
    device.detail = detail;
    halt_dma();
    return false;
}
static bool quiet(void) {
    if (!device.tx) return true;
    if (!rtl8851be_pci_drain(&device.pci) || !rtl8851be_mac_quiet(device.pci.io))
        return station_failure(1);
    device.tx = false;
    return true;
}
static bool tune(unsigned channel) {
    if (!rtl8851be_listening() || !channel || channel > 11 || !quiet()) return false;
    if (rtl8851be_phy_rx_channel(&device.phy, channel)) {
        device.channel = (uint8_t)channel;
        return true;
    }
    if (device.phy.ready && !device.phy.failed) return false; /* temporarily busy with Bluetooth */
    device.stage = RF_SETUP;
    device.detail = RTL8851BE_PHY_CALIBRATION;
    halt_dma();
    return false;
}
static bool mac(uint8_t address[6]) {
    if (!address || !rtl8851be_listening()) return false;
    memcpy(address, device.board->mac, 6);
    return true;
}
static bool unlink_only(const uint8_t *ap, unsigned aid) {
    return rtl8851be_listening() && !ap && !aid;
}
static int receive(uint8_t *frame, size_t capacity, int *signal) {
    if (!rtl8851be_listening()) return -1;
    uint64_t now = zos_net_now_ms();
    if (device.tx && now >= device.track_at) {
        device.track_at = now + 2000;
        if (!rtl8851be_phy_tx_track(&device.phy)) {
            station_failure(8);
            return -1;
        }
    }
    int n = rtl8851be_pci_rx(&device.pci, frame, capacity, signal);
    if (n < 0) {
        device.stage = RX_QUEUES;
        halt_dma();
    }
    return n;
}
static const struct wlan_radio_ops passive_radio = {
    .ready = rtl8851be_listening, .channel = tune, .mac = mac,
    .link = unlink_only, .rx = receive
};
static bool role_command(void *ctx, const void *data, size_t size, bool done) {
    return rtl8851be_pci_command(ctx, data, size, done);
}
static bool rates(uint16_t basic, unsigned rate) {
    if (!basic || rate >= 12 || !(basic & (1u << rate))) return false;
    device.rate = (uint8_t)rate;
    return true;
}
static bool target(const uint8_t ap[6], unsigned supported, unsigned interval, int max_dbm) {
    if (!rtl8851be_listening() || !supported || supported > 0xfff || !interval ||
        interval > 65535 || !quiet()) return false;
    const struct rtl8851be_io *io = device.pci.io;
    if (!rtl8851be_power_channel(io, device.board, device.channel, max_dbm)) return false;
    if (!rtl8851be_phy_tx_calibrate(&device.phy, device.channel)) return station_failure(2);
    if (!device.role.command) {
        if (!rtl8851be_mac_tables(io, device.board->mss[0] != 255 || device.board->mss[1] != 255) ||
            !rtl8851be_mac_port(io, false, interval) ||
            !rtl8851be_role_start(&device.role, &device.pci, role_command, device.board->mac))
            return station_failure(3);
    }
    if (!rtl8851be_role_target(&device.role, ap)) return station_failure(4);
    device.interval = (uint16_t)interval;
    device.peer_rates = (uint16_t)supported;
    device.tx = true; /* cleanup closes the gate even if enabling it fails halfway */
    device.track_at = zos_net_now_ms() + 2000;
    if (!rtl8851be_mac_station(io)) return station_failure(5);
    return true;
}
static bool link(const uint8_t ap[6], unsigned aid) {
    if (!rtl8851be_listening()) return false;
    if (!ap) {
        if (!quiet()) return false;
        if (!device.role.command) return true;
        if (!rtl8851be_mac_port(device.pci.io, false, 0) || !rtl8851be_role_leave(&device.role))
            return station_failure(6);
        return true;
    }
    if (!device.tx || memcmp(ap, device.role.bssid, 6)) return false;
    if (!rtl8851be_role_join(&device.role, aid, device.peer_rates, device.channel) ||
        !rtl8851be_mac_port(device.pci.io, true, device.interval)) return station_failure(7);
    return true;
}
static bool transmit(const uint8_t *mpdu, size_t size) {
    if (!device.tx || !device.role.valid || !mpdu || size < 24 ||
        memcmp(mpdu+4, device.role.bssid, 6) || memcmp(mpdu+10, device.board->mac, 6)) return false;
    return rtl8851be_pci_station_tx(&device.pci, mpdu, size, 0, device.rate);
}
static const struct wlan_radio_ops station_radio = {
    .ready = rtl8851be_listening, .channel = tune, .mac = mac, .link = link,
    .rates = rates, .tx = transmit, .rx = receive, .target = target
};
static bool firmware_packet(void *context, const void *data, size_t size, bool section) {
    return rtl8851be_pci_send(context, data, size, section);
}
static bool radio_page(void *context, unsigned page, const uint32_t *words, unsigned count) {
    if (!words || !count || count > RTL8851BE_RF_PAGE_WORDS || page > 255) return false;
    uint32_t command[2 + RTL8851BE_RF_PAGE_WORDS];
    size_t size = (count + 2u) * sizeof(uint32_t);
    uint8_t seq = device.role.sequence;
    command[0] = 2u | (8u << 2) | (page << 8) | ((uint32_t)seq << 24);
    command[1] = (uint32_t)size | ((seq % 4u == 0) ? (1u << 14) : 0);
    memcpy(command + 2, words, size - 8);
    if (!rtl8851be_pci_send(context, command, size, false)) return false;
    ++device.role.sequence;
    return true;
}
static bool run_firmware(void *context) {
    const struct rtl8851be_io *io = device.pci.io;
    device.board->rom = 1;
    device.stage = FIRMWARE;
    device.detail = rtl8851be_fw_download(io, device.board, context, firmware_packet);
    if (device.detail != RTL8851BE_FW_OK) goto failed;
    device.stage = BASEBAND;
    if (!rtl8851be_phy_enable(io, device.board)) goto failed;
    device.stage = RECEIVE_MAC;
    if (!rtl8851be_mac_receive(io)) goto failed;
    device.stage = RX_QUEUES;
    if (!rtl8851be_pci_operational(&device.pci)) goto failed;
    /* RTL8851B's normal firmware offload configuration is the first H2C
     * on the operating image, after the download queue has been retired. */
    uint32_t config[] = {1u | (9u << 2) | (0x14u << 8), 16u | (3u << 14), 9, 0x5e};
    if (!rtl8851be_pci_command(&device.pci, config, sizeof config, true)) {
        device.detail = 1;
        goto failed;
    }
    device.role.sequence = 1;
    device.stage = RF_SETUP;
    device.detail = rtl8851be_phy_init(&device.phy, io, device.board, radio_page, context);
    if (device.detail != RTL8851BE_PHY_RX_READY ||
        !rtl8851be_phy_rx_channel(&device.phy, 1)) goto failed;
    device.channel = 1;
    bool can_transmit = rtl8851be_phy_tx_capable(&device.phy) && rtl8851be_power_capable(device.board);
    if (!zos_wlan_select(can_transmit ? &station_radio : &passive_radio)) goto failed;
    device.stage = LISTENING;
    return true;
failed:
    halt_dma();
    return false;
}
static bool attach(void *unused, const struct rtl8851be_io *io, struct rtl8851be_board *board) {
    (void)unused;
    uint8_t share_mode = 0;
    device.stage = IMAGE;
    if (!rtl8851be_fw_idmem(board, &share_mode)) {
        device.detail = (board->cut != 1) ? RTL8851BE_FW_CUT :
            ((board->mss[0] != 255 || board->mss[1] != 255) ? RTL8851BE_FW_MSS : RTL8851BE_FW_IMAGE);
        return false;
    }
    device.stage = RINGS;
    if (!rtl8851be_pci_prepare(&device.pci, io, device.physical, device.memory, RTL8851BE_DMA_BYTES)) {
        device.detail = device.pci.prepare_step;
        return false;
    }
    device.stage = DMA_START;
    device.enabled = true;
    if (device.master(true) && rtl8851be_pci_start(&device.pci)) {
        device.stage = BOOT_ROM;
        if (rtl8851be_rom_session(io, board->mss[0] == 255 && board->mss[1] == 255 ? -1 : share_mode,
                                  run_firmware, &device.pci)) return true;
        if (device.stage == BOOT_ROM) board->rom = 2;
    }
    halt_dma();
    return false;
}
unsigned rtl8851be_device_start(const struct rtl8851be_io *io, struct rtl8851be_board *board,
                                uintptr_t physical, void *memory, bool (*master)(bool)) {
    if (device.quarantined || device.enabled || !master) return RTL8851BE_STOP;
    device.board = board;
    device.physical = physical;
    device.memory = memory;
    device.master = master;
    device.detail = 0;
    device.role = (struct rtl8851be_role){0};
    device.phy = (struct rtl8851be_phy){0};
    device.stage = BOARD;
    return rtl8851be_open_board(io, board, attach, NULL);
}
