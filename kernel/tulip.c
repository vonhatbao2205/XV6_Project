//
// A driver for qemu's "tulip" DEC 21143 NIC.
//
// see: Digital Semiconductor 21143 PCI/CardBus 10/100-Mb/s Ethernet
//      LAN Controller Hardware Reference Manual
//

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"

// The CSRs used here (Section 3.2.2). Each is 32 bits wide, and they
// are 8 bytes apart.
#define CSR_TX_POLL 1 // write: look for frames to transmit
#define CSR_RX_POLL 2 // write: look for free receive descriptors
#define CSR_RX_LIST 3 // address of the receive ring
#define CSR_TX_LIST 4 // address of the transmit ring
#define CSR_STATUS  5 // interrupt causes; write 1 to clear
#define CSR_OPMODE  6 // start and stop the device
#define CSR_INTR    7 // interrupt enable

#define OPMODE_SR  (1 << 1)  // start receive
#define OPMODE_PR  (1 << 6)  // promiscuous
#define OPMODE_ST  (1 << 13) // start transmit
#define OPMODE_MBO (1 << 25) // must be one

// Interrupt causes: CSR7 enables them, CSR5 reports them.
#define INTR_TI  (1 << 0)  // a frame was transmitted
#define INTR_RI  (1 << 6)  // a frame was received
#define INTR_NIS (1 << 16) // summary bit: enables TI and RI
#define INTR_ALL (INTR_NIS | INTR_RI | INTR_TI) // causes the driver uses

// Transmit descriptor (Figure 4-7).
struct tx_desc {
  uint32 status;  // TDES0
  uint32 control; // TDES1
  uint32 buf;     // TDES2, physical address of the frame
  uint32 unused;  // TDES3
};

#define TDES0_OWN (1U << 31) // set: the NIC owns the descriptor
#define TDES1_TER (1 << 25)  // last descriptor of the ring
#define TDES1_FS  (1 << 29)  // buffer holds the start of the frame
#define TDES1_LS  (1 << 30)  // buffer holds the end of the frame
#define TDES1_IC  (1U << 31) // interrupt when transmitted

// Receive descriptor (Figure 4-2).
struct rx_desc {
  uint32 status;  // RDES0
  uint32 control; // RDES1
  uint32 buf;     // RDES2, physical address of the buffer
  uint32 unused;  // RDES3
};

#define RDES0_OWN (1U << 31) // set: the NIC owns the descriptor
#define RDES0_FS  (1 << 9)   // buffer holds the start of the frame
#define RDES0_LS  (1 << 8)   // buffer holds the end of the frame
#define RDES0_ES  (1 << 15)  // the frame has an error
#define RDES0_FL(status) (((status) >> 16) & 0x3fff) // length with CRC
#define RDES1_RER (1 << 25)  // last descriptor of the ring

#define NTX 16
#define NRX 16
#define RX_BUF_SIZE 1020 // must be a multiple of 4
#define FRAME_MAX   1514 // Ethernet header and 1500 bytes, without CRC
#define CRC_LEN     4

static volatile uint64 *regs; // CSR0

// Protects the rings and everything below. The interrupt handler must
// not hold it while calling net_rx(), since arp_rx() calls tulip_xmit().
static struct spinlock tulip_lock;

// The kernel maps RAM at its physical address, so a pointer to a ring or
// a buffer is also the address the NIC needs for DMA. The NIC writes
// descriptors too, hence volatile.
static volatile struct tx_desc tx_ring[NTX] __attribute__((aligned(16)));
static volatile struct rx_desc rx_ring[NRX] __attribute__((aligned(16)));

// tx_bufs[i] is the buffer tx_ring[i] is sending, or 0 if the
// descriptor is free. Once the NIC has a buffer, only tx_reclaim()
// may free it.
static char *tx_bufs[NTX];
static int tx_next; // next descriptor to fill

static char *rx_bufs[NRX]; // rx_bufs[i] is the buffer of rx_ring[i]
static int rx_next;        // next descriptor to look at for a frame

static uint32
csr_read(int n)
{
  return *(volatile uint32 *)&regs[n];
}

static void
csr_write(int n, uint32 val)
{
  *(volatile uint32 *)&regs[n] = val;
}

// Give rx_ring[i] to the NIC, with buf as its buffer.
static void
rx_give(int i, char *buf)
{
  rx_bufs[i] = buf;
  rx_ring[i].buf = (uint64)buf;
  rx_ring[i].control = RX_BUF_SIZE | (i == NRX - 1 ? RDES1_RER : 0);
  // the NIC may use the descriptor as soon as it sees OWN.
  __sync_synchronize();
  rx_ring[i].status = RDES0_OWN;
}

