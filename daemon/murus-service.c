// SPDX-FileCopyrightText: 2026 Murus contributors
// SPDX-License-Identifier: Apache-2.0
/*
 * Murus M3 service VM backend.
 *
 * The service VM is a Linux guest. This daemon maps the virtio-mmio register
 * pages read-write and the peer ADAS VM's RAM through /dev/mem. For each
 * device Murus also maps a read-only notification alias at reg_base+0x01000000;
 * stage 2 traps writes to that alias and forwards InterruptStatus writes to the
 * owning ADAS guest. The service VM's canonical page is writable; owner
 * register writes arrive through the mailbox and feature/queue semantics are
 * implemented here, including the selected-queue view exposed to the owner. It
 * serves three devices:
 *
 *   blk   (device ID 2,  reg 0x0b000000): virtio-blk from a 64 MiB RAM disk
 *   net   (device ID 1,  reg 0x0b001000): internal 10.0.2.2 ARP/ICMP peer
 *   vsock (device ID 19, reg 0x0b002000): host CID 2, echo server on port 1234
 *
 * Device feature negotiation and queue setup are intercepted by Murus: the
 * owner sees no direct mapping of the register page, and each raw register
 * write is delivered through the mailbox. This daemon implements feature
 * selection, per-queue configuration and the selected-queue view, consumes the
 * standard split virtqueues in peer RAM, and signals the owner by writing 1 to
 * InterruptStatus (offset 0x060) through the notification alias.
 *
 * Queues (q0, q1, q2):
 *   blk   q0 request
 *   net   q0 receive, q1 transmit
 *   vsock q0 receive, q1 transmit, q2 event
 *
 * The vsock event queue is tracked/validated but receives no completions:
 * this backend has no transport-reset events to report, so the guest's posted
 * event buffers stay armed. (Linux's driver only treats an event as valid when
 * the used length is exactly 4; fabricating a length-0 completion would make
 * the guest drop it and immediately refill.)
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <linux/if_packet.h>
#include <linux/if_ether.h>
#include <poll.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define PAGE_SIZE 4096u
#define RAMDISK_SIZE (64u * 1024u * 1024u)
#define SECTOR_SIZE 512u

#define REG_DEVICE_FEATURES 0x010u
#define REG_DEVICE_FEATURES_SEL 0x014u
#define REG_QUEUE_SEL 0x030u
#define REG_QUEUE_NUM 0x038u
#define REG_QUEUE_READY 0x044u
#define REG_QUEUE_NOTIFY 0x050u
#define REG_INTERRUPT_STATUS 0x060u
#define REG_STATUS 0x070u
#define REG_QUEUE_DESC_LOW 0x080u
#define REG_QUEUE_DESC_HIGH 0x084u
#define REG_QUEUE_AVAIL_LOW 0x090u
#define REG_QUEUE_AVAIL_HIGH 0x094u
#define REG_QUEUE_USED_LOW 0x0a0u
#define REG_QUEUE_USED_HIGH 0x0a4u
#define REG_CONFIG 0x100u
#define MAILBOX_HEAD 0x800u
#define MAILBOX_ACK 0x804u
#define MAILBOX_OFFSET 0x808u
#define MAILBOX_SIZE 0x80cu
#define MAILBOX_VALUE 0x810u
#define MAILBOX_FLAGS 0x818u
#define SHADOW_QUEUE_NUM 0x00u
#define SHADOW_QUEUE_READY 0x04u
#define SHADOW_QUEUE_DESC_LOW 0x08u
#define SHADOW_QUEUE_DESC_HIGH 0x0cu
#define SHADOW_QUEUE_AVAIL_LOW 0x10u
#define SHADOW_QUEUE_AVAIL_HIGH 0x14u
#define SHADOW_QUEUE_USED_LOW 0x18u
#define SHADOW_QUEUE_USED_HIGH 0x1cu

#define VIRTQ_DESC_F_NEXT 1u
#define VIRTQ_DESC_F_WRITE 2u

#define VIRTIO_BLK_T_IN 0u
#define VIRTIO_BLK_T_OUT 1u
#define VIRTIO_BLK_T_FLUSH 4u
#define VIRTIO_BLK_T_GET_ID 8u
#define VIRTIO_BLK_T_DISCARD 11u
#define VIRTIO_BLK_T_WRITE_ZEROS 13u

#define VIRTIO_NET_HDR_LEN 12u
#define HOST_MAC_0 0x52u
#define HOST_MAC_1 0x54u
#define HOST_MAC_2 0x00u
#define HOST_MAC_3 0x12u
#define HOST_MAC_4 0x34u
#define HOST_MAC_5 0x56u

#define VSOCK_CID_HOST 2ull
#define VSOCK_PORT_ECHO 1234u
#define VSOCK_PORT_TEST_HALT 1235u
#define VSOCK_BUF_ALLOC (64u * 1024u)
#define VIRTIO_VSOCK_TYPE_STREAM 1u
#define VIRTIO_VSOCK_OP_INVALID 0u
#define VIRTIO_VSOCK_OP_REQUEST 1u
#define VIRTIO_VSOCK_OP_RESPONSE 2u
#define VIRTIO_VSOCK_OP_RST 3u
#define VIRTIO_VSOCK_OP_SHUTDOWN 4u
#define VIRTIO_VSOCK_OP_RW 5u
#define VIRTIO_VSOCK_OP_CREDIT_UPDATE 6u
#define VIRTIO_VSOCK_OP_CREDIT_REQUEST 7u

#define MAX_QUEUES 3u
#define MAX_CHAIN 64u
#define GATHER_SIZE (4u * 1024u * 1024u)
#define VIRTIO_QUEUE_MAX 256u

struct vring_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed));

struct vring_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[];
} __attribute__((packed));

struct vring_used_elem {
    uint32_t id;
    uint32_t len;
} __attribute__((packed));

struct vring_used {
    uint16_t flags;
    uint16_t idx;
    struct vring_used_elem ring[];
} __attribute__((packed));

struct blk_req_hdr {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} __attribute__((packed));

struct virtio_vsock_hdr {
    uint64_t src_cid;
    uint64_t dst_cid;
    uint32_t src_port;
    uint32_t dst_port;
    uint32_t len;
    uint16_t type;
    uint16_t op;
    uint32_t flags;
    uint32_t buf_alloc;
    uint32_t fwd_cnt;
} __attribute__((packed));

struct eth_hdr {
    uint8_t dst[6];
    uint8_t src[6];
    uint16_t type;
} __attribute__((packed));

struct arp_hdr {
    uint16_t htype;
    uint16_t ptype;
    uint8_t hlen;
    uint8_t plen;
    uint16_t oper;
    uint8_t sha[6];
    uint8_t spa[4];
    uint8_t tha[6];
    uint8_t tpa[4];
} __attribute__((packed));

struct ip_hdr {
    uint8_t ihl_version;
    uint8_t tos;
    uint16_t tot_len;
    uint16_t id;
    uint16_t frag_off;
    uint8_t ttl;
    uint8_t protocol;
    uint16_t check;
    uint32_t saddr;
    uint32_t daddr;
} __attribute__((packed));

struct icmp_hdr {
    uint8_t type;
    uint8_t code;
    uint16_t check;
    uint32_t rest;
} __attribute__((packed));

_Static_assert(sizeof(struct vring_desc) == 16, "vring_desc size");
_Static_assert(sizeof(struct vring_used_elem) == 8, "vring_used_elem size");
_Static_assert(sizeof(struct virtio_vsock_hdr) == 44, "virtio_vsock_hdr size");
_Static_assert(sizeof(struct eth_hdr) == 14, "eth_hdr size");
_Static_assert(sizeof(struct arp_hdr) == 28, "arp_hdr size");
_Static_assert(sizeof(struct icmp_hdr) == 8, "icmp_hdr size");

enum device_kind {
    DEV_BLK = 0,
    DEV_NET = 1,
    DEV_VSOCK = 2,
    DEV_COUNT = 3,
};

struct queue_view {
    struct vring_desc *desc;
    struct vring_avail *avail;
    struct vring_used *used;
};

struct queue_state {
    int active;
    uint16_t qnum;
    uint64_t desc_pa;
    uint64_t avail_pa;
    uint64_t used_pa;
    uint16_t last_avail;
};

struct queue_config {
    uint32_t ready;
    uint32_t num;
    uint64_t desc;
    uint64_t avail;
    uint64_t used;
};

struct device_state {
    const char *name;
    enum device_kind kind;
    unsigned nqueues;
    uint64_t reg_pa;
    uint64_t notify_pa;
    uint64_t peer_base;
    uint64_t peer_size;
    uint8_t *peer;
    volatile uint8_t *regs;
    volatile uint8_t *notify;
    struct queue_state q[MAX_QUEUES];
    struct queue_config cfg[MAX_QUEUES];
    uint32_t feature_sel;
    uint32_t queue_sel;
    uint32_t status;
};

static struct device_state devices[DEV_COUNT] = {
    {"blk", DEV_BLK, 1, 0x0b000000ull, 0, 0, 0, NULL, NULL, NULL, {{0}}, {{0}}, 0, 0, 0},
    {"net", DEV_NET, 3, 0x0b001000ull, 0, 0, 0, NULL, NULL, NULL, {{0}}, {{0}}, 0, 0, 0},
    {"vsock", DEV_VSOCK, 3, 0x0b002000ull, 0, 0, 0, NULL, NULL, NULL, {{0}}, {{0}}, 0, 0, 0},
};

static inline uint32_t rd32_at(const volatile uint8_t *base, uint32_t off);
static inline uint64_t rd64_at(const volatile uint8_t *base, uint32_t off);
static inline void wr32_at(volatile uint8_t *base, uint32_t off, uint32_t v);

static uint32_t feature_low(enum device_kind kind) {
    switch (kind) {
    case DEV_BLK:
        return (1u << 9) | (1u << 11) | (1u << 13) | (1u << 14);
    case DEV_NET:
        return (1u << 3) | (1u << 5) | (1u << 16) | (1u << 17) | (1u << 23);
    default:
        return 0;
    }
}

static void service_update_features(struct device_state *dev) {
    uint32_t word = dev->feature_sel ? 1u : feature_low(dev->kind);
    wr32_at(dev->regs, REG_DEVICE_FEATURES, word);
}

static void service_show_queue(struct device_state *dev) {
    unsigned qi = dev->queue_sel;
    if (qi >= MAX_QUEUES) {
        return;
    }
    wr32_at(dev->regs, REG_QUEUE_NUM, dev->cfg[qi].num);
    wr32_at(dev->regs, REG_QUEUE_READY, dev->cfg[qi].ready);
    wr32_at(dev->regs, REG_QUEUE_DESC_LOW, (uint32_t)dev->cfg[qi].desc);
    wr32_at(dev->regs, REG_QUEUE_DESC_HIGH, (uint32_t)(dev->cfg[qi].desc >> 32));
    wr32_at(dev->regs, REG_QUEUE_AVAIL_LOW, (uint32_t)dev->cfg[qi].avail);
    wr32_at(dev->regs, REG_QUEUE_AVAIL_HIGH, (uint32_t)(dev->cfg[qi].avail >> 32));
    wr32_at(dev->regs, REG_QUEUE_USED_LOW, (uint32_t)dev->cfg[qi].used);
    wr32_at(dev->regs, REG_QUEUE_USED_HIGH, (uint32_t)(dev->cfg[qi].used >> 32));
}

static void service_reset(struct device_state *dev) {
    memset(dev->cfg, 0, sizeof dev->cfg);
    for (unsigned i = 0; i < MAX_QUEUES; i++) {
        dev->q[i].active = 0;
        dev->q[i].last_avail = 0;
    }
    dev->feature_sel = 0;
    dev->queue_sel = 0;
    dev->status = 0;
    wr32_at(dev->regs, REG_DEVICE_FEATURES_SEL, 0);
    service_update_features(dev);
    service_show_queue(dev);
}

static void service_register_write(struct device_state *dev, uint32_t off,
                                   uint32_t size, uint64_t value) {
    (void)size;
    if (off == REG_STATUS) {
        dev->status = (uint32_t)value;
        if (value == 0) {
            service_reset(dev);
        }
        return;
    }
    if (off == REG_DEVICE_FEATURES_SEL) {
        dev->feature_sel = (uint32_t)value & 1u;
        service_update_features(dev);
        return;
    }
    if (off == REG_QUEUE_SEL) {
        dev->queue_sel = (uint32_t)value;
        service_show_queue(dev);
        return;
    }
    if (off == REG_INTERRUPT_STATUS) {
        uint32_t existing = rd32_at(dev->regs, REG_INTERRUPT_STATUS);
        wr32_at(dev->regs, REG_INTERRUPT_STATUS, existing & ~(uint32_t)value);
        return;
    }
    unsigned qi = dev->queue_sel;
    if (qi >= MAX_QUEUES) {
        return;
    }
    switch (off) {
    case REG_QUEUE_NUM:
        dev->cfg[qi].num = (uint32_t)value;
        break;
    case REG_QUEUE_READY:
        dev->cfg[qi].ready = (uint32_t)value & 1u;
        if (!dev->cfg[qi].ready) {
            dev->q[qi].active = 0;
            dev->q[qi].last_avail = 0;
        }
        break;
    case REG_QUEUE_DESC_LOW:
        dev->cfg[qi].desc = (dev->cfg[qi].desc & 0xffffffff00000000ull) | (uint32_t)value;
        break;
    case REG_QUEUE_DESC_HIGH:
        dev->cfg[qi].desc = (dev->cfg[qi].desc & 0xffffffffull) | ((uint64_t)(uint32_t)value << 32);
        break;
    case REG_QUEUE_AVAIL_LOW:
        dev->cfg[qi].avail = (dev->cfg[qi].avail & 0xffffffff00000000ull) | (uint32_t)value;
        break;
    case REG_QUEUE_AVAIL_HIGH:
        dev->cfg[qi].avail = (dev->cfg[qi].avail & 0xffffffffull) | ((uint64_t)(uint32_t)value << 32);
        break;
    case REG_QUEUE_USED_LOW:
        dev->cfg[qi].used = (dev->cfg[qi].used & 0xffffffff00000000ull) | (uint32_t)value;
        break;
    case REG_QUEUE_USED_HIGH:
        dev->cfg[qi].used = (dev->cfg[qi].used & 0xffffffffull) | ((uint64_t)(uint32_t)value << 32);
        break;
    default:
        break;
    }
}

static bool service_mailbox(struct device_state *dev) {
    if (!dev->regs) {
        return false;
    }
    uint32_t head = rd32_at(dev->regs, MAILBOX_HEAD);
    uint32_t ack = rd32_at(dev->regs, MAILBOX_ACK);
    if (head == ack) {
        return false;
    }
    uint32_t off = rd32_at(dev->regs, MAILBOX_OFFSET);
    uint32_t size = rd32_at(dev->regs, MAILBOX_SIZE);
    uint64_t value = rd64_at(dev->regs, MAILBOX_VALUE);
    uint32_t flags = rd32_at(dev->regs, MAILBOX_FLAGS);
    if (flags & 1u) {
        service_register_write(dev, off, size, value);
    }
    __sync_synchronize();
    wr32_at(dev->regs, MAILBOX_ACK, head);
    return true;
}

static uint8_t *peer;
static uint64_t peer_base = 0x51000000ull;
static uint64_t peer_size = 0x10000000ull;
static uint64_t peer_bases[DEV_COUNT];
static uint64_t peer_sizes[DEV_COUNT];
static unsigned peer_range_count;
static uint8_t *ramdisk;
static int host_blk_fd = -1;
static int host_net_fd = -1;
static int host_vsock_fd = -1;
static bool sa004_test_halt;
static bool sa004_halt_requested;
static uint8_t host_blk_buf[GATHER_SIZE];
static uint8_t host_net_rx[VIRTIO_NET_HDR_LEN + 2048];
static uint32_t host_fwd_cnt;
static uint8_t gather_buf[GATHER_SIZE];
static uint8_t reply_buf[GATHER_SIZE];

static uint8_t host_mac[6] = {
    HOST_MAC_0, HOST_MAC_1, HOST_MAC_2, HOST_MAC_3, HOST_MAC_4, HOST_MAC_5,
};
static const uint8_t host_ip[4] = {10, 0, 2, 2};

/* Crash diagnostics: the handler reports what job was running and translates
 * the faulting virtual address back to peer RAM or an MMIO register page. */
