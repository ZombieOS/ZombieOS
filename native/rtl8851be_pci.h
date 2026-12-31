/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef ZOS_RTL8851BE_PCI_H
#define ZOS_RTL8851BE_PCI_H
#include "rtl8851be.h"
#include <stddef.h>

/* All memory visible to the device is in one page-aligned, contiguous,
 * caller-owned allocation. Its physical end must fit below 4 GiB. */
#define RTL8851BE_DMA_BYTES (62u * 4096u)
struct rtl8851be_tx_page {
    uint64_t submission;
    uint16_t token;
    uint8_t queue;
    bool used, released;
};
struct rtl8851be_pci {
    const struct rtl8851be_io *io;
    uint8_t *memory;
    uint32_t physical;
    uint64_t submitted, consumed;
    uint8_t rx_head[2], prepare_step;
    uint16_t pending_head, pending_bytes;
    uint16_t next_token;
    uint64_t tx_write[2], tx_read[2];
    struct rtl8851be_tx_page pages[8];
    bool prepared, running, operational;
};
bool rtl8851be_pci_quiesce(const struct rtl8851be_io *io);
bool rtl8851be_pci_prepare(struct rtl8851be_pci *, const struct rtl8851be_io *,
                           uint64_t physical, void *memory, size_t length);
bool rtl8851be_pci_start(struct rtl8851be_pci *);
bool rtl8851be_pci_send(struct rtl8851be_pci *, const void *, size_t, bool section);
bool rtl8851be_pci_command(struct rtl8851be_pci *, const void *, size_t, bool done);
bool rtl8851be_pci_drain(struct rtl8851be_pci *);
/* After the firmware and normal MAC configuration are ready. */
bool rtl8851be_pci_operational(struct rtl8851be_pci *);
/* Validated MPDU without FCS, 0 if no complete frame, -1 on bus failure. */
int rtl8851be_pci_rx(struct rtl8851be_pci *, void *, size_t capacity, int *rssi);
bool rtl8851be_pci_station_tx(struct rtl8851be_pci *, const void *mpdu, size_t length,
                             unsigned macid, unsigned rate);
bool rtl8851be_pci_stop(struct rtl8851be_pci *);
#endif
