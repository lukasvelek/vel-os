#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "drivers/pci.h"
#include "drivers/timer.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "net/net.h"

// Intel 82574 (e1000e, QEMU's default network card on q35), 82540EM (e1000, QEMU -device e1000)
// and 82545EM (VMware's e1000).
// Both use the same legacy descriptors: NDESC to receive into and NDESC to send from, each with a
// 2 KiB buffer. The interrupt (MSI-X or MSI on the 82574, the legacy INTx line on the 82540, which
// has no MSI) only wakes the receivers; sends are reaped when their slot comes round again.

#define REG_CTRL  0x0000
#define REG_EERD  0x0014
#define REG_ICR   0x00C0 // interrupt causes; write 1s to clear them
#define REG_IMS   0x00D0 // write: enable these causes
#define REG_IMC   0x00D8 // write: disable these causes
#define REG_IVAR  0x00E4 // which MSI-X vector each cause uses
#define REG_RCTL  0x0100
#define REG_TCTL  0x0400
#define REG_TIPG  0x0410
#define REG_RDBAL 0x2800
#define REG_RDBAH 0x2804
#define REG_RDLEN 0x2808
#define REG_RDH   0x2810
#define REG_RDT   0x2818
#define REG_TDBAL 0x3800
#define REG_TDBAH 0x3804
#define REG_TDLEN 0x3808
#define REG_TDH   0x3810
#define REG_TDT   0x3818
#define REG_MTA   0x5200 // 128 words of multicast filter
#define REG_RAL   0x5400
#define REG_RAH   0x5404

#define CTRL_SLU    (1 << 6)  // set link up
#define CTRL_RST    (1 << 26)
#define EERD_START  1
#define EERD_DONE   2
#define EERD_DONE_82540 (1 << 4)
#define RCTL_EN     (1 << 1)
#define RCTL_BAM    (1 << 15) // accept broadcasts (DHCP, ARP)
#define RCTL_SECRC  (1 << 26) // strip the Ethernet checksum; buffer size bits 0: 2048 bytes
#define TCTL_EN     (1 << 1)
#define TCTL_PSP    (1 << 3)  // pad short frames
#define TCTL_CT     (0x0F << 4)
#define TCTL_COLD   (0x3F << 12)
#define TIPG_DEFAULT 0x0060200A
#define ICR_RXT0    (1 << 7)  // a frame arrived (MSI)
#define ICR_RXQ0    (1 << 20) // the same, in MSI-X mode
#define IVAR_RXQ0_VECTOR0 (1 << 3) // receive queue 0 -> MSI-X vector 0 (bit 3 = entry valid)
#define RAH_AV      (1u << 31)

struct rx_desc { uint64_t addr; uint16_t len, csum; uint8_t status, errors; uint16_t special; };
struct tx_desc { uint64_t addr; uint16_t len; uint8_t cso, cmd, status, css; uint16_t special; };
#define DESC_DD  1 // status: the card is done with it
#define RX_EOP   2
#define TX_EOP   1
#define TX_IFCS  2
#define TX_RS    8 // report status (sets DD)

#define NDESC    32
#define BUF_SIZE 2048

struct e1000e {
    struct nic nic;             // first, so a nic * is an e1000e *
    volatile uint32_t *regs;
    spinlock_t lock;            // guards the rings; the irq handler takes it too
    struct waitq rx_wait;
    volatile struct rx_desc *rx;
    volatile struct tx_desc *tx;
    uint8_t *rx_buf[NDESC], *tx_buf[NDESC];
    uint32_t rx_next, tx_next;  // the next descriptor to look at
    bool e1000;                 // an 82540: no MSI, no IVAR, the older EERD layout
};

#define MAX_CARDS 4
static struct e1000e *cards[MAX_CARDS]; // one irq handler serves them all
static int ncards;

#define reg(c, r) ((c)->regs[(r) / 4])