static const char *volatile crash_step = "startup";
static uint64_t volatile crash_phys;

static size_t crash_append(char *buf, size_t cap, size_t off, const char *s) {
    while (*s && off + 1 < cap) {
        buf[off++] = *s++;
    }
    return off;
}

static size_t crash_dec(char *buf, size_t cap, size_t off, unsigned v) {
    char tmp[16];
    size_t n = 0;
    if (v == 0) {
        tmp[n++] = '0';
    } else {
        while (v && n < sizeof tmp) {
            tmp[n++] = (char)('0' + v % 10);
            v /= 10;
        }
    }
    while (n && off + 1 < cap) {
        buf[off++] = tmp[--n];
    }
    return off;
}

static size_t crash_hex(char *buf, size_t cap, size_t off, uint64_t v) {
    static const char digits[] = "0123456789abcdef";
    char tmp[16];
    size_t n = 0;
    if (v == 0) {
        tmp[n++] = '0';
    } else {
        while (v && n < sizeof tmp) {
            tmp[n++] = digits[v & 0xfu];
            v >>= 4;
        }
    }
    while (n && off + 1 < cap) {
        buf[off++] = tmp[--n];
    }
    return off;
}

static void crash_handler(int sig, siginfo_t *si, void *ctx) {
    char buf[512];
    size_t off = 0;
    uintptr_t addr = (uintptr_t)si->si_addr;
    uintptr_t pc = 0;
    uint64_t phys = 0;
    bool have_phys = false;
    const char *region = "other";

#if defined(__aarch64__)
    if (ctx) {
        pc = (uintptr_t)((ucontext_t *)ctx)->uc_mcontext.pc;
    }
#endif
    off = crash_append(buf, sizeof buf, off, "[murus-service] FATAL signal=");
    off = crash_dec(buf, sizeof buf, off, (unsigned)sig);
    off = crash_append(buf, sizeof buf, off, " addr=0x");
    off = crash_hex(buf, sizeof buf, off, (uint64_t)addr);
    off = crash_append(buf, sizeof buf, off, " pc=0x");
    off = crash_hex(buf, sizeof buf, off, (uint64_t)pc);
    off = crash_append(buf, sizeof buf, off, " step=");
    off = crash_append(buf, sizeof buf, off, (const char *)crash_step);
    for (unsigned i = 0; i < DEV_COUNT; i++) {
        if (devices[i].peer &&
            addr >= (uintptr_t)devices[i].peer &&
            addr < (uintptr_t)devices[i].peer + devices[i].peer_size) {
            region = "peer";
            phys = devices[i].peer_base +
                   (uint64_t)(addr - (uintptr_t)devices[i].peer);
            have_phys = true;
            break;
        }
    }
    if (!have_phys) {
        for (unsigned i = 0; i < DEV_COUNT; i++) {
            if (devices[i].regs &&
                addr >= (uintptr_t)devices[i].regs &&
                addr < (uintptr_t)devices[i].regs + PAGE_SIZE) {
                region = devices[i].name;
                phys = devices[i].reg_pa + (uint64_t)(addr - (uintptr_t)devices[i].regs);
                have_phys = true;
                break;
            }
            if (devices[i].notify &&
                addr >= (uintptr_t)devices[i].notify &&
                addr < (uintptr_t)devices[i].notify + PAGE_SIZE) {
                region = "notify";
                phys = devices[i].notify_pa + (uint64_t)(addr - (uintptr_t)devices[i].notify);
                have_phys = true;
                break;
            }
        }
    }
    off = crash_append(buf, sizeof buf, off, " region=");
    off = crash_append(buf, sizeof buf, off, region);
    if (have_phys) {
        off = crash_append(buf, sizeof buf, off, " phys=0x");
        off = crash_hex(buf, sizeof buf, off, phys);
    }
    off = crash_append(buf, sizeof buf, off, " last_phys=0x");
    off = crash_hex(buf, sizeof buf, off, (uint64_t)crash_phys);
    off = crash_append(buf, sizeof buf, off, "\n");
    (void)!write(STDERR_FILENO, buf, off);
    signal(sig, SIG_DFL);
    raise(sig);
    _exit(128 + sig);
}

