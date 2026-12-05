/*
 * installer.c - SaylterOS UEFI 安装器（El Torito EFI 启动镜像）
 * ------------------------------------------------------------
 * 从安装 ISO 启动后：
 *   1. 用 Block I/O 找到光盘（2048B 块，只读）；
 *   2. 找到可写目标盘（512B 块，整盘，LogicalPartition = 0）；
 *   3. 把 ISO 内固定 LBA 的完整系统镜像逐块复制到目标盘；
 *   4. 清安装介质标记 LBA8190，写启动模式标记 LBA8191；
 *   5. 提示安装完成，用户重启即可从硬盘启动。
 *
 * 不依赖 ISO9660 文件系统驱动：payload 在 ISO 中的位置由构建工具
 * 固定（LBA 2048），与 BIOS 安装器完全一致。
 */

typedef unsigned char      UINT8;
typedef unsigned short     UINT16;
typedef unsigned int       UINT32;
typedef unsigned long long UINT64;
typedef UINT64             UINTN;
typedef long long          INT64;
typedef UINTN              EFI_STATUS;
typedef void              *EFI_HANDLE;

#define EFIAPI __attribute__((ms_abi))
#define EFI_SUCCESS 0ULL
#define EFI_ERROR(x) ((INT64)(x) < 0)

typedef struct {
    UINT32 Data1;
    UINT16 Data2;
    UINT16 Data3;
    UINT8  Data4[8];
} EFI_GUID;

typedef struct {
    UINT64 Signature;
    UINT32 Revision;
    UINT32 HeaderSize;
    UINT32 CRC32;
    UINT32 Reserved;
} EFI_TABLE_HEADER;

typedef struct {
    UINT32 MediaId;
    UINT8  RemovableMedia;
    UINT8  MediaPresent;
    UINT8  LogicalPartition;
    UINT8  ReadOnly;
    UINT8  WriteCached;
    UINT8  Pad[3];
    UINT32 BlockSize;
    UINT32 IoAlign;
    UINT64 LastBlock;
    UINT32 LowestAlignedLba;
    UINT32 LogicalBlocksPerPhysicalBlock;
    UINT32 OptimalTransferLengthGranularity;
} EFI_BLOCK_IO_MEDIA;

typedef struct {
    UINT64 Revision;
    EFI_BLOCK_IO_MEDIA *Media;
    EFI_STATUS (EFIAPI *Reset)(void *self, UINT8 extended);
    EFI_STATUS (EFIAPI *ReadBlocks)(void *self, UINT32 media, UINT64 lba,
                                    UINTN size, void *buf);
    EFI_STATUS (EFIAPI *WriteBlocks)(void *self, UINT32 media, UINT64 lba,
                                     UINTN size, void *buf);
    EFI_STATUS (EFIAPI *FlushBlocks)(void *self);
} EFI_BLOCK_IO_PROTOCOL;

