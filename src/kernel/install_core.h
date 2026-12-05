/* ============================================================
 * install_core.h - 安装写入与首次启动承接
 * ============================================================ */

#ifndef SAYLTER_INSTALL_CORE_H
#define SAYLTER_INSTALL_CORE_H

#include <stdint.h>
#include "../include/install_marker.h"

#ifdef __cplusplus
extern "C" {
#endif

enum InstallStage {
    INST_STAGE_PREP = 0,
    INST_STAGE_COPY,
    INST_STAGE_VERIFY,
    INST_STAGE_FINISH,
    INST_STAGE_DONE
};

enum InstallResult {
    INST_OK = 0,
    INST_ERR_SOURCE_BACKEND,
    INST_ERR_NO_TARGET,
    INST_ERR_TARGET_SMALL,
    INST_ERR_SOURCE_READ,
    INST_ERR_TARGET_WRITE,
    INST_ERR_VERIFY,
    INST_ERR_ACCOUNT,
    INST_ERR_MARKER
};

struct InstallOptions {
    char     username[24];
    char     password[32];
    uint8_t  boot_mode;        /* 0=tty, 1=gui */
    uint8_t  lang;             /* 0=en, 1=zh */
    uint8_t  region_id;
    int8_t   timezone;
    uint32_t payload_sectors;
};

typedef void (*InstallProgressFn)(int percent, int stage, void *ctx);

int install_execute(const struct InstallOptions *opt,
                    InstallProgressFn cb, void *ctx);

/* 目标盘首次启动：导入安装向导创建的用户，成功后清标记。 */
int install_apply_first_boot(void);

#ifdef __cplusplus
}
#endif

#endif /* SAYLTER_INSTALL_CORE_H */