static void e1000e_irq(void)
{
    for (int i = 0; i < __atomic_load_n(&ncards, __ATOMIC_ACQUIRE); i++)
    {
        struct e1000e *c = cards[i];
        // clear what we saw: MSI-X sends no new message for it, and INTx stays asserted until then
        reg(c, REG_ICR) = reg(c, REG_ICR);
        spin_lock(&c->lock);
        wake_all(&c->rx_wait);
        spin_unlock(&c->lock);
    }
}

static size_t e1000e_recv(struct nic *nic, void *frame)
{
    struct e1000e *c = (struct e1000e *)nic;
    uint64_t flags = spin_lock_irqsave(&c->lock);
    volatile struct rx_desc *d = &c->rx[c->rx_next];
    while (!(d->status & DESC_DD))
        wait_on(&c->rx_wait, &c->lock);

    // a 2 KiB buffer holds any frame, so one without EOP or with errors is dropped (length 0)
    size_t len = (d->status & RX_EOP) && d->errors == 0 && d->len <= NIC_FRAME_MAX ? d->len : 0;
    memcpy(frame, c->rx_buf[c->rx_next], len);
    d->status = 0;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    reg(c, REG_RDT) = c->rx_next; // the descriptor is the card's again
    c->rx_next = (c->rx_next + 1) % NDESC;
    spin_unlock_irqrestore(&c->lock, flags);
    return len;
}

static int e1000e_send(struct nic *nic, const void *frame, size_t len)
{
    struct e1000e *c = (struct e1000e *)nic;
    uint64_t flags = spin_lock_irqsave(&c->lock);
    volatile struct tx_desc *d = &c->tx[c->tx_next];
    while (!(d->status & DESC_DD)) // all NDESC still being sent: wait for the oldest
    {
        spin_unlock_irqrestore(&c->lock, flags);
        thread_yield();
        flags = spin_lock_irqsave(&c->lock);
    }

    memcpy(c->tx_buf[c->tx_next], frame, len);
    d->len = len;
    d->cmd = TX_EOP | TX_IFCS | TX_RS;
    d->status = 0;
    c->tx_next = (c->tx_next + 1) % NDESC;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    reg(c, REG_TDT) = c->tx_next;
    spin_unlock_irqrestore(&c->lock, flags);
    return 0;
}

static uint16_t eeprom_read(struct e1000e *c, uint8_t word)
{
    // the 82540 has the word at bits 8-15 and done at bit 4; the 82574 at bits 2-15 and bit 1
    reg(c, REG_EERD) = (uint32_t)word << (c->e1000 ? 8 : 2) | EERD_START;
    uint32_t done = c->e1000 ? EERD_DONE_82540 : EERD_DONE;
    for (int i = 0; i < 1000 && !(reg(c, REG_EERD) & done); i++)
        timer_sleep_ms(1);
    return reg(c, REG_EERD) >> 16;
}

// one page holds the NDESC descriptors (16 bytes each); their buffers come two per page
static uint64_t alloc_ring(uint8_t *bufs[NDESC], uint64_t addrs_out[NDESC])
{
    uint64_t ring = pmm_alloc();
    for (int i = 0; i < NDESC; i += 2)
    {
        uint64_t page = pmm_alloc();
        for (int k = 0; k < 2; k++)
        {
            addrs_out[i + k] = page + k * BUF_SIZE;
            bufs[i + k] = (uint8_t *)PHYS_TO_VIRT(page) + k * BUF_SIZE;
        }
    }
    return ring;
}

