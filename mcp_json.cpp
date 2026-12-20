#include "mcp_json.h"
#include "rapidjson/include/rapidjson/writer.h"
#include "rapidjson/include/rapidjson/stringbuffer.h"

namespace mcpp_async {
    namespace {
        const rj::Value* member(const rj::Value& v, const char* k) {
            if (!v.IsObject()) return 0;
            rj::Value::ConstMemberIterator it = v.FindMember(k);
            if (it == v.MemberEnd()) return 0;
            return &it->value;
        }
    }

    namespace args {
        bool has(const rj::Value& v, const char* key) {
            return member(v, key) != 0;
        }

        const rj::Value* get(const rj::Value& v, const char* key) { 
            return member(v, key); 
        }

        std::string str(const rj::Value& v, const char* key, const std::string& def) {
            const rj::Value* m = member(v, key);
            if (m && m->IsString()) {
                return std::string(m->GetString(), m->GetStringLength());
            }
            return def;
        }
        int64_t integer(const rj::Value& v, const char* key, int64_t def) {
            const rj::Value* m = member(v, key);
            if (!m) return def;
            if (m->IsInt64())  return m->GetInt64();
            if (m->IsUint64()) return static_cast<int64_t>(m->GetUint64());
            if (m->IsDouble()) return static_cast<int64_t>(m->GetDouble());
            return def;
        }
        double number(const rj::Value& v, const char* key, double def) {
            const rj::Value* m = member(v, key);
            if (m && m->IsNumber()) {
                return m->GetDouble();
            }
            return def;
        }
        bool boolean(const rj::Value& v, const char* key, bool def) {
            const rj::Value* m = member(v, key);
            if (m && m->IsBool()) {
                return m->GetBool();
            }
            return def;
        }
        
    }

    namespace json {
        void addStr(rj::Value& o, const char* k, const std::string& s, Alloc& a) {
            rj::Value v(s, a);
            o.AddMember(rj::StringRef(k), v, a);
        }
        void addInt(rj::Value& o, const char* k, long long n, Alloc& a) {
            rj::Value v(static_cast<int64_t>(n)); o.AddMember(rj::StringRef(k), v, a);
        }
        void addBool(rj::Value& o, const char* k, bool b, Alloc& a) {
            rj::Value v(b); o.AddMember(rj::StringRef(k), v, a);
        }
        void addVal(rj::Value& o, const char* k, rj::Value& v, Alloc& a) {
            o.AddMember(rj::StringRef(k), v, a);   // moves v
        }
        void addKeyVal(rj::Value& o, const std::string& key, rj::Value& v, Alloc& a) {
            rj::Value k(key, a); o.AddMember(k, v, a);
        }
        void pushStr(rj::Value& arr, const std::string& s, Alloc& a) {
            rj::Value v(s, a); arr.PushBack(v, a);
        }
        std::string serialize(const rj::Value& v) {
            rj::StringBuffer sb;
            rj::Writer<rj::StringBuffer> w(sb);
            v.Accept(w);
            return validUtf8(std::string(sb.GetString(), sb.GetSize()));
        }
        // JSON has to be UTF-8, but strings can come from anywhere (a Latin-1 file, a command's output):
        // every byte that isn't part of a valid sequence becomes U+FFFD
        std::string validUtf8(const std::string& s) {
            std::string out;
            size_t kept = 0; // everything before this is already in out
            for (size_t i = 0; i < s.size();) {
                unsigned char c = (unsigned char)s[i];
                size_t len = c < 0x80 ? 1 : c >= 0xC2 && c <= 0xDF ? 2 : (c & 0xF0) == 0xE0 ? 3 : c >= 0xF0 && c <= 0xF4 ? 4 : 0;
                bool ok = len != 0 && i + len <= s.size();
                for (size_t k = 1; ok && k < len; ++k) ok = ((unsigned char)s[i + k] & 0xC0) == 0x80;
                if (ok && len >= 3) {
                    unsigned char d = (unsigned char)s[i + 1];
                    // overlong forms, surrogates, and anything past U+10FFFF
                    if ((c == 0xE0 && d < 0xA0) || (c == 0xED && d > 0x9F) || (c == 0xF0 && d < 0x90) || (c == 0xF4 && d > 0x8F)) ok = false;
                }
                if (ok) { i += len; continue; }
                out.append(s, kept, i - kept);
                out += "\xEF\xBF\xBD";
                kept = ++i;
            }
            if (kept == 0) return s;
            return out.append(s, kept, std::string::npos);
        }
        bool withinDepth(const char* text, size_t len, int maxDepth) {
            int depth = 0;
            bool inString = false, escaped = false;
            for (size_t i = 0; i < len; ++i) {
                char c = text[i];
                if (inString) {
                    if (escaped) escaped = false;
                    else if (c == '\\') escaped = true;
                    else if (c == '"') inString = false;
                }
                else if (c == '"') inString = true;
                else if (c == '[' || c == '{') { if (++depth > maxDepth) return false; }
                else if (c == ']' || c == '}') --depth;
            }
            return true;
        }

        bool parseInto(const std::string& raw, rj::Value& out, Alloc& a) {
            if (!withinDepth(raw.c_str(), raw.size())) return false;
            rj::Document d;
            d.Parse(raw.c_str());
            if (d.HasParseError()) return false;
            out.CopyFrom(d, a);
            return true;
        }
    }
}