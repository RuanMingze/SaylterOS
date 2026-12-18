#ifndef SLYZ3_LSP_H
#define SLYZ3_LSP_H

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================
 * slyz3_lsp.h - SLYZ v3 语言服务器的内部接口
 * ------------------------------------------------------------
 * 协议层（slyz3_lsp.c）只负责 JSON-RPC、文档同步与消息分发；
 * 所有语法/语义判断都由编译器本体（slyz3c.c）提供，避免出现
 * "编辑器认一套、编译器认另一套"的双标准。
 * ============================================================ */

#define SLYZ3_LSP_MSG_MAX 512

typedef struct {
    int  line;        /* 1-based，与编译器内部一致 */
    int  col;         /* 1-based，按字节计数 */
    int  severity;    /* 0 = error，1 = warning */
    char message[SLYZ3_LSP_MSG_MAX];
} Slyz3LspDiag;

/**
 * 分析一份内存中的源码。
 *
 * @param path 源文件路径，仅用于诊断定位
 * @param src  源码字节（UTF-8）
 * @param len  字节数
 * @param out  诊断输出缓冲区
 * @param max  缓冲区容量（条）
 * @return 实际写入的诊断条数
 *
 * 该函数复用编译器的全局状态，因此不可重入；LSP 服务是单线程的，
 * 每次 didChange 之后串行调用一次即可。
 */
int slyz3_analyze_source(const char *path, const char *src, int len,
                         Slyz3LspDiag *out, int max);

/**
 * LSP 服务主循环：从 stdin 读 Content-Length 帧，向 stdout 写响应，
 * 直到收到 exit 通知或 stdin 关闭。
 *
 * @return 进程退出码（0 正常退出）
 */
int slyz3_lsp_run(void);

#ifdef __cplusplus
}
#endif

#endif /* SLYZ3_LSP_H */
