/* ============================================================
 * notification.c - 系统通知子系统实现
 * ------------------------------------------------------------
 * 存储模型（借鉴集中式通知库的通用做法，不是照搬某个平台的文件）：
 *
 *   etc\notify\notify.db        一个集中库，管全部应用的通知历史
 *                               与"待点击动作"（相当于两张表）
 *   etc\notify\img\<hash>.<ext> 图片旁路缓存，库里只存引用字符串
 *
 * 为什么是"单库 + 定长槽"而不是每应用一个文件：
 *   1. 通知中心要按时间全局排序，分散存储每次展示都得扫目录；
 *   2. 删除单条要能立刻回收槽位（数据库删记录就是删行），
 *      追加日志做不到，只能打墓碑让文件越滚越大；
 *   3. 掉电恢复只需要校验一次 CRC，不需要逐个文件试读。
 *
 * 为什么槽位定长而不做变长压缩：
 *   通知字段上限由 ABI 固定（标题 96 / 正文 320 / 按钮 3×32），
 *   定长槽让"读第 N 条"是 O(1) 的指针运算，回放一次顺序读即可。
 *   代价是几十 KB 的固定开销，相对内核几 MB 的 .bss 可以忽略。
 *
 * 并发：全部入口都在内核态、单核 GUI 主循环或系统调用路径上调用，
 * 用 sched_irq_save 关中断保护"内存表 + 动作队列"的一致性。落盘
 * 不在临界区里做——写盘会等块设备，关着中断等 I/O 会把整机拖住。
 * ============================================================ */

#include <stdint.h>

#include "notification.h"
#include "vfs.h"
#include "net.h"
#include "sched.h"
#include "applist.h"

/* 本地墙上时间（gui_core.c 导出，已内含时区偏移）。
 * 只用它给落盘记录盖时间戳，不参与任何界面排版，
 * 所以这里不把整个 gui_internal.h 拉进来。 */
extern int gui_time_local(int *year, int *month, int *day,
                          int *hour, int *minute, int *second);

/* 把一次按钮点击推进目标应用的事件队列（slyz_ring3.c 实现）。
 * 返回 1 = 应用在线且已投递，0 = 应用不在场。 */
extern int slyz_r3_notify_hook(uint32_t pid, uint32_t notify_id,
                               uint32_t button);

/* ============================================================
 * 库文件布局
 * ------------------------------------------------------------
 * header 32B：
 *   0   magic[6]  "SLNDB1"
 *   6   u16       version
 *   8   u32       slot_total
 *   12  u32       slot_used
 *   16  u32       action_total
 *   20  u32       action_used
 *   24  u32       next_id
 *   28  u32       crc32（覆盖 0..27 与 32..末尾两段）
 *
 * slot 864B，字段顺序写死；action 16B。
 * 全部小端。定长整数避免结构体填充在不同编译器下的漂移。
 * ============================================================ */

#define DB_MAGIC_OFF     0
#define DB_VERSION_OFF   6
#define DB_SLOT_TOT_OFF  8
#define DB_SLOT_USE_OFF  12
#define DB_ACT_TOT_OFF   16
#define DB_ACT_USE_OFF   20
#define DB_NEXT_ID_OFF   24
#define DB_CRC_OFF       28
#define DB_HEADER_BYTES  32

#define SLOT_BYTES       864
#define ACTION_BYTES     16
#define DB_BYTES         (DB_HEADER_BYTES + \
                          NOTIFY_DB_SLOTS * SLOT_BYTES + \
                          NOTIFY_MAX_ACTIONS * ACTION_BYTES)

/* slot 内部偏移 */
#define SL_ACTIVE        0
#define SL_ID            4
#define SL_DELIVERY      8
#define SL_BTN_COUNT     12
#define SL_READ          16
#define SL_CREATED_MS    20
#define SL_TTL_MS        24
#define SL_COLLAPSED     28
#define SL_PID           32
#define SL_HOOK          36
#define SL_STAMP         40
#define SL_WALL_SEC      44
#define SL_APP           48
#define SL_TITLE         (SL_APP + SAYLTER_NOTIFY_APP_MAX)
#define SL_BODY          (SL_TITLE + SAYLTER_NOTIFY_TITLE_MAX)
#define SL_ICON          (SL_BODY + SAYLTER_NOTIFY_BODY_MAX)
#define SL_IMAGE         (SL_ICON + SAYLTER_NOTIFY_ICON_MAX)
#define SL_BUTTONS       (SL_IMAGE + SAYLTER_NOTIFY_IMAGE_MAX)

/* ============================================================
 * 运行状态
 * ============================================================ */

static struct NotifyRecord g_recs[NOTIFY_MAX_RECORDS];
static int g_rec_count = 0;

static struct SaylterNotifyAction g_acts[NOTIFY_MAX_ACTIONS];
static uint32_t               g_act_wall[NOTIFY_MAX_ACTIONS];
static int                    g_act_count = 0;

static uint32_t g_next_id = 1;
static uint32_t g_stamp = 1;
static int      g_ready = 0;
static int      g_db_ok = 0;
static int      g_dirty = 0;
static uint32_t g_last_flush_ms = 0;

/* 落盘缓冲：几十 KB，必须静态。放栈上会直接打爆内核栈（8KB 的
 * 中断栈除外，普通内核栈也只有几十 KB），放 kmalloc 则每次刷盘都
 * 要找一段连续大块，长期运行后必然碎片化。 */
static uint8_t g_db_buf[DB_BYTES];

/* 节流表：每个应用最近一秒的发送窗口。项数按"同时发通知的应用
 * 不会超过十来个"估，满了就丢最旧的一项（宁可少节流一次，
 * 也不能因为表满而拒绝一条合法通知）。 */
#define THROTTLE_SLOTS 16
struct NotifyThrottle {
    uint32_t app_hash;
    uint32_t window_ms;
    uint32_t count;
    uint32_t used;
};
static struct NotifyThrottle g_thr[THROTTLE_SLOTS];

/* ============================================================
 * 小工具
 * ============================================================ */

static int n_strlen(const char *s) {
    int n = 0;
    while (s && s[n]) n++;
    return n;
}

