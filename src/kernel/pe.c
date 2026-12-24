/* ============================================================
 * pe.c - PE64 加载器 / 导入绑定 / 运行时 shim 管理
 * ------------------------------------------------------------
 * 只实现 PE32+（Magic = 0x20B）x86-64 镜像，够用即可：
 *   - 映射 headers 与 section（页面粒度为 4KB，全部可写）
 *   - 应用 IMAGE_REL_BASED_DIR64 / HIGHLOW 重定位
 *   - 解析导入表，把函数地址写成用户态 shim 的地址
 *
 * 所有对"用户地址空间"的读写都通过 vm_user_phys() 做物理翻译，
 * 内核绝不直接解引用用户指针。
 * ============================================================ */

#include <stdint.h>
#include "pe.h"
#include "vm.h"
#include "mem.h"
#include "tty.h"
#include "bsod.h"
#include "saylter_syscall.h"

/* 构建期内嵌（build.ps1 用 objcopy 生成） */
extern const unsigned char peruntime_pe_blob[];
extern const unsigned char peruntime_pe_blob_end[];
extern const unsigned char pehello_blob[];
extern const unsigned char pehello_blob_end[];

extern void kserial_puts(const char *s);
extern void kserial_dec32(uint32_t v);
extern void kserial_hex32(uint32_t v);

extern void *slyzfs_open(const char *path, const char *mode);
extern int   slyzfs_read(void *fh, uint8_t *buf, int n);
extern void  slyzfs_close(void *fh);

/* 与 src/include/slysfs.h 的 struct SlysDirEntry 逐字节一致（280 字节，
 * SlyzFS v2 模块 ABI）的目录项布局，这里只取 size 字段。 */
#pragma pack(push, 1)
struct PeDirEntry {
    uint8_t  type;
    uint8_t  flags;
    uint16_t name_len;
    char     name[256];
    uint32_t size;
    uint32_t start_lba;
    uint32_t created_ts;
    uint32_t modified_ts;
    uint16_t mode;
    uint8_t  uid;
    uint8_t  gid;
};
#pragma pack(pop)
extern int slyzfs_stat(const char *path, struct PeDirEntry *out);

#define PE_SEC_MAX 16

struct PeSection {
    uint32_t va;
    uint32_t vsize;
    uint32_t raw;
    uint32_t rawsize;
};

struct PeInfo {
    int      valid;
    uint64_t image_base;
    uint32_t entry_rva;
    uint32_t size_of_image;
    uint32_t size_of_headers;
    uint32_t section_alignment;
    uint32_t import_rva;
    uint32_t import_size;
    uint32_t reloc_rva;
    uint32_t reloc_size;
    uint32_t export_rva;
    uint32_t export_size;
    uint32_t resource_rva;
    uint32_t resource_size;
    uint16_t nsections;
    struct PeSection sec[PE_SEC_MAX];
};

/* ============================================================
 * 小端读取
 * ============================================================ */

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static int pe_parse(const uint8_t *f, uint32_t len, struct PeInfo *pi) {
    for (uint32_t i = 0; i < sizeof(*pi); i++) ((uint8_t *)pi)[i] = 0;

    if (len < 0x40 || f[0] != 'M' || f[1] != 'Z') return 0;
    uint32_t lfanew = rd32(f + 0x3C);
    if (lfanew + 24u > len) return 0;
    if (f[lfanew] != 'P' || f[lfanew + 1] != 'E') return 0;
    if (rd16(f + lfanew + 4) != 0x8664u) return 0;   /* x86-64 */

    uint16_t nsect = rd16(f + lfanew + 6);
    uint16_t optsz = rd16(f + lfanew + 20);
    uint32_t opt = lfanew + 24u;
    if (optsz < 112 || opt + optsz > len) return 0;
    if (rd16(f + opt) != 0x20Bu) return 0;            /* PE32+ */

    pi->entry_rva = rd32(f + opt + 16);
    pi->image_base = rd64(f + opt + 24);
    pi->section_alignment = rd32(f + opt + 32);
    pi->size_of_image = rd32(f + opt + 56);
    pi->size_of_headers = rd32(f + opt + 60);

    uint32_t ndd = rd32(f + opt + 108);
    if (ndd > 16) ndd = 16;
    if (112u + ndd * 8u > optsz) ndd = (optsz - 112u) / 8u;
    if (ndd > 1) {
        pi->import_rva = rd32(f + opt + 112 + 8);
        pi->import_size = rd32(f + opt + 112 + 12);
    }
    if (ndd > 5) {
        pi->reloc_rva = rd32(f + opt + 112 + 5 * 8);
        pi->reloc_size = rd32(f + opt + 112 + 5 * 8 + 4);
    }
    if (ndd > 0) {
        pi->export_rva = rd32(f + opt + 112);
        pi->export_size = rd32(f + opt + 112 + 4);
    }
    if (ndd > 2) {
        pi->resource_rva = rd32(f + opt + 112 + 2 * 8);
        pi->resource_size = rd32(f + opt + 112 + 2 * 8 + 4);
    }

    uint32_t sec_off = opt + optsz;
    if (sec_off + (uint32_t)nsect * 40u > len) return 0;
    if (nsect > PE_SEC_MAX) nsect = PE_SEC_MAX;
    pi->nsections = nsect;
    for (uint16_t i = 0; i < nsect; i++) {
        const uint8_t *s = f + sec_off + (uint32_t)i * 40u;
        pi->sec[i].vsize = rd32(s + 8);
        pi->sec[i].va = rd32(s + 12);
        pi->sec[i].rawsize = rd32(s + 16);
        pi->sec[i].raw = rd32(s + 20);
    }
    pi->valid = 1;
    return 1;
}

