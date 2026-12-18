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
#define SLYZ3_SYM_NAME_MAX 96
#define SLYZ3_SYM_DETAIL_MAX 160

typedef struct {
    int  line;        /* 1-based，与编译器内部一致 */
    int  col;         /* 1-based，按字节计数 */
    int  severity;    /* 0 = error，1 = warning */
    char message[SLYZ3_LSP_MSG_MAX];
} Slyz3LspDiag;

typedef enum {
    SLYZ3_SYM_GLOBAL = 0,   /* state xxx */
    SLYZ3_SYM_FUNCTION,     /* fn xxx(...) */
    SLYZ3_SYM_PARAM,        /* 函数参数 */
    SLYZ3_SYM_LOCAL,        /* 函数体里的 let */
    SLYZ3_SYM_HANDLER,      /* on start / click / key / tick */
    SLYZ3_SYM_BUILTIN       /* 编译器内建函数，如 fs.write */
} Slyz3SymbolKind;

typedef struct {
    char name[SLYZ3_SYM_NAME_MAX];
    char detail[SLYZ3_SYM_DETAIL_MAX];
    int  kind;              /* Slyz3SymbolKind */
    int  line;              /* 声明位置，1-based */
    int  col;
    int  owner;             /* 所属函数下标；-1 表示不属于任何函数 */
} Slyz3Symbol;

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
 * 收集最近一次分析产生的符号。
 *
 * @param out 输出缓冲区
 * @param max 容量（条）
 * @return 实际写入条数
 *
 * 符号来自编译器自己的 AST，因此与命令行看到的名字、签名完全一致。
 * 内置函数不包含在内，用 slyz3_builtin_* 单独查询。
 */
int slyz3_collect_symbols(Slyz3Symbol *out, int max);

/** 编译器内建函数数量。 */
int slyz3_builtin_count(void);

/**
 * 取第 index 个内建函数的签名。
 *
 * @param index    0 ~ slyz3_builtin_count()-1
 * @param name     输出：函数名，如 "fs.write"
 * @param name_size name 缓冲大小
 * @param argc     输出：参数个数
 * @return 1 表示成功，0 表示下标越界
 */
int slyz3_builtin_at(int index, char *name, int name_size, int *argc);

/** 语言关键字数量（以 0 结尾的静态表，这里返回有效条目数）。 */
int slyz3_keyword_count(void);

/** 取第 index 个关键字，返回 1 表示成功。 */
int slyz3_keyword_at(int index, char *out, int out_size);

typedef enum {
    SLYZ3_TOK_KEYWORD = 0,
    SLYZ3_TOK_IDENT,
    SLYZ3_TOK_NUMBER,
    SLYZ3_TOK_STRING,
    SLYZ3_TOK_PUNCT
} Slyz3TokenKind;

typedef struct {
    int start;      /* 起始字节偏移 */
    int end;        /* 结束字节偏移（不含） */
    int kind;       /* Slyz3TokenKind */
} Slyz3Token;

/**
 * 扫描一份源码的词法单元，供语义高亮使用。
 *
 * 扫描复用编译器的 lex_next，因此关键字集合、字符串转义、注释跳过规则
 * 与真实编译完全一致。注释不会产生 token（由编辑器自身的语法着色处理）。
 * 遇到未终止字符串等致命词法错误时，返回已经扫描到的部分，不中断服务。
 *
 * @return 实际写入的 token 数
 */
int slyz3_scan_tokens(const char *src, int len, Slyz3Token *out, int max);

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