static void n_copy(char *dst, const char *src, int cap) {
    int i = 0;
    if (cap <= 0) return;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static int n_streq(const char *a, const char *b) {
    int i = 0;
    if (!a || !b) return a == b;
    while (a[i] && b[i]) {
        if (a[i] != b[i]) return 0;
        i++;
    }
    return a[i] == b[i];
}

static uint32_t n_hash(const char *s) {
    uint32_t h = 2166136261u;
    if (!s) return 0;
    while (*s) {
        h ^= (uint32_t)(uint8_t)(*s++);
        h *= 16777619u;
    }
    return h;
}

static void n_memzero(void *p, uint32_t n) {
    uint8_t *b = (uint8_t *)p;
    for (uint32_t i = 0; i < n; i++) b[i] = 0;
}

static void n_put16(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static uint32_t n_get16(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

static void n_put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static uint32_t n_get32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* CRC-32/ISO-HDLC，与引导状态块同一套多项式。逐位实现而不是查表：
 * 通知库最多一秒写一次，几十 KB 的逐位计算完全够快，省下 1KB 的
 * 常量表——内核 .bss 里每一 KB 都要跟驱动镜像抢空间。 */
static uint32_t n_crc32_update(uint32_t crc, const uint8_t *data, uint32_t len) {
    crc = ~crc;
    for (uint32_t i = 0; i < len; i++) {
        crc ^= (uint32_t)data[i];
        for (int k = 0; k < 8; k++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
        }
    }
    return ~crc;
}

/* 墙上 Unix 秒。RTC 未初始化时返回 0，调用方按"时间未知"处理：
 * TTL 判定降级为"本次开机内有效"，不会把历史全判过期。 */
static uint32_t n_wall_sec(void) {
    int y = 1970, mo = 1, d = 1, h = 0, mi = 0, s = 0;
    if (!gui_time_local(&y, &mo, &d, &h, &mi, &s)) return 0;
    if (y < 1970 || y > 2200) return 0;

    int64_t days = 0;
    for (int yy = 1970; yy < y; yy++) {
        int leap = ((yy % 4 == 0 && yy % 100 != 0) || (yy % 400 == 0));
        days += leap ? 366 : 365;
    }
    static const int mdays[12] = { 31, 28, 31, 30, 31, 30,
                                   31, 31, 30, 31, 30, 31 };
    int leap = ((y % 4 == 0 && y % 100 != 0) || (y % 400 == 0));
    for (int mm = 1; mm < mo; mm++) {
        days += mdays[mm - 1];
        if (mm == 2 && leap) days++;
    }
    days += d - 1;

    return (uint32_t)(days * 86400 + (int64_t)h * 3600 +
                      (int64_t)mi * 60 + s);
}

static uint32_t n_default_ttl(void) {
    return 24u * 60u * 60u * 1000u;
}

/* ============================================================
 * 过期判定
 * ------------------------------------------------------------
 * 同一会话内用开机毫秒；跨重启后开机毫秒归零，必须换成墙上时间，
 * 否则"昨天的通知"会被算成"刚刚创建"。墙上时间不可用时（RTC 没
 * 起来）一律视为未过期——宁可多留几条，也不能把用户的历史清空。
 * ============================================================ */

static int n_expired(const struct NotifyRecord *r, uint32_t now_ms,
                     uint32_t wall_now) {
    uint32_t ttl = r->ttl_ms ? r->ttl_ms : n_default_ttl();

    /* 墙上时间可用时优先用它：开机毫秒每次重启都归零，
     * 只有墙上时间能把"昨天的通知"和"刚发的通知"分开。
     * RTC 没起来（wall != 0 不成立）时退回开机毫秒，宁可多留几条，
     * 也不能因为时间源缺失把用户的历史全清空。 */
    if (r->wall_sec && wall_now) {
        if (wall_now < r->wall_sec) return 0;
        return (uint64_t)(wall_now - r->wall_sec) * 1000ull > (uint64_t)ttl;
    }
    return (uint32_t)(now_ms - r->created_ms) > ttl;
}

/* ============================================================
 * 序列化
 * ============================================================ */

static void n_slot_write(uint8_t *p, const struct NotifyRecord *r,
                         uint32_t wall_sec) {
    n_memzero(p, SLOT_BYTES);
    n_put32(p + SL_ACTIVE, 1);
    n_put32(p + SL_ID, r->id);
    n_put32(p + SL_DELIVERY, r->delivery);
    n_put32(p + SL_BTN_COUNT, r->button_count);
    n_put32(p + SL_READ, r->read);
    n_put32(p + SL_CREATED_MS, r->created_ms);
    n_put32(p + SL_TTL_MS, r->ttl_ms);
    n_put32(p + SL_COLLAPSED, r->collapsed);
    n_put32(p + SL_PID, r->pid);
    n_put32(p + SL_HOOK, r->hook_func);
    n_put32(p + SL_STAMP, r->stamp);
    n_put32(p + SL_WALL_SEC, wall_sec);

    const char *app = r->app;
    for (int i = 0; i < SAYLTER_NOTIFY_APP_MAX; i++) {
        p[SL_APP + i] = (uint8_t)app[i];
        if (!app[i]) break;
    }
    for (int i = 0; i < SAYLTER_NOTIFY_TITLE_MAX; i++) {
        p[SL_TITLE + i] = (uint8_t)r->title[i];
        if (!r->title[i]) break;
    }
    for (int i = 0; i < SAYLTER_NOTIFY_BODY_MAX; i++) {
        p[SL_BODY + i] = (uint8_t)r->body[i];
        if (!r->body[i]) break;
    }
    for (int i = 0; i < SAYLTER_NOTIFY_ICON_MAX; i++) {
        p[SL_ICON + i] = (uint8_t)r->icon[i];
        if (!r->icon[i]) break;
    }
    for (int i = 0; i < SAYLTER_NOTIFY_IMAGE_MAX; i++) {
        p[SL_IMAGE + i] = (uint8_t)r->image[i];
        if (!r->image[i]) break;
    }
    for (int b = 0; b < SAYLTER_NOTIFY_BTN_MAX; b++) {
        const char *t = r->button_text[b];
        for (int i = 0; i < SAYLTER_NOTIFY_BTN_TEXT; i++) {
            p[SL_BUTTONS + b * SAYLTER_NOTIFY_BTN_TEXT + i] = (uint8_t)t[i];
            if (!t[i]) break;
        }
    }
}

static void n_slot_read(const uint8_t *p, struct NotifyRecord *r) {
    n_memzero(r, (uint32_t)sizeof(*r));
    r->id = n_get32(p + SL_ID);
    r->delivery = n_get32(p + SL_DELIVERY);
    r->button_count = n_get32(p + SL_BTN_COUNT);
    r->read = n_get32(p + SL_READ);
    r->created_ms = n_get32(p + SL_CREATED_MS);
    r->ttl_ms = n_get32(p + SL_TTL_MS);
    r->collapsed = n_get32(p + SL_COLLAPSED);
    r->pid = n_get32(p + SL_PID);
    r->hook_func = n_get32(p + SL_HOOK);
    r->stamp = n_get32(p + SL_STAMP);
    r->wall_sec = n_get32(p + SL_WALL_SEC);

    n_copy(r->app, (const char *)(p + SL_APP), SAYLTER_NOTIFY_APP_MAX);
    n_copy(r->title, (const char *)(p + SL_TITLE), SAYLTER_NOTIFY_TITLE_MAX);
    n_copy(r->body, (const char *)(p + SL_BODY), SAYLTER_NOTIFY_BODY_MAX);
    n_copy(r->icon, (const char *)(p + SL_ICON), SAYLTER_NOTIFY_ICON_MAX);
    n_copy(r->image, (const char *)(p + SL_IMAGE), SAYLTER_NOTIFY_IMAGE_MAX);

    /* 字符区来自磁盘，必须逐字段强制 NUL 结尾：库里哪怕被截断一个
     * 字节，也不能让后面的渲染拿越界指针去量宽度。 */
    r->app[SAYLTER_NOTIFY_APP_MAX - 1] = '\0';
    r->title[SAYLTER_NOTIFY_TITLE_MAX - 1] = '\0';
    r->body[SAYLTER_NOTIFY_BODY_MAX - 1] = '\0';
    r->icon[SAYLTER_NOTIFY_ICON_MAX - 1] = '\0';
    r->image[SAYLTER_NOTIFY_IMAGE_MAX - 1] = '\0';

    for (int b = 0; b < SAYLTER_NOTIFY_BTN_MAX; b++) {
        n_copy(r->button_text[b],
               (const char *)(p + SL_BUTTONS + b * SAYLTER_NOTIFY_BTN_TEXT),
               SAYLTER_NOTIFY_BTN_TEXT);
        r->button_text[b][SAYLTER_NOTIFY_BTN_TEXT - 1] = '\0';
    }

    if (r->button_count > SAYLTER_NOTIFY_BTN_MAX) {
        r->button_count = SAYLTER_NOTIFY_BTN_MAX;
    }
    if (r->delivery > SAYLTER_NOTIFY_LAUNCH) {
        r->delivery = SAYLTER_NOTIFY_DROP;
    }
}

/* 把整张表拼进 g_db_buf。wall_sec 只对本次会话创建过的记录有意义，
 * 回放读进来的记录保留原值，这里用 created_ms 是否"未来"来判断来源：
 * 从盘上读的记录 created_ms 原样保留，新记录在创建时写入当前墙上时间。 */
static void n_serialize(void) {
    n_memzero(g_db_buf, DB_BYTES);

    static const char magic[6] = { NOTIFY_DB_MAGIC0, NOTIFY_DB_MAGIC1,
                                   NOTIFY_DB_MAGIC2, NOTIFY_DB_MAGIC3,
                                   NOTIFY_DB_MAGIC4, NOTIFY_DB_MAGIC5 };
    for (int i = 0; i < 6; i++) g_db_buf[DB_MAGIC_OFF + i] = (uint8_t)magic[i];
    n_put16(g_db_buf + DB_VERSION_OFF, NOTIFY_DB_VERSION);
    n_put32(g_db_buf + DB_SLOT_TOT_OFF, NOTIFY_DB_SLOTS);
    n_put32(g_db_buf + DB_SLOT_USE_OFF, (uint32_t)g_rec_count);
    n_put32(g_db_buf + DB_ACT_TOT_OFF, NOTIFY_MAX_ACTIONS);
    n_put32(g_db_buf + DB_ACT_USE_OFF, (uint32_t)g_act_count);
    n_put32(g_db_buf + DB_NEXT_ID_OFF, g_next_id);

    for (int i = 0; i < g_rec_count; i++) {
        uint8_t *p = g_db_buf + DB_HEADER_BYTES + (uint32_t)i * SLOT_BYTES;
        n_slot_write(p, &g_recs[i], g_recs[i].wall_sec);
    }

    for (int i = 0; i < g_act_count; i++) {
        uint8_t *p = g_db_buf + DB_HEADER_BYTES +
                     NOTIFY_DB_SLOTS * SLOT_BYTES + (uint32_t)i * ACTION_BYTES;
        n_put32(p + 0, g_acts[i].id);
        n_put32(p + 4, g_acts[i].button);
        n_put32(p + 8, g_acts[i].at_ms);
        n_put32(p + 12, g_act_wall[i]);
    }

    uint32_t crc = 0;
    crc = n_crc32_update(crc, g_db_buf, DB_CRC_OFF);
    crc = n_crc32_update(crc, g_db_buf + DB_HEADER_BYTES,
                         DB_BYTES - DB_HEADER_BYTES);
    n_put32(g_db_buf + DB_CRC_OFF, crc);
}

/* ============================================================
 * 落盘
 * ============================================================ */

static void n_write_db(void) {
    if (!g_ready) return;

    n_serialize();

    void *fh = vfs_open(NOTIFY_DB_PATH, "w");
    if (!fh) {
        g_db_ok = 0;
        return;
    }

    int written = 0;
    int ok = 1;
    while (written < DB_BYTES) {
        int chunk = DB_BYTES - written;
        if (chunk > 32768) chunk = 32768;
        int n = vfs_write(fh, g_db_buf + written, chunk);
        if (n <= 0) { ok = 0; break; }
        written += n;
    }
    vfs_close(fh);

    g_db_ok = ok && written == DB_BYTES;
    if (g_db_ok) {
        g_dirty = 0;
        g_last_flush_ms = net_now_ms();
    }
}

/* 读库并回放。返回 1 = 有可用数据，0 = 文件不存在或损坏（调用方
 * 保持空表，首次写入会重建）。 */
static int n_load_db(void) {
    struct VfsStat st;
    if (!vfs_stat(NOTIFY_DB_PATH, &st)) return 0;
    if (st.size < DB_HEADER_BYTES || st.size > DB_BYTES) return 0;

    void *fh = vfs_open(NOTIFY_DB_PATH, "r");
    if (!fh) return 0;

    int got = 0;
    while (got < (int)st.size) {
        int n = vfs_read(fh, g_db_buf + got, (int)st.size - got);
        if (n <= 0) break;
        got += n;
    }
    vfs_close(fh);
    if (got < DB_HEADER_BYTES) return 0;

    static const char magic[6] = { NOTIFY_DB_MAGIC0, NOTIFY_DB_MAGIC1,
                                   NOTIFY_DB_MAGIC2, NOTIFY_DB_MAGIC3,
                                   NOTIFY_DB_MAGIC4, NOTIFY_DB_MAGIC5 };
    for (int i = 0; i < 6; i++) {
        if (g_db_buf[DB_MAGIC_OFF + i] != (uint8_t)magic[i]) return 0;
    }
    if (n_get16(g_db_buf + DB_VERSION_OFF) != NOTIFY_DB_VERSION) return 0;

    uint32_t crc_stored = n_get32(g_db_buf + DB_CRC_OFF);
    uint32_t crc = 0;
    uint32_t span = (uint32_t)got;
    crc = n_crc32_update(crc, g_db_buf, DB_CRC_OFF);
    if (span > DB_HEADER_BYTES) {
        crc = n_crc32_update(crc, g_db_buf + DB_HEADER_BYTES,
                             span - DB_HEADER_BYTES);
    }
    if (crc != crc_stored) return 0;

    uint32_t slots = n_get32(g_db_buf + DB_SLOT_USE_OFF);
    if (slots > NOTIFY_DB_SLOTS) slots = NOTIFY_DB_SLOTS;
    if (DB_HEADER_BYTES + slots * SLOT_BYTES > (uint32_t)got) {
        slots = (uint32_t)(got - DB_HEADER_BYTES) / SLOT_BYTES;
        if (slots > NOTIFY_DB_SLOTS) slots = NOTIFY_DB_SLOTS;
    }

    g_rec_count = 0;
    for (uint32_t i = 0; i < slots; i++) {
        const uint8_t *p = g_db_buf + DB_HEADER_BYTES + i * SLOT_BYTES;
        if (n_get32(p + SL_ACTIVE) != 1) continue;
        struct NotifyRecord *r = &g_recs[g_rec_count];
        n_slot_read(p, r);
        if (r->id == 0) continue;
        /* 回放时把 created_ms 换算成"相对本次开机"：盘上记的是
         * 上一次开机的毫秒数，直接沿用会让 n_expired 走跨会话分支，
         * 这是正确的。保持不变即可。 */
        g_rec_count++;
    }

    uint32_t acts = n_get32(g_db_buf + DB_ACT_USE_OFF);
    if (acts > NOTIFY_MAX_ACTIONS) acts = NOTIFY_MAX_ACTIONS;
    uint32_t act_base = DB_HEADER_BYTES + NOTIFY_DB_SLOTS * SLOT_BYTES;
    if (act_base + acts * ACTION_BYTES > (uint32_t)got) {
        acts = ((uint32_t)got > act_base) ? (got - act_base) / ACTION_BYTES : 0;
        if (acts > NOTIFY_MAX_ACTIONS) acts = NOTIFY_MAX_ACTIONS;
    }
    g_act_count = 0;
    for (uint32_t i = 0; i < acts; i++) {
        const uint8_t *p = g_db_buf + act_base + i * ACTION_BYTES;
        g_acts[g_act_count].id = n_get32(p + 0);
        g_acts[g_act_count].button = n_get32(p + 4);
        g_acts[g_act_count].at_ms = n_get32(p + 8);
        g_acts[g_act_count].reserved = 0;
        g_act_wall[g_act_count] = n_get32(p + 12);
        if (g_acts[g_act_count].id) g_act_count++;
    }

    uint32_t next = n_get32(g_db_buf + DB_NEXT_ID_OFF);
    if (next < 1) next = 1;
    g_next_id = next;

    /* stamp 必须接在已有记录之后，否则同一毫秒内的排序会倒退。 */
    for (int i = 0; i < g_rec_count; i++) {
        if (g_recs[i].stamp >= g_stamp) g_stamp = g_recs[i].stamp + 1;
        if (g_recs[i].id >= g_next_id) g_next_id = g_recs[i].id + 1;
    }

    return 1;
}

/* ============================================================
 * 内存表维护
 * ============================================================ */

/* 记录按"最旧在前"存放；这个函数把第 from 条之后的元素整体前移一位。
 * 64 项的搬移是几十次 memcpy 级别的工作，比维护链表指针更不容易错。 */
static void n_remove_index(int idx) {
    if (idx < 0 || idx >= g_rec_count) return;
    for (int i = idx; i + 1 < g_rec_count; i++) {
        g_recs[i] = g_recs[i + 1];
    }
    g_rec_count--;
    n_memzero(&g_recs[g_rec_count], (uint32_t)sizeof(g_recs[0]));
}

/* 找一个可以覆盖的槽位：优先已读的最旧记录；全是未读就返回 -1，
 * 由调用方决定报 ENOSPC（明确拒绝，不偷偷丢掉未读通知）。 */
static int n_reclaim_index(void) {
    for (int i = 0; i < g_rec_count; i++) {
        if (g_recs[i].read) return i;
    }
    return -1;
}

/* 按 id 找下标，-1 表示不存在。 */
static int n_index_of(uint32_t id) {
    for (int i = 0; i < g_rec_count; i++) {
        if (g_recs[i].id == id) return i;
    }
    return -1;
}

/* 节流：返回 1 = 本次超限（调用方应折叠计数而不是新建记录）。 */
static int n_throttle_hit(const char *app) {
    uint32_t now = net_now_ms();
    uint32_t h = n_hash(app);

    for (int i = 0; i < THROTTLE_SLOTS; i++) {
        if (!g_thr[i].used) continue;
        if (g_thr[i].app_hash != h) continue;
        if ((uint32_t)(now - g_thr[i].window_ms) >= 1000u) {
            g_thr[i].window_ms = now;
            g_thr[i].count = 1;
            return 0;
        }
        g_thr[i].count++;
        return g_thr[i].count > NOTIFY_THROTTLE_PER_SEC;
    }

    for (int i = 0; i < THROTTLE_SLOTS; i++) {
        if (g_thr[i].used) continue;
        g_thr[i].used = 1;
        g_thr[i].app_hash = h;
        g_thr[i].window_ms = now;
        g_thr[i].count = 1;
        return 0;
    }

    /* 表满：覆盖第一项，从头开始新的窗口。 */
    g_thr[0].app_hash = h;
    g_thr[0].window_ms = now;
    g_thr[0].count = 1;
    return 0;
}

/* 把一条通知的"可见内容"更新时间戳，供折叠与节流复用。
 * wall 由调用方在关中断之前算好传进来：RTC 读取是端口 I/O，
 * 应该在临界区之外做。 */
static void n_touch(uint32_t idx, const struct SaylterNotifySend *req,
                    uint32_t wall) {
    struct NotifyRecord *r = &g_recs[idx];
    r->created_ms = net_now_ms();
    r->wall_sec = wall;
    r->stamp = g_stamp++;
    /* 内容变了：如果原来的组已经到点消失，这条应该重新弹一次；
     * 如果组还在，gui_notify_tick 会按 newest_id 刷新倒计时。 */
    r->shown = 0;
    if (req->body[0]) n_copy(r->body, req->body, SAYLTER_NOTIFY_BODY_MAX);
    if (req->title[0]) n_copy(r->title, req->title, SAYLTER_NOTIFY_TITLE_MAX);
    if (req->icon[0]) n_copy(r->icon, req->icon, SAYLTER_NOTIFY_ICON_MAX);
    if (req->image[0]) n_copy(r->image, req->image, SAYLTER_NOTIFY_IMAGE_MAX);
    if (req->buttons > 0 && req->buttons <= SAYLTER_NOTIFY_BTN_MAX) {
        r->button_count = req->buttons;
        for (uint32_t b = 0; b < req->buttons; b++) {
            n_copy(r->button_text[b], req->button_text[b],
                   SAYLTER_NOTIFY_BTN_TEXT);
        }
    }
    r->read = 0;
}

/* ============================================================
 * 生命周期
 * ============================================================ */

void notification_init(void) {
    n_memzero(g_recs, (uint32_t)sizeof(g_recs));
    n_memzero(g_acts, (uint32_t)sizeof(g_acts));
    n_memzero(g_act_wall, (uint32_t)sizeof(g_act_wall));
    n_memzero(g_thr, (uint32_t)sizeof(g_thr));
    g_rec_count = 0;
    g_act_count = 0;
    g_next_id = 1;
    g_stamp = 1;
    g_dirty = 0;
    g_db_ok = 0;
    g_ready = 1;

    if (!vfs_ready()) {
        /* 文件系统还没起来：子系统保持可用（内存里的通知照常弹），
         * 只是不落盘。这样"断网/文件系统半死"时通知不会跟着失效。 */
        g_ready = 0;
        return;
    }

    /* 目录不存在就建。已存在时 vfs_mkdir 返回失败，这不是错误。 */
    (void)vfs_mkdir(NOTIFY_DB_DIR);
    (void)vfs_mkdir(NOTIFY_IMG_DIR);

    if (!n_load_db()) {
        /* 库不存在或损坏：保持空表。首次写入会重建一个干净的库，
         * 不需要在这里立刻写盘——没有通知时写一个空库只会白耗 I/O。 */
        g_rec_count = 0;
        g_next_id = 1;
        g_stamp = 1;
        g_db_ok = 1;
        return;
    }

    /* 回放后立刻清掉已经过期的记录，免得通知中心一打开全是昨天的。 */
    uint32_t now = net_now_ms();
    int i = 0;
    while (i < g_rec_count) {
        if (n_expired(&g_recs[i], now, n_wall_sec())) {
            n_remove_index(i);
            continue;
        }
        /* 历史一律视为"已经上过屏"：重启不该把昨天的通知重新弹成
         * toast，它们只属于通知中心。 */
        g_recs[i].shown = 1;
        i++;
    }

    g_db_ok = vfs_ready();
}

void notification_tick(void) {
    uint32_t now = net_now_ms();

    /* 过期清理：每秒最多扫一次，64 项线性扫描在这个频率下没有成本。 */
    static uint32_t last_sweep = 0;
    if ((uint32_t)(now - last_sweep) >= 1000u) {
        last_sweep = now;
        uint32_t wall = n_wall_sec();
        int changed = 0;
        int i = 0;
        while (i < g_rec_count) {
            if (n_expired(&g_recs[i], now, wall)) {
                n_remove_index(i);
                changed = 1;
                continue;
            }
            i++;
        }
        if (changed) g_dirty = 1;
    }

    /* 写盘节流：一秒最多一次。通知是瞬时事件，落盘晚一秒不影响
     * 任何交互；反过来每次 send 都同步写 55KB 会把拖动中的窗口
     * 卡出可感知的停顿。 */
    if (g_dirty && g_db_ok && (uint32_t)(now - g_last_flush_ms) >= 1000u) {
        n_write_db();
    }
}

/* ============================================================
 * 发送
 * ============================================================ */

int notification_send(const char *app, uint32_t pid,
                      const struct SaylterNotifySend *req,
                      uint32_t hook_func) {
    if (!req) return SAYLTER_EINVAL;

    /* 按钮数上限是硬门槛：超过直接拒绝，不静默截断。
     * "静默截断"会让应用以为第 4 个按钮能点，实际永远收不到回调。 */
    if (req->buttons > SAYLTER_NOTIFY_BTN_MAX) return SAYLTER_EINVAL;

    /* 标题与正文至少有一个：两条都空的 toast 等于一个白框。 */
    if (!req->title[0] && !req->body[0]) return SAYLTER_EINVAL;

    if (req->delivery > SAYLTER_NOTIFY_LAUNCH) return SAYLTER_EINVAL;
    if (req->flags != 0) return SAYLTER_EINVAL;

    char appname[SAYLTER_NOTIFY_APP_MAX];
    n_copy(appname, (app && app[0]) ? app : "unknown", SAYLTER_NOTIFY_APP_MAX);

    /* launch 的硬门槛：applist.cfg 里必须有一条有效注册。
     * 没注册就想拉起，直接拒绝并且不弹通知——弹了用户点了也拉不起来，
     * 比不弹更糟。 */
    if (req->delivery == SAYLTER_NOTIFY_LAUNCH) {
        char why[96];
        if (!applist_valid(appname, why, (int)sizeof(why))) return SAYLTER_ENOENT;
    }

    uint64_t flags = sched_irq_save();

    uint32_t now = net_now_ms();
    uint32_t wall = n_wall_sec();

    /* 1) 同应用 + 同标题：合并计数，只刷新可见内容。 */
    for (int i = 0; i < g_rec_count; i++) {
        struct NotifyRecord *r = &g_recs[i];
        if (!n_streq(r->app, appname)) continue;
        if (!n_streq(r->title, req->title)) continue;
        if (n_expired(r, now, wall)) continue;

        r->collapsed++;
        n_touch(i, req, wall);
        r->delivery = req->delivery;
        r->pid = pid;
        r->hook_func = hook_func;
        sched_irq_restore(flags);
        g_dirty = 1;
        return (int)r->id;
    }

    /* 2) 节流：同一应用每秒超过 N 条时，不新建记录，把计数叠到
     *    该应用最新一条上。界面显示"还有 X 条"，
     *    用户点开仍然能看到每一条的正文（新记录仍然创建，
     *    只是不单独占用一个 toast 位）。 */
    int throttled = n_throttle_hit(appname);

    /* 3) 需要新记录。先腾位置。 */
    if (g_rec_count >= NOTIFY_MAX_RECORDS) {
        int victim = n_reclaim_index();
        if (victim < 0) {
            sched_irq_restore(flags);
            return SAYLTER_ENOSPC;
        }
        n_remove_index(victim);
    }

    struct NotifyRecord *r = &g_recs[g_rec_count];
    n_memzero(r, (uint32_t)sizeof(*r));
    r->id = g_next_id++;
    if (g_next_id == 0) g_next_id = 1;
    r->delivery = req->delivery;
    r->button_count = req->buttons;
    r->read = 0;
    r->created_ms = now;
    r->ttl_ms = req->ttl_ms ? req->ttl_ms : n_default_ttl();
    r->collapsed = throttled ? 1u : 0u;
    r->pid = pid;
    r->hook_func = hook_func;
    r->stamp = g_stamp++;
    r->wall_sec = wall;
    r->shown = 0;

    n_copy(r->app, appname, SAYLTER_NOTIFY_APP_MAX);
    n_copy(r->title, req->title, SAYLTER_NOTIFY_TITLE_MAX);
    n_copy(r->body, req->body, SAYLTER_NOTIFY_BODY_MAX);
    n_copy(r->icon, req->icon, SAYLTER_NOTIFY_ICON_MAX);
    n_copy(r->image, req->image, SAYLTER_NOTIFY_IMAGE_MAX);
    for (uint32_t b = 0; b < req->buttons && b < SAYLTER_NOTIFY_BTN_MAX; b++) {
        n_copy(r->button_text[b], req->button_text[b], SAYLTER_NOTIFY_BTN_TEXT);
    }

    g_rec_count++;
    int id = (int)r->id;

    sched_irq_restore(flags);
    g_dirty = 1;
    return id;
}

/* ============================================================
 * 查询
 * ============================================================ */

const struct NotifyRecord *notification_find(uint32_t id) {
    uint64_t flags = sched_irq_save();
    int idx = n_index_of(id);
    struct NotifyRecord *r = (idx >= 0) ? &g_recs[idx] : 0;
    sched_irq_restore(flags);
    return r;
}

int notification_count(void) {
    uint64_t flags = sched_irq_save();
    int n = g_rec_count;
    sched_irq_restore(flags);
    return n;
}

const struct NotifyRecord *notification_at(int index) {
    uint64_t flags = sched_irq_save();
    struct NotifyRecord *r = 0;
    if (index >= 0 && index < g_rec_count) r = &g_recs[index];
    sched_irq_restore(flags);
    return r;
}

int notification_app_count(const char *app) {
    if (!app || !app[0]) return 0;
    uint64_t flags = sched_irq_save();
    int n = 0;
    for (int i = 0; i < g_rec_count; i++) {
        if (n_streq(g_recs[i].app, app)) n++;
    }
    sched_irq_restore(flags);
    return n;
}

const struct NotifyRecord *notification_app_at(const char *app, int nth) {
    if (!app || !app[0] || nth < 0) return 0;
    uint64_t flags = sched_irq_save();
    struct NotifyRecord *found = 0;

    /* 按 stamp 从新到旧取：先收集该应用的全部下标，再做一次
     * 插入排序（同应用的通知通常只有几条，插入排序比快排更省事）。 */
    int idxs[NOTIFY_MAX_RECORDS];
    int n = 0;
    for (int i = 0; i < g_rec_count && n < NOTIFY_MAX_RECORDS; i++) {
        if (!n_streq(g_recs[i].app, app)) continue;
        int j = n - 1;
        while (j >= 0 && g_recs[idxs[j]].stamp < g_recs[i].stamp) {
            idxs[j + 1] = idxs[j];
            j--;
        }
        idxs[j + 1] = i;
        n++;
    }
    if (nth < n) found = &g_recs[idxs[nth]];
    sched_irq_restore(flags);
    return found;
}

/* ============================================================
 * 已读 / 删除
 * ============================================================ */

int notification_mark_read(uint32_t id) {
    uint64_t flags = sched_irq_save();
    int idx = n_index_of(id);
    int ok = 0;
    if (idx >= 0 && !g_recs[idx].read) {
        g_recs[idx].read = 1;
        g_dirty = 1;
        ok = 1;
    }
    sched_irq_restore(flags);
    return ok;
}

void notification_mark_all_read(void) {
    uint64_t flags = sched_irq_save();
    int changed = 0;
    for (int i = 0; i < g_rec_count; i++) {
        if (!g_recs[i].read) {
            g_recs[i].read = 1;
            changed = 1;
        }
    }
    sched_irq_restore(flags);
    if (changed) g_dirty = 1;
}

void notification_mark_shown(uint32_t id) {
    uint64_t flags = sched_irq_save();
    int idx = n_index_of(id);
    if (idx >= 0) g_recs[idx].shown = 1;
    sched_irq_restore(flags);
}

int notification_unread_count(void) {
    uint64_t flags = sched_irq_save();
    int n = 0;
    for (int i = 0; i < g_rec_count; i++) {
        if (!g_recs[i].read) n++;
    }
    sched_irq_restore(flags);
    return n;
}

int notification_remove(uint32_t id) {
    uint64_t flags = sched_irq_save();
    int idx = n_index_of(id);
    if (idx < 0) {
        sched_irq_restore(flags);
        return 0;
    }
    n_remove_index(idx);

    /* 该通知对应的待点击动作一并作废：用户已经把通知关掉了，
     * 再让应用拿到一次"点了但用户没看见"的回调只会让它困惑。 */
    int w = 0;
    for (int i = 0; i < g_act_count; i++) {
        if (g_acts[i].id == id) continue;
        g_acts[w] = g_acts[i];
        g_act_wall[w] = g_act_wall[i];
        w++;
    }
    g_act_count = w;

    sched_irq_restore(flags);
    g_dirty = 1;
    return 1;
}

void notification_clear_app(const char *app) {
    if (!app || !app[0]) return;
    uint64_t flags = sched_irq_save();

    int w = 0;
    for (int i = 0; i < g_rec_count; i++) {
        if (n_streq(g_recs[i].app, app)) continue;
        g_recs[w++] = g_recs[i];
    }
    g_rec_count = w;

    /* 动作队列里属于该应用的条目一并清掉。这里直接在表内查 id，
     * 不能调用 notification_find：那个函数自己会 sched_irq_save，
     * 嵌套进已经关中断的区间会让最内层的 restore 提前开中断。 */
    int aw = 0;
    for (int i = 0; i < g_act_count; i++) {
        int keep = 0;
        for (int k = 0; k < g_rec_count; k++) {
            if (g_recs[k].id == g_acts[i].id) { keep = 1; break; }
        }
        if (keep) {
            g_acts[aw] = g_acts[i];
            g_act_wall[aw] = g_act_wall[i];
            aw++;
        }
    }
    g_act_count = aw;

    sched_irq_restore(flags);
    g_dirty = 1;
}

void notification_clear_all(void) {
    uint64_t flags = sched_irq_save();
    n_memzero(g_recs, (uint32_t)sizeof(g_recs));
    g_rec_count = 0;
    g_act_count = 0;
    sched_irq_restore(flags);
    g_dirty = 1;
}

/* ============================================================
 * 撤销
 * ============================================================ */

int notification_cancel(uint32_t id) {
    return notification_remove(id);
}

/* ============================================================
 * 动作队列
 * ============================================================ */

static int n_push_action(uint32_t id, uint32_t button, uint32_t at_ms) {
    /* 同一条通知的同一次点击只记一次：重复点击或界面重入
     * 不应该让应用收到两条一模一样的事件。 */
    for (int i = 0; i < g_act_count; i++) {
        if (g_acts[i].id == id && g_acts[i].button == button) return 1;
    }

    if (g_act_count >= NOTIFY_MAX_ACTIONS) {
        /* 满了丢最旧一条：动作队列是"错过就补"的语义，
         * 保留最近的点击比保留一个月前的那次更有意义。 */
        for (int i = 0; i + 1 < g_act_count; i++) {
            g_acts[i] = g_acts[i + 1];
            g_act_wall[i] = g_act_wall[i + 1];
        }
        g_act_count--;
    }

    g_acts[g_act_count].id = id;
    g_acts[g_act_count].button = button;
    g_acts[g_act_count].at_ms = at_ms;
    g_acts[g_act_count].reserved = 0;
    g_act_wall[g_act_count] = n_wall_sec();
    g_act_count++;
    g_dirty = 1;
    return 1;
}

int notification_pending_action(struct SaylterNotifyAction *out, int consume) {
    if (!out) return 0;
    uint64_t flags = sched_irq_save();
    if (g_act_count <= 0) {
        sched_irq_restore(flags);
        return 0;
    }
    *out = g_acts[0];
    if (consume) {
        for (int i = 0; i + 1 < g_act_count; i++) {
            g_acts[i] = g_acts[i + 1];
            g_act_wall[i] = g_act_wall[i + 1];
        }
        g_act_count--;
        g_dirty = 1;
    }
    sched_irq_restore(flags);
    return 1;
}

int notification_pending_count(void) {
    uint64_t flags = sched_irq_save();
    int n = g_act_count;
    sched_irq_restore(flags);
    return n;
}

/* ============================================================
 * 按钮点击
 * ------------------------------------------------------------
 * 交付顺序（每一档都明确，不做"尽量试试"）：
 *
 *   launch —— 先尝试 hook（应用可能恰好在前台），失败再拉起应用，
 *             同时把动作写进队列。三条路里任意一条通都不会丢事件。
 *   queue  —— 先尝试 hook，失败落队列，应用下次启动取走。
 *   drop   —— 只尝试 hook，应用不在就作废，不留任何痕迹。
 * ============================================================ */

int notification_click_button(uint32_t id, uint32_t button) {
    uint64_t flags = sched_irq_save();
    int idx = n_index_of(id);
    if (idx < 0) {
        sched_irq_restore(flags);
        return SAYLTER_ENOENT;
    }
    /* 先把字段取到本地：sched_irq_restore 之后表可能被别的路径改动，
     * 但这次点击的语义只由点击瞬间的状态决定。 */
    uint32_t delivery = g_recs[idx].delivery;
    uint32_t pid = g_recs[idx].pid;
    uint32_t btn = button;
    char app[SAYLTER_NOTIFY_APP_MAX];
    n_copy(app, g_recs[idx].app, SAYLTER_NOTIFY_APP_MAX);
    sched_irq_restore(flags);

    if (btn >= SAYLTER_NOTIFY_BTN_MAX) return SAYLTER_EINVAL;

    /* 点击后该条标记已读：用户已经处理过它了。 */
    notification_mark_read(id);

    /* 第一优先：应用还在线，直接把事件推进它的事件队列。
     * 这是"非轮询"的那条路——应用的事件循环下一帧就会把
     * SAYLTER_GUI_EV_NOTIFY 分发给 notify 处理函数。 */
    if (pid && slyz_r3_notify_hook(pid, id, btn)) {
        /* launch 档即使 hook 成功也要留一份队列记录：应用可能在
         * 处理事件之前崩溃，重启后仍能补上这次点击。 */
        if (delivery == SAYLTER_NOTIFY_LAUNCH) {
            uint64_t f2 = sched_irq_save();
            n_push_action(id, btn, net_now_ms());
            sched_irq_restore(f2);
        }
        return 1;
    }

    if (delivery == SAYLTER_NOTIFY_DROP) return 0;

    /* 落队列：queue 与 launch 都要留一份，应用重启后能取走。 */
    {
        uint64_t f2 = sched_irq_save();
        n_push_action(id, btn, net_now_ms());
        sched_irq_restore(f2);
    }

    if (delivery == SAYLTER_NOTIFY_QUEUE) return 1;

    /* launch：校验 + 拉起。校验在 send 时做过一次，这里必须再做一次：
     * 从发通知到用户点按钮之间，用户完全可能把应用删了。 */
    char why[96];
    if (!applist_valid(app, why, (int)sizeof(why))) {
        /* 不重试、不静默：界面靠返回值标红并写诊断。 */
        return SAYLTER_ENOENT;
    }

    char arg[48];
    int p = 0;
    const char *head = "notify:";
    while (*head && p < (int)sizeof(arg) - 16) arg[p++] = *head++;
    char num[12];
    int n = 0;
    uint32_t v = id;
    if (v == 0) { num[n++] = '0'; }
    while (v > 0 && n < (int)sizeof(num)) { num[n++] = (char)('0' + v % 10u); v /= 10u; }
    while (n > 0 && p < (int)sizeof(arg) - 12) arg[p++] = num[--n];
    if (p < (int)sizeof(arg) - 2) arg[p++] = ':';
    v = btn;
    n = 0;
    if (v == 0) { num[n++] = '0'; }
    while (v > 0 && n < (int)sizeof(num)) { num[n++] = (char)('0' + v % 10u); v /= 10u; }
    while (n > 0 && p < (int)sizeof(arg) - 1) arg[p++] = num[--n];
    arg[p] = '\0';

    if (!applist_launch(app, arg)) return SAYLTER_EIO;
    return 1;
}

/* ============================================================
 * 图片旁路缓存
 * ------------------------------------------------------------
 * 引用形式：
 *   asset:<name>          -> 由应用自带资源解析，不落缓存
 *   https://...           -> 下载后缓存成 etc\notify\img\<hash>.<ext>
 *   其它（相对路径）       -> 直接当路径用
 * ============================================================ */

static void n_hex8(char *out, uint32_t v) {
    static const char digits[16] = { '0', '1', '2', '3', '4', '5', '6', '7',
                                     '8', '9', 'a', 'b', 'c', 'd', 'e', 'f' };
    for (int i = 7; i >= 0; i--) {
        out[i] = digits[v & 0xFu];
        v >>= 4;
    }
    out[8] = '\0';
}

static void n_ref_ext(const char *ref, char *out, int cap) {
    int len = n_strlen(ref);
    int dot = -1;
    for (int i = len - 1; i >= 0; i--) {
        if (ref[i] == '.') { dot = i; break; }
        if (ref[i] == '/' || ref[i] == '\\' || ref[i] == '?') break;
    }
    if (dot < 0 || len - dot > 5) {
        n_copy(out, ".bin", cap);
        return;
    }
    int p = 0;
    for (int i = dot; i < len && p < cap - 1; i++) out[p++] = ref[i];
    out[p] = '\0';
}

const char *notification_image_path(const char *ref) {
    static char path[VFS_PATH_MAX];
    if (!ref || !ref[0]) return 0;

    /* asset: 是应用自带资源，交给 img_src 直接解析，不走缓存。 */
    if (ref[0] == 'a' && ref[1] == 's' && ref[2] == 's' && ref[3] == 'e' &&
        ref[4] == 't' && ref[5] == ':') {
        return 0;
    }

    int is_http = (ref[0] == 'h' && ref[1] == 't' && ref[2] == 't' &&
                   ref[3] == 'p');

    if (!is_http) {
        /* 本地路径：能 stat 到就直接用。 */
        struct VfsStat st;
        n_copy(path, ref, VFS_PATH_MAX);
        return vfs_stat(path, &st) ? path : 0;
    }

    char hex[9];
    n_hex8(hex, n_hash(ref));
    char ext[8];
    n_ref_ext(ref, ext, (int)sizeof(ext));

    int p = 0;
    const char *dir = NOTIFY_IMG_DIR;
    while (dir[p] && p < VFS_PATH_MAX - 16) { path[p] = dir[p]; p++; }
    if (p < VFS_PATH_MAX - 16) path[p++] = '\\';
    for (int i = 0; hex[i] && p < VFS_PATH_MAX - 8; i++) path[p++] = hex[i];
    for (int i = 0; ext[i] && p < VFS_PATH_MAX - 1; i++) path[p++] = ext[i];
    path[p] = '\0';

    struct VfsStat st;
    return vfs_stat(path, &st) ? path : 0;
}

const char *notification_image_store(const char *ref,
                                     const uint8_t *data, int len) {
    static char path[VFS_PATH_MAX];
    if (!ref || !ref[0] || !data || len <= 0) return 0;
    if (!vfs_ready()) return 0;

    /* 先在缓存里找：同一个 URL 的图片只存一份。 */
    const char *exist = notification_image_path(ref);
    if (exist) {
        n_copy(path, exist, VFS_PATH_MAX);
        return path;
    }

    (void)vfs_mkdir(NOTIFY_IMG_DIR);

    char hex[9];
    n_hex8(hex, n_hash(ref));
    char ext[8];
    n_ref_ext(ref, ext, (int)sizeof(ext));

    int p = 0;
    const char *dir = NOTIFY_IMG_DIR;
    while (dir[p] && p < VFS_PATH_MAX - 16) { path[p] = dir[p]; p++; }
    if (p < VFS_PATH_MAX - 16) path[p++] = '\\';
    for (int i = 0; hex[i] && p < VFS_PATH_MAX - 8; i++) path[p++] = hex[i];
    for (int i = 0; ext[i] && p < VFS_PATH_MAX - 1; i++) path[p++] = ext[i];
    path[p] = '\0';

    void *fh = vfs_open(path, "w");
    if (!fh) return 0;

    int written = 0;
    int ok = 1;
    while (written < len) {
        int chunk = len - written;
        if (chunk > 32768) chunk = 32768;
        int n = vfs_write(fh, data + written, chunk);
        if (n <= 0) { ok = 0; break; }
        written += n;
    }
    vfs_close(fh);

    if (!ok || written != len) {
        (void)vfs_remove(path);
        return 0;
    }
    return path;
}

/* ============================================================
 * 诊断
 * ============================================================ */

static void n_put_dec(char *out, int *pos, int cap, uint32_t v) {
    char tmp[12];
    int n = 0;
    if (v == 0) {
        tmp[n++] = '0';
    } else {
        while (v > 0 && n < (int)sizeof(tmp)) {
            tmp[n++] = (char)('0' + v % 10u);
            v /= 10u;
        }
    }
    while (n > 0 && *pos < cap - 1) out[(*pos)++] = tmp[--n];
}

static void n_put_str(char *out, int *pos, int cap, const char *s) {
    while (s && *s && *pos < cap - 1) out[(*pos)++] = *s++;
}

void notification_stats(char *out, int cap) {
    if (!out || cap <= 0) return;
    int p = 0;
    n_put_str(out, &p, cap, "notify: records=");
    n_put_dec(out, &p, cap, (uint32_t)notification_count());
    n_put_str(out, &p, cap, " unread=");
    n_put_dec(out, &p, cap, (uint32_t)notification_unread_count());
    n_put_str(out, &p, cap, " actions=");
    n_put_dec(out, &p, cap, (uint32_t)notification_pending_count());
    n_put_str(out, &p, cap, " db=");
    n_put_str(out, &p, cap, g_db_ok ? "ok" : "unavailable");
    out[p] = '\0';
}
