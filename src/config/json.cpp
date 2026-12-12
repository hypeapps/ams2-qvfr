#include "json.h"

#include <cstring>

namespace qvfr::config::json {

namespace {

constexpr int kMaxDepth = 64;

struct Reader {
    const char* p;
    const char* end;

    void Space() {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) ++p;
    }
    bool Literal(const char* word) {
        const size_t n = strlen(word);
        if ((size_t)(end - p) < n || memcmp(p, word, n) != 0) return false;
        p += n;
        return true;
    }
    static void Utf8(unsigned c, std::string& out) {
        if (c < 0x80) {
            out += (char)c;
        } else if (c < 0x800) {
            out += (char)(0xC0 | (c >> 6));
            out += (char)(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            out += (char)(0xE0 | (c >> 12));
            out += (char)(0x80 | ((c >> 6) & 0x3F));
            out += (char)(0x80 | (c & 0x3F));
        } else {
            out += (char)(0xF0 | (c >> 18));
            out += (char)(0x80 | ((c >> 12) & 0x3F));
            out += (char)(0x80 | ((c >> 6) & 0x3F));
            out += (char)(0x80 | (c & 0x3F));
        }
    }
    bool Hex4(unsigned& c) {
        if (end - p < 4) return false;
        c = 0;
        for (int i = 0; i < 4; ++i, ++p) {
            const char h = *p;
            c <<= 4;
            if (h >= '0' && h <= '9') c |= (unsigned)(h - '0');
            else if (h >= 'a' && h <= 'f') c |= (unsigned)(h - 'a' + 10);
            else if (h >= 'A' && h <= 'F') c |= (unsigned)(h - 'A' + 10);
            else return false;
        }
        return true;
    }
    bool String(std::string& out) {
        if (p >= end || *p != '"') return false;
        ++p;
        while (p < end && *p != '"') {
            if ((unsigned char)*p < 0x20) return false;
            if (*p != '\\') {
                out += *p++;
                continue;
            }
            if (++p >= end) return false;
            const char e = *p++;
            switch (e) {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u': {
                unsigned c = 0;
                if (!Hex4(c)) return false;
                if (c >= 0xD800 && c < 0xDC00 && end - p >= 6 && p[0] == '\\' && p[1] == 'u') {
                    p += 2;
                    unsigned lo = 0;
                    if (!Hex4(lo) || lo < 0xDC00 || lo > 0xDFFF) return false;
                    c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
                }
                Utf8(c, out);
                break;
            }
            default: return false;
            }
        }
        if (p >= end) return false;
        ++p;
        return true;
    }
    bool Number(std::string& out) {
        const char* s = p;
        if (p < end && *p == '-') ++p;
        const char* digits = p;
        while (p < end && ((*p >= '0' && *p <= '9') || *p == '.' || *p == 'e' || *p == 'E' || *p == '+' || *p == '-')) ++p;
        if (p == digits) return false;
        out.assign(s, p);
        return true;
    }
    bool Parse(Value& v, int depth) {
        if (depth > kMaxDepth) return false;
        Space();
        if (p >= end) return false;
        switch (*p) {
        case '{': {
            v.type = Value::Type::Object;
            ++p;
            Space();
            if (p < end && *p == '}') return ++p, true;
            for (;;) {
                Space();
                std::string key;
                if (!String(key)) return false;
                Space();
                if (p >= end || *p != ':') return false;
                ++p;
                v.members.emplace_back(std::move(key), Value{});
                if (!Parse(v.members.back().second, depth + 1)) return false;
                Space();
                if (p < end && *p == ',') {
                    ++p;
                    continue;
                }
                if (p < end && *p == '}') return ++p, true;
                return false;
            }
        }
        case '[': {
            v.type = Value::Type::Array;
            ++p;
            Space();
            if (p < end && *p == ']') return ++p, true;
            for (;;) {
                v.items.emplace_back();
                if (!Parse(v.items.back(), depth + 1)) return false;
                Space();
                if (p < end && *p == ',') {
                    ++p;
                    continue;
                }
                if (p < end && *p == ']') return ++p, true;
                return false;
            }
        }
        case '"': v.type = Value::Type::String; return String(v.text);
        case 't': v.type = Value::Type::Bool; v.boolean = true; return Literal("true");
        case 'f': v.type = Value::Type::Bool; return Literal("false");
        case 'n': v.type = Value::Type::Null; return Literal("null");
        default: v.type = Value::Type::Number; return Number(v.text);
        }
    }
};

}  // namespace

const Value* Value::Find(const char* key) const {
    if (type != Type::Object) return nullptr;
    for (const auto& m : members)
        if (m.first == key) return &m.second;
    return nullptr;
}

std::string Value::Str(const char* key) const {
    const Value* v = Find(key);
    return v && v->type == Type::String ? v->text : std::string();
}

bool Value::Flag(const char* key) const {
    const Value* v = Find(key);
    return v && v->type == Type::Bool && v->boolean;
}

bool Parse(const std::string& text, Value& out) {
    out = Value{};
    Reader r{text.data(), text.data() + text.size()};
    if (!r.Parse(out, 0)) return false;
    r.Space();
    return r.p == r.end;
}

}  // namespace qvfr::config::json