static void install_crash_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGSEGV, &sa, NULL);
}

#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__)
#error "murus-service assumes a little-endian host"
#endif

static inline uint32_t rd32_at(const volatile uint8_t *base, uint32_t off) {
    uint32_t v;
    memcpy(&v, (const void *)(base + off), sizeof v);
    return v;
}

static inline uint64_t rd64_at(const volatile uint8_t *base, uint32_t off) {
    uint64_t v;
    memcpy(&v, (const void *)(base + off), sizeof v);
    return v;
}

static inline void wr32_at(volatile uint8_t *base, uint32_t off, uint32_t v) {
    memcpy((void *)(base + off), &v, sizeof v);
    __sync_synchronize();
}

static void *peer_ptr(struct device_state *dev, uint64_t phys, uint64_t len) {
    if (phys < dev->peer_base || len > dev->peer_size ||
        phys - dev->peer_base > dev->peer_size - len) {
        return NULL;
    }
    return dev->peer + (phys - dev->peer_base);
}

/*
 * /dev/mem maps the peer's RAM as Device memory in this guest (stage 2 still
 * backs it with Normal memory). Unaligned wide accesses to Device memory are
 * not permitted, and peer descriptors may point at 2-byte-aligned buffers, so
 * every bulk peer access goes through byte-wise volatile loads/stores.
 */
static bool peer_copy_from(struct device_state *dev, void *dst, uint64_t phys,
                           size_t len) {
    volatile uint8_t *p = peer_ptr(dev, phys, len);
    if (!p) {
        fprintf(stderr,
                "[murus-service] %s peer copy_from fail phys=0x%llx len=%zu base=0x%llx size=0x%llx\n",
                dev->name, (unsigned long long)phys, len,
                (unsigned long long)dev->peer_base,
                (unsigned long long)dev->peer_size);
        return false;
    }
    uint8_t *d = dst;
    for (size_t i = 0; i < len; i++) {
        d[i] = p[i];
    }
    return true;
}

static bool peer_copy_to(struct device_state *dev, uint64_t phys,
                         const void *src, size_t len) {
    volatile uint8_t *p = peer_ptr(dev, phys, len);
    if (!p) {
        fprintf(stderr,
                "[murus-service] %s peer copy_to fail phys=0x%llx len=%zu base=0x%llx size=0x%llx\n",
                dev->name, (unsigned long long)phys, len,
                (unsigned long long)dev->peer_base,
                (unsigned long long)dev->peer_size);
        return false;
    }
    const uint8_t *s = src;
    for (size_t i = 0; i < len; i++) {
        p[i] = s[i];
    }
    __sync_synchronize();
    return true;
}

static char *read_text(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return NULL;
    }
    char *buf = calloc(1, 4096);
    if (!buf) {
        close(fd);
        return NULL;
    }
    ssize_t n = read(fd, buf, 4095);
    close(fd);
    if (n <= 0) {
        free(buf);
        return NULL;
    }
    buf[n] = '\0';
    return buf;
}

