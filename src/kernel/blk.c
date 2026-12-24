/* ============================================================
 * blk.c - 块设备后端选择
 * ------------------------------------------------------------
 * 顺序：xHCI(USB3) -> EHCI(USB2) -> NVMe -> AHCI(SATA) -> ATA PIO。
 * 选择在初始化时确定一次：U 盘在系统运行期间不会被替换，
 * 固定后端可以避免每次读写都做探测。
 *
 * 选择标准不是"谁能初始化成功"，而是"谁的盘上真的有本系统"。
 * 这条规则是实机踩出来的：
 *   U 盘插在 USB 口，主板另有一块 SATA 系统盘。只要 USB 后端初始
 *   化失败（Legacy BIOS 没把 xHCI 交出来、EHCI 端口路由被固件占着），
 *   选择就落到 AHCI，读到的是那块系统盘的 LBA6144 —— 与本系统毫无
 *   关系。症状不是"读盘失败"报错，而是"内核起来了、SlyzFS 挂载失败"，
 *   模块头校验不过，文件系统驱动永远起不来。
 * 因此每个可用后端都要做一次内容确认：读 LBA6144 的 .slys 头，
 * 前 8 字节必须是 "SLYSDRV\0"。都没匹配时退回第一个可用后端——
 * 系统仍然要能跑（哪怕文件系统挂不上），不能让选择逻辑本身变成
 * 新的启动失败点。
 * ============================================================ */

#include "blk.h"
#include "usb_msc.h"
#include "ehci_msc.h"
#include "nvme.h"
#include "ahci.h"
#include "ata.h"

#define BLK_ATA   0
#define BLK_XHCI  1
#define BLK_EHCI  2
#define BLK_AHCI  3
#define BLK_NVME  4
#define BLK_BACKENDS 5

/* 引导盘签名位置：SlyzFS 模块（slyzfs2.slys）的原始扇区。
 * 与 slyzfs2_bridge.c 的 SLYZFS_MODULE_LBA 必须一致。 */
#define BLK_SIG_LBA 6144u

static int g_initialized;
static int g_backend;
static int g_boot_sig_ok;      /* 1 = 选中后端上验证到本系统模块 */
static uint8_t g_probe_mask;   /* bit(id) = 该后端探测到可用设备 */

/* 后端 id -> 初始化。返回 1 表示该后端上有可用设备。 */
static int blk_backend_init(int id) {
    switch (id) {
    case BLK_XHCI: return usb_msc_init() && usb_msc_present();
    case BLK_EHCI: return ehci_msc_init() && ehci_msc_present();
    case BLK_NVME: return nvme_init() && nvme_present();
    case BLK_AHCI: return ahci_init() && ahci_present();
    default:       return ata_disk_present();
    }
}

/* 校验当前 g_backend 指向的盘是不是引导盘。
 * 只读 1 个扇区，失败按"不是"处理：探测阶段的任何异常都不该
 * 让启动停在半路。 */
static int blk_sig_present(void) {
    static const uint8_t want[8] = { 'S', 'L', 'Y', 'S', 'D', 'R', 'V', 0 };
    uint8_t sec[512];

    if (!blk_read(BLK_SIG_LBA, sec)) return 0;
    for (int i = 0; i < 8; i++) {
        if (sec[i] != want[i]) return 0;
    }
    return 1;
}

void blk_init(void) {
    static const int order[BLK_BACKENDS] = {
        BLK_XHCI, BLK_EHCI, BLK_NVME, BLK_AHCI, BLK_ATA
    };
    int first_ok = -1;
    int chosen = -1;

    if (g_initialized) {
        return;
    }
    g_initialized = 1;

    g_probe_mask = 0;
    g_boot_sig_ok = 0;

    for (int i = 0; i < BLK_BACKENDS; i++) {
        int id = order[i];
        if (!blk_backend_init(id)) {
            continue;
        }
        g_probe_mask |= (uint8_t)(1u << id);
        g_backend = id;
        if (blk_sig_present()) {
            chosen = id;
            g_boot_sig_ok = 1;
            break;
        }
        if (first_ok < 0) first_ok = id;
    }

    if (chosen < 0) {
        chosen = (first_ok >= 0) ? first_ok : BLK_ATA;
    }
    g_backend = chosen;

    /* ACPI 已完成控制器/设备枚举与 D0 上电，这里再打开 ATA 写缓存：
     * 顺序写走缓存、提交点显式 flush，兼顾机械盘性能与掉电一致性。 */
    if (g_backend == BLK_ATA) {
        ata_enable_write_cache();
    }
}

int blk_boot_sig_ok(void) {
    if (!g_initialized) blk_init();
    return g_boot_sig_ok;
}

uint8_t blk_probe_mask(void) {
    if (!g_initialized) blk_init();
    return g_probe_mask;
}

int blk_try_usb(void) {
    if (g_initialized) {
        return 1;
    }
    if (usb_msc_init() && usb_msc_present()) {
        g_backend = BLK_XHCI;
        g_initialized = 1;
        return 1;
    }
    if (ehci_msc_init() && ehci_msc_present()) {
        g_backend = BLK_EHCI;
        g_initialized = 1;
        return 1;
    }
    return 0;
}