/* RVA -> 文件偏移（读取 shim 导出表时使用）。 */
static int pe_rva_to_file(const struct PeInfo *pi, uint32_t len,
                          uint32_t rva, uint32_t *out) {
    if (rva < pi->size_of_headers) {
        *out = rva;
        return rva < len;
    }
    for (uint16_t i = 0; i < pi->nsections; i++) {
        const struct PeSection *s = &pi->sec[i];
        uint32_t size = s->vsize > s->rawsize ? s->vsize : s->rawsize;
        if (rva >= s->va && rva < s->va + size) {
            uint32_t off = s->raw + (rva - s->va);
            if (off < len) { *out = off; return 1; }
            return 0;
        }
    }
    return 0;
}

/* ============================================================
 * 用户地址空间读写
 * ============================================================ */

static int pe_map_zero(struct Process *p, uint64_t va, uint32_t size) {
    if (size == 0) return 1;
    uint64_t start = va & ~(uint64_t)(VM_PAGE_SIZE - 1u);
    uint64_t end = (va + size + VM_PAGE_SIZE - 1u) & ~(uint64_t)(VM_PAGE_SIZE - 1u);
    for (uint64_t a = start; a < end; a += VM_PAGE_SIZE) {
        if (!vm_user_page_present(p->cr3, a)) {
            if (!process_map_page(p, a)) return 0;
        }
    }
    return 1;
}

static int pe_write(struct Process *p, uint64_t va, const uint8_t *src, uint32_t n) {
    while (n > 0) {
        uint32_t phys = vm_user_phys(p->cr3, va);
        if (!phys) return 0;
        uint32_t in_page = VM_PAGE_SIZE - (uint32_t)(va & (VM_PAGE_SIZE - 1u));
        uint32_t chunk = n < in_page ? n : in_page;
        uint8_t *dst = (uint8_t *)(uintptr_t)phys;
        for (uint32_t i = 0; i < chunk; i++) dst[i] = src[i];
        va += chunk;
        src += chunk;
        n -= chunk;
    }
    return 1;
}

static int pe_read(struct Process *p, uint64_t va, uint8_t *dst, uint32_t n) {
    while (n > 0) {
        uint32_t phys = vm_user_phys(p->cr3, va);
        if (!phys) return 0;
        uint32_t in_page = VM_PAGE_SIZE - (uint32_t)(va & (VM_PAGE_SIZE - 1u));
        uint32_t chunk = n < in_page ? n : in_page;
        const uint8_t *src = (const uint8_t *)(uintptr_t)phys;
        for (uint32_t i = 0; i < chunk; i++) dst[i] = src[i];
        va += chunk;
        dst += chunk;
        n -= chunk;
    }
    return 1;
}

static uint64_t pe_read64(struct Process *p, uint64_t va) {
    uint8_t b[8];
    if (!pe_read(p, va, b, 8)) return 0;
    return rd64(b);
}

static uint32_t pe_read32(struct Process *p, uint64_t va) {
    uint8_t b[4];
    if (!pe_read(p, va, b, 4)) return 0;
    return rd32(b);
}

static uint16_t pe_read16(struct Process *p, uint64_t va) {
    uint8_t b[2];
    if (!pe_read(p, va, b, 2)) return 0;
    return rd16(b);
}

static int pe_write64(struct Process *p, uint64_t va, uint64_t v) {
    uint8_t b[8];
    for (int i = 0; i < 8; i++) b[i] = (uint8_t)(v >> (i * 8));
    return pe_write(p, va, b, 8);
}

static int pe_write32(struct Process *p, uint64_t va, uint32_t v) {
    uint8_t b[4];
    for (int i = 0; i < 4; i++) b[i] = (uint8_t)(v >> (i * 8));
    return pe_write(p, va, b, 4);
}

static int pe_read_str(struct Process *p, uint64_t va, char *out, uint32_t cap) {
    if (cap == 0) return 0;
    uint32_t i = 0;
    while (i + 1u < cap) {
        uint32_t phys = vm_user_phys(p->cr3, va + i);
        if (!phys) break;
        char c = *(const char *)(uintptr_t)phys;
        out[i++] = c;
        if (c == '\0') return 1;
    }
    out[i] = '\0';
    return i > 0;
}

/* ============================================================
 * 运行时 shim 导出表
 * ============================================================ */

#define PE_SYM_MAX 512

struct PeSym {
    char     name[56];
    uint64_t va;
};