static void parse_cmdline(void) {
    char *cmdline = read_text("/proc/cmdline");
    if (!cmdline) {
        return;
    }
    /*
     * Murus emits one generic `murus.virtio=<base>` token and one
     * `murus.virtio_notify=<alias>` token per device in configuration order
     * (blk, net, vsock), interleaved with the peer RAM range. Named
     * `murus.virtio_blk/net/vsock=` and corresponding
     * `murus.virtio_notify_blk/net/vsock=` tokens remain available for manual
     * bring-up and take precedence over the generic lists.
     */
    uint64_t generic[DEV_COUNT];
    uint64_t generic_notify[DEV_COUNT];
    unsigned generic_count = 0;
    unsigned generic_notify_count = 0;
    bool named[DEV_COUNT] = {false, false, false};
    bool named_notify[DEV_COUNT] = {false, false, false};
    char *save = NULL;
    for (char *tok = strtok_r(cmdline, " \t\r\n", &save); tok; tok = strtok_r(NULL, " \t\r\n", &save)) {
        if (strcmp(tok, "murus.sa004_test=halt") == 0) {
            sa004_test_halt = true;
        } else if (strncmp(tok, "murus.peer_ram=", 15) == 0) {
            unsigned long long b = 0, s = 0;
            if (sscanf(tok + 15, "%llx:%llx", &b, &s) == 2 && b && s) {
                peer_base = b;
                peer_size = s;
                if (peer_range_count < DEV_COUNT) {
                    peer_bases[peer_range_count] = b;
                    peer_sizes[peer_range_count] = s;
                    peer_range_count++;
                }
            }
        } else if (strncmp(tok, "murus.virtio=", 13) == 0) {
            unsigned long long x = strtoull(tok + 13, NULL, 0);
            if (x && generic_count < DEV_COUNT) {
                generic[generic_count++] = x;
            }
        } else if (strncmp(tok, "murus.virtio_notify=", 20) == 0) {
            unsigned long long x = strtoull(tok + 20, NULL, 0);
            if (x && generic_notify_count < DEV_COUNT) {
                generic_notify[generic_notify_count++] = x;
            }
        } else if (strncmp(tok, "murus.virtio_blk=", 17) == 0) {
            unsigned long long x = strtoull(tok + 17, NULL, 0);
            if (x) {
                devices[DEV_BLK].reg_pa = x;
                named[DEV_BLK] = true;
            }
        } else if (strncmp(tok, "murus.virtio_net=", 17) == 0) {
            unsigned long long x = strtoull(tok + 17, NULL, 0);
            if (x) {
                devices[DEV_NET].reg_pa = x;
                named[DEV_NET] = true;
            }
        } else if (strncmp(tok, "murus.virtio_vsock=", 19) == 0) {
            unsigned long long x = strtoull(tok + 19, NULL, 0);
            if (x) {
                devices[DEV_VSOCK].reg_pa = x;
                named[DEV_VSOCK] = true;
            }
        } else if (strncmp(tok, "murus.virtio_notify_blk=", 24) == 0) {
            unsigned long long x = strtoull(tok + 24, NULL, 0);
            if (x) {
                devices[DEV_BLK].notify_pa = x;
                named_notify[DEV_BLK] = true;
            }
        } else if (strncmp(tok, "murus.virtio_notify_net=", 24) == 0) {
            unsigned long long x = strtoull(tok + 24, NULL, 0);
            if (x) {
                devices[DEV_NET].notify_pa = x;
                named_notify[DEV_NET] = true;
            }
        } else if (strncmp(tok, "murus.virtio_notify_vsock=", 26) == 0) {
            unsigned long long x = strtoull(tok + 26, NULL, 0);
            if (x) {
                devices[DEV_VSOCK].notify_pa = x;
                named_notify[DEV_VSOCK] = true;
            }
        }
    }
    /* Generic tokens fill the unnamed devices in blk, net, vsock order. */
    unsigned gi = 0;
    for (unsigned i = 0; i < DEV_COUNT; i++) {
        if (!named[i] && gi < generic_count) {
            devices[i].reg_pa = generic[gi++];
        }
    }
    unsigned ni = 0;
    for (unsigned i = 0; i < DEV_COUNT; i++) {
        if (!named_notify[i] && ni < generic_notify_count) {
            devices[i].notify_pa = generic_notify[ni++];
        }
    }
    free(cmdline);
}

static void map_regions(void) {
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) {
        fprintf(stderr, "[murus-service] open /dev/mem: %s\n", strerror(errno));
        _exit(1);
    }
    if (peer_range_count == 0) {
        peer_bases[0] = peer_base;
        peer_sizes[0] = peer_size;
        peer_range_count = 1;
    }
    for (unsigned i = 0; i < DEV_COUNT; i++) {
        unsigned ri = peer_range_count == 1 ? 0 : (i < peer_range_count ? i : peer_range_count - 1);
        uint64_t pb = peer_bases[ri];
        uint64_t ps = peer_sizes[ri];
        void *p = mmap(NULL, (size_t)ps, PROT_READ | PROT_WRITE,
                       MAP_SHARED, fd, (off_t)pb);
        if (p == MAP_FAILED) {
            fprintf(stderr, "[murus-service] mmap peer %s 0x%llx: %s\n",
                    devices[i].name, (unsigned long long)pb, strerror(errno));
            _exit(1);
        }
        devices[i].peer = p;
        devices[i].peer_base = pb;
        devices[i].peer_size = ps;
        if (i == 0) {
            peer = p;
            peer_base = pb;
            peer_size = ps;
        }
    }
    for (unsigned i = 0; i < DEV_COUNT; i++) {
        void *r = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED,
                       fd, (off_t)devices[i].reg_pa);
        if (r == MAP_FAILED) {
            fprintf(stderr, "[murus-service] mmap %s regs 0x%llx: %s\n",
                    devices[i].name, (unsigned long long)devices[i].reg_pa,
                    strerror(errno));
            devices[i].regs = NULL;
        } else {
            devices[i].regs = r;
        }

        /*
         * The notification alias is mapped writable at stage 1; Murus maps it
         * read-only at stage 2, so writes trap and InterruptStatus writes are
         * forwarded to the owning ADAS guest. Older bootarg sets
         * without a notify token fall back to the canonical page so QEMU and
         * manual bring-up still work.
         */
        if (devices[i].notify_pa) {
            void *n = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED,
                           fd, (off_t)devices[i].notify_pa);
            if (n == MAP_FAILED) {
                fprintf(stderr, "[murus-service] mmap %s notify 0x%llx: %s\n",
                        devices[i].name,
                        (unsigned long long)devices[i].notify_pa,
                        strerror(errno));
                close(fd);
                _exit(1);
            }
            devices[i].notify = n;
        } else {
            devices[i].notify_pa = devices[i].reg_pa;
            devices[i].notify = devices[i].regs;
            fprintf(stderr,
                    "[murus-service] %s notify alias missing; using canonical regs\n",
                    devices[i].name);
        }
    }
    close(fd);
    fprintf(stderr,
            "[murus-service] regs blk=0x%llx net=0x%llx vsock=0x%llx "
            "notify blk=0x%llx net=0x%llx vsock=0x%llx peer=0x%llx:%llu\n",
            (unsigned long long)devices[DEV_BLK].reg_pa,
            (unsigned long long)devices[DEV_NET].reg_pa,
            (unsigned long long)devices[DEV_VSOCK].reg_pa,
            (unsigned long long)devices[DEV_BLK].notify_pa,
            (unsigned long long)devices[DEV_NET].notify_pa,
            (unsigned long long)devices[DEV_VSOCK].notify_pa,
            (unsigned long long)peer_base, (unsigned long long)peer_size);
}

