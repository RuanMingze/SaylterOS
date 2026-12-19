/* ============================================================
 * shortcut.c - 快捷方式解析（SLYK 文本 / Windows LNK 二进制）
 * ------------------------------------------------------------
 * 设计原则：
 *   1. 解析结果统一成 ShortcutInfo，桌面不关心来源格式；
 *   2. 任何越界、缺字段、格式不符都返回 0，不产出半可信结果；
 *   3. 不依赖 libc，字符串处理全部自带。
 *
 * LNK 解析范围（按项目约定）：
 *   ShellLinkHeader（76 字节）
 *   LinkTargetIDList（跳过，只用于推进偏移）
 *   LinkInfo（LocalBasePath / CommonPathSuffix，Unicode 优先）
 *   StringData（NAME / RELATIVE_PATH / WORKING_DIR / ARGUMENTS / ICON）
 *   ExtraData 不解析，直接忽略。
 * ============================================================ */

#include <stdint.h>

#include "shortcut.h"
#include "mem.h"

/* ============================================================
 * SlyzFS 接口
 * ============================================================ */

#pragma pack(push, 1)
struct ShortcutDirEntry {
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

extern int   slyzfs_stat(const char *path, struct ShortcutDirEntry *out);
extern void *slyzfs_open(const char *path, const char *mode);
extern int   slyzfs_read(void *fh, uint8_t *buf, int n);
extern void  slyzfs_close(void *fh);

/* ============================================================
 * 小工具
 * ============================================================ */

#define SHORTCUT_FILE_MAX (256u * 1024u)

static int sc_strlen(const char *s) {
    int n = 0;
    while (s && s[n]) n++;
    return n;
}

static void sc_copy(char *dst, const char *src, int cap) {
    int i = 0;
    if (cap <= 0) return;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static char sc_lower(char c) {
    if (c >= 'A' && c <= 'Z') return (char)(c - 'A' + 'a');
    return c;
}

static int sc_ieq(const char *a, const char *b) {
    while (*a && *b) {
        if (sc_lower(*a) != sc_lower(*b)) return 0;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static int sc_isspace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f';
}

static char *sc_trim(char *s) {
    while (*s && sc_isspace(*s)) s++;
    int n = sc_strlen(s);
    while (n > 0 && sc_isspace(s[n - 1])) s[--n] = '\0';
    return s;
}

static int sc_atoi(const char *s) {
    int sign = 1;
    int v = 0;
    while (*s && sc_isspace(*s)) s++;
    if (*s == '-') { sign = -1; s++; }
    else if (*s == '+') s++;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        s++;
    }
    return v * sign;
}

static void sc_clear(struct ShortcutInfo *out) {
    uint8_t *p = (uint8_t *)out;
    for (uint32_t i = 0; i < sizeof(*out); i++) p[i] = 0;
    out->order = -1;
}

static const char *sc_basename(const char *path) {
    const char *base = path;
    for (const char *p = path; *p; p++) {
        if (*p == '\\' || *p == '/') base = p + 1;
    }
    return base;
}

/* 去掉扩展名，就地修改。 */
static void sc_strip_ext(char *s) {
    int len = sc_strlen(s);
    for (int i = len - 1; i >= 0; i--) {
        if (s[i] == '\\' || s[i] == '/') return;
        if (s[i] == '.') {
            s[i] = '\0';
            return;
        }
    }
}

/* ============================================================
 * UTF-16LE -> UTF-8
 * ============================================================ */

/* 把一个码点编码进 UTF-8，返回写入字节数。 */
static int sc_put_utf8(uint32_t cp, char *dst, int cap) {
    if (cp < 0x80) {
        if (cap < 1) return 0;
        dst[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        if (cap < 2) return 0;
        dst[0] = (char)(0xC0 | (cp >> 6));
        dst[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        if (cap < 3) return 0;
        dst[0] = (char)(0xE0 | (cp >> 12));
        dst[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        dst[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    if (cap < 4) return 0;
    dst[0] = (char)(0xF0 | (cp >> 18));
    dst[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    dst[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    dst[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/*
 * 转换 UTF-16LE 字节流到 UTF-8。
 * byte_len 是字节数；遇到 U+0000 提前结束。
 * 代理对不完整时输出 '?'，不越界。
 */
static void sc_u16_to_u8(const uint8_t *src, int byte_len, char *dst, int cap) {
    int w = 0;
    int i = 0;
    if (cap <= 0) return;

    while (i + 1 < byte_len) {
        uint32_t u = (uint32_t)src[i] | ((uint32_t)src[i + 1] << 8);
        i += 2;
        if (u == 0) break;

        if (u >= 0xD800 && u <= 0xDBFF) {
            if (i + 1 < byte_len) {
                uint32_t lo = (uint32_t)src[i] | ((uint32_t)src[i + 1] << 8);
                if (lo >= 0xDC00 && lo <= 0xDFFF) {
                    i += 2;
                    u = 0x10000u + ((u - 0xD800u) << 10) + (lo - 0xDC00u);
                } else {
                    u = '?';
                }
            } else {
                u = '?';
            }
        } else if (u >= 0xDC00 && u <= 0xDFFF) {
            u = '?';
        }

        int n = sc_put_utf8(u, dst + w, cap - 1 - w);
        if (n <= 0) break;
        w += n;
    }
    dst[w] = '\0';
}

/* ANSI 路径：按单字节复制。非 ASCII 字节原样保留，至少不丢数据。 */
static void sc_ansi_to_u8(const uint8_t *src, int byte_len, char *dst, int cap) {
    int w = 0;
    if (cap <= 0) return;
    for (int i = 0; i < byte_len && w < cap - 1; i++) {
        uint8_t c = src[i];
        if (c == 0) break;
        dst[w++] = (char)c;
    }
    dst[w] = '\0';
}

/* ============================================================
 * SLYK 文本解析
 * ============================================================ */

/* 把一个键值对写入结果。键名大小写不敏感。 */
static void slyk_assign(struct ShortcutInfo *out, const char *key, const char *val) {
    if (sc_ieq(key, "Target")) {
        sc_copy(out->target, val, SHORTCUT_TARGET_MAX);
    } else if (sc_ieq(key, "Name")) {
        sc_copy(out->name, val, SHORTCUT_NAME_MAX);
    } else if (sc_ieq(key, "Icon")) {
        sc_copy(out->icon, val, SHORTCUT_ICON_MAX);
    } else if (sc_ieq(key, "Args")) {
        sc_copy(out->args, val, SHORTCUT_ARGS_MAX);
    } else if (sc_ieq(key, "WorkDir")) {
        sc_copy(out->workdir, val, SHORTCUT_DIR_MAX);
    } else if (sc_ieq(key, "Order")) {
        out->order = sc_atoi(val);
    }
}

static int slyk_parse(const uint8_t *data, int len, struct ShortcutInfo *out) {
    char line[512];
    int has_slyk_section = 0;
    int in_shortcut = 0;
    int li = 0;
    int n = len < 0x7FFFFFFF ? len : 0x7FFFFFFF;

    for (int i = 0; i <= n; i++) {
        int end = (i == n) || data[i] == '\n' || data[i] == '\r';

        if (!end) {
            if (li < (int)sizeof(line) - 1) line[li++] = (char)data[i];
            continue;
        }

        line[li] = '\0';
        li = 0;

        char *s = sc_trim(line);
        if (*s == '\0' || *s == ';' || *s == '#') continue;

        if (*s == '[') {
            char *close = s;
            while (*close && *close != ']') close++;
            if (*close != ']') continue;
            *close = '\0';
            char *section = sc_trim(s + 1);
            if (sc_ieq(section, "SLYK")) {
                has_slyk_section = 1;
                in_shortcut = 0;
            } else if (sc_ieq(section, "Shortcut")) {
                in_shortcut = 1;
            } else {
                in_shortcut = 0;
            }
            continue;
        }

        if (!in_shortcut) continue;

        char *eq = s;
        while (*eq && *eq != '=') eq++;
        if (*eq != '=') continue;
        *eq = '\0';

        char *key = sc_trim(s);
        char *val = sc_trim(eq + 1);
        slyk_assign(out, key, val);
    }

    /* 必须声明 [SLYK] 且给出 Target，否则不认。 */
    if (!has_slyk_section) return 0;
    if (out->target[0] == '\0') return 0;
    out->kind = SHORTCUT_KIND_SLYK;
    return 1;
}

/* ============================================================
 * Windows LNK 解析
 * ============================================================ */

#define LNK_HEADER_SIZE 0x4Cu

#define LNK_HAS_IDLIST        0x00000001u
#define LNK_HAS_LINKINFO      0x00000002u
#define LNK_HAS_NAME          0x00000004u
#define LNK_HAS_RELPATH       0x00000008u
#define LNK_HAS_WORKDIR       0x00000010u
#define LNK_HAS_ARGS          0x00000020u
#define LNK_HAS_ICON          0x00000040u
#define LNK_IS_UNICODE        0x00000080u
#define LNK_FORCE_NO_LINKINFO 0x00000100u

static const uint8_t LNK_CLSID[16] = {
    0x01, 0x14, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00,
    0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46
};

static uint16_t lnk_rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t lnk_rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* 从 CountedString（u16 字符数 + 字符数据）读入 UTF-8 缓冲。 */
static int lnk_read_counted(const uint8_t *d, int n, int *pos, int unicode,
                            char *dst, int cap) {
    if (*pos + 2 > n) return 0;
    uint16_t count = lnk_rd16(d + *pos);
    *pos += 2;

    int bytes = unicode ? (int)count * 2 : (int)count;
    if (bytes < 0 || *pos + bytes > n) return 0;

    if (unicode) sc_u16_to_u8(d + *pos, bytes, dst, cap);
    else sc_ansi_to_u8(d + *pos, bytes, dst, cap);

    *pos += bytes;
    return 1;
}

/* LinkInfo 内的 NUL 结尾 UTF-16LE 字符串。 */
static void lnk_read_u16z(const uint8_t *p, int avail, char *dst, int cap) {
    int max = avail;
    if (max > 32768) max = 32768;
    sc_u16_to_u8(p, max, dst, cap);
}

/* 去掉图标路径末尾的 ",索引"。 */
static void lnk_strip_icon_index(char *s) {
    int len = sc_strlen(s);
    for (int i = len - 1; i >= 0; i--) {
        if (s[i] == '\\' || s[i] == '/') return;
        if (s[i] == ',') {
            s[i] = '\0';
            return;
        }
    }
}

static int lnk_parse(const uint8_t *d, int n, struct ShortcutInfo *out) {
    if (n < (int)LNK_HEADER_SIZE) return 0;
    if (lnk_rd32(d) != LNK_HEADER_SIZE) return 0;
    for (int i = 0; i < 16; i++) {
        if (d[4 + i] != LNK_CLSID[i]) return 0;
    }

    uint32_t flags = lnk_rd32(d + 20);
    int pos = LNK_HEADER_SIZE;

    /* LinkTargetIDList：u16 总长度，后面是 IDList 字节。 */
    if (flags & LNK_HAS_IDLIST) {
        if (pos + 2 > n) return 0;
        uint16_t idlen = lnk_rd16(d + pos);
        pos += 2 + (int)idlen;
        if (pos > n) return 0;
    }

    char local[SHORTCUT_TARGET_MAX];
    char suffix[SHORTCUT_TARGET_MAX];
    local[0] = '\0';
    suffix[0] = '\0';

    if ((flags & LNK_HAS_LINKINFO) && !(flags & LNK_FORCE_NO_LINKINFO)) {
        if (pos + 4 > n) return 0;
        uint32_t li_size = lnk_rd32(d + pos);
        if (li_size < 0x1Cu || pos + (int)li_size > n) return 0;

        const uint8_t *li = d + pos;
        uint32_t li_hdr = lnk_rd32(li + 4);
        uint32_t li_flags = lnk_rd32(li + 8);
        uint32_t lbp_off = lnk_rd32(li + 16);
        uint32_t cps_off = lnk_rd32(li + 24);
        uint32_t lbp_u = 0;
        uint32_t cps_u = 0;
        if (li_hdr >= 0x24u && li_size >= 0x24u) {
            lbp_u = lnk_rd32(li + 28);
            cps_u = lnk_rd32(li + 32);
        }

        /* 只有 VolumeIDAndLocalBasePath 时才有本地路径。 */
        if (li_flags & 0x1u) {
            if (lbp_u != 0 && lbp_u < li_size) {
                lnk_read_u16z(li + lbp_u, (int)(li_size - lbp_u),
                              local, SHORTCUT_TARGET_MAX);
            } else if (lbp_off != 0 && lbp_off < li_size) {
                sc_ansi_to_u8(li + lbp_off, (int)(li_size - lbp_off),
                              local, SHORTCUT_TARGET_MAX);
            }
            if (cps_u != 0 && cps_u < li_size) {
                lnk_read_u16z(li + cps_u, (int)(li_size - cps_u),
                              suffix, SHORTCUT_TARGET_MAX);
            } else if (cps_off != 0 && cps_off < li_size) {
                sc_ansi_to_u8(li + cps_off, (int)(li_size - cps_off),
                              suffix, SHORTCUT_TARGET_MAX);
            }
        }

        pos += (int)li_size;
    }

    int unicode = (flags & LNK_IS_UNICODE) ? 1 : 0;

    if (flags & LNK_HAS_NAME) {
        if (!lnk_read_counted(d, n, &pos, unicode, out->name, SHORTCUT_NAME_MAX)) return 0;
    }
    if (flags & LNK_HAS_RELPATH) {
        char rel[SHORTCUT_TARGET_MAX];
        rel[0] = '\0';
        if (!lnk_read_counted(d, n, &pos, unicode, rel, SHORTCUT_TARGET_MAX)) return 0;
        if (local[0] == '\0' && rel[0] != '\0') {
            sc_copy(local, rel, SHORTCUT_TARGET_MAX);
        }
    }
    if (flags & LNK_HAS_WORKDIR) {
        if (!lnk_read_counted(d, n, &pos, unicode, out->workdir, SHORTCUT_DIR_MAX)) return 0;
    }
    if (flags & LNK_HAS_ARGS) {
        if (!lnk_read_counted(d, n, &pos, unicode, out->args, SHORTCUT_ARGS_MAX)) return 0;
    }
    if (flags & LNK_HAS_ICON) {
        if (!lnk_read_counted(d, n, &pos, unicode, out->icon, SHORTCUT_ICON_MAX)) return 0;
        lnk_strip_icon_index(out->icon);
    }

    /* 目标 = LocalBasePath + CommonPathSuffix。 */
    int w = 0;
    for (int i = 0; local[i] && w < SHORTCUT_TARGET_MAX - 1; i++) {
        out->target[w++] = local[i];
    }
    for (int i = 0; suffix[i] && w < SHORTCUT_TARGET_MAX - 1; i++) {
        if (w > 0 && out->target[w - 1] == '\\' && suffix[i] == '\\') continue;
        out->target[w++] = suffix[i];
    }
    out->target[w] = '\0';

    if (out->target[0] == '\0') return 0;
    out->kind = SHORTCUT_KIND_LNK;
    return 1;
}

/* ============================================================
 * 公共入口
 * ============================================================ */

int shortcut_is(const char *name) {
    if (!name) return 0;
    int len = sc_strlen(name);
    if (len >= 5 && sc_ieq(name + len - 5, ".slyk")) return 1;
    if (len >= 4 && sc_ieq(name + len - 4, ".lnk")) return 1;
    return 0;
}

/* 没有显式 Name 时，用目标文件名兜底（去扩展名），保证桌面不会出现空标题。 */
static void shortcut_fill_default_name(struct ShortcutInfo *out) {
    if (out->name[0] != '\0') return;
    const char *base = sc_basename(out->target);
    if (!base || !base[0]) return;
    sc_copy(out->name, base, SHORTCUT_NAME_MAX);
    sc_strip_ext(out->name);
}

int shortcut_parse(const uint8_t *data, int len, struct ShortcutInfo *out) {
    if (!data || !out || len <= 0) return 0;
    sc_clear(out);

    int ok = 0;

    /* LNK 是二进制：初始 4 字节为 0x4C 0x00 0x00 0x00。 */
    if (len >= 4 && data[0] == 0x4C && data[1] == 0x00 &&
        data[2] == 0x00 && data[3] == 0x00) {
        ok = lnk_parse(data, len, out);
    } else {
        ok = slyk_parse(data, len, out);
    }

    if (!ok) return 0;
    shortcut_fill_default_name(out);
    return 1;
}

int shortcut_load(const char *path, struct ShortcutInfo *out) {
    if (!path || !out) return 0;
    sc_clear(out);

    struct ShortcutDirEntry ent;
    if (!slyzfs_stat(path, &ent)) return 0;
    if (ent.type == 0x02) return 0;
    if (ent.size < 8 || ent.size > SHORTCUT_FILE_MAX) return 0;

    int len = (int)ent.size;
    uint8_t *buf = (uint8_t *)kmalloc_tag((uint32_t)len, "shortcut");
    if (!buf) return 0;

    void *fh = slyzfs_open(path, "r");
    if (!fh) {
        kfree(buf);
        return 0;
    }
    int got = 0;
    while (got < len) {
        int n = slyzfs_read(fh, buf + got, len - got);
        if (n <= 0) break;
        got += n;
    }
    slyzfs_close(fh);

    int ok = 0;
    if (got == len) ok = shortcut_parse(buf, len, out);
    kfree(buf);
    return ok;
}

const char *shortcut_kind_name(int kind) {
    if (kind == SHORTCUT_KIND_SLYK) return "SLYK";
    if (kind == SHORTCUT_KIND_LNK) return "LNK";
    return "none";
}
