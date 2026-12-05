/* ============================================================
 * remote_proto.h - SaylterOS 远程控制应用层协议（Ruanftrix Remote Protocol）
 * ------------------------------------------------------------
 * 这个文件被三处同时包含，必须保持纯 C、固定宽度、显式小端：
 *   1. 内核（能力检查与统计）
 *   2. Ring3 被控端 rcd（TLS 1.3 PSK 服务端）
 *   3. Windows C++ 客户端（TLS 1.3 PSK 客户端）
 *
 * 传输层固定为 TLS 1.3（RFC 8446）PSK-only，密码套件
 * TLS_AES_128_GCM_SHA256，密钥交换 psk_dhe_ke + secp256r1。
 * 应用层报文只出现在加密记录里，网络上不存在明文画面/输入。
 *
 * 字节序：本文件所有多字节字段都是小端。TLS 握手字段按 RFC 使用
 * 大端，那部分不在这里定义，见 remote_tls.c / client 的 tls13.cpp。
 * ============================================================ */

#ifndef SAYLTER_REMOTE_PROTO_H
#define SAYLTER_REMOTE_PROTO_H

#include <stdint.h>

/* ---------- 协议版本与传输参数 ---------- */

#define RRP_VERSION          1u
#define RRP_MAGIC            0x31505252u   /* "RRP1"（小端读取） */
#define RRP_DEFAULT_PORT     8443u
#define RRP_MAX_PORT         65535u
#define RRP_MIN_PORT         1024u

/* PSK 长度固定 32 字节；配置文件里用 64 个十六进制字符表示。 */
#define RRP_PSK_BYTES        32u
#define RRP_PSK_HEX_CHARS    64u
#define RRP_PSK_IDENTITY     "ruanftrix-remote-v1"
#define RRP_PSK_IDENTITY_LEN 19u

/* 服务端对外公布的画面网格：固定 1280x720（16:9）。
 * 源屏幕可以是任意分辨率，服务端按最近邻缩放到这个尺寸再切片。 */
#define RRP_FRAME_WIDTH      1280u
#define RRP_FRAME_HEIGHT     720u
#define RRP_TILE_SIZE        32u
#define RRP_TILE_COLS        ((RRP_FRAME_WIDTH + RRP_TILE_SIZE - 1) / RRP_TILE_SIZE)   /* 40 */
#define RRP_TILE_ROWS        ((RRP_FRAME_HEIGHT + RRP_TILE_SIZE - 1) / RRP_TILE_SIZE)  /* 23 */
#define RRP_TILE_COUNT       (RRP_TILE_COLS * RRP_TILE_ROWS)     /* 920 */

/* 单个 tile 的原始像素字节数（32 * 32 * 4）。 */
#define RRP_TILE_RAW_BYTES   (RRP_TILE_SIZE * RRP_TILE_SIZE * 4u)

/* 单个 tile 压缩后的上限：RLE 最坏情况 6 字节/像素，超过就退回 RAW。 */
#define RRP_TILE_MAX_BYTES   (1u + RRP_TILE_RAW_BYTES)

/* TLS 记录层明文上限。应用层按这个值分片，一个 TLS 记录恰好装一块。 */
#define RRP_TLS_RECORD_MAX   16384u
/* 应用层头 16 字节，单块 tile 载荷必须 <= RRP_TLS_RECORD_MAX - 16。 */
#define RRP_MAX_PAYLOAD      (RRP_TLS_RECORD_MAX - 16u)

/* 会话参数。 */
#define RRP_HANDSHAKE_TIMEOUT_MS  10000u
#define RRP_IDLE_TIMEOUT_MS       30000u
#define RRP_PING_INTERVAL_MS      2000u
#define RRP_FRAME_INTERVAL_MS     33u      /* 约 30fps 上限 */
#define RRP_SEND_TIMEOUT_MS       4000u
#define RRP_SESSION_MAX           1u       /* 单会话串行：同一时刻只允许一个控制端 */

/* ---------- 应用层报文 ---------- */

#pragma pack(push, 1)

/* 每个明文应用报文都以这个 16 字节头开始。 */
struct RrpHeader {
    uint32_t magic;      /* RRP_MAGIC */
    uint8_t  type;       /* RRP_MSG_* */
    uint8_t  flags;      /* 目前保留，必须为 0 */
    uint16_t length;     /* 头之后的载荷字节数（0..RRP_MAX_PAYLOAD） */
    uint32_t seq;        /* 会话内单调递增；PONG 回显 PING 的值 */
    uint32_t aux;        /* tile 索引 / 错误码 / 画面帧号，按类型解释 */
};

/* HELLO：客户端 -> 服务端。 */
struct RrpHello {
    uint32_t version;    /* RRP_VERSION */
    uint32_t capabilities;/* RRP_CAP_* */
    uint32_t client_w;   /* 客户端画面区域宽（仅用于诊断） */
    uint32_t client_h;
};

/* HELLO_ACK：服务端 -> 客户端。 */
struct RrpHelloAck {
    uint32_t version;
    uint32_t screen_w;   /* 服务端真实屏幕宽 */
    uint32_t screen_h;
    uint32_t frame_w;    /* RRP_FRAME_WIDTH */
    uint32_t frame_h;    /* RRP_FRAME_HEIGHT */
    uint32_t tile_size;
    uint32_t tile_cols;
    uint32_t tile_rows;
    uint32_t session_id;
    uint32_t flags;      /* RRP_SRV_FLAG_* */
};