static struct PeSym g_syms[PE_SYM_MAX];
static int g_sym_count;
static int g_runtime_ready;
static uint64_t g_shim_image_base;

static int pe_rt_load_exports(void) {
    const uint8_t *f = peruntime_pe_blob;
    uint32_t len = (uint32_t)(peruntime_pe_blob_end - peruntime_pe_blob);
    struct PeInfo pi;
    if (!pe_parse(f, len, &pi) || !pi.export_rva || !pi.export_size) {
        return 0;
    }
    g_shim_image_base = pi.image_base;

    uint32_t dir_off = 0;
    if (!pe_rva_to_file(&pi, len, pi.export_rva, &dir_off) ||
        dir_off + 40u > len) {
        return 0;
    }
    const uint8_t *d = f + dir_off;
    uint32_t nfunc = rd32(d + 20);
    uint32_t nnames = rd32(d + 24);
    uint32_t af_rva = rd32(d + 28);
    uint32_t an_rva = rd32(d + 32);
    uint32_t ao_rva = rd32(d + 36);
    (void)nfunc;

    uint32_t af_off = 0, an_off = 0, ao_off = 0;
    if (!pe_rva_to_file(&pi, len, af_rva, &af_off) ||
        !pe_rva_to_file(&pi, len, an_rva, &an_off) ||
        !pe_rva_to_file(&pi, len, ao_rva, &ao_off)) {
        return 0;
    }

    for (uint32_t i = 0; i < nnames && g_sym_count < PE_SYM_MAX; i++) {
        uint32_t name_rva = rd32(f + an_off + i * 4u);
        uint32_t name_off = 0;
        if (!pe_rva_to_file(&pi, len, name_rva, &name_off)) continue;
        uint16_t ord = rd16(f + ao_off + i * 2u);
        uint32_t func_rva = rd32(f + af_off + (uint32_t)ord * 4u);
        if (!func_rva) continue;

        struct PeSym *s = &g_syms[g_sym_count];
        uint32_t k = 0;
        while (k + 1u < sizeof(s->name) && f[name_off + k]) {
            s->name[k] = (char)f[name_off + k];
            k++;
        }
        s->name[k] = '\0';
        s->va = pi.image_base + func_rva;
        g_sym_count++;
    }

    kserial_puts("[PE] runtime exports: ");
    kserial_dec32((uint32_t)g_sym_count);
    kserial_puts("\r\n");
    return g_sym_count > 0;
}

int pe_runtime_init(void) {
    if (g_runtime_ready) return 1;
    if (!pe_rt_load_exports()) {
        kserial_puts("[PE] runtime init FAILED\r\n");
        return 0;
    }
    g_runtime_ready = 1;
    return 1;
}

static uint64_t pe_resolve(const char *name) {
    for (int i = 0; i < g_sym_count; i++) {
        const char *a = g_syms[i].name;
        const char *b = name;
        while (*a && *a == *b) { a++; b++; }
        if (*a == '\0' && *b == '\0') return g_syms[i].va;
    }
    return 0;
}

/* ============================================================
 * 重定位 / 导入
 * ============================================================ */

static int pe_apply_relocs(struct Process *p, const struct PeInfo *pi,
                           uint64_t load_base) {
    if (!pi->reloc_rva || !pi->reloc_size) {
        return (load_base == pi->image_base) ? 1 : 0;
    }
    int64_t delta = (int64_t)(load_base - pi->image_base);

    uint32_t rva = pi->reloc_rva;
    uint32_t left = pi->reloc_size;
    uint32_t guard = 0;

    while (left >= 8u && guard++ < 4096u) {
        uint32_t page_rva = pe_read32(p, load_base + rva);
        uint32_t block = pe_read32(p, load_base + rva + 4);
        if (block < 8u || block > left) break;

        for (uint32_t off = 8; off + 2u <= block; off += 2u) {
            uint16_t ent = pe_read16(p, load_base + rva + off);
            uint32_t type = (uint32_t)(ent >> 12);
            uint32_t ofs = (uint32_t)(ent & 0xFFFu);
            if (type == 0) continue;

            uint64_t target = load_base + page_rva + ofs;
            if (type == 10) {           /* IMAGE_REL_BASED_DIR64 */
                uint64_t v = pe_read64(p, target);
                v = (uint64_t)((int64_t)v + delta);
                if (!pe_write64(p, target, v)) return 0;
            } else if (type == 3) {     /* IMAGE_REL_BASED_HIGHLOW */
                uint32_t v = pe_read32(p, target);
                v = (uint32_t)((int32_t)v + (int32_t)delta);
                if (!pe_write32(p, target, v)) return 0;
            } else if (type != 0) {
                kserial_puts("[PE] unsupported reloc type ");
                kserial_dec32(type);
                kserial_puts("\r\n");
                return 0;
            }
        }
        rva += block;
        left -= block;
    }
    return 1;
}

/* 一条缺失导入最多打印多少行。真实工具可能一次缺几十个 API，刷屏会把
 * 崩溃现场的关键行冲出串口缓冲区，所以超出部分只给总数。 */
