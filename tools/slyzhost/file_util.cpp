/* ============================================================
 * file_util.cpp - 宿主侧的文件读写与路径规范化
 * ------------------------------------------------------------
 * 这些函数只服务于"把本地文件搬进卷里"和"把卷里的文件搬出来"。
 * 关键约定：写入一律先落临时文件再改名，避免扩展在写一半时被
 * 用户取消，留下一个长度对但内容截断的文件。
 * ============================================================ */

#include "slyzhost.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace slyzhost {

bool read_file_all(const std::string& path, std::string* out, std::string* err) {
    if (!out) return false;

    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        if (err) *err = "打不开文件：" + path;
        return false;
    }
    if (std::fseek(f, 0, SEEK_END) != 0) {
        std::fclose(f);
        if (err) *err = "无法定位文件末尾：" + path;
        return false;
    }
    long long size = (long long)std::ftell(f);
    if (size < 0) {
        std::fclose(f);
        if (err) *err = "无法读取文件大小：" + path;
        return false;
    }
    std::rewind(f);

    out->clear();
    out->resize((size_t)size);
    if (size > 0) {
        size_t got = std::fread(&(*out)[0], 1, (size_t)size, f);
        std::fclose(f);
        if (got != (size_t)size) {
            out->clear();
            if (err) *err = "读取长度不足：" + path;
            return false;
        }
    } else {
        std::fclose(f);
    }
    return true;
}

bool write_file_all(const std::string& path, const void* data, size_t len,
                    std::string* err) {
    std::string tmp = path + ".slyzhost-tmp";

    std::FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) {
        if (err) *err = "无法创建临时文件：" + tmp;
        return false;
    }
    bool ok = true;
    if (len > 0 && data) {
        ok = std::fwrite(data, 1, len, f) == len;
    }
    if (std::fflush(f) != 0) ok = false;
    if (std::fclose(f) != 0) ok = false;
    if (!ok) {
        std::remove(tmp.c_str());
        if (err) *err = "写入失败：" + tmp;
        return false;
    }

#ifdef _WIN32
    /* Windows 的 rename 在目标存在时失败，这里用 MoveFileEx 覆盖。 */
    std::wstring wtmp, wdst;
    for (char c : tmp) wtmp += (wchar_t)(unsigned char)c;
    for (char c : path) wdst += (wchar_t)(unsigned char)c;
    if (!MoveFileExW(wtmp.c_str(), wdst.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::remove(tmp.c_str());
        if (err) *err = "无法替换目标文件：" + path;
        return false;
    }
#else
    if (std::rename(tmp.c_str(), path.c_str()) != 0) {
        std::remove(tmp.c_str());
        if (err) *err = "无法替换目标文件：" + path;
        return false;
    }
#endif
    return true;
}

std::string normalize_volume_path(const std::string& raw) {
    /* SlyzFS 只认反斜杠。用户从 VS Code 拿到的路径可能是斜杠也可能是
     * 反斜杠，还常带首尾分隔符，这里一次性规整掉。
     * 另外把连续的重复分隔符压成一个，避免 "a\\b" 解析成空组件。 */
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        char ch = c;
        if (ch == '/') ch = '\\';
        if (ch == '\\' && (out.empty() || out.back() == '\\')) continue;
        out += ch;
    }
    while (!out.empty() && out.back() == '\\') out.pop_back();
    while (!out.empty() && out.front() == '\\') out.erase(out.begin());
    return out;
}

} /* namespace slyzhost */
