// json.h —— 极简 JSON 解析器（header-only，无第三方依赖）
// 只做一件事：把接口返回的 JSON 解析成可遍历的树。
// 支持 object / array / string / number / bool / null，字符串支持 \uXXXX 转 UTF-8。
#pragma once

#include <cmath>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace nj {

enum class Type { Null, Bool, Number, String, Array, Object };

struct Value {
    Type type = Type::Null;
    bool boolean = false;
    double number = 0;
    std::string str;
    std::vector<Value> arr;
    std::vector<std::pair<std::string, Value>> obj;

    bool is_object() const { return type == Type::Object; }
    bool is_array() const { return type == Type::Array; }

    const Value* find(const char* key) const {
        if (type != Type::Object) return nullptr;
        for (const auto& kv : obj) {
            if (kv.first == key) return &kv.second;
        }
        return nullptr;
    }

    const Value* at(size_t i) const {
        if (type != Type::Array || i >= arr.size()) return nullptr;
        return &arr[i];
    }

    size_t size() const {
        if (type == Type::Array) return arr.size();
        if (type == Type::Object) return obj.size();
        return 0;
    }

    // 取字符串字段；不存在或类型不对时返回 def
    std::string get_str(const char* key, const std::string& def = std::string()) const {
        const Value* v = find(key);
        return (v && v->type == Type::String) ? v->str : def;
    }

    // 取整数字段；接口里 id 有时是数字有时是字符串，两种都吃
    int64_t get_int(const char* key, int64_t def = 0) const {
        const Value* v = find(key);
        if (!v) return def;
        if (v->type == Type::Number) return static_cast<int64_t>(std::llround(v->number));
        if (v->type == Type::String) {
            try {
                return std::stoll(v->str);
            } catch (...) {
                return def;
            }
        }
        return def;
    }
};

class Parser {
public:
    explicit Parser(const std::string& text) : p_(text.c_str()), end_(text.c_str() + text.size()) {}

    bool parse(Value& out) {
        skip_ws();
        if (!parse_value(out)) return false;
        skip_ws();
        if (p_ != end_) {
            fail("trailing characters");
            return false;
        }
        return true;
    }

    const std::string& error() const { return err_; }

private:
    const char* p_;
    const char* end_;
    std::string err_;

    void fail(const char* msg) {
        if (err_.empty()) err_ = msg;
    }

    void skip_ws() {
        while (p_ < end_ && (*p_ == ' ' || *p_ == '\t' || *p_ == '\r' || *p_ == '\n')) ++p_;
    }

    bool parse_value(Value& out) {
        if (p_ >= end_) {
            fail("unexpected end");
            return false;
        }
        switch (*p_) {
            case '{': return parse_object(out);
            case '[': return parse_array(out);
            case '"': out.type = Type::String; return parse_string(out.str);
            case 't':
                if (end_ - p_ >= 4 && std::string(p_, 4) == "true") { p_ += 4; out.type = Type::Bool; out.boolean = true; return true; }
                fail("bad literal"); return false;
            case 'f':
                if (end_ - p_ >= 5 && std::string(p_, 5) == "false") { p_ += 5; out.type = Type::Bool; out.boolean = false; return true; }
                fail("bad literal"); return false;
            case 'n':
                if (end_ - p_ >= 4 && std::string(p_, 4) == "null") { p_ += 4; out.type = Type::Null; return true; }
                fail("bad literal"); return false;
            default: return parse_number(out);
        }
    }

    bool parse_number(Value& out) {
        const char* start = p_;
        if (p_ < end_ && (*p_ == '-' || *p_ == '+')) ++p_;
        bool digits = false;
        while (p_ < end_ && ((*p_ >= '0' && *p_ <= '9') || *p_ == '.' || *p_ == 'e' || *p_ == 'E' || *p_ == '-' || *p_ == '+')) {
            if (*p_ >= '0' && *p_ <= '9') digits = true;
            ++p_;
        }
        if (!digits) {
            fail("bad number");
            return false;
        }
        std::string token(start, p_);
        try {
            out.type = Type::Number;
            out.number = std::stod(token);
            return true;
        } catch (...) {
            fail("bad number");
            return false;
        }
    }

    static void append_utf8(std::string& out, uint32_t cp) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool parse_hex4(uint32_t& out) {
        if (end_ - p_ < 4) {
            fail("short \\u escape");
            return false;
        }
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = *p_++;
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(c - 'A' + 10);
            else { fail("bad \\u escape"); return false; }
        }
        out = v;
        return true;
    }

    bool parse_string(std::string& out) {
        out.clear();
        if (p_ >= end_ || *p_ != '"') {
            fail("expected string");
            return false;
        }
        ++p_;
        while (p_ < end_) {
            char c = *p_++;
            if (c == '"') return true;
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (p_ >= end_) break;
            char esc = *p_++;
            switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!parse_hex4(cp)) return false;
                    // 代理对：高代理 D800-DBFF 后面必须跟低代理 DC00-DFFF
                    if (cp >= 0xD800 && cp <= 0xDBFF && end_ - p_ >= 6 && p_[0] == '\\' && p_[1] == 'u') {
                        const char* save = p_;
                        p_ += 2;
                        uint32_t low = 0;
                        if (parse_hex4(low) && low >= 0xDC00 && low <= 0xDFFF) {
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                        } else {
                            p_ = save;
                        }
                    }
                    append_utf8(out, cp);
                    break;
                }
                default: fail("bad escape"); return false;
            }
        }
        fail("unterminated string");
        return false;
    }

    bool parse_array(Value& out) {
        out.type = Type::Array;
        ++p_;  // '['
        skip_ws();
        if (p_ < end_ && *p_ == ']') {
            ++p_;
            return true;
        }
        for (;;) {
            Value item;
            skip_ws();
            if (!parse_value(item)) return false;
            out.arr.push_back(std::move(item));
            skip_ws();
            if (p_ >= end_) { fail("unterminated array"); return false; }
            if (*p_ == ',') { ++p_; continue; }
            if (*p_ == ']') { ++p_; return true; }
            fail("expected , or ]");
            return false;
        }
    }

    bool parse_object(Value& out) {
        out.type = Type::Object;
        ++p_;  // '{'
        skip_ws();
        if (p_ < end_ && *p_ == '}') {
            ++p_;
            return true;
        }
        for (;;) {
            skip_ws();
            std::string key;
            if (!parse_string(key)) return false;
            skip_ws();
            if (p_ >= end_ || *p_ != ':') {
                fail("expected :");
                return false;
            }
            ++p_;
            skip_ws();
            Value val;
            if (!parse_value(val)) return false;
            out.obj.emplace_back(std::move(key), std::move(val));
            skip_ws();
            if (p_ >= end_) { fail("unterminated object"); return false; }
            if (*p_ == ',') { ++p_; continue; }
            if (*p_ == '}') { ++p_; return true; }
            fail("expected , or }");
            return false;
        }
    }
};

inline bool parse(const std::string& text, Value& out, std::string* err = nullptr) {
    Parser p(text);
    bool ok = p.parse(out);
    if (!ok && err) *err = p.error();
    return ok;
}

}  // namespace nj