// Free the buffer of every frame the NIC has finished sending.
// Caller must hold tulip_lock.
static void
tx_reclaim(void)
{
  for (int i = 0; i < NTX; i++) {
    if (tx_bufs[i] && (tx_ring[i].status & TDES0_OWN) == 0) {
      kfree(tx_bufs[i]);
      tx_bufs[i] = 0;
    }
  }
}

//
// called by pci_init().
// csrs is the memory address at which the
// tulip's 16 command and status registers (CSRs) are mapped.
//
void
tulip_init(volatile uint64 *csrs)
{
  regs = csrs;
  initlock(&tulip_lock, "tulip");

  // the driver owns every transmit descriptor until it has a frame to send.
  for (int i = 0; i < NTX; i++) {
    tx_ring[i].status = 0;
    tx_ring[i].control = (i == NTX - 1 ? TDES1_TER : 0);
  }

  // the NIC owns every receive descriptor until a frame arrives.
  for (int i = 0; i < NRX; i++) {
    char *buf = kalloc();
    if (buf == 0)
      panic("tulip_init: kalloc");
    rx_give(i, buf);
  }
  __sync_synchronize();

  // the ring addresses must be set before the device is started.
  csr_write(CSR_RX_LIST, (uint64)rx_ring);
  csr_write(CSR_TX_LIST, (uint64)tx_ring);
  csr_write(CSR_INTR, INTR_ALL);
  csr_write(CSR_OPMODE, OPMODE_MBO | OPMODE_ST | OPMODE_SR | OPMODE_PR);
}

//
// buf contains an ethernet frame. ask the NIC to transmit it, without
// waiting for that to finish. the driver always takes over buf: it calls
// kfree(buf) once the NIC is done, or right away on failure.
// returns 0, or -1 if len is bad or the transmit ring is full.
//
int
tulip_xmit(char *buf, int len)
{
  // Ethernet allows no longer frame. send() can ask for up to a page,
  // which would not even fit the 11-bit length field in TDES1.
  if (len <= 0 || len > FRAME_MAX) {
    kfree(buf);
    return -1;
  }

  acquire(&tulip_lock);

  tx_reclaim();
  int i = tx_next;
  if (tx_bufs[i]) {
    // the NIC still owns the oldest descriptor: the ring is full.
    release(&tulip_lock);
    kfree(buf);
    return -1;
  }
  tx_next = (i + 1) % NTX;

  tx_bufs[i] = buf;
  tx_ring[i].buf = (uint64)buf;
  tx_ring[i].control = len | TDES1_FS | TDES1_LS | TDES1_IC |
                       (i == NTX - 1 ? TDES1_TER : 0);
  // OWN goes last: from then on the NIC may read the descriptor and buf.
  __sync_synchronize();
  tx_ring[i].status = TDES0_OWN;
  __sync_synchronize();
  csr_write(CSR_TX_POLL, 1);

  release(&tulip_lock);
  return 0;
}

//
// called by devintr() when the NIC has sent or received frames.
//
void
tulip_intr(void)
{
  acquire(&tulip_lock);

  // acknowledge before looking at the rings, so that a frame that arrives
  // after the scan below raises a new interrupt. always clear the enabled
  // causes, even if the read did not return them: one that appeared between
  // the read and the write would stay set and hold the interrupt line high,
  // and qemu's PLIC reports an interrupt only when the line rises.
  csr_write(CSR_STATUS, csr_read(CSR_STATUS) | INTR_ALL);

  tx_reclaim();

  // one interrupt may stand for several frames.
  while ((rx_ring[rx_next].status & RDES0_OWN) == 0) {
    int i = rx_next;
    uint32 status = rx_ring[i].status;
    char *buf = rx_bufs[i];
    char *fresh = 0;

    // read OWN before the frame the NIC wrote.
    __sync_synchronize();

    // accept only frames that fit in one buffer and have no error.
    if ((status & (RDES0_FS | RDES0_LS | RDES0_ES)) == (RDES0_FS | RDES0_LS))
      fresh = kalloc();

    // when dropping the frame, or out of memory, reuse the old buffer:
    // the ring must not lose a descriptor.
    rx_give(i, fresh ? fresh : buf);
    rx_next = (i + 1) % NRX;

    if (fresh) {
      release(&tulip_lock);
      net_rx(buf, RDES0_FL(status) - CRC_LEN); // takes over buf
      acquire(&tulip_lock);
    }
  }

  // the NIC suspends reception when it runs out of descriptors.
  __sync_synchronize();
  csr_write(CSR_RX_POLL, 1);

  release(&tulip_lock);
}