#define PE_IMPORT_REPORT_MAX 24

struct PeImportStats {
    uint32_t dlls;       /* 导入描述符（DLL）数 */
    uint32_t symbols;    /* 导入符号总数 */
    uint32_t resolved;   /* 成功绑定 */
    uint32_t missing;    /* 未找到（含序号导入与损坏项） */
};

static void pe_report_missing(const char *dll, const char *name) {
    kserial_puts("[PE] missing import ");
    kserial_puts(dll);
    kserial_puts("!");
    kserial_puts(name);
    kserial_puts("\r\n");
}

/* 按序解析整张导入表：把每个 DLL 的每个 thunk 都过一遍，缺失的统一
 * 报告完再判定失败。以前遇到第一个缺失就 return 0，导致"缺 A 修好
 * 才发现还缺 B"的来回拉锯，也看不到真实工具到底需要多少 API。 */
static int pe_resolve_imports(struct Process *p, const struct PeInfo *pi,
                              uint64_t load_base) {
    if (!pi->import_rva || pi->import_size == 0) return 1;

    uint32_t img = pi->size_of_image;
    uint32_t desc = pi->import_rva;
    struct PeImportStats st;
    for (uint32_t i = 0; i < sizeof(st); i++) ((uint8_t *)&st)[i] = 0;

    for (uint32_t guard = 0; guard < 64u; guard++, desc += 20u) {
        if (img && desc + 20u > img) break;
        uint32_t oft = pe_read32(p, load_base + desc);
        uint32_t dll_rva = pe_read32(p, load_base + desc + 12);
        uint32_t ft = pe_read32(p, load_base + desc + 16);
        if (!oft && !ft && !dll_rva) break;
        /* 空/损坏的导入目录：直接结束，而不是误报"未解析符号"。
         * 链接器有时会生成一个全 0 的占位描述符。 */
        if (img && (oft >= img || ft >= img || dll_rva >= img)) break;
        if (!ft) ft = oft;
        if (!oft) oft = ft;

        char dll[96];
        if (dll_rva) pe_read_str(p, load_base + dll_rva, dll, sizeof(dll));
        else dll[0] = '\0';
        st.dlls++;

        for (uint32_t i = 0; i < 4096u; i++) {
            uint64_t thunk = pe_read64(p, load_base + oft + i * 8u);
            if (!thunk) break;
            st.symbols++;
            if (thunk & (1ull << 63)) {
                kserial_puts("[PE] ordinal import unsupported in ");
                kserial_puts(dll);
                kserial_puts("\r\n");
                st.missing++;
                continue;               /* 序号导入解析不了，但不影响继续盘点 */
            }
            uint32_t name_rva = (uint32_t)thunk;
            if (img && name_rva + 2u >= img) break;
            char name[128];
            if (!pe_read_str(p, load_base + name_rva + 2u, name, sizeof(name))) {
                kserial_puts("[PE] import name unreadable in ");
                kserial_puts(dll);
                kserial_puts("\r\n");
                st.missing++;
                break;
            }
            uint64_t addr = pe_resolve(name);
            if (!addr) {
                st.missing++;
                if (st.missing <= PE_IMPORT_REPORT_MAX) {
                    pe_report_missing(dll, name);
                    kserial_puts("[PE]   desc dll_rva=0x");
                    kserial_hex32(dll_rva);
                    kserial_puts(" oft=0x");
                    kserial_hex32(oft);
                    kserial_puts(" ft=0x");
                    kserial_hex32(ft);
                    kserial_puts("\r\n");
                }
                continue;
            }
            st.resolved++;
            if (!pe_write64(p, load_base + ft + i * 8u, addr)) return 0;
        }
    }

    kserial_puts("[PE] imports: ");
    kserial_dec32(st.symbols);
    kserial_puts(" symbols / ");
    kserial_dec32(st.dlls);
    kserial_puts(" dlls, resolved ");
    kserial_dec32(st.resolved);
    kserial_puts(", missing ");
    kserial_dec32(st.missing);
    kserial_puts(" (dir rva=0x");
    kserial_hex32(pi->import_rva);
    kserial_puts(" size=0x");
    kserial_hex32(pi->import_size);
    kserial_puts(")\r\n");
    if (st.missing > PE_IMPORT_REPORT_MAX) {
        kserial_puts("[PE] ");
        kserial_dec32(st.missing - PE_IMPORT_REPORT_MAX);
        kserial_puts(" more missing imports not listed\r\n");
    }
    return st.missing == 0;
}

/* DLL 名比较：链接器给出的大小写不固定（"USER32.dll" / "user32.dll"
 * 都出现过），导入判定必须忽略大小写。 */
static int pe_name_ieq(const char *a, const char *b) {
    while (*a && *b) {
        char ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + 32);
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + 32);
        if (ca != cb) return 0;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

