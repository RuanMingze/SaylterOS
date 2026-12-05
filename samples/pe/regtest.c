/* ============================================================
 * samples/pe/regtest.c - EXE 注册表重定向验收
 * ------------------------------------------------------------
 * 期望：
 *   - HKCU\Software\SaylterOS\theme      -> etc\system.cfg 的 theme=light
 *   - HKCU\Software\SaylterOS\timezone   -> etc\system.cfg 的 timezone=9
 *   - 未知系统键                         -> ERROR_NOT_SUPPORTED (50)
 *   - HKCU\Software\<App>\...            -> etc\apps\regtest.cfg
 *   - HKLM\SYSTEM\...                    -> ERROR_NOT_SUPPORTED (50)
 * ============================================================ */

#include <stdio.h>
#include <windows.h>

static void show(const char *what, LONG st) {
    printf("  %-42s -> %ld\n", what, (long)st);
}

int main(void) {
    HKEY k = NULL;
    DWORD disp = 0;
    DWORD tz = 9;
    char buf[128];
    DWORD cb = sizeof(buf);
    DWORD type = 0;
    LONG st;

    printf("SaylterOS registry redirection test\n");

    st = RegCreateKeyExA(HKEY_CURRENT_USER, "Software\\SaylterOS", 0, NULL, 0,
                         KEY_ALL_ACCESS, NULL, &k, &disp);
    show("Create HKCU\\Software\\SaylterOS", st);

    st = RegSetValueExA(k, "theme", 0, REG_SZ,
                        (const BYTE *)"light", 6);
    show("Set SaylterOS\\theme=light", st);

    st = RegSetValueExA(k, "timezone", 0, REG_DWORD,
                        (const BYTE *)&tz, 4);
    show("Set SaylterOS\\timezone=9", st);

    st = RegSetValueExA(k, "not_a_setting", 0, REG_SZ,
                        (const BYTE *)"x", 2);
    show("Set unsupported SaylterOS\\not_a_setting", st);
    RegCloseKey(k);

    st = RegOpenKeyExA(HKEY_CURRENT_USER, "Software\\SaylterOS", 0,
                       KEY_READ, &k);
    cb = sizeof(buf);
    type = 0;
    st = RegQueryValueExA(k, "theme", NULL, &type, (BYTE *)buf, &cb);
    printf("  Query SaylterOS\\theme -> st=%ld type=%lu value=%s\n",
           (long)st, (unsigned long)type, buf);
    RegCloseKey(k);

    st = RegCreateKeyExA(HKEY_CURRENT_USER, "Software\\RegTestApp", 0, NULL, 0,
                         KEY_ALL_ACCESS, NULL, &k, &disp);
    show("Create HKCU\\Software\\RegTestApp", st);
    st = RegSetValueExA(k, "WindowX", 0, REG_SZ,
                        (const BYTE *)"120", 4);
    show("Set RegTestApp\\WindowX=120", st);
    cb = sizeof(buf);
    type = 0;
    st = RegQueryValueExA(k, "WindowX", NULL, &type, (BYTE *)buf, &cb);
    printf("  Query RegTestApp\\WindowX -> st=%ld value=%s\n",
           (long)st, buf);
    RegCloseKey(k);

    st = RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet", 0,
                       KEY_READ, &k);
    show("Open HKLM\\SYSTEM\\CurrentControlSet", st);
    st = RegSetValueExA(k, "Test", 0, REG_SZ, (const BYTE *)"x", 2);
    show("Set HKLM\\SYSTEM\\... (must be 50)", st);
    if (k) RegCloseKey(k);

    printf("registry test done\n");
    return 0;
}