int blk_present(void) {
    if (!g_initialized) {
        blk_init();
    }
    if (g_backend == BLK_XHCI || g_backend == BLK_EHCI ||
        g_backend == BLK_AHCI || g_backend == BLK_NVME) {
        return 1;
    }
    return ata_disk_present();
}

int blk_read(uint32_t lba, uint8_t *buf) {
    if (!g_initialized) {
        blk_init();
    }
    if (g_backend == BLK_XHCI) {
        return usb_msc_read(lba, buf);
    }
    if (g_backend == BLK_EHCI) {
        return ehci_msc_read(lba, buf);
    }
    if (g_backend == BLK_AHCI) {
        return ahci_read(lba, buf);
    }
    if (g_backend == BLK_NVME) {
        return nvme_read(lba, buf);
    }
    return ata_read_sector(lba, buf);
}

int blk_read_multi(uint32_t lba, uint32_t count, uint8_t *buf) {
    if (!g_initialized) {
        blk_init();
    }
    if (count == 0) return 1;

    /* 各后端都提供批量接口：ATA 走总线主控 DMA，USB 走多扇区
     * READ(10)/WRITE(10)。批量失败或不支持时再逐扇区回退。 */
    if (count > 1) {
        if (g_backend == BLK_ATA && ata_read_multi(lba, count, buf)) return 1;
        if (g_backend == BLK_XHCI && usb_msc_read_multi(lba, count, buf)) return 1;
        if (g_backend == BLK_EHCI && ehci_msc_read_multi(lba, count, buf)) return 1;
    }

    for (uint32_t i = 0; i < count; i++) {
        if (!blk_read(lba + i, buf + i * 512u)) return 0;
    }
    return 1;
}

int blk_write(uint32_t lba, const uint8_t *buf) {
    if (!g_initialized) {
        blk_init();
    }
    if (g_backend == BLK_XHCI) {
        return usb_msc_write(lba, buf);
    }
    if (g_backend == BLK_EHCI) {
        return ehci_msc_write(lba, buf);
    }
    if (g_backend == BLK_AHCI) {
        return ahci_write(lba, buf);
    }
    if (g_backend == BLK_NVME) {
        return nvme_write(lba, buf);
    }
    return ata_write_sector(lba, buf);
}

int blk_write_multi(uint32_t lba, uint32_t count, const uint8_t *buf) {
    if (!g_initialized) {
        blk_init();
    }
    if (count == 0) return 1;

    if (count > 1) {
        if (g_backend == BLK_ATA && ata_write_multi(lba, count, buf)) return 1;
        if (g_backend == BLK_XHCI && usb_msc_write_multi(lba, count, buf)) return 1;
        if (g_backend == BLK_EHCI && ehci_msc_write_multi(lba, count, buf)) return 1;
    }

    for (uint32_t i = 0; i < count; i++) {
        if (!blk_write(lba + i, buf + i * 512u)) return 0;
    }
    return 1;
}

int blk_flush(void) {
    if (!g_initialized) {
        blk_init();
    }
    if (g_backend == BLK_XHCI) {
        return usb_msc_flush();
    }
    if (g_backend == BLK_EHCI) {
        return ehci_msc_flush();
    }
    if (g_backend == BLK_AHCI) {
        return ahci_flush();
    }
    if (g_backend == BLK_NVME) {
        return nvme_flush();
    }
    return ata_flush();
}

uint32_t blk_total_sectors(void) {    if (!g_initialized) {
        blk_init();
    }
    if (g_backend == BLK_XHCI) {
        return usb_msc_total_sectors();
    }
    if (g_backend == BLK_EHCI) {
        return ehci_msc_total_sectors();
    }
    if (g_backend == BLK_AHCI) {
        return ahci_total_sectors();
    }
    if (g_backend == BLK_NVME) {
        return nvme_total_sectors();
    }
    return ata_total_sectors();
}

void blk_stats(uint32_t *reads, uint32_t *writes) {
    if (!g_initialized) {
        blk_init();
    }
    if (g_backend == BLK_XHCI) {
        usb_msc_stats(reads, writes);
    } else if (g_backend == BLK_EHCI) {
        ehci_msc_stats(reads, writes);
    } else if (g_backend == BLK_AHCI) {
        ahci_stats(reads, writes);
    } else if (g_backend == BLK_NVME) {
        nvme_stats(reads, writes);
    } else {
        ata_stats(reads, writes);
    }
}

const char *blk_backend(void) {
    if (!g_initialized) {
        blk_init();
    }
    if (g_backend == BLK_XHCI) {
        return "USB3(xHCI/MSC)";
    }
    if (g_backend == BLK_EHCI) {
        return "USB2(EHCI/MSC)";
    }
    if (g_backend == BLK_AHCI) {
        return "SATA(AHCI)";
    }
    if (g_backend == BLK_NVME) {
        return "NVMe(PCIe)";
    }
    return "ATA PIO";
}