/* FRAME_BEGIN：一帧开始。aux = frame_id。载荷为空。 */
/* FRAME_TILE：一块 tile。aux = tile 索引；载荷 = 编码后的 tile。 */
/* FRAME_END：一帧结束。aux = frame_id；seq = 本帧 tile 数。 */

/* 首帧标志：客户端收到后清空本地画布。 */
#define RRP_FRAME_FULL   0x01u

/* INPUT_MOUSE：客户端 -> 服务端，坐标已是服务端屏幕像素。 */
struct RrpMouseInput {
    int16_t  x;
    int16_t  y;
    uint8_t  buttons;    /* bit0 左 / bit1 右 / bit2 中 */
    int8_t   wheel;      /* 滚轮格数 */
    uint16_t reserved;
};

/* INPUT_KEY：客户端 -> 服务端。 */
struct RrpKeyInput {
    uint8_t  scancode;   /* PS/2 Set 1 扫描码（不含 0x80 释放位） */
    uint8_t  down;       /* 1 = 按下，0 = 抬起 */
    uint8_t  extended;   /* 1 = 需要 0xE0 前缀 */
    uint8_t  reserved;
};

/* PING / PONG：seq 回显，aux 保留。 */

/* DISCONNECT：任一方发送后立即关闭会话。aux = 原因码。 */
#define RRP_CLOSE_NORMAL       0u
#define RRP_CLOSE_KICKED       1u   /* 被控端执行了 remote kickall */
#define RRP_CLOSE_PROTOCOL     2u
#define RRP_CLOSE_TIMEOUT      3u
#define RRP_CLOSE_REPLACED     4u

/* ERROR：服务端 -> 客户端。aux = RRP_ERR_*。 */
#define RRP_ERR_NONE           0u
#define RRP_ERR_VERSION        1u
#define RRP_ERR_BUSY           2u
#define RRP_ERR_BAD_FRAME      3u
#define RRP_ERR_INTERNAL       4u
#define RRP_ERR_PROTOCOL       5u

enum {
    RRP_MSG_HELLO       = 1,
    RRP_MSG_HELLO_ACK   = 2,
    RRP_MSG_FRAME_BEGIN = 3,
    RRP_MSG_FRAME_TILE  = 4,
    RRP_MSG_FRAME_END   = 5,
    RRP_MSG_INPUT_MOUSE = 6,
    RRP_MSG_INPUT_KEY   = 7,
    RRP_MSG_PING        = 8,
    RRP_MSG_PONG        = 9,
    RRP_MSG_DISCONNECT  = 10,
    RRP_MSG_ERROR       = 11
};

/* HELLO capabilities。 */
#define RRP_CAP_MOUSE       0x0001u
#define RRP_CAP_KEYBOARD    0x0002u
#define RRP_CAP_WHEEL       0x0004u

/* HELLO_ACK flags。 */
#define RRP_SRV_FLAG_INPUT  0x0001u   /* 服务端允许注入输入 */
#define RRP_SRV_FLAG_FULL   0x0002u   /* 下一帧一定是全量帧 */

/* tile 编码方式（载荷第一个字节）。 */
#define RRP_TILE_RAW        0u
#define RRP_TILE_RLE        1u

/* RLE run：uint16 count（1..4096） + uint32 bgra。 */
#define RRP_RLE_RUN_BYTES   6u

/* ---------- 服务端本地配置 ---------- */

#define RRP_CFG_PATH        "etc\\remote.cfg"
#define RRP_KEY_PATH        "etc\\remote.key"
#define RRP_CFG_MAX_BYTES   4096u
#define RRP_KEY_FILE_BYTES  (RRP_PSK_HEX_CHARS + 2u)  /* 64 hex + CRLF */

/* 功能开关（remote.cfg 的键）。默认全部关闭。 */
struct RrpConfig {
    uint32_t enabled;      /* 0 = 默认关闭；1 = 允许监听 */
    uint32_t port;         /* 1024..65535，默认 8443 */
    uint32_t allow_input;  /* 1 = 允许鼠标键盘注入（默认 1） */
    uint32_t max_fps;      /* 1..60，默认 30 */
};

/* 内核与被控端共享的会话统计（SYS_REMOTE_QUERY）。 */
struct RrpStatus {
    uint32_t supported;    /* 1 = 内核具备全部远程能力 */
    uint32_t enabled;      /* 1 = 服务正在监听 */
    uint32_t connected;    /* 当前是否有控制端 */
    uint32_t sessions;     /* 累计接受的会话数 */
    uint32_t kicked;       /* 累计被 kickall 断开的会话数 */
    uint32_t last_error;   /* 最近一次协议/TLS 错误（RRP_ERR_*） */
    uint32_t kick_seq;     /* 内核 kickall 计数器，被控端据此断开全部会话 */
    uint32_t reserved;
};

#pragma pack(pop)

/* ---------- 小端读写辅助（三端共用） ---------- */

static inline uint16_t rrp_rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static inline uint32_t rrp_rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline void rrp_wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}
static inline void rrp_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

/* 判断一个 tile 索引是否在协议网格内。 */
static inline int rrp_tile_valid(uint32_t idx) {
    return idx < RRP_TILE_COUNT;
}

/* 由 tile 索引求左上角坐标（协议画面内）。 */
static inline void rrp_tile_origin(uint32_t idx, uint32_t *x, uint32_t *y) {
    uint32_t col = idx % RRP_TILE_COLS;
    uint32_t row = idx / RRP_TILE_COLS;
    *x = col * RRP_TILE_SIZE;
    *y = row * RRP_TILE_SIZE;
}

#endif /* SAYLTER_REMOTE_PROTO_H */