int pe_imports_dll(const void *image, uint32_t len, const char *dll) {
    const uint8_t *f = (const uint8_t *)image;
    struct PeInfo pi;
    if (!f || !dll || !pe_parse(f, len, &pi) || !pi.import_rva) return 0;

    uint32_t desc = pi.import_rva;
    for (uint32_t guard = 0; guard < 64u; guard++, desc += 20u) {
        uint32_t off = 0;
        if (!pe_rva_to_file(&pi, len, desc, &off) || off + 20u > len) break;
        uint32_t dll_rva = rd32(f + off + 12);
        if (!dll_rva) break;                 /* 全 0 描述符 = 表结束 */
        uint32_t name_off = 0;
        if (!pe_rva_to_file(&pi, len, dll_rva, &name_off)) break;
        if (pe_name_ieq((const char *)(f + name_off), dll)) return 1;
    }
    return 0;
}

/* ============================================================
 * 镜像加载
 * ============================================================ */

uint64_t pe_load_image(struct Process *p, const void *image, uint32_t len,
                       uint64_t load_base) {
    if (!p || !image || len == 0) return 0;
    const uint8_t *f = (const uint8_t *)image;

    struct PeInfo pi;
    if (!pe_parse(f, len, &pi)) {
        kserial_puts("[PE] not a PE32+ x86-64 image\r\n");
        return 0;
    }
    if (!load_base) load_base = USER_BASE;

    /* headers */
    uint32_t headers = pi.size_of_headers ? pi.size_of_headers : 0x400u;
    if (headers > len) headers = len;
    if (!pe_map_zero(p, load_base, pi.size_of_headers ? pi.size_of_headers : headers)) {
        return 0;
    }
    if (!pe_write(p, load_base, f, headers)) return 0;

    /* sections */
    for (uint16_t i = 0; i < pi.nsections; i++) {
        const struct PeSection *s = &pi.sec[i];
        uint32_t vsize = s->vsize > s->rawsize ? s->vsize : s->rawsize;
        if (vsize == 0) continue;
        if (!pe_map_zero(p, load_base + s->va, vsize)) {
            kserial_puts("[PE] section map failed\r\n");
            return 0;
        }
        if (s->rawsize && s->raw < len) {
            uint32_t n = s->rawsize;
            if (s->raw + n > len) n = len - s->raw;
            if (!pe_write(p, load_base + s->va, f + s->raw, n)) {
                kserial_puts("[PE] section copy failed\r\n");
                return 0;
            }
        }
    }

    if (!pe_apply_relocs(p, &pi, load_base)) {
        kserial_puts("[PE] relocation failed (image base mismatch)\r\n");
        return 0;
    }
    if (!pe_resolve_imports(p, &pi, load_base)) {
        kserial_puts("[PE] import binding failed\r\n");
        return 0;
    }

    return load_base + pi.entry_rva;
}

/* ============================================================
 * 运行
 * ============================================================ */

/* Windows x64 程序通过 GS 段访问 TEB（gs:0x30 = TEB Self，
 * TEB+0x60 = PEB，PEB+0x08 = ImageBaseAddress）。这里为用户进程
 * 建立最小 TEB/PEB/ProcessParameters，并把 GS 基址交给调度器在
 * 切换时设置。CRT 启动代码会读 PEB->ProcessParameters 的命令行/
 * 环境块，缺失时 argv 会解析成垃圾指针。 */
#define USER_TEB_BASE   (USER_BASE + 0x00E00000ull)
#define USER_PEB_BASE   (USER_BASE + 0x00E01000ull)
#define USER_PARAM_BASE (USER_BASE + 0x00E02000ull)
#define USER_STR_BASE   (USER_BASE + 0x00E03000ull)
#define USER_TLS_BASE   (USER_BASE + 0x00E04000ull)

static int pe_write16(struct Process *p, uint64_t va, uint16_t v) {
    uint8_t b[2];
    b[0] = (uint8_t)v;
    b[1] = (uint8_t)(v >> 8);
    return pe_write(p, va, b, 2);
}

static uint32_t pe_write_wstr(struct Process *p, uint64_t va, const char *s) {
    uint32_t n = 0;
    while (s[n]) {
        if (!pe_write16(p, va + (uint64_t)n * 2u, (uint16_t)(unsigned char)s[n])) {
            return 0;
        }
        n++;
    }
    pe_write16(p, va + (uint64_t)n * 2u, 0);
    return n * 2u;
}

/* UNICODE_STRING { u16 Length; u16 MaximumLength; u32 pad; wchar_t *Buffer } */
static int pe_write_ustr(struct Process *p, uint64_t va, const char *ascii,
                         uint64_t buf_va) {
    uint32_t bytes = pe_write_wstr(p, buf_va, ascii);
    if (!pe_write16(p, va + 0, (uint16_t)bytes)) return 0;
    if (!pe_write16(p, va + 2, (uint16_t)(bytes + 2))) return 0;
    if (!pe_write32(p, va + 4, 0)) return 0;
    return pe_write64(p, va + 8, buf_va);
}

