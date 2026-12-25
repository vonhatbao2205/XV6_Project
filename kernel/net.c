#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"
#include "fs.h"
#include "sleeplock.h"
#include "file.h"
#include "net.h"

// xv6's ethernet MAC and IP addresses.
// these are determined by qemu.
static uint8 local_mac[ETHADDR_LEN] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x56};
static uint32 local_ip = MAKE_IP_ADDR(10, 0, 2, 15);

// qemu host's ethernet address.
static uint8 host_mac[ETHADDR_LEN] = {0x52, 0x55, 0x0a, 0x00, 0x02, 0x02};

static struct spinlock netlock;

// netlock protects the port table and each live FIFO. A queue owns the
// pages between head and head + count until recv or unbind takes them.
#define NPORTS (1 << 16)
#define QSIZE  16

struct datagram {
  char *buf;
  uint32 src;
  uint16 sport;
  uint16 offset;
  uint16 len;
};

struct udpqueue {
  uint64 generation;
  int head;
  int count;
  struct datagram packets[QSIZE];
};

static struct udpqueue *ports[NPORTS];
static uint64 next_generation;

void
netinit(void)
{
  initlock(&netlock, "netlock");
}

//
// bind(int port)
// prepare to receive UDP packets address to the port,
// i.e. allocate any queues &c needed.
//
uint64
sys_bind(void)
{
  int port;
  argint(0, &port);
  if (port <= 0 || port >= NPORTS)
    return -1;

  struct udpqueue *q = (struct udpqueue *)kalloc();
  if (q == 0)
    return -1;
  q->head = q->count = 0;

  acquire(&netlock);
  if (ports[port]) {
    release(&netlock);
    kfree(q);
    return -1;
  }
  q->generation = ++next_generation;
  ports[port] = q;
  release(&netlock);
  return 0;
}

//
// unbind(int port)
// release any resources previously created by bind(port);
// from now on UDP packets addressed to port should be dropped.
//
uint64
sys_unbind(void)
{
  int port;
  argint(0, &port);
  if (port <= 0 || port >= NPORTS)
    return -1;

  acquire(&netlock);
  struct udpqueue *q = ports[port];
  if (q == 0) {
    release(&netlock);
    return -1;
  }
  ports[port] = 0;
  wakeup(&ports[port]);
  release(&netlock);

  // The detached queue is private, even if the port is already bound again.
  for (int i = 0; i < q->count; i++)
    kfree(q->packets[(q->head + i) % QSIZE].buf);
  kfree(q);
  return 0;
}

//
// recv(int dport, int *src, short *sport, char *buf, int maxlen)
// if there's a received UDP packet already queued that was
// addressed to dport, then return it.
// otherwise wait for such a packet.
//
// sets *src to the IP source address.
// sets *sport to the UDP source port.
// copies up to maxlen bytes of UDP payload to buf.
// returns the number of bytes copied,
// and -1 if there was an error.
//
// dport, *src, and *sport are host byte order.
// bind(dport) must previously have been called.
//
uint64
sys_recv(void)
{
  struct proc *p = myproc();
  int port, maxlen;
  uint64 src, sport, buf;
  argint(0, &port);
  argaddr(1, &src);
  argaddr(2, &sport);
  argaddr(3, &buf);
  argint(4, &maxlen);
  if (port <= 0 || port >= NPORTS)
    return -1;

  acquire(&netlock);
  struct udpqueue *q = ports[port];
  if (q == 0) {
    release(&netlock);
    return -1;
  }
  uint64 generation = q->generation;
  while (q->count == 0) {
    if (killed(p)) {
      release(&netlock);
      return -1;
    }
    // Register while the queue is locked. Sleep on the permanent table
    // entry, not the queue page that unbind can free while we sleep.
    sleep_prepare(&ports[port]);
    release(&netlock);
    sleep();
    acquire(&netlock);
    q = ports[port];
    if (q == 0 || q->generation != generation) {
      release(&netlock);
      return -1;
    }
  }
  struct datagram pkt = q->packets[q->head];
  q->head = (q->head + 1) % QSIZE;
  q->count--;
  release(&netlock);

  // maxlen is a uint32 in the system call's interface, so a value that
  // looks negative here is just a large limit.
  int n = pkt.len < (uint32)maxlen ? pkt.len : maxlen;
  pagetable_t pt = p->pagetable;
  if (copyout(pt, p->sz, src, (char *)&pkt.src, sizeof(pkt.src)) < 0 ||
      copyout(pt, p->sz, sport, (char *)&pkt.sport, sizeof(pkt.sport)) < 0 ||
      copyout(pt, p->sz, buf, pkt.buf + pkt.offset, n) < 0)
    n = -1;
  kfree(pkt.buf);
  return n;
}