static void host_backend_init(void) {
    /* Use the MAC that the hypervisor exposes in the virtio-net config page;
     * this is the per-VM configured, stable MAC. */
    if (devices[DEV_NET].regs) {
        for (int i = 0; i < 6; i++) {
            host_mac[i] = devices[DEV_NET].regs[REG_CONFIG + i];
        }
    }
    /* M4 host net: the service VM sees its QEMU virtio-net-pci NIC as eth0.
     * We bridge raw Ethernet frames, so no IP/DHCP configuration is needed;
     * the interface only has to be administratively up for AF_PACKET TX. */
    struct ifreq ifr;
    memset(&ifr, 0, sizeof ifr);
    strncpy(ifr.ifr_name, "eth0", IFNAMSIZ - 1);
    int ctl = socket(AF_INET, SOCK_DGRAM, 0);
    if (ctl >= 0) {
        if (ioctl(ctl, SIOCGIFFLAGS, &ifr) == 0) {
            ifr.ifr_flags |= IFF_UP | IFF_RUNNING | IFF_PROMISC;
            (void)ioctl(ctl, SIOCSIFFLAGS, &ifr);
        }
        close(ctl);
    }
    host_net_fd = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
    if (host_net_fd >= 0) {
        struct sockaddr_ll sll;
        memset(&sll, 0, sizeof sll);
        sll.sll_family = AF_PACKET;
        sll.sll_protocol = htons(ETH_P_ALL);
        sll.sll_ifindex = if_nametoindex("eth0");
        if (sll.sll_ifindex == 0 ||
            bind(host_net_fd, (struct sockaddr *)&sll, sizeof sll) != 0) {
            close(host_net_fd);
            host_net_fd = -1;
        } else {
            fprintf(stderr, "[murus-service] host net backend eth0\n");
        }
    }
    /* The virtio-serial-pci device is enumerated after host blk/net, so its
     * port is usually /dev/vport2p1 rather than vport0p1. Probe the common
     * port numbers and use the first one that exists. */
    for (int i = 0; i < 8; i++) {
        char path[32];
        snprintf(path, sizeof path, "/dev/vport%dp1", i);
        host_vsock_fd = open(path, O_RDWR | O_NOCTTY);
        if (host_vsock_fd >= 0) {
            fprintf(stderr, "[murus-service] host vsock backend %s\n", path);
            break;
        }
    }
}

static void load_ramdisk(void) {
    /* M4 host backend: a PCIe virtio-blk device exported by QEMU appears as
     * /dev/vda in the service VM. Prefer it when present; otherwise fall back
     * to the M3 RAM disk used on configurations without host PCIe. */
    host_blk_fd = open("/dev/vda", O_RDWR);
    if (host_blk_fd >= 0) {
        fprintf(stderr, "[murus-service] host blk backend /dev/vda\n");
        return;
    }
    ramdisk = mmap(NULL, RAMDISK_SIZE, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ramdisk == MAP_FAILED) {
        fprintf(stderr, "[murus-service] ramdisk mmap: %s\n", strerror(errno));
        _exit(1);
    }
    const char *paths[] = {"/rootfs.ext2", "/usr/share/murus/rootfs.ext2", "/mnt/rootfs.ext2"};
    int fd = -1;
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        fd = open(paths[i], O_RDONLY);
        if (fd >= 0) {
            fprintf(stderr, "[murus-service] rootfs image %s\n", paths[i]);
            break;
        }
    }
    if (fd < 0) {
        fprintf(stderr, "[murus-service] no rootfs image found\n");
        _exit(1);
    }
    size_t off = 0;
    while (off < RAMDISK_SIZE) {
        ssize_t n = read(fd, ramdisk + off, RAMDISK_SIZE - off);
        if (n <= 0) break;
        off += (size_t)n;
    }
    close(fd);
    fprintf(stderr, "[murus-service] ramdisk loaded %zu bytes\n", off);
}

static bool queue_refresh(struct device_state *dev, unsigned qi, struct queue_view *v) {
    struct queue_state *q = &dev->q[qi];
    uint32_t ready;
    crash_step = "queue_refresh";
    if (!dev->regs) {
        return false;
    }
    ready = dev->cfg[qi].ready;
    if (!(ready & 1u)) {
        if (q->active) {
            fprintf(stderr, "[murus-service] %s q%u reset\n", dev->name, qi);
            q->active = 0;
            q->last_avail = 0;
        }
        return false;
    }
    uint16_t qnum = (uint16_t)(dev->cfg[qi].num & 0xffffu);
    uint64_t desc_pa = dev->cfg[qi].desc;
    uint64_t avail_pa = dev->cfg[qi].avail;
    uint64_t used_pa = dev->cfg[qi].used;
    if (qnum == 0 || qnum > VIRTIO_QUEUE_MAX || !desc_pa || !avail_pa || !used_pa) {
        return false;
    }
    if (!q->active || q->qnum != qnum || q->desc_pa != desc_pa ||
        q->avail_pa != avail_pa || q->used_pa != used_pa) {
        if (q->active) {
            fprintf(stderr, "[murus-service] %s q%u reconfigured\n", dev->name, qi);
        }
        q->active = 0;
        q->last_avail = 0;
    }
    struct vring_desc *desc = peer_ptr(dev, desc_pa, (uint64_t)qnum * sizeof *desc);
    struct vring_avail *avail =
        peer_ptr(dev, avail_pa, sizeof *avail + (uint64_t)qnum * 2);
    struct vring_used *used =
        peer_ptr(dev, used_pa, sizeof *used + (uint64_t)qnum * 8);
    if (!desc || !avail || !used) {
        return false;
    }
    if (!q->active) {
        q->active = 1;
        q->qnum = qnum;
        q->desc_pa = desc_pa;
        q->avail_pa = avail_pa;
        q->used_pa = used_pa;
        q->last_avail = 0;
        fprintf(stderr,
                "[murus-service] %s q%u ready num=%u desc=0x%llx avail=0x%llx used=0x%llx\n",
                dev->name, qi, qnum, (unsigned long long)desc_pa,
                (unsigned long long)avail_pa, (unsigned long long)used_pa);
    }
    v->desc = desc;
    v->avail = avail;
    v->used = used;
    return true;
}

static size_t desc_chain(const struct vring_desc *table, uint16_t qnum, uint16_t head,
                         uint16_t *out, size_t max_out) {
    size_t n = 0;
    uint16_t id = head;
    for (;;) {
        if (id >= qnum || n >= max_out) {
            return 0;
        }
        out[n++] = id;
        if (!(table[id].flags & VIRTQ_DESC_F_NEXT)) {
            return n;
        }
        id = table[id].next;
    }
}

static void complete(struct device_state *dev, struct queue_state *q,
                     struct queue_view *v, uint16_t head, uint32_t len) {
    crash_step = "complete";
    __sync_synchronize();
    uint16_t idx = v->used->idx;
    v->used->ring[idx % q->qnum].id = head;
    v->used->ring[idx % q->qnum].len = len;
    __sync_synchronize();
    v->used->idx = (uint16_t)(idx + 1);
    __sync_synchronize();
    if (dev->notify) {
        wr32_at(dev->notify, REG_INTERRUPT_STATUS, 1u);
    }
}

static bool gather_chain(struct device_state *dev, struct queue_view *v,
                         const uint16_t *chain, size_t n, uint8_t *out,
                         size_t cap, size_t *total_out) {
    size_t off = 0;
    for (size_t i = 0; i < n; i++) {
        struct vring_desc *d = &v->desc[chain[i]];
        if (d->len == 0) {
            continue;
        }
        if (d->len > cap - off) {
            return false;
        }
        crash_step = "gather_peer";
        crash_phys = d->addr;
        if (!peer_copy_from(dev, out + off, d->addr, d->len)) {
            return false;
        }
        off += d->len;
    }
    *total_out = off;
    return true;
}

static bool rx_send(struct device_state *dev, unsigned qi, const uint8_t *data, size_t len) {
    struct queue_state *q = &dev->q[qi];
    struct queue_view v;
    crash_step = "rx_send";
    if (!queue_refresh(dev, qi, &v)) {
        return false;
    }
    __sync_synchronize();
    if (q->last_avail == v.avail->idx) {
        return false;
    }
    uint16_t head = v.avail->ring[q->last_avail % q->qnum];
    q->last_avail++;
    uint16_t chain[MAX_CHAIN];
    size_t n = desc_chain(v.desc, q->qnum, head, chain, MAX_CHAIN);
    if (n == 0) {
        return false;
    }
    size_t off = 0;
    for (size_t i = 0; i < n && off < len; i++) {
        struct vring_desc *d = &v.desc[chain[i]];
        if (!(d->flags & VIRTQ_DESC_F_WRITE) || d->len == 0) {
            complete(dev, q, &v, head, 0);
            return false;
        }
        size_t chunk = d->len;
        if (chunk > len - off) {
            chunk = len - off;
        }
        crash_step = "rx_peer";
        crash_phys = d->addr;
        if (!peer_copy_to(dev, d->addr, data + off, chunk)) {
            complete(dev, q, &v, head, 0);
            return false;
        }
        off += chunk;
    }
    if (off != len) {
        complete(dev, q, &v, head, 0);
        return false;
    }
    complete(dev, q, &v, head, (uint32_t)len);
    return true;
}