static int pe_setup_teb(struct Process *p, const char *name) {
    if (!pe_map_zero(p, USER_TEB_BASE, VM_PAGE_SIZE * 4u)) return 0;

    /* TEB */
    if (!pe_write64(p, USER_TEB_BASE + 0x08, USER_STACK_TOP)) return 0;
    if (!pe_write64(p, USER_TEB_BASE + 0x10,
                    USER_STACK_TOP - USER_STACK_SIZE)) return 0;
    if (!pe_write64(p, USER_TEB_BASE + 0x30, USER_TEB_BASE)) return 0;
    if (!pe_write64(p, USER_TEB_BASE + 0x60, USER_PEB_BASE)) return 0;

    /* TLS 槽位表：TEB+0x58 = ThreadLocalStoragePointer，与真实 Win64
     * 布局一致。peruntime 的 TlsAlloc/TlsGetValue 通过 gs:0x58 直接
     * 读写这块数组，所以槽位是"每线程一份"而不是全局共享。
     * 这里先把整片清零（map_zero 保证页存在），再挂到 TEB 上。 */
    if (!pe_map_zero(p, USER_TLS_BASE,
                     SAYLTER_PE_TLS_SLOTS * (uint32_t)sizeof(uint64_t))) {
        return 0;
    }
    if (!pe_write64(p, USER_TEB_BASE + 0x58, USER_TLS_BASE)) return 0;

    /* TEB+0x68 = LastErrorValue：GetLastError / SetLastError 的后端。 */
    if (!pe_write64(p, USER_TEB_BASE + 0x68, 0)) return 0;

    /* PEB */
    if (!pe_write64(p, USER_PEB_BASE + 0x08, USER_BASE)) return 0;
    if (!pe_write64(p, USER_PEB_BASE + 0x10, 0)) return 0;   /* Ldr */
    if (!pe_write64(p, USER_PEB_BASE + 0x18, USER_PARAM_BASE)) return 0;
    if (!pe_write64(p, USER_PEB_BASE + 0x30, 1)) return 0;   /* ProcessHeap */

    /* RTL_USER_PROCESS_PARAMETERS */
    const char *image = (name && name[0]) ? name : "app.exe";
    if (!pe_write32(p, USER_PARAM_BASE + 0x00, 0x400)) return 0;
    if (!pe_write32(p, USER_PARAM_BASE + 0x04, 0x400)) return 0;
    if (!pe_write_ustr(p, USER_PARAM_BASE + 0x38, "C:\\",
                       USER_STR_BASE + 0x100)) return 0;
    if (!pe_write_ustr(p, USER_PARAM_BASE + 0x60, image,
                       USER_STR_BASE + 0x200)) return 0;
    if (!pe_write_ustr(p, USER_PARAM_BASE + 0x70, image,
                       USER_STR_BASE + 0x300)) return 0;
    /* 空环境块：一个 UTF-16 的 0，两个字节即可。 */
    if (!pe_write16(p, USER_STR_BASE + 0x400, 0)) return 0;
    if (!pe_write64(p, USER_PARAM_BASE + 0x80, USER_STR_BASE + 0x400)) return 0;

    p->teb_va = USER_TEB_BASE;
    return 1;
}

/* 把 TEB、运行时 shim、目标镜像依次装进进程，返回入口 VA（0 = 失败）。
 * 不运行进程：调用方可以同步跑（runexe）也可以交给桌面托管（user32
 * 窗口应用由 GUI 每帧推进一个时间片）。 */
uint64_t pe_prepare_process(struct Process *p, const char *name,
                            const void *image, uint32_t len) {
    if (!p || !image || len == 0) return 0;
    if (!pe_runtime_init()) {
        printk("runexe: user runtime unavailable\n");
        return 0;
    }
    if (!pe_setup_teb(p, name)) {
        printk("runexe: TEB setup failed\n");
        return 0;
    }

    uint32_t shim_len = (uint32_t)(peruntime_pe_blob_end - peruntime_pe_blob);
    uint64_t shim_entry = pe_load_image(p, peruntime_pe_blob, shim_len,
                                        g_shim_image_base ? g_shim_image_base
                                                          : PE_SHIM_BASE);
    if (!shim_entry) {
        printk("runexe: loading runtime shim failed\n");
        return 0;
    }

    uint64_t entry = pe_load_image(p, image, len, USER_BASE);
    if (!entry) {
        printk("runexe: loading exe failed\n");
        return 0;
    }
    return entry;
}

int pe_run_image(const char *name, const void *image, uint32_t len) {
    struct Process *p = process_create(name ? name : "exe", 0);
    if (!p) {
        printk("runexe: process_create failed\n");
        return -1;
    }

    uint64_t entry = pe_prepare_process(p, name, image, len);
    if (!entry) {
        process_destroy(p);
        return -1;
    }

    p->user_rip = entry;
    p->ctx.rip = entry;

    kserial_puts("[PE] entering ");
    kserial_puts(name ? name : "exe");
    kserial_puts(" entry=0x");
    kserial_hex32((uint32_t)(entry & 0xFFFFFFFFu));
    kserial_puts("\r\n");

    int status = process_run(p);
    int faulted = (p->state == PROC_FAULTED);
    process_destroy(p);

    if (faulted) {
        printk("runexe: %s crashed (see crash dialog / serial log)\n",
               name ? name : "exe");
    } else {
        printk("runexe: %s exited with %d\n", name ? name : "exe", status);
    }
    return status;
}