static int e1000e_probe(struct pci_device *pd)
{
    volatile uint32_t *regs = pci_map_bar(pd, 0, NULL);
    if (ncards == MAX_CARDS || regs == NULL)
        return -1;

    struct e1000e *c = kmalloc(sizeof(*c));
    bool e1000 = pd->device != 0x10d3;
    *c = (struct e1000e){ .nic = { .driver = e1000 ? "e1000" : "e1000e", .send = e1000e_send, .recv = e1000e_recv },
                          .regs = regs, .lock = SPINLOCK_INIT, .rx_wait = WAITQ_INIT, .e1000 = e1000 };

    reg(c, REG_IMC) = 0xFFFFFFFF;
    reg(c, REG_CTRL) |= CTRL_RST;
    for (int i = 0; i < 100 && (reg(c, REG_CTRL) & CTRL_RST); i++)
        timer_sleep_ms(1);
    reg(c, REG_IMC) = 0xFFFFFFFF;
    reg(c, REG_ICR) = reg(c, REG_ICR);
    reg(c, REG_CTRL) |= CTRL_SLU;

    for (int i = 0; i < 3; i++)
    {
        uint16_t w = eeprom_read(c, i);
        c->nic.mac[2 * i] = w & 0xFF;
        c->nic.mac[2 * i + 1] = w >> 8;
    }
    const uint8_t *m = c->nic.mac;
    reg(c, REG_RAL) = m[0] | m[1] << 8 | m[2] << 16 | (uint32_t)m[3] << 24;
    reg(c, REG_RAH) = m[4] | m[5] << 8 | RAH_AV;
    for (int i = 0; i < 128; i++)
        reg(c, REG_MTA + 4 * i) = 0;

    uint64_t addrs[NDESC];
    uint64_t rx_phys = alloc_ring(c->rx_buf, addrs);
    c->rx = PHYS_TO_VIRT(rx_phys);
    for (int i = 0; i < NDESC; i++)
        c->rx[i].addr = addrs[i];
    uint64_t tx_phys = alloc_ring(c->tx_buf, addrs);
    c->tx = PHYS_TO_VIRT(tx_phys);
    for (int i = 0; i < NDESC; i++)
    {
        c->tx[i].addr = addrs[i];
        c->tx[i].status = DESC_DD; // free
    }

    reg(c, REG_RDBAL) = (uint32_t)rx_phys;
    reg(c, REG_RDBAH) = rx_phys >> 32;
    reg(c, REG_RDLEN) = NDESC * sizeof(struct rx_desc);
    reg(c, REG_RDH) = 0;
    reg(c, REG_RDT) = NDESC - 1; // all but one belong to the card (RDT == RDH would mean none)
    reg(c, REG_RCTL) = RCTL_EN | RCTL_BAM | RCTL_SECRC;
    reg(c, REG_TDBAL) = (uint32_t)tx_phys;
    reg(c, REG_TDBAH) = tx_phys >> 32;
    reg(c, REG_TDLEN) = NDESC * sizeof(struct tx_desc);
    reg(c, REG_TDH) = 0;
    reg(c, REG_TDT) = 0;
    reg(c, REG_TIPG) = TIPG_DEFAULT;
    reg(c, REG_TCTL) = TCTL_EN | TCTL_PSP | TCTL_CT | TCTL_COLD;

    cards[ncards] = c; // before the irq can come
    __atomic_store_n(&ncards, ncards + 1, __ATOMIC_RELEASE);
    if (pci_enable_irq(pd, e1000e_irq) < 0)
    {
        __atomic_store_n(&ncards, ncards - 1, __ATOMIC_RELEASE);
        reg(c, REG_RCTL) = 0;
        reg(c, REG_TCTL) = 0;
        return -1; // shortcut: the pages and the struct stay allocated
    }
    if (!e1000)
        reg(c, REG_IVAR) = IVAR_RXQ0_VECTOR0; // ignored with MSI
    reg(c, REG_IMS) = ICR_RXT0 | (e1000 ? 0 : ICR_RXQ0);

    pd->priv = c;
    net_register(&c->nic);
    return 0;
}

static const struct pci_id e1000e_ids[] = { { 0x8086, 0x10d3, PCI_ANY, PCI_ANY }, { 0 } };
const struct pci_driver e1000e_driver = { "e1000e", e1000e_ids, e1000e_probe };

// 100e: 82540EM (QEMU, VirtualBox); 100f: 82545EM (VMware)
static const struct pci_id e1000_ids[] = { { 0x8086, 0x100e, PCI_ANY, PCI_ANY }, { 0x8086, 0x100f, PCI_ANY, PCI_ANY }, { 0 } };
const struct pci_driver e1000_driver = { "e1000", e1000_ids, e1000e_probe };