/* ---- virtio-blk ------------------------------------------------------- */

struct virtio_blk_range {
    uint64_t sector;
    uint32_t num_sectors;
    uint32_t flags;
} __attribute__((packed));

static bool zero_backend_range(uint64_t off, uint64_t len) {
    if (off > RAMDISK_SIZE || len > RAMDISK_SIZE - off) {
        return false;
    }
    if (host_blk_fd >= 0) {
        memset(host_blk_buf, 0, sizeof host_blk_buf);
        while (len > 0) {
            size_t chunk = len > sizeof host_blk_buf ? sizeof host_blk_buf : (size_t)len;
            if (pwrite(host_blk_fd, host_blk_buf, chunk, (off_t)off) != (ssize_t)chunk) {
                return false;
            }
            off += chunk;
            len -= chunk;
        }
        return true;
    }
    if (!ramdisk) {
        return false;
    }
    memset(ramdisk + off, 0, (size_t)len);
    return true;
}

static void process_blk(struct device_state *dev, struct queue_state *q,
                        struct queue_view *v, uint16_t head) {
    crash_step = "blk_request";
    uint16_t chain[MAX_CHAIN];
    size_t n = desc_chain(v->desc, q->qnum, head, chain, MAX_CHAIN);
    if (n < 2) {
        return;
    }
    struct blk_req_hdr hdr;
    if (v->desc[chain[0]].len < sizeof hdr) {
        return;
    }
    crash_phys = v->desc[chain[0]].addr;
    if (!peer_copy_from(dev, &hdr, v->desc[chain[0]].addr, sizeof hdr)) {
        return;
    }
    uint32_t status = 0;
    uint32_t used_len = 0;
    uint64_t sector = hdr.sector;
    uint64_t off = 0;
    const char *why = "none";
    uint64_t why_off = 0;
    uint32_t why_len = 0;

    if (hdr.type == VIRTIO_BLK_T_IN || hdr.type == VIRTIO_BLK_T_OUT) {
        for (size_t i = 1; i + 1 < n; i++) {
            struct vring_desc *d = &v->desc[chain[i]];
            if (d->len == 0) {
                continue;
            }
            uint64_t byte_off = sector * SECTOR_SIZE + off;
            if (byte_off > RAMDISK_SIZE || d->len > RAMDISK_SIZE - byte_off) {
                status = 1; why = "bounds"; why_off = byte_off; why_len = d->len;
                break;
            }
            if (hdr.type == VIRTIO_BLK_T_IN) {
                if (!(d->flags & VIRTQ_DESC_F_WRITE) || d->len > sizeof host_blk_buf) {
                    status = 1; why = "in_flags_or_len"; why_off = byte_off; why_len = d->len;
                    break;
                }
                if (host_blk_fd >= 0) {
                    ssize_t n = pread(host_blk_fd, host_blk_buf, d->len,
                                      (off_t)byte_off);
                    if (n < 0 || (size_t)n < d->len) {
                        memset(host_blk_buf + (n > 0 ? (size_t)n : 0), 0,
                               d->len - (n > 0 ? (size_t)n : 0));
                    }
                    if (!peer_copy_to(dev, d->addr, host_blk_buf, d->len)) {
                        status = 1; why = "copy_to_host"; why_off = byte_off; why_len = d->len;
                        break;
                    }
                } else if (!peer_copy_to(dev, d->addr, ramdisk + byte_off, d->len)) {
                    status = 1; why = "copy_to_ramdisk"; why_off = byte_off; why_len = d->len;
                    break;
                }
                used_len += d->len;
            } else {
                if ((d->flags & VIRTQ_DESC_F_WRITE) || d->len > sizeof host_blk_buf) {
                    status = 1; why = "out_flags_or_len"; why_off = byte_off; why_len = d->len;
                    break;
                }
                if (host_blk_fd >= 0) {
                    if (!peer_copy_from(dev, host_blk_buf, d->addr, d->len) ||
                        pwrite(host_blk_fd, host_blk_buf, d->len,
                               (off_t)byte_off) != (ssize_t)d->len) {
                        status = 1;
                        break;
                    }
                } else if (!peer_copy_from(dev, ramdisk + byte_off, d->addr, d->len)) {
                    status = 1;
                    break;
                }
            }
            off += d->len;
        }
    } else if (hdr.type == VIRTIO_BLK_T_DISCARD ||
               hdr.type == VIRTIO_BLK_T_WRITE_ZEROS) {
        for (size_t i = 1; i + 1 < n; i++) {
            struct vring_desc *d = &v->desc[chain[i]];
            if (d->len == 0) {
                continue;
            }
            if (d->len > sizeof host_blk_buf ||
                !peer_copy_from(dev, host_blk_buf, d->addr, d->len)) {
                status = 1;
                break;
            }
            size_t pos = 0;
            while (pos + sizeof(struct virtio_blk_range) <= d->len) {
                struct virtio_blk_range r;
                memcpy(&r, host_blk_buf + pos, sizeof r);
                pos += sizeof r;
                uint64_t byte_off = r.sector * SECTOR_SIZE;
                uint64_t byte_len = (uint64_t)r.num_sectors * SECTOR_SIZE;
                if (!zero_backend_range(byte_off, byte_len)) {
                    status = 1;
                    break;
                }
            }
            if (status != 0) {
                break;
            }
        }
    } else if (hdr.type == VIRTIO_BLK_T_FLUSH || hdr.type == VIRTIO_BLK_T_GET_ID) {
        if (hdr.type == VIRTIO_BLK_T_FLUSH && host_blk_fd >= 0) {
            (void)fsync(host_blk_fd);
        }
        status = 0;
    } else {
        status = 2;
    }

    struct vring_desc *sd = &v->desc[chain[n - 1]];
    uint8_t status_byte = (uint8_t)status;
    if (status != 0) {
        fprintf(stderr,
                "[murus-service] %s blk status=%u type=%u sector=%llu desc=0x%llx len=%u why=%s off=%llu dlen=%u\n",
                dev->name, status, hdr.type, (unsigned long long)hdr.sector,
                (unsigned long long)v->desc[chain[0]].addr, v->desc[chain[0]].len,
                why, (unsigned long long)why_off, why_len);
    }
    if (sd->len < 1 || !peer_copy_to(dev, sd->addr, &status_byte, 1)) {
        return;
    }
    complete(dev, q, v, head, used_len + 1);
}

static bool poll_blk(struct device_state *dev) {
    struct queue_view v;
    struct queue_state *q = &dev->q[0];
    if (!queue_refresh(dev, 0, &v)) {
        return false;
    }
    __sync_synchronize();
    uint16_t avail_idx = v.avail->idx;
    bool did = false;
    while (q->last_avail != avail_idx) {
        uint16_t head = v.avail->ring[q->last_avail % q->qnum];
        q->last_avail++;
        process_blk(dev, q, &v, head);
        did = true;
    }
    return did;
}

/* ---- virtio-net ------------------------------------------------------- */

static uint16_t csum_be(const uint8_t *p, size_t len) {
    uint32_t sum = 0;
    while (len > 1) {
        sum += ((uint16_t)p[0] << 8) | p[1];
        p += 2;
        len -= 2;
    }
    if (len) {
        sum += (uint16_t)p[0] << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xffffu) + (sum >> 16);
    }
    return (uint16_t)~sum;
}

