// SPDX-FileCopyrightText: 2026 Murus contributors
// SPDX-License-Identifier: Apache-2.0
/*
 * Murus M3 service VM backend.
 *
 * The service VM is a Linux guest. This daemon maps the virtio-mmio register
 * page (read-only in stage 2, so guest writes trap to EL2) and the peer ADAS
 * VM's RAM (mapped read-write by the hypervisor) through /dev/mem. It serves
 * virtio-blk requests from an in-memory 64 MiB RAM disk loaded from
 * /rootfs.ext2. Device feature negotiation and queue setup are handled by the
 * guest driver directly on the backing register page; this process only
 * consumes the virtqueue and completes requests.
 *
 * The register page's InterruptStatus write is applied by EL2 and forwarded
 * to the owning VM as its configured IRQ, across vCPUs.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define PAGE_SIZE 4096u
#define RAMDISK_SIZE (64u * 1024u * 1024u)
#define SECTOR_SIZE 512u

#define REG_QUEUE_SEL       0x030u
#define REG_QUEUE_NUM       0x038u
#define REG_QUEUE_READY     0x044u
#define REG_INTERRUPT_STATUS 0x060u
#define REG_STATUS          0x070u
#define REG_QUEUE_DESC_LOW  0x080u
#define REG_QUEUE_DESC_HIGH 0x084u
#define REG_QUEUE_DRIVER_LOW 0x090u
#define REG_QUEUE_DRIVER_HIGH 0x094u
#define REG_QUEUE_DEVICE_LOW 0x0A0u
#define REG_QUEUE_DEVICE_HIGH 0x0A4u

#define VIRTQ_DESC_F_NEXT  1u
#define VIRTQ_DESC_F_WRITE 2u

#define VIRTIO_BLK_T_IN    0u
#define VIRTIO_BLK_T_OUT   1u
#define VIRTIO_BLK_T_FLUSH 4u
#define VIRTIO_BLK_T_GET_ID 8u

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

static volatile uint8_t *regs;
static uint8_t *peer;
static uint64_t peer_base;
static uint64_t peer_size;
static uint8_t *ramdisk;
static uint64_t last_avail;

static inline uint32_t rd32(uint32_t off) {
    uint32_t v;
    memcpy(&v, (const void *)(regs + off), sizeof v);
    return v;
}

static inline uint64_t rd64(uint32_t off) {
    uint64_t v;
    memcpy(&v, (const void *)(regs + off), sizeof v);
    return v;
}

static inline void wr32(uint32_t off, uint32_t v) {
    memcpy((void *)(regs + off), &v, sizeof v);
    __sync_synchronize();
}

static void *peer_ptr(uint64_t phys, uint64_t len) {
    if (phys < peer_base || len > peer_size || phys - peer_base > peer_size - len) {
        return NULL;
    }
    return peer + (phys - peer_base);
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
    uint64_t reg_base = 0x0b000000ull;
    peer_base = 0x51000000ull;
    peer_size = 0x10000000ull;
    char *cmdline = read_text("/proc/cmdline");
    if (cmdline) {
        char *save = NULL;
        for (char *tok = strtok_r(cmdline, " \t\r\n", &save); tok; tok = strtok_r(NULL, " \t\r\n", &save)) {
            if (strncmp(tok, "murus.virtio=", 13) == 0) {
                unsigned long long v = strtoull(tok + 13, NULL, 0);
                if (v) reg_base = v;
            } else if (strncmp(tok, "murus.peer_ram=", 15) == 0) {
                unsigned long long b = 0, s = 0;
                if (sscanf(tok + 15, "%llx:%llx", &b, &s) == 2 && b && s) {
                    peer_base = b;
                    peer_size = s;
                }
            }
        }
        free(cmdline);
    }
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) {
        fprintf(stderr, "[murus-service] open /dev/mem: %s\n", strerror(errno));
        _exit(1);
    }
    size_t reg_len = PAGE_SIZE;
    void *r = mmap(NULL, reg_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)reg_base);
    if (r == MAP_FAILED) {
        fprintf(stderr, "[murus-service] mmap regs 0x%llx: %s\n", (unsigned long long)reg_base, strerror(errno));
        _exit(1);
    }
    regs = r;
    void *p = mmap(NULL, (size_t)peer_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)peer_base);
    if (p == MAP_FAILED) {
        fprintf(stderr, "[murus-service] mmap peer 0x%llx: %s\n", (unsigned long long)peer_base, strerror(errno));
        _exit(1);
    }
    peer = p;
    close(fd);
    fprintf(stderr, "[murus-service] regs=0x%llx peer=0x%llx:%llu\n",
            (unsigned long long)reg_base, (unsigned long long)peer_base,
            (unsigned long long)peer_size);
}

static void load_ramdisk(void) {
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

static uint64_t desc_chain(struct vring_desc *table, uint16_t qnum, uint16_t head,
                           uint16_t *out, size_t max_out) {
    size_t n = 0;
    uint16_t id = head;
    while (n < max_out) {
        if (id >= qnum) return 0;
        out[n++] = id;
        if (!(table[id].flags & VIRTQ_DESC_F_NEXT)) break;
        id = table[id].next;
    }
    return n;
}

static void complete(struct vring_used *used, uint16_t head, uint32_t len,
                     uint16_t qnum) {
    __sync_synchronize();
    uint16_t idx = used->idx;
    used->ring[idx % qnum].id = head;
    used->ring[idx % qnum].len = len;
    __sync_synchronize();
    used->idx = (uint16_t)(idx + 1);
    __sync_synchronize();
    wr32(REG_INTERRUPT_STATUS, rd32(REG_INTERRUPT_STATUS) | 1u);
}

static void process_request(struct vring_desc *desc, struct vring_used *used,
                            uint16_t qnum, uint16_t head) {
    uint16_t chain[32];
    uint64_t n = desc_chain(desc, qnum, head, chain, 32);
    if (n < 2) return;
    struct blk_req_hdr hdr;
    void *hp = peer_ptr(desc[chain[0]].addr, sizeof hdr);
    if (!hp || desc[chain[0]].len < sizeof hdr) return;
    memcpy(&hdr, hp, sizeof hdr);
    uint32_t status = 0;
    uint32_t used_len = 0;
    uint64_t sector = hdr.sector;
    uint64_t off = 0;

    if (hdr.type == VIRTIO_BLK_T_IN || hdr.type == VIRTIO_BLK_T_OUT) {
        for (uint64_t i = 1; i + 1 < n; i++) {
            struct vring_desc *d = &desc[chain[i]];
            if (d->len == 0) continue;
            uint64_t byte_off = sector * SECTOR_SIZE + off;
            if (byte_off > RAMDISK_SIZE || d->len > RAMDISK_SIZE - byte_off) {
                status = 1;
                break;
            }
            void *gp = peer_ptr(d->addr, d->len);
            if (!gp) {
                status = 1;
                break;
            }
            if (hdr.type == VIRTIO_BLK_T_IN) {
                if (!(d->flags & VIRTQ_DESC_F_WRITE)) {
                    status = 1;
                    break;
                }
                memcpy(gp, ramdisk + byte_off, d->len);
                used_len += d->len;
            } else {
                if (d->flags & VIRTQ_DESC_F_WRITE) {
                    status = 1;
                    break;
                }
                memcpy(ramdisk + byte_off, gp, d->len);
            }
            off += d->len;
        }
    } else if (hdr.type == VIRTIO_BLK_T_FLUSH || hdr.type == VIRTIO_BLK_T_GET_ID) {
        status = 0;
    } else {
        status = 2;
    }

    struct vring_desc *sd = &desc[chain[n - 1]];
    void *sp = peer_ptr(sd->addr, sd->len < 1 ? 1 : sd->len);
    if (!sp || sd->len < 1) return;
    *(uint8_t *)sp = (uint8_t)status;
    __sync_synchronize();
    complete(used, head, used_len + 1, qnum);
}

static void serve(void) {
    uint16_t qnum = 0;
    uint64_t desc_pa = 0, avail_pa = 0, used_pa = 0;
    int have_queue = 0;
    for (;;) {
        if ((regs[REG_STATUS] & 1u) == 0 || (regs[REG_QUEUE_READY] & 1u) == 0) {
            if (have_queue) {
                fprintf(stderr, "[murus-service] queue reset\n");
            }
            last_avail = 0;
            have_queue = 0;
            usleep(1000);
            continue;
        }
        if (!have_queue) {
            qnum = (uint16_t)(rd32(REG_QUEUE_NUM) & 0xffffu);
            desc_pa = rd64(REG_QUEUE_DESC_LOW);
            avail_pa = rd64(REG_QUEUE_DRIVER_LOW);
            used_pa = rd64(REG_QUEUE_DEVICE_LOW);
            if (qnum == 0 || qnum > 1024 || !desc_pa || !avail_pa || !used_pa) {
                usleep(1000);
                continue;
            }
            have_queue = 1;
            last_avail = 0;
            fprintf(stderr, "[murus-service] queue ready num=%u desc=0x%llx avail=0x%llx used=0x%llx\n",
                    qnum, (unsigned long long)desc_pa,
                    (unsigned long long)avail_pa, (unsigned long long)used_pa);
        }
        struct vring_desc *desc = peer_ptr(desc_pa, (uint64_t)qnum * sizeof *desc);
        struct vring_avail *avail = peer_ptr(avail_pa, sizeof *avail + (uint64_t)qnum * 2);
        struct vring_used *used = peer_ptr(used_pa, sizeof *used + (uint64_t)qnum * 8);
        if (!desc || !avail || !used) {
            usleep(1000);
            continue;
        }
        uint16_t avail_idx = avail->idx;
        if (avail_idx == last_avail) {
            usleep(200);
            continue;
        }
        while (last_avail != avail_idx) {
            uint16_t head = avail->ring[last_avail % qnum];
            last_avail++;
            process_request(desc, used, qnum, head);
        }
    }
}

int main(void) {
    setvbuf(stderr, NULL, _IONBF, 0);
    fprintf(stderr, "[murus-service] starting\n");
    parse_cmdline();
    load_ramdisk();
    serve();
    return 0;
}
