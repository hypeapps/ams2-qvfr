// A small JSON reader for GitHub's releases list and VectorXR's settings: objects, arrays, strings (\u escapes to UTF-8), numbers kept as their
// text, true, false and null.
#pragma once

#include <string>
#include <utility>
#include <vector>

namespace qvfr::config::json {

struct Value {
    enum class Type { Null, Bool, Number, String, Array, Object } type = Type::Null;
    bool boolean = false;
    std::string text;  // a string's value, or a number as written
    std::vector<Value> items;
    std::vector<std::pair<std::string, Value>> members;

    const Value* Find(const char* key) const;  // an object's member, null when missing
    std::string Str(const char* key) const;    // a string member, empty when missing or not a string
    bool Flag(const char* key) const;          // a bool member, false when missing
};

// False when `text` is not one JSON value (with whitespace around it).
bool Parse(const std::string& text, Value& out);

}  // namespace qvfr::config::json