typedef struct {
    EFI_TABLE_HEADER Hdr;

    EFI_STATUS (EFIAPI *RaiseTPL)(UINTN);
    void       (EFIAPI *RestoreTPL)(UINTN);
    EFI_STATUS (EFIAPI *AllocatePages)(UINT32, UINT32, UINTN, UINT64 *);
    EFI_STATUS (EFIAPI *FreePages)(UINT64, UINTN);
    EFI_STATUS (EFIAPI *GetMemoryMap)(UINTN *, void *, UINTN *, UINTN *, UINT32 *);
    EFI_STATUS (EFIAPI *AllocatePool)(UINT32, UINTN, void **);
    EFI_STATUS (EFIAPI *FreePool)(void *);
    EFI_STATUS (EFIAPI *CreateEvent)(UINT32, UINTN, void *, void *, void **);
    EFI_STATUS (EFIAPI *SetTimer)(void *, UINT64, UINT64);
    EFI_STATUS (EFIAPI *WaitForEvent)(UINTN, void **, UINTN *);
    EFI_STATUS (EFIAPI *SignalEvent)(void *);
    EFI_STATUS (EFIAPI *CloseEvent)(void *);
    EFI_STATUS (EFIAPI *CheckEvent)(void *);
    EFI_STATUS (EFIAPI *InstallProtocolInterface)(EFI_HANDLE *, EFI_GUID *, UINTN, void *);
    EFI_STATUS (EFIAPI *ReinstallProtocolInterface)(EFI_HANDLE, EFI_GUID *, void *, void *);
    EFI_STATUS (EFIAPI *UninstallProtocolInterface)(EFI_HANDLE, EFI_GUID *, void *);
    EFI_STATUS (EFIAPI *HandleProtocol)(EFI_HANDLE, EFI_GUID *, void **);
    void *Reserved;
    EFI_STATUS (EFIAPI *RegisterProtocolNotify)(EFI_GUID *, void *, void **);
    EFI_STATUS (EFIAPI *LocateHandle)(UINT32, EFI_GUID *, void *, UINTN *, EFI_HANDLE *);
    EFI_STATUS (EFIAPI *LocateDevicePath)(EFI_GUID *, EFI_HANDLE *, EFI_HANDLE *);
    EFI_STATUS (EFIAPI *InstallConfigurationTable)(EFI_GUID *, void *);
    EFI_STATUS (EFIAPI *LoadImage)(UINT32, EFI_HANDLE, void *, void *, UINTN, EFI_HANDLE *);
    EFI_STATUS (EFIAPI *StartImage)(EFI_HANDLE, UINTN *, UINT16 **);
    EFI_STATUS (EFIAPI *Exit)(EFI_HANDLE, EFI_STATUS, UINTN, UINT16 *);
    EFI_STATUS (EFIAPI *UnloadImage)(EFI_HANDLE);
    EFI_STATUS (EFIAPI *ExitBootServices)(EFI_HANDLE, UINTN);
    EFI_STATUS (EFIAPI *GetNextMonotonicCount)(UINT64 *);
    EFI_STATUS (EFIAPI *Stall)(UINTN);
    EFI_STATUS (EFIAPI *SetWatchdogTimer)(UINTN, UINT64, UINTN, UINT16 *);
    EFI_STATUS (EFIAPI *ConnectController)(EFI_HANDLE, EFI_HANDLE *, void *, UINT32);
    EFI_STATUS (EFIAPI *DisconnectController)(EFI_HANDLE, EFI_HANDLE, EFI_HANDLE);
    EFI_STATUS (EFIAPI *OpenProtocol)(EFI_HANDLE, EFI_GUID *, void **, EFI_HANDLE, EFI_HANDLE, UINT32);
    EFI_STATUS (EFIAPI *CloseProtocol)(EFI_HANDLE, EFI_GUID *, EFI_HANDLE, EFI_HANDLE);
    EFI_STATUS (EFIAPI *OpenProtocolInformation)(EFI_HANDLE, void ***, UINTN *);
    EFI_STATUS (EFIAPI *ProtocolsPerHandle)(EFI_HANDLE, EFI_GUID ***, UINTN *);
    EFI_STATUS (EFIAPI *LocateHandleBuffer)(UINT32, EFI_GUID *, void *, UINTN *, EFI_HANDLE **);
    EFI_STATUS (EFIAPI *LocateProtocol)(EFI_GUID *, void *, void **);
} EFI_BOOT_SERVICES;

typedef struct {
    EFI_TABLE_HEADER Hdr;
    UINT16 *FirmwareVendor;
    UINT32 FirmwareRevision;
    EFI_HANDLE ConsoleInHandle;
    void *ConIn;
    EFI_HANDLE ConsoleOutHandle;
    void *ConOut;
    EFI_HANDLE StandardErrorHandle;
    void *StdErr;
    void *RuntimeServices;
    EFI_BOOT_SERVICES *BootServices;
    UINTN NumberOfTableEntries;
    void *ConfigurationTable;
} EFI_SYSTEM_TABLE;

static EFI_SYSTEM_TABLE *g_st;

static const EFI_GUID block_io_guid =
    { 0x964E5B21, 0x6459, 0x11D2, { 0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B } };

/* ---- 与 mkiso.cpp 固定布局一致 ---- */
#define CD_PAYLOAD_LBA   2048ULL          /* 2048B 块 */
#define PAYLOAD_SECTORS  262144ULL        /* 512B 块（128MB） */
#define MEDIA_MARK_LBA   8190ULL
#define BOOT_MODE_LBA    8191ULL
#define CHUNK_BYTES      (1ULL << 20)