static const char *pe_basename(const char *path) {
    const char *b = path ? path : "";
    for (const char *p = b; *p; p++) {
        if (*p == '\\' || *p == '/') b = p + 1;
    }
    return b;
}

int pe_run_path(const char *path) {    struct PeDirEntry ent;
    if (!slyzfs_stat(path, &ent)) {
        printk("runexe: %s: no such file\n", path);
        return 0;
    }
    if (ent.size == 0 || ent.size > 4u * 1024u * 1024u) {
        printk("runexe: %s: invalid size\n", path);
        return 0;
    }

    void *fh = slyzfs_open(path, "r");
    if (!fh) {
        printk("runexe: %s: permission denied\n", path);
        return 0;
    }

    uint8_t *buf = (uint8_t *)kmalloc_tag(ent.size, "pe-image");
    if (!buf) {
        slyzfs_close(fh);
        printk("runexe: out of memory\n");
        return 0;
    }

    uint32_t got = 0;
    while (got < ent.size) {
        int n = slyzfs_read(fh, buf + got, (int)(ent.size - got));
        if (n <= 0) break;
        got += (uint32_t)n;
    }
    slyzfs_close(fh);

    if (got == 0) {
        kfree(buf);
        printk("runexe: read failed\n");
        return 0;
    }

    pe_run_image(pe_basename(path), buf, got);
    kfree(buf);
    return 1;
}

int pe_run_demo(void) {
    uint32_t len = (uint32_t)(pehello_blob_end - pehello_blob);
    return pe_run_image("hello.exe", pehello_blob, len);
}

/* ============================================================
 * 图标资源提取
 * ------------------------------------------------------------
 * EXE 的图标不是单个资源：RT_GROUP_ICON 保存的是"选型表"，真正的
 * 位图在 RT_ICON 里按 ID 分开存放。这里把两者拼成一个标准 ICO 内存
 * 镜像，交给 ico.c 统一解码，避免在 PE 资源树上再实现一遍 DIB 解析。
 *
 * 资源树固定三层：类型 → 名称/ID → 语言。任意一层读取失败都返回 0，
 * 让调用方回退到通用图标；不返回"半张图标"。
 * ============================================================ */

#define PE_RT_ICON       3
#define PE_RT_GROUPICON  14
#define PE_RES_DIR_SIZE  16
#define PE_RES_ENTRY_SZ  8
#define PE_GRP_ENTRY_SZ  14
/* 组图标里最多 32 个尺寸条目。与 ico.h 的 ICO_MAX_ENTRIES 同值，
 * 但这里不引入图片解码头：PE 加载器的编译单元只依赖 PE 结构。 */
#define PE_ICON_ENTRIES_MAX 32

/* 在资源目录里查找条目。any=1 时取第一个条目（通常是 ID 0）。
 * 返回的偏移已去掉"是否子目录"的最高位。 */
static int pe_res_dir(const uint8_t *f, uint32_t limit, uint32_t root,
                      uint32_t dir_off, uint32_t want_id, int any,
                      uint32_t *out_off, int *out_is_dir) {
    uint32_t d = root + dir_off;
    if (d + PE_RES_DIR_SIZE > limit) return 0;

    uint16_t named = rd16(f + d + 12);
    uint16_t ids = rd16(f + d + 14);
    uint32_t total = (uint32_t)named + (uint32_t)ids;
    if (total == 0) return 0;
    if (d + PE_RES_DIR_SIZE + total * PE_RES_ENTRY_SZ > limit) return 0;

    for (uint32_t i = 0; i < total; i++) {
        const uint8_t *e = f + d + PE_RES_DIR_SIZE + i * PE_RES_ENTRY_SZ;
        uint32_t name = rd32(e);
        uint32_t off = rd32(e + 4);
        int is_named = (name & 0x80000000u) != 0;

        if (!any) {
            if (is_named) continue;
            if (name != want_id) continue;
        }

        *out_off = off & 0x7FFFFFFFu;
        *out_is_dir = (off & 0x80000000u) != 0;
        return 1;
    }
    return 0;
}

/* 读取一个语言目录下的数据条目（RVA + 大小）。 */
static int pe_res_data_entry(const uint8_t *f, uint32_t limit, uint32_t root,
                             uint32_t dir_off, uint32_t *rva, uint32_t *size) {
    uint32_t off = 0;
    int is_dir = 0;
    if (!pe_res_dir(f, limit, root, dir_off, 0, 1, &off, &is_dir)) return 0;
    if (is_dir) return 0;

    uint32_t de = root + off;
    if (de + 16u > limit) return 0;
    *rva = rd32(f + de);
    *size = rd32(f + de + 4);
    return 1;
}