static bool net_reply_arp(struct device_state *dev, const struct eth_hdr *eth, size_t frame_len) {
    if (frame_len < sizeof *eth + sizeof(struct arp_hdr)) {
        return false;
    }
    const struct arp_hdr *arp = (const struct arp_hdr *)(eth + 1);
    if (ntohs(arp->htype) != 1 || ntohs(arp->ptype) != 0x0800 ||
        arp->hlen != 6 || arp->plen != 4 || ntohs(arp->oper) != 1 ||
        memcmp(arp->tpa, host_ip, 4) != 0) {
        return false;
    }
    memset(reply_buf, 0, VIRTIO_NET_HDR_LEN);
    struct eth_hdr *out_eth = (struct eth_hdr *)(reply_buf + VIRTIO_NET_HDR_LEN);
    memcpy(out_eth->dst, arp->sha, 6);
    memcpy(out_eth->src, host_mac, 6);
    out_eth->type = htons(0x0806);
    struct arp_hdr *out = (struct arp_hdr *)(out_eth + 1);
    out->htype = htons(1);
    out->ptype = htons(0x0800);
    out->hlen = 6;
    out->plen = 4;
    out->oper = htons(2);
    memcpy(out->sha, host_mac, 6);
    memcpy(out->spa, host_ip, 4);
    memcpy(out->tha, arp->sha, 6);
    memcpy(out->tpa, arp->spa, 4);
    return rx_send(dev, 0, reply_buf,
                   VIRTIO_NET_HDR_LEN + sizeof *out_eth + sizeof *out);
}

static bool net_reply_icmp(struct device_state *dev, const struct eth_hdr *eth, size_t frame_len) {
    if (frame_len < sizeof *eth + sizeof(struct ip_hdr)) {
        return false;
    }
    const struct ip_hdr *ip = (const struct ip_hdr *)(eth + 1);
    if ((ip->ihl_version >> 4) != 4) {
        return false;
    }
    size_t ihl = (size_t)(ip->ihl_version & 0x0fu) * 4;
    if (ihl < sizeof *ip) {
        return false;
    }
    size_t ip_len = ntohs(ip->tot_len);
    if (ip_len < ihl + sizeof(struct icmp_hdr) ||
        sizeof *eth + ip_len > frame_len) {
        return false;
    }
    if (ip->protocol != 1 || memcmp(&ip->daddr, host_ip, 4) != 0 ||
        (ntohs(ip->frag_off) & 0x1fffu) != 0) {
        return false;
    }
    const struct icmp_hdr *icmp = (const struct icmp_hdr *)((const uint8_t *)ip + ihl);
    if (icmp->type != 8 || icmp->code != 0) {
        return false;
    }
    if (VIRTIO_NET_HDR_LEN + sizeof *eth + ip_len > GATHER_SIZE) {
        return false;
    }
    memset(reply_buf, 0, VIRTIO_NET_HDR_LEN);
    struct eth_hdr *out_eth = (struct eth_hdr *)(reply_buf + VIRTIO_NET_HDR_LEN);
    memcpy(out_eth->dst, eth->src, 6);
    memcpy(out_eth->src, host_mac, 6);
    out_eth->type = htons(0x0800);
    uint8_t *out_ip = (uint8_t *)(out_eth + 1);
    memcpy(out_ip, ip, ip_len);
    struct ip_hdr *out = (struct ip_hdr *)out_ip;
    uint32_t tmp = out->saddr;
    out->saddr = out->daddr;
    out->daddr = tmp;
    out->check = 0;
    out->check = htons(csum_be(out_ip, ihl));
    struct icmp_hdr *out_icmp = (struct icmp_hdr *)(out_ip + ihl);
    out_icmp->type = 0;
    out_icmp->code = 0;
    out_icmp->check = 0;
    out_icmp->check = htons(csum_be((const uint8_t *)out_icmp, ip_len - ihl));
    return rx_send(dev, 0, reply_buf, VIRTIO_NET_HDR_LEN + sizeof *out_eth + ip_len);
}

static void process_net_tx(struct device_state *dev, struct queue_state *q,
                           struct queue_view *v, uint16_t head) {
    uint16_t chain[MAX_CHAIN];
    size_t n = desc_chain(v->desc, q->qnum, head, chain, MAX_CHAIN);
    if (n == 0) {
        return;
    }
    size_t total = 0;
    crash_step = "net_tx";
    if (gather_chain(dev, v, chain, n, gather_buf, sizeof gather_buf, &total) &&
        total >= VIRTIO_NET_HDR_LEN + sizeof(struct eth_hdr)) {
        const struct eth_hdr *eth =
            (const struct eth_hdr *)(gather_buf + VIRTIO_NET_HDR_LEN);
        size_t frame_len = total - VIRTIO_NET_HDR_LEN;
        uint16_t type = ntohs(eth->type);
        crash_step = "net_reply";
        if (host_net_fd >= 0) {
            (void)send(host_net_fd, gather_buf + VIRTIO_NET_HDR_LEN, frame_len, 0);
            complete(dev, q, v, head, 0);
            return;
        }
        if (type == 0x0806) {
            (void)net_reply_arp(dev, eth, frame_len);
        } else if (type == 0x0800) {
            (void)net_reply_icmp(dev, eth, frame_len);
        }
    }
    complete(dev, q, v, head, 0);
}

static void process_net_ctrl(struct device_state *dev, struct queue_state *q,
                             struct queue_view *v, uint16_t head) {
    uint16_t chain[MAX_CHAIN];
    size_t n = desc_chain(v->desc, q->qnum, head, chain, MAX_CHAIN);
    if (n < 2) {
        return;
    }
    size_t total = 0;
    if (!gather_chain(dev, v, chain, n, gather_buf, sizeof gather_buf, &total) || total < 2) {
        return;
    }
    uint8_t *status = gather_buf; /* not used for status; send via last desc */
    struct vring_desc *sd = &v->desc[chain[n - 1]];
    uint8_t result = 0;
    uint8_t class = gather_buf[0];
    uint8_t cmd = gather_buf[1];
    if (class == 1 && cmd == 1 && total >= 8) {
        /* VIRTIO_NET_CTRL_MAC / VIRTIO_NET_CTRL_MAC_ADDR_SET */
        for (int i = 0; i < 6; i++) {
            host_mac[i] = gather_buf[2 + i];
        }
    }
    (void)status;
    if (sd->len >= 1) {
        (void)peer_copy_to(dev, sd->addr, &result, 1);
    }
    complete(dev, q, v, head, 1);
}

static bool poll_net(struct device_state *dev) {
    struct queue_view rx_v;
    crash_step = "poll_net";
    struct queue_view tx_v;
    struct queue_state *tx_q = &dev->q[1];
    /* Keep the receive queue initialized/tracked even before the first reply. */
    (void)queue_refresh(dev, 0, &rx_v);
    if (!queue_refresh(dev, 1, &tx_v)) {
        return false;
    }
    __sync_synchronize();
    uint16_t avail_idx = tx_v.avail->idx;
    bool did = false;
    while (tx_q->last_avail != avail_idx) {
        uint16_t head = tx_v.avail->ring[tx_q->last_avail % tx_q->qnum];
        tx_q->last_avail++;
        process_net_tx(dev, tx_q, &tx_v, head);
        did = true;
    }
    if (host_net_fd >= 0) {
        for (;;) {
            ssize_t n = recv(host_net_fd, host_net_rx + VIRTIO_NET_HDR_LEN,
                             sizeof host_net_rx - VIRTIO_NET_HDR_LEN, MSG_DONTWAIT);
            if (n <= 0) {
                break;
            }
            memset(host_net_rx, 0, VIRTIO_NET_HDR_LEN);
            (void)rx_send(dev, 0, host_net_rx,
                          (size_t)n + VIRTIO_NET_HDR_LEN);
            did = true;
        }
    }
    struct queue_view ctrl_v;
    if (queue_refresh(dev, 2, &ctrl_v)) {
        struct queue_state *ctrl_q = &dev->q[2];
        __sync_synchronize();
        uint16_t avail_idx = ctrl_v.avail->idx;
        while (ctrl_q->last_avail != avail_idx) {
            uint16_t head = ctrl_v.avail->ring[ctrl_q->last_avail % ctrl_q->qnum];
            ctrl_q->last_avail++;
            process_net_ctrl(dev, ctrl_q, &ctrl_v, head);
            did = true;
        }
    }
    return did;
}

