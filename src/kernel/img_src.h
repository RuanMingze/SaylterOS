/* ============================================================
 * img_src.h - 远程磁盘镜像的按需读取器
 * ------------------------------------------------------------
 * sfc repair --full 的修复源是服务器上的完整磁盘镜像。内核堆只有
 * 6MB，不可能把 128MB 镜像整体读入内存，因此这里把镜像当成一个
 * 只读的随机访问块设备：
 *
 *   - 打开时用 HTTP Range 读取 512 字节探测服务器是否支持 206；
 *   - 读取以 64KB 窗口为单位，窗口内命中直接内存拷贝；
 *   - 窗口未命中时发起一次 Range 请求，并带三次重试。
 *
 * 镜像总长度来自 Content-Range，用于边界检查和容量预检。
 * 只支持 http:// 与 https://。
 * ============================================================ */

#ifndef IMG_SRC_H
#define IMG_SRC_H

#include <stdint.h>

#define IMG_SRC_WINDOW_BYTES (64u * 1024u)
#define IMG_SRC_IO_BYTES     (IMG_SRC_WINDOW_BYTES + 8192u)

struct ImgSrc {
    char     url[512];
    uint32_t total;        /* 镜像总字节数（来自 Content-Range） */
    int      ready;

    uint8_t  win[IMG_SRC_WINDOW_BYTES];
    uint32_t win_off;
    uint32_t win_len;
    int      win_valid;

    uint8_t  io[IMG_SRC_IO_BYTES];
};

/* 打开镜像源并探测 Range 支持。
 * 成功返回 0；失败返回 NET_HTTP_ERR_*（见 net.h）。 */
int img_src_open(struct ImgSrc *src, const char *url);

/* 关闭镜像源。当前实现使用短连接，只需清状态。 */
void img_src_close(struct ImgSrc *src);

/* 读取 [off, off+len)。成功返回 1，失败返回 0。 */
int img_src_read(struct ImgSrc *src, uint32_t off, void *buf, uint32_t len);

/* 镜像总字节数。 */
uint32_t img_src_size(const struct ImgSrc *src);

#endif /* IMG_SRC_H */
