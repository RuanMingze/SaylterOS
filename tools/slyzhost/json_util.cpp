/* ============================================================
 * json_util.cpp - 本工具需要的 JSON 输出与文本小工具
 * ------------------------------------------------------------
 * 为什么不引第三方库：这个工具要被 VS Code 扩展在任意开发机上
 * 直接调用，构建链里只允许出现 gcc/g++。JSON 这一侧我们只需要
 * "构造"，不需要"解析"，手写反而更容易保证字节级可控。
 *
 * 转义规则按 RFC 8259 执行：控制字符一律 \u00XX，非 ASCII 原样
 * 输出（调用方给的都是 UTF-8）。这样中文路径不会被转成乱码。
 * ============================================================ */

#include "slyzhost.h"

#include <cstdio>
#include <cstring>

namespace slyzhost {

/* ============================================================
 * JSON 字符串转义
 * ============================================================ */

static void append_hex4(std::string& out, unsigned v) {
    static const char* hex = "0123456789abcdef";
    out += '\\';
    out += 'u';
    out += hex[(v >> 12) & 0xF];
    out += hex[(v >> 8) & 0xF];
    out += hex[(v >> 4) & 0xF];
    out += hex[v & 0xF];
}

void json_append_quoted(std::string& out, const char* s, size_t n) {
    out += '"';
    if (s) {
        for (size_t i = 0; i < n; i++) {
            unsigned char c = (unsigned char)s[i];
            switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            default:
                if (c < 0x20) {
                    append_hex4(out, c);
                } else {
                    out += (char)c;
                }
                break;
            }
        }
    }
    out += '"';
}

void json_append_quoted(std::string& out, const std::string& s) {
    json_append_quoted(out, s.c_str(), s.size());
}

/* ============================================================
 * JsonWriter
 * ============================================================ */

JsonWriter::JsonWriter() {
    out_.reserve(4096);
}

void JsonWriter::newline_indent(size_t depth) {
    /* 缩进只为调试方便；扩展侧用 JSON.parse，不关心空白。
     * depth 直接就是"要缩进几组两空格"。 */
    out_ += '\n';
    for (size_t i = 0; i < depth; i++) out_ += "  ";
}

void JsonWriter::before_value() {
    if (first_.empty()) return;

    /* key() 已经处理过逗号与缩进，紧跟其后的值不能再插一次，
     * 否则会写出 "k": ,v 这种非法 JSON。 */
    if (pending_key_) {
        pending_key_ = false;
        return;
    }

    if (!first_.back()) out_ += ',';
    first_.back() = false;
    newline_indent(first_.size());
}

void JsonWriter::begin_object() {
    /* 容器也可以是一个"值"：出现在数组里要补逗号与缩进，
     * 出现在 key() 之后则什么都不用补（pending_key_ 会拦住）。
     * 少了这一句就会写出 [{...}{...}] 这种非法 JSON。 */
    before_value();
    out_ += '{';
    first_.push_back(true);
    object_.push_back(true);
}

void JsonWriter::end_object() {
    if (first_.empty() || !object_.back()) {
        out_ += '}';
        if (!first_.empty()) { first_.pop_back(); object_.pop_back(); }
        return;
    }
    /* 闭合括号与开启它的那一行对齐：出栈后再按父层深度换行。 */
    bool was_empty = first_.back();
    first_.pop_back();
    object_.pop_back();
    if (!was_empty) newline_indent(first_.size());
    out_ += '}';
}

void JsonWriter::begin_array() {
    before_value();
    out_ += '[';
    first_.push_back(true);
    object_.push_back(false);
}

void JsonWriter::end_array() {
    if (first_.empty() || object_.back()) {
        out_ += ']';
        if (!first_.empty()) { first_.pop_back(); object_.pop_back(); }
        return;
    }
    bool was_empty = first_.back();
    first_.pop_back();
    object_.pop_back();
    if (!was_empty) newline_indent(first_.size());
    out_ += ']';
}

void JsonWriter::key(const char* k) {
    if (first_.empty() || !object_.back()) return;
    if (!first_.back()) out_ += ',';
    first_.back() = false;
    newline_indent(first_.size());
    json_append_quoted(out_, k, std::strlen(k));
    out_ += ": ";
    pending_key_ = true;
}

void JsonWriter::value_string(const char* s) {
    before_value();
    json_append_quoted(out_, s, s ? std::strlen(s) : 0);
}

void JsonWriter::value_string(const std::string& s) {
    before_value();
    json_append_quoted(out_, s);
}

void JsonWriter::value_string_len(const char* s, size_t n) {
    before_value();
    json_append_quoted(out_, s, n);
}

void JsonWriter::value_int(int64_t v) {
    before_value();
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%lld", (long long)v);
    out_ += buf;
}

void JsonWriter::value_bool(bool v) {
    before_value();
    out_ += v ? "true" : "false";
}

void JsonWriter::value_null() {
    before_value();
    out_ += "null";
}

void JsonWriter::value_raw(const std::string& raw) {
    before_value();
    out_ += raw;
}

void JsonWriter::field_string(const char* k, const std::string& v) {
    key(k);
    value_string(v);
}

void JsonWriter::field_int(const char* k, int64_t v) {
    key(k);
    value_int(v);
}

void JsonWriter::field_bool(const char* k, bool v) {
    key(k);
    value_bool(v);
}

std::string make_error_json(const char* kind, const std::string& message) {
    JsonWriter w;
    w.begin_object();
    w.field_bool("ok", false);
    w.field_string("error_kind", kind ? kind : "unknown");
    w.field_string("error", message);
    w.end_object();
    return w.text();
}

/* ============================================================
 * Args
 * ============================================================ */

bool Args::has(const char* key) const {
    for (const auto& kv : options) {
        if (kv.first == key) return true;
    }
    return false;
}

std::string Args::get(const char* key, const char* fallback) const {
    for (const auto& kv : options) {
        if (kv.first == key) return kv.second;
    }
    return fallback ? std::string(fallback) : std::string();
}

int64_t Args::get_int(const char* key, int64_t fallback) const {
    for (const auto& kv : options) {
        if (kv.first != key) continue;
        const char* s = kv.second.c_str();
        int neg = 0;
        if (*s == '-' || *s == '+') { neg = (*s == '-'); s++; }
        int64_t v = 0;
        int digits = 0;
        while (*s >= '0' && *s <= '9') {
            v = v * 10 + (*s - '0');
            s++;
            digits++;
        }
        if (!digits) return fallback;
        return neg ? -v : v;
    }
    return fallback;
}

/* ============================================================
 * 文本小工具
 * ============================================================ */

bool equals_ignore_case(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++) {
        unsigned char x = (unsigned char)a[i];
        unsigned char y = (unsigned char)b[i];
        if (x >= 'A' && x <= 'Z') x = (unsigned char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (unsigned char)(y - 'A' + 'a');
        if (x != y) return false;
    }
    return true;
}

} /* namespace slyzhost */