// This code is lifted from FreeBSD's ping.c, and is copyright by the Regents
// of the University of California.
static unsigned short
in_cksum(const unsigned char *addr, int len)
{
  int nleft = len;
  const unsigned short *w = (const unsigned short *)addr;
  unsigned int sum = 0;
  unsigned short answer = 0;

  /*
   * Our algorithm is simple, using a 32 bit accumulator (sum), we add
   * sequential 16 bit words to it, and at the end, fold back all the
   * carry bits from the top 16 bits into the lower 16 bits.
   */
  while (nleft > 1) {
    sum += *w++;
    nleft -= 2;
  }

  /* mop up an odd byte, if necessary */
  if (nleft == 1) {
    *(unsigned char *)(&answer) = *(const unsigned char *)w;
    sum += answer;
  }

  /* add back carry outs from top 16 bits to low 16 bits */
  sum = (sum & 0xffff) + (sum >> 16);
  sum += (sum >> 16);
  /* guaranteed now that the lower 16 bits of sum are correct */

  answer = ~sum; /* truncate to 16 bits */
  return answer;
}

//
// send(int sport, int dst, int dport, char *buf, int len)
//
uint64
sys_send(void)
{
  struct proc *p = myproc();
  int sport;
  int dst;
  int dport;
  uint64 bufaddr;
  int len;

  argint(0, &sport);
  argint(1, &dst);
  argint(2, &dport);
  argaddr(3, &bufaddr);
  argint(4, &len);

  int total = len + sizeof(struct eth) + sizeof(struct ip) + sizeof(struct udp);
  if (total > PGSIZE)
    return -1;

  char *buf = kalloc();
  if (buf == 0) {
    printk("sys_send: kalloc failed\n");
    return -1;
  }
  memset(buf, 0, PGSIZE);

  struct eth *eth = (struct eth *)buf;
  memmove(eth->dhost, host_mac, ETHADDR_LEN);
  memmove(eth->shost, local_mac, ETHADDR_LEN);
  eth->type = htons(ETHTYPE_IP);

  struct ip *ip = (struct ip *)(eth + 1);
  ip->ip_vhl = 0x45; // version 4, header length 4*5
  ip->ip_tos = 0;
  ip->ip_len = htons(sizeof(struct ip) + sizeof(struct udp) + len);
  ip->ip_id = 0;
  ip->ip_off = 0;
  ip->ip_ttl = 100;
  ip->ip_p = IPPROTO_UDP;
  ip->ip_src = htonl(local_ip);
  ip->ip_dst = htonl(dst);
  ip->ip_sum = in_cksum((unsigned char *)ip, sizeof(*ip));

  struct udp *udp = (struct udp *)(ip + 1);
  udp->sport = htons(sport);
  udp->dport = htons(dport);
  udp->ulen = htons(len + sizeof(struct udp));

  char *payload = (char *)(udp + 1);
  if (copyin(p->pagetable, p->sz, payload, bufaddr, len) < 0) {
    kfree(buf);
    printk("send: copyin failed\n");
    return -1;
  }

  return tulip_xmit(buf, total);
}