/* ---- virtio-vsock ----------------------------------------------------- */

static bool vsock_send(struct device_state *dev, const struct virtio_vsock_hdr *req,
                       uint16_t op, const uint8_t *payload, uint32_t payload_len) {
    if ((size_t)payload_len > sizeof reply_buf - sizeof(struct virtio_vsock_hdr)) {
        return false;
    }
    struct virtio_vsock_hdr *h = (struct virtio_vsock_hdr *)reply_buf;
    h->src_cid = VSOCK_CID_HOST;
    h->dst_cid = req->src_cid;
    h->src_port = req->dst_port;
    h->dst_port = req->src_port;
    h->len = payload_len;
    h->type = req->type;
    h->op = op;
    h->flags = 0;
    h->buf_alloc = VSOCK_BUF_ALLOC;
    /* fwd_cnt is per connection.  A RESPONSE starts a fresh receive window;
     * otherwise a previous connection's consumed bytes would be acknowledged
     * against the new socket's zero tx_cnt and underflow the guest's credit
     * calculation. */
    h->fwd_cnt = op == VIRTIO_VSOCK_OP_RESPONSE ? 0u : host_fwd_cnt;
    if (payload_len) {
        memcpy(reply_buf + sizeof(struct virtio_vsock_hdr), payload, payload_len);
    }
    bool sent = rx_send(dev, 0, reply_buf,
                        sizeof(struct virtio_vsock_hdr) + payload_len);
    return sent;
}

static void process_vsock_tx(struct device_state *dev, struct queue_state *q,
                             struct queue_view *v, uint16_t head) {
    uint16_t chain[MAX_CHAIN];
    size_t n = desc_chain(v->desc, q->qnum, head, chain, MAX_CHAIN);
    if (n == 0) {
        return;
    }
    size_t total = 0;
    crash_step = "vsock_tx";
    if (gather_chain(dev, v, chain, n, gather_buf, sizeof gather_buf, &total) &&
        total >= sizeof(struct virtio_vsock_hdr)) {
        const struct virtio_vsock_hdr *h =
            (const struct virtio_vsock_hdr *)gather_buf;
        uint32_t payload_len = h->len;
        bool echo_port = h->dst_port == VSOCK_PORT_ECHO;
        bool halt_port = sa004_test_halt && h->dst_port == VSOCK_PORT_TEST_HALT;
        if (payload_len <= total - sizeof *h && h->type == VIRTIO_VSOCK_TYPE_STREAM &&
            h->dst_cid == VSOCK_CID_HOST && (echo_port || halt_port)) {
            const uint8_t *payload = gather_buf + sizeof *h;
            if (halt_port && h->op != VIRTIO_VSOCK_OP_REQUEST &&
                h->op != VIRTIO_VSOCK_OP_SHUTDOWN &&
                h->op != VIRTIO_VSOCK_OP_CREDIT_REQUEST &&
                h->op != VIRTIO_VSOCK_OP_CREDIT_UPDATE &&
                !(h->op == VIRTIO_VSOCK_OP_RW && payload_len == 4 &&
                  memcmp(payload, "halt", 4) == 0)) {
                (void)vsock_send(dev, h, VIRTIO_VSOCK_OP_RST, NULL, 0);
                complete(dev, q, v, head, 0);
                return;
            }
            switch (h->op) {
                case VIRTIO_VSOCK_OP_REQUEST:
                    (void)vsock_send(dev, h, VIRTIO_VSOCK_OP_RESPONSE, NULL, 0);
                    break;
                case VIRTIO_VSOCK_OP_RW:
                    if (halt_port) {
                        sa004_halt_requested = true;
                        (void)vsock_send(dev, h, VIRTIO_VSOCK_OP_RW, payload, payload_len);
                        break;
                    }
                    host_fwd_cnt += payload_len;
                    if (host_vsock_fd >= 0 && payload_len <= 2048) {
                        ssize_t wn = write(host_vsock_fd, payload, payload_len);
                        struct pollfd pfd;
                        pfd.fd = host_vsock_fd;
                        pfd.events = POLLIN;
                        pfd.revents = 0;
                        uint8_t echo[2048];
                        size_t got = 0;
                        /* QEMU TCG + host chardev echo can take longer than
                         * 2s under load; leave headroom for CI. */
                        if (wn == (ssize_t)payload_len &&
                            poll(&pfd, 1, 5000) > 0) {
                            while (got < payload_len) {
                                ssize_t rn = read(host_vsock_fd, echo + got,
                                                  payload_len - got);
                                if (rn <= 0) {
                                    break;
                                }
                                got += (size_t)rn;
                            }
                        }
                        if (got == payload_len) {
                            (void)vsock_send(dev, h, VIRTIO_VSOCK_OP_RW,
                                             echo, payload_len);
                        } else {
                            (void)vsock_send(dev, h, VIRTIO_VSOCK_OP_RST,
                                             NULL, 0);
                        }
                    } else {
                        (void)vsock_send(dev, h, VIRTIO_VSOCK_OP_RW,
                                         payload, payload_len);
                    }
                    break;
                case VIRTIO_VSOCK_OP_CREDIT_REQUEST:
                    (void)vsock_send(dev, h, VIRTIO_VSOCK_OP_CREDIT_UPDATE, NULL, 0);
                    break;
                case VIRTIO_VSOCK_OP_SHUTDOWN:
                    (void)vsock_send(dev, h, VIRTIO_VSOCK_OP_RST, NULL, 0);
                    break;
                default:
                    break;
            }
        }
    }
    complete(dev, q, v, head, 0);
}

static bool poll_vsock(struct device_state *dev) {
    struct queue_view event_v;
    crash_step = "poll_vsock";
    struct queue_view tx_v;
    struct queue_state *tx_q = &dev->q[1];
    /*
     * Queue 2 is the guest-to-host event ring. It only carries device
     * notifications; this backend has none to send, so the buffers remain
     * posted. Refreshing it validates the selected-queue view without consuming it.
     */
    (void)queue_refresh(dev, 2, &event_v);
    (void)queue_refresh(dev, 0, &event_v);
    if (!queue_refresh(dev, 1, &tx_v)) {
        return false;
    }
    __sync_synchronize();
    uint16_t avail_idx = tx_v.avail->idx;
    bool did = false;
    while (tx_q->last_avail != avail_idx) {
        uint16_t head = tx_v.avail->ring[tx_q->last_avail % tx_q->qnum];
        tx_q->last_avail++;
        process_vsock_tx(dev, tx_q, &tx_v, head);
        did = true;
    }
    return did;
}

int main(void) {
    install_crash_handlers();
    setvbuf(stderr, NULL, _IONBF, 0);
    fprintf(stderr, "[murus-service] starting\n");
    parse_cmdline();
    map_regions();
    host_backend_init();
    load_ramdisk();
    if (sa004_test_halt) {
        fprintf(stderr,
                "[murus-service] test halt control ready on vsock port %u\n",
                VSOCK_PORT_TEST_HALT);
    }
    for (;;) {
        if (sa004_halt_requested) {
            fprintf(stderr,
                    "[murus-service] isolation-2 halt requested via vsock port %u\n",
                    VSOCK_PORT_TEST_HALT);
            sync();
            if (reboot(RB_POWER_OFF) != 0) {
                fprintf(stderr, "[murus-service] poweroff failed: %s\n",
                        strerror(errno));
            }
            for (;;) {
                pause();
            }
        }
        bool did = false;
        for (unsigned i = 0; i < DEV_COUNT; i++) {
            did |= service_mailbox(&devices[i]);
        }
        crash_step = "poll_blk";
        if (devices[DEV_BLK].regs) {
            did |= poll_blk(&devices[DEV_BLK]);
        }
        if (devices[DEV_NET].regs) {
            did |= poll_net(&devices[DEV_NET]);
        }
        crash_step = "poll_vsock";
        if (devices[DEV_VSOCK].regs) {
            did |= poll_vsock(&devices[DEV_VSOCK]);
        }
        if (!did) {
            crash_step = "idle";
            usleep(200);
        }
    }
    return 0;
}
