// Redaction of the user's name from the session log. Header-only, so the log,
// its tests and any other diagnostic use the same code without linking more.
#pragma once

#include <cstddef>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

namespace dq8::diag {

// What the log prints for a value it could not read.
inline constexpr const char *kUnknown = "desconhecido";

namespace redact_detail {

inline constexpr std::string_view kReplacement = "<user>";

inline bool isSeparator(char c) {
    return c == '/' || c == '\\';
}

// Characters that end a path component without being separators: the ones
// Windows forbids in file names, plus tab and the line breaks.
inline bool endsComponent(char c) {
    switch (c) {
    case '"':
    case ':':
    case '<':
    case '>':
    case '|':
    case '*':
    case '?':
    case '\t':
    case '\r':
    case '\n':
        return true;
    default:
        return isSeparator(c);
    }
}

inline char foldAscii(char c, bool ignoreCase) {
    if (ignoreCase && c >= 'A' && c <= 'Z') {
        return static_cast<char>(c - 'A' + 'a');
    }
    return c;
}

// Equal byte for byte, or equal in ASCII letters when ignoreCase is set. Other
// bytes, such as UTF-8 accents, always compare exactly.
inline bool sameText(std::string_view a, std::string_view b, bool ignoreCase) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (foldAscii(a[i], ignoreCase) != foldAscii(b[i], ignoreCase)) {
            return false;
        }
    }
    return true;
}

// The last component of a path, as the user's name is taken from USERPROFILE
// or HOME.
inline std::string lastComponent(std::string_view path) {
    std::size_t end = path.size();
    while (end > 0 && isSeparator(path[end - 1])) {
        --end;
    }
    std::size_t start = end;
    while (start > 0 && !isSeparator(path[start - 1])) {
        --start;
    }
    return std::string(path.substr(start, end - start));
}

// The value of an environment variable, or an empty string when it is not set.
// MSVC gets the secure variant, which its CRT does not warn about.
inline std::string environmentValue(const char *name) {
#if defined(_MSC_VER)
    char *value = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&value, &length, name) != 0 || value == nullptr) {
        return std::string();
    }
    std::string text(value);
    std::free(value);
    return text;
#else
    const char *value = std::getenv(name);
    return value != nullptr ? std::string(value) : std::string();
#endif
}

// Names of the current user from the environment. Read once by redact().
// Empty or one-letter entries are harmless: redactWith ignores them.
inline std::vector<std::string> environmentNames() {
    std::vector<std::string> names;
    names.push_back(lastComponent(environmentValue("USERPROFILE")));
    names.push_back(lastComponent(environmentValue("HOME")));
    names.push_back(environmentValue("USERNAME"));
    names.push_back(environmentValue("USER"));
    return names;
}

// Windows file names are case-insensitive; other systems are not.
inline constexpr bool kNamesIgnoreCase =
#if defined(_WIN32)
    true;
#else
    false;
#endif

}  // namespace redact_detail

// Replaces each path component that is the user's name with <user>. A
// component is the text between separators (/ or \, a run counts as one) and
// ends at one of " : < > | * ? tab or a line break. A component is redacted
// when the component before it is Users or home, which covers the user's
// profile folder on Windows and macOS and the home folder on Linux, or when it
// equals one of the names. Names shorter than two bytes are ignored. Separators
// and everything else are copied unchanged.
inline std::string redactWith(std::string_view text, const std::vector<std::string> &names,
                              bool ignoreCase) {
    using namespace redact_detail;
    std::string out;
    out.reserve(text.size());
    // True when the last component was Users or home and only separators have
    // come since: the component now is the user's folder.
    bool afterUsersFolder = false;
    std::size_t i = 0;
    while (i < text.size()) {
        const char c = text[i];
        if (isSeparator(c)) {
            out.push_back(c);
            ++i;
            continue;
        }
        if (endsComponent(c)) {
            out.push_back(c);
            afterUsersFolder = false;
            ++i;
            continue;
        }
        const std::size_t start = i;
        while (i < text.size() && !endsComponent(text[i])) {
            ++i;
        }
        const std::string_view component = text.substr(start, i - start);

        bool redacted = afterUsersFolder;
        for (const std::string &name : names) {
            if (!redacted && name.size() >= 2 && sameText(component, name, ignoreCase)) {
                redacted = true;
            }
        }
        if (redacted) {
            out.append(kReplacement);
        } else {
            out.append(component);
        }
        afterUsersFolder = sameText(component, "Users", ignoreCase) ||
                           sameText(component, "home", ignoreCase);
    }
    return out;
}

// redactWith with the names of the current user, read from the environment the
// first time this is called.
inline std::string redact(std::string_view text) {
    static const std::vector<std::string> names = redact_detail::environmentNames();
    return redactWith(text, names, redact_detail::kNamesIgnoreCase);
}

}  // namespace dq8::diag
