// The little of JSON that's needed to read GitHub's answers and a browser's settings.
#pragma once
#include <string>
#include <string_view>
#include <vector>

namespace json {
/// What comes after `"key":` in `json`. A quote inside a JSON string is always written \", so text in a release's notes can't
/// look like a key.
inline std::string_view valueOf(std::string_view json, const std::string& key) {
    const std::string quoted = "\"" + key + "\"";
    for (size_t at = json.find(quoted); at != std::string_view::npos; at = json.find(quoted, at + 1)) {
        size_t i = json.find_first_not_of(" \t\r\n", at + quoted.size());
        if (i == std::string_view::npos || json[i] != ':') continue;
        i = json.find_first_not_of(" \t\r\n", i + 1);
        return i == std::string_view::npos ? std::string_view() : json.substr(i);
    }
    return {};
}

/// The objects in a JSON list, each with everything in it.
inline std::vector<std::string_view> objectsIn(std::string_view list) {
    std::vector<std::string_view> objects;
    int depth = 0;
    size_t start = 0;
    bool inString = false;
    for (size_t i = 0; i < list.size(); i++) {
        const char c = list[i];
        if (inString) {
            if (c == '\\') i++;
            else if (c == '"') inString = false;
        } else if (c == '"') {
            inString = true;
        } else if (c == '{') {
            if (depth++ == 0) start = i;
        } else if (c == '}' && depth > 0 && --depth == 0) {
            objects.push_back(list.substr(start, i - start + 1));
        }
    }
    return objects;
}
}