void
ip_rx(char *buf, int len)
{
  // don't delete this printk; make grade depends on it.
  static int seen_ip = 0;
  if (seen_ip == 0)
    printk("ip_rx: received an IP packet\n");
  seen_ip = 1;

  // Ethernet leaves the IP header unaligned. Copy the fixed fields only.
  struct ip ip;
  struct udp udp;
  int ethlen = sizeof(struct eth);
  if (len < ethlen + (int)sizeof(ip))
    goto drop;
  memmove(&ip, buf + ethlen, sizeof(ip));
  int ihl = (ip.ip_vhl & 0xf) * 4;
  int total = ntohs(ip.ip_len);
  // Reject MF and non-zero fragment offsets. We don't reassemble IPv4.
  if ((ip.ip_vhl >> 4) != 4 || ihl < sizeof(ip) || ip.ip_p != IPPROTO_UDP ||
      ntohl(ip.ip_dst) != local_ip || (ntohs(ip.ip_off) & 0x3fff) ||
      total < ihl + sizeof(udp) || total > len - ethlen)
    goto drop;

  memmove(&udp, buf + ethlen + ihl, sizeof(udp));
  int ulen = ntohs(udp.ulen);
  if (ulen < sizeof(udp) || ulen > total - ihl)
    goto drop;

  uint16 port = ntohs(udp.dport);
  acquire(&netlock);
  struct udpqueue *q = ports[port];
  if (q == 0 || q->count == QSIZE) {
    release(&netlock);
    goto drop;
  }
  int tail = (q->head + q->count) % QSIZE;
  q->packets[tail] = (struct datagram){
    .buf = buf,
    .src = ntohl(ip.ip_src),
    .sport = ntohs(udp.sport),
    .offset = ethlen + ihl + sizeof(udp),
    .len = ulen - sizeof(udp),
  };
  q->count++;
  wakeup(&ports[port]);
  release(&netlock);
  return;

drop:
  kfree(buf);
}

//
// send an ARP reply packet to tell qemu to map
// xv6's ip address to its ethernet address.
// this is the bare minimum needed to persuade
// qemu to send IP packets to xv6; the real ARP
// protocol is more complex.
//
void
arp_rx(char *inbuf)
{
  static int seen_arp = 0;

  if (seen_arp) {
    kfree(inbuf);
    return;
  }
  printk("arp_rx: received an ARP packet\n");
  seen_arp = 1;

  struct eth *ineth = (struct eth *)inbuf;
  struct arp *inarp = (struct arp *)(ineth + 1);

  char *buf = kalloc();
  if (buf == 0)
    panic("send_arp_reply");

  struct eth *eth = (struct eth *)buf;
  memmove(eth->dhost, ineth->shost,
          ETHADDR_LEN); // ethernet destination = query source
  memmove(eth->shost, local_mac,
          ETHADDR_LEN); // ethernet source = xv6's ethernet address
  eth->type = htons(ETHTYPE_ARP);

  struct arp *arp = (struct arp *)(eth + 1);
  arp->hrd = htons(ARP_HRD_ETHER);
  arp->pro = htons(ETHTYPE_IP);
  arp->hln = ETHADDR_LEN;
  arp->pln = sizeof(uint32);
  arp->op = htons(ARP_OP_REPLY);

  memmove(arp->sha, local_mac, ETHADDR_LEN);
  arp->sip = htonl(local_ip);
  memmove(arp->tha, ineth->shost, ETHADDR_LEN);
  arp->tip = inarp->sip;

  tulip_xmit(buf, sizeof(*eth) + sizeof(*arp));

  kfree(inbuf);
}

//
// the tulip driver should call net_rx() for each
// packet received. net_rx() takes ownership of buf; a queued UDP
// packet is freed later by recv() or unbind().
//
void
net_rx(char *buf, int len)
{
  struct eth *eth = (struct eth *)buf;

  if (len >= sizeof(struct eth) + sizeof(struct arp) &&
      ntohs(eth->type) == ETHTYPE_ARP) {
    arp_rx(buf);
  } else if (len >= sizeof(struct eth) + sizeof(struct ip) &&
             ntohs(eth->type) == ETHTYPE_IP) {
    ip_rx(buf, len);
  } else {
    printk("net_rx: unknown ether type %x\n", ntohs(eth->type));
    kfree(buf);
  }
}
