/* ============================================================
 * install_text.h - 安装向导双语文案
 * ============================================================ */

#ifndef SAYLTER_INSTALL_TEXT_H
#define SAYLTER_INSTALL_TEXT_H

#ifdef __cplusplus
extern "C" {
#endif

enum {
    IT_APP_TITLE = 0,
    IT_APP_SUBTITLE,
    IT_STEP_OF,
    IT_STEP_REGION,
    IT_REGION_HINT,
    IT_STEP_USER,
    IT_USER_HINT,
    IT_USERNAME,
    IT_PASSWORD,
    IT_CONFIRM,
    IT_STEP_BOOT,
    IT_BOOT_HINT,
    IT_BOOT_GUI,
    IT_BOOT_GUI_DESC,
    IT_BOOT_TTY,
    IT_BOOT_TTY_DESC,
    IT_STEP_PROGRESS,
    IT_PROGRESS_PREP,
    IT_PROGRESS_COPY,
    IT_PROGRESS_VERIFY,
    IT_PROGRESS_FINISH,
    IT_STEP_DONE,
    IT_STEP_ERROR,
    IT_DONE_HINT,
    IT_DONE_USER,
    IT_DONE_REGION,
    IT_DONE_BOOT,
    IT_BTN_NEXT,
    IT_BTN_BACK,
    IT_BTN_INSTALL,
    IT_BTN_REBOOT,
    IT_BTN_RETRY,
    IT_BTN_SHUTDOWN,
    IT_ERR_NAME,
    IT_ERR_PASS_SHORT,
    IT_ERR_PASS_MISMATCH,
    IT_ERR_NO_TARGET,
    IT_ERR_TARGET_SMALL,
    IT_ERR_SOURCE,
    IT_ERR_WRITE,
    IT_ERR_VERIFY,
    IT_ERR_VBE,
    IT_FULL_NOTE,
    IT_COUNT
};

/* lang: 0 = English, 1 = 简体中文 */
const char *install_text(int id, int lang);

#ifdef __cplusplus
}
#endif

#endif /* SAYLTER_INSTALL_TEXT_H */