int pe_extract_icon(const uint8_t *file, uint32_t len,
                    uint8_t *out, uint32_t cap, uint32_t *out_len) {
    if (!file || !out || !out_len) return 0;
    *out_len = 0;
    if (cap < 6) return 0;

    struct PeInfo pi;
    if (!pe_parse(file, len, &pi)) return 0;
    if (!pi.resource_rva || !pi.resource_size) return 0;

    uint32_t root = 0;
    if (!pe_rva_to_file(&pi, len, pi.resource_rva, &root)) return 0;
    uint32_t limit = root + pi.resource_size;
    if (limit < root || limit > len) limit = len;

    /* 第一层：类型。优先按 ID 14 找；某些链接器把组图标放在命名
     * 条目里，取第一个条目兜底。 */
    uint32_t type_dir = 0;
    int is_dir = 0;
    if (!pe_res_dir(file, limit, root, 0, PE_RT_GROUPICON, 0, &type_dir, &is_dir)) {
        if (!pe_res_dir(file, limit, root, 0, 0, 1, &type_dir, &is_dir)) return 0;
    }
    if (!is_dir) return 0;

    uint32_t name_dir = 0;
    if (!pe_res_dir(file, limit, root, type_dir, 0, 1, &name_dir, &is_dir)) return 0;
    if (!is_dir) return 0;

    uint32_t lang_dir = 0;
    if (!pe_res_dir(file, limit, root, name_dir, 0, 1, &lang_dir, &is_dir)) return 0;
    if (!is_dir) return 0;

    uint32_t grp_rva = 0;
    uint32_t grp_size = 0;
    if (!pe_res_data_entry(file, limit, root, lang_dir, &grp_rva, &grp_size)) return 0;
    if (grp_size < 6 || grp_size > 64u * 1024u) return 0;

    uint32_t grp_off = 0;
    if (!pe_rva_to_file(&pi, len, grp_rva, &grp_off)) return 0;
    if (grp_off + grp_size > len) return 0;

    const uint8_t *grp = file + grp_off;
    if (rd16(grp) != 0 || rd16(grp + 2) != 1) return 0;

    uint32_t count = rd16(grp + 4);
    if (count == 0 || count > PE_ICON_ENTRIES_MAX) return 0;
    if (6u + count * PE_GRP_ENTRY_SZ > grp_size) return 0;

    uint32_t hdr_bytes = 6u + count * 16u;
    if (hdr_bytes > cap) return 0;

    out[0] = 0;
    out[1] = 0;
    out[2] = 1;
    out[3] = 0;
    out[4] = (uint8_t)(count & 0xFFu);
    out[5] = (uint8_t)((count >> 8) & 0xFFu);

    uint32_t cursor = hdr_bytes;

    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *ge = grp + 6 + i * PE_GRP_ENTRY_SZ;
        uint16_t icon_id = rd16(ge + 12);

        uint32_t icon_type = 0;
        if (!pe_res_dir(file, limit, root, 0, PE_RT_ICON, 0, &icon_type, &is_dir)) return 0;
        if (!is_dir) return 0;

        uint32_t icon_name = 0;
        if (!pe_res_dir(file, limit, root, icon_type, icon_id, 0, &icon_name, &is_dir)) {
            if (!pe_res_dir(file, limit, root, icon_type, 0, 1, &icon_name, &is_dir)) return 0;
        }
        if (!is_dir) return 0;

        uint32_t icon_lang = 0;
        if (!pe_res_dir(file, limit, root, icon_name, 0, 1, &icon_lang, &is_dir)) return 0;
        if (!is_dir) return 0;

        uint32_t data_rva = 0;
        uint32_t data_size = 0;
        if (!pe_res_data_entry(file, limit, root, icon_lang, &data_rva, &data_size)) return 0;
        if (data_size == 0 || data_size > 1024u * 1024u) return 0;

        uint32_t data_off = 0;
        if (!pe_rva_to_file(&pi, len, data_rva, &data_off)) return 0;
        if (data_off + data_size > len) return 0;
        if (cursor + data_size > cap) return 0;

        uint8_t *ent = out + 6 + i * 16;
        ent[0] = ge[0];
        ent[1] = ge[1];
        ent[2] = ge[2];
        ent[3] = ge[3];
        ent[4] = ge[4];
        ent[5] = ge[5];
        ent[6] = ge[6];
        ent[7] = ge[7];

        ent[8] = (uint8_t)(data_size & 0xFFu);
        ent[9] = (uint8_t)((data_size >> 8) & 0xFFu);
        ent[10] = (uint8_t)((data_size >> 16) & 0xFFu);
        ent[11] = (uint8_t)((data_size >> 24) & 0xFFu);
        ent[12] = (uint8_t)(cursor & 0xFFu);
        ent[13] = (uint8_t)((cursor >> 8) & 0xFFu);
        ent[14] = (uint8_t)((cursor >> 16) & 0xFFu);
        ent[15] = (uint8_t)((cursor >> 24) & 0xFFu);

        for (uint32_t k = 0; k < data_size; k++) {
            out[cursor + k] = file[data_off + k];
        }
        cursor += data_size;
    }

    *out_len = cursor;
    return 1;
}