/* ---------------- 串口日志 ---------------- */
static inline void outb(UINT16 port, UINT8 v) {
    __asm__ volatile ("outb %0, %1" : : "a"(v), "Nd"(port));
}

static inline UINT8 inb(UINT16 port) {
    UINT8 v;
    __asm__ volatile ("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static void serial_init(void) {
    outb(0x3F8 + 1, 0x00);
    outb(0x3F8 + 3, 0x80);
    outb(0x3F8 + 0, 0x01);
    outb(0x3F8 + 1, 0x00);
    outb(0x3F8 + 3, 0x03);
    outb(0x3F8 + 2, 0xC7);
    outb(0x3F8 + 4, 0x0B);
}

static void serial_putc(char c) {
    for (int i = 0; i < 100000 && (inb(0x3F8 + 5) & 0x20) == 0; i++) { }
    outb(0x3F8, (UINT8)c);
}

static void serial_puts(const char *s) {
    while (*s) {
        if (*s == '\n') serial_putc('\r');
        serial_putc(*s++);
    }
}

static void serial_dec(UINT64 v) {
    char buf[24];
    int i = 0;
    if (v == 0) {
        serial_putc('0');
        return;
    }
    while (v > 0 && i < (int)sizeof(buf)) {
        buf[i++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (i > 0) serial_putc(buf[--i]);
}

static UINT8 *mem_zero(UINT8 *dst, UINTN n) {
    while (n--) *dst++ = 0;
    return dst;
}

/* ---------------- 安装核心 ---------------- */
static EFI_BLOCK_IO_PROTOCOL *find_cdrom(EFI_BOOT_SERVICES *bs) {
    UINTN count = 0;
    EFI_HANDLE *handles = 0;
    EFI_STATUS st = bs->LocateHandleBuffer(2, (EFI_GUID *)&block_io_guid,
                                           0, &count, &handles);
    if (EFI_ERROR(st) || !handles) return 0;

    EFI_BLOCK_IO_PROTOCOL *found = 0;
    for (UINTN i = 0; i < count; i++) {
        EFI_BLOCK_IO_PROTOCOL *io = 0;
        st = bs->HandleProtocol(handles[i], (EFI_GUID *)&block_io_guid,
                                (void **)&io);
        if (EFI_ERROR(st) || !io || !io->Media) continue;
        EFI_BLOCK_IO_MEDIA *m = io->Media;
        if (m->MediaPresent && m->BlockSize == 2048 &&
            m->LastBlock + 1 >= CD_PAYLOAD_LBA + PAYLOAD_SECTORS / 4) {
            found = io;
            break;
        }
    }
    bs->FreePool(handles);
    return found;
}

static EFI_BLOCK_IO_PROTOCOL *find_target_disk(EFI_BOOT_SERVICES *bs) {
    UINTN count = 0;
    EFI_HANDLE *handles = 0;
    EFI_STATUS st = bs->LocateHandleBuffer(2, (EFI_GUID *)&block_io_guid,
                                           0, &count, &handles);
    if (EFI_ERROR(st) || !handles) return 0;

    EFI_BLOCK_IO_PROTOCOL *found = 0;
    for (UINTN i = 0; i < count; i++) {
        EFI_BLOCK_IO_PROTOCOL *io = 0;
        st = bs->HandleProtocol(handles[i], (EFI_GUID *)&block_io_guid,
                                (void **)&io);
        if (EFI_ERROR(st) || !io || !io->Media) continue;
        EFI_BLOCK_IO_MEDIA *m = io->Media;
        if (!m->MediaPresent || m->ReadOnly) continue;
        if (m->LogicalPartition != 0) continue;
        if (m->BlockSize != 512) continue;
        if (m->LastBlock < PAYLOAD_SECTORS - 1) continue;
        found = io;
        break;
    }
    bs->FreePool(handles);
    return found;
}

static EFI_STATUS copy_payload(EFI_BOOT_SERVICES *bs,
                               EFI_BLOCK_IO_PROTOCOL *cd,
                               EFI_BLOCK_IO_PROTOCOL *disk,
                               UINT8 *buf) {
    UINT64 copied = 0;
    UINT64 cd_lba = CD_PAYLOAD_LBA;
    UINT64 disk_lba = 0;
    UINT32 cd_media = cd->Media->MediaId;
    UINT32 disk_media = disk->Media->MediaId;

    while (copied < PAYLOAD_SECTORS * 512ULL) {
        UINTN n = (UINTN)((PAYLOAD_SECTORS * 512ULL - copied > CHUNK_BYTES)
                              ? CHUNK_BYTES
                              : (PAYLOAD_SECTORS * 512ULL - copied));
        EFI_STATUS st = cd->ReadBlocks(cd, cd_media, cd_lba, n, buf);
        if (EFI_ERROR(st)) {
            serial_puts("[UEFI-INST] CD read failed at lba=");
            serial_dec(cd_lba);
            serial_puts("\n");
            return st;
        }
        st = disk->WriteBlocks(disk, disk_media, disk_lba, n, buf);
        if (EFI_ERROR(st)) {
            serial_puts("[UEFI-INST] disk write failed at lba=");
            serial_dec(disk_lba);
            serial_puts("\n");
            return st;
        }
        copied += n;
        cd_lba += n / 2048;
        disk_lba += n / 512;

        if ((copied & ((16ULL << 20) - 1)) == 0) {
            serial_puts("[UEFI-INST] copied ");
            serial_dec(copied >> 20);
            serial_puts(" MB\n");
        }
    }
    return EFI_SUCCESS;
}

static EFI_STATUS write_marker(EFI_BLOCK_IO_PROTOCOL *disk, UINT8 *buf) {
    UINT32 media = disk->Media->MediaId;

    /* LBA8190：清安装介质标记 */
    mem_zero(buf, 512);
    EFI_STATUS st = disk->WriteBlocks(disk, media, MEDIA_MARK_LBA, 512, buf);
    if (EFI_ERROR(st)) return st;

    /* LBA8191：SLYBMODE + GUI(1) */
    mem_zero(buf, 512);
    const char *magic = "SLYBMODE";
    for (int i = 0; i < 8; i++) buf[i] = (UINT8)magic[i];
    buf[8] = 1;
    return disk->WriteBlocks(disk, media, BOOT_MODE_LBA, 512, buf);
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *sys) {
    (void)image;
    g_st = sys;
    serial_init();
    serial_puts("[UEFI-INST] SaylterOS UEFI installer\n");

    EFI_BOOT_SERVICES *bs = sys->BootServices;

    EFI_BLOCK_IO_PROTOCOL *cd = find_cdrom(bs);
    if (!cd) {
        serial_puts("[UEFI-INST] ERROR: no CD-ROM with payload found\n");
        return 1;
    }
    serial_puts("[UEFI-INST] CD found, block size=");
    serial_dec(cd->Media->BlockSize);
    serial_puts("\n");

    EFI_BLOCK_IO_PROTOCOL *disk = find_target_disk(bs);
    if (!disk) {
        serial_puts("[UEFI-INST] ERROR: no writable target disk >= 128MB\n");
        return 1;
    }
    serial_puts("[UEFI-INST] target disk found, blocks=");
    serial_dec(disk->Media->LastBlock + 1);
    serial_puts("\n");

    UINT8 *raw = 0;
    EFI_STATUS st = bs->AllocatePool(2 /* EfiLoaderData */, CHUNK_BYTES + 4096,
                                     (void **)&raw);
    if (EFI_ERROR(st) || !raw) {
        serial_puts("[UEFI-INST] ERROR: out of memory\n");
        return 1;
    }
    UINTN align = cd->Media->IoAlign;
    if (align < disk->Media->IoAlign) align = disk->Media->IoAlign;
    UINT8 *buf = raw;
    if (align > 1) {
        UINTN addr = (UINTN)raw;
        UINTN rem = addr % align;
        if (rem) buf = raw + (align - rem);
    }

    serial_puts("[UEFI-INST] copying 128MB payload...\n");
    st = copy_payload(bs, cd, disk, buf);
    if (EFI_ERROR(st)) {
        bs->FreePool(raw);
        return st;
    }

    st = write_marker(disk, buf);
    if (EFI_ERROR(st)) {
        serial_puts("[UEFI-INST] ERROR: marker write failed\n");
        bs->FreePool(raw);
        return st;
    }

    disk->FlushBlocks(disk);
    bs->FreePool(raw);

    serial_puts("[UEFI-INST] installation complete. Reboot to start SaylterOS.\n");
    bs->Stall(3000000);
    return EFI_SUCCESS;
}
