#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ds {

inline constexpr uint32_t kInvalidNode = UINT32_MAX;

struct Node {
    std::string name;
    uint64_t size = 0;
    uint64_t created = 0;   // unix timestamp (seconds)
    uint64_t modified = 0;  // unix timestamp (seconds)
    uint32_t parent = kInvalidNode;
    uint32_t errors = 0;
    bool is_dir = false;
    bool deleted = false;
    std::vector<uint32_t> children;
};

struct Tree {
    std::string root_path;
    std::vector<Node> nodes;

    uint32_t emplace_node(std::string name, uint32_t parent, bool is_dir,
                          uint64_t size = 0, uint64_t created = 0, uint64_t modified = 0) {
        uint32_t id = static_cast<uint32_t>(nodes.size());
        Node n;
        n.name = std::move(name);
        n.parent = parent;
        n.is_dir = is_dir;
        n.size = size;
        n.created = created;
        n.modified = modified;
        nodes.push_back(std::move(n));
        return id;
    }

    std::string full_path(uint32_t id) const {
        if (id == kInvalidNode || id >= nodes.size()) return {};
        if (id == 0) return root_path;

        std::vector<std::string_view> parts;
        uint32_t cur = id;
        while (cur != 0 && cur != kInvalidNode) {
            parts.push_back(nodes[cur].name);
            cur = nodes[cur].parent;
        }
        std::string out = root_path;
#ifdef _WIN32
        constexpr char kSep = '\\';
#else
        constexpr char kSep = '/';
#endif
        for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
            if (!out.empty() && out.back() != '/' && out.back() != '\\') {
                out.push_back(kSep);
            }
            out.append(*it);
        }
        return out;
    }

    // Итеративно (без рекурсии) суммирует размеры снизу вверх и сортирует детей по убыванию.
    void finalize() {
        if (nodes.empty()) return;
        std::vector<uint32_t> order;
        order.reserve(nodes.size());
        std::vector<uint32_t> stack;
        stack.push_back(0);
        while (!stack.empty()) {
            uint32_t id = stack.back();
            stack.pop_back();
            order.push_back(id);
            for (uint32_t child : nodes[id].children) {
                if (nodes[child].is_dir) {
                    stack.push_back(child);
                }
            }
        }
        for (auto it = order.rbegin(); it != order.rend(); ++it) {
            uint32_t id = *it;
            uint64_t total = 0;
            uint32_t errs = nodes[id].errors;
            for (uint32_t child : nodes[id].children) {
                if (!nodes[child].deleted) {
                    total += nodes[child].size;
                    errs += nodes[child].errors;
                }
            }
            nodes[id].size = total;
            nodes[id].errors = errs;
            std::sort(nodes[id].children.begin(), nodes[id].children.end(),
                      [this](uint32_t a, uint32_t b) {
                          return nodes[a].size > nodes[b].size;
                      });
        }
    }

    // Мгновенное вычитание размера удалённого узла без пересканирования всего диска.
    void mark_deleted_and_subtract(uint32_t id, uint64_t removed_size) {
        if (id == kInvalidNode || id >= nodes.size() || nodes[id].deleted) return;
        nodes[id].deleted = true;
        uint32_t cur = nodes[id].parent;
        while (cur != kInvalidNode) {
            if (nodes[cur].size >= removed_size) {
                nodes[cur].size -= removed_size;
            } else {
                nodes[cur].size = 0;
            }
            std::sort(nodes[cur].children.begin(), nodes[cur].children.end(),
                      [this](uint32_t a, uint32_t b) {
                          if (nodes[a].deleted != nodes[b].deleted) return !nodes[a].deleted;
                          return nodes[a].size > nodes[b].size;
                      });
            cur = nodes[cur].parent;
        }
    }
};

inline std::string to_lower_ascii_utf8(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        // Кириллица UTF-8: 'А'..'П' (D0 90..D0 9F) -> D0 B0..D0 BF, 'Р'..'Я' (D0 A0..D0 AF) -> D1 80..D1 8F
        if (c == 0xD0 && i + 1 < s.size()) {
            unsigned char c2 = static_cast<unsigned char>(s[i + 1]);
            if (c2 >= 0x90 && c2 <= 0x9F) {
                out.push_back(static_cast<char>(0xD0));
                out.push_back(static_cast<char>(c2 + 0x20));
                ++i;
                continue;
            }
            if (c2 >= 0xA0 && c2 <= 0xAF) {
                out.push_back(static_cast<char>(0xD1));
                out.push_back(static_cast<char>(c2 - 0x20));
                ++i;
                continue;
            }
            if (c2 == 0x81) { // 'Ё' -> 'ё'
                out.push_back(static_cast<char>(0xD1));
                out.push_back(static_cast<char>(0x91));
                ++i;
                continue;
            }
        }
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

inline bool is_token_char(char c) {
    unsigned char uc = static_cast<unsigned char>(c);
    return std::isalnum(uc) != 0 || uc >= 0x80;
}

inline bool has_token(std::string_view low, std::string_view token) {
    size_t pos = 0;
    while ((pos = low.find(token, pos)) != std::string_view::npos) {
        bool left_ok = (pos == 0) || !is_token_char(low[pos - 1]);
        size_t end = pos + token.size();
        bool right_ok = (end == low.size()) || !is_token_char(low[end]);
        if (left_ok && right_ok) return true;
        pos = pos + 1;
    }
    return false;
}

inline bool ends_with(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

inline bool is_1c_path(std::string_view path) {
    std::string low = to_lower_ascii_utf8(path);

    static constexpr std::array<std::string_view, 15> kMarkers = {
        "1cv8", "1cv7", "1cedt", "1cestart", "srv1cv8", "usr1cv8",
        "ibases.v8i", "1c:enterprise", "1c enterprise",
        "1с:предприятие", "1с предприятие",
        "базы 1с", "база 1с", "archive_db", "база розница",
    };
    for (auto m : kMarkers) {
        if (low.find(m) != std::string::npos) return true;
    }

    static constexpr std::array<std::string_view, 18> kExts = {
        ".1cd", ".1cl", ".dt", ".cf", ".cfe", ".epf", ".erf", ".efd",
        ".grs", ".mxl", ".v8i", ".v8", ".cfl", ".cdx", ".dbf", ".lgp",
        ".lgf", ".mlg",
    };
    size_t slash = low.find_last_of("/\\");
    std::string_view base = (slash == std::string::npos) ? std::string_view(low) : std::string_view(low).substr(slash + 1);
    size_t dot = base.find_last_of('.');
    if (dot != std::string_view::npos) {
        std::string_view ext = base.substr(dot);
        for (auto e : kExts) {
            if (ext == e) return true;
        }
    }

    // Проверка токенов 1c / 1с / 1c8 / ibases в сегментах пути
    size_t start = 0;
    while (start < low.size()) {
        size_t next = low.find_first_of("/\\", start);
        std::string_view part = (next == std::string::npos)
            ? std::string_view(low).substr(start)
            : std::string_view(low).substr(start, next - start);
        if (has_token(part, "1c") || has_token(part, "1с") ||
            has_token(part, "1c8") || has_token(part, "ibases") ||
            has_token(part, "1sconst")) {
            return true;
        }
        if (next == std::string::npos) break;
        start = next + 1;
    }

    return false;
}

inline std::string format_bytes(uint64_t size) {
    static constexpr std::array<const char*, 5> kUnits = {"Б", "КБ", "МБ", "ГБ", "ТБ"};
    double v = static_cast<double>(size);
    size_t i = 0;
    while (v >= 1024.0 && i + 1 < kUnits.size()) {
        v /= 1024.0;
        ++i;
    }
    char buf[64];
    if (i == 0) {
        std::snprintf(buf, sizeof(buf), "%llu %s", static_cast<unsigned long long>(size), kUnits[i]);
    } else {
        std::snprintf(buf, sizeof(buf), "%.1f %s", v, kUnits[i]);
    }
    return buf;
}

// Подсчитывает количество печатных колонок UTF-8 строки (кириллица = 1 колонка, а не 2 байта).
inline size_t utf8_cols(std::string_view s) {
    size_t cols = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if ((c & 0xC0) != 0x80) {
            ++cols;
        }
    }
    return cols;
}

// Обрезает UTF-8 строку по количеству отображаемых колонок (не разрезая многобайтовые символы).
inline std::string utf8_trunc(std::string_view s, size_t max_cols) {
    if (max_cols == 0) return {};
    size_t cols = 0;
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        size_t char_len = 1;
        if ((c & 0xE0) == 0xC0) char_len = 2;
        else if ((c & 0xF0) == 0xE0) char_len = 3;
        else if ((c & 0xF8) == 0xF0) char_len = 4;
        if (cols + 1 > max_cols) break;
        if (i + char_len > s.size()) break;
        i += char_len;
        ++cols;
    }
    return std::string(s.substr(0, i));
}

inline std::string utf8_pad_left(std::string_view s, size_t width) {
    std::string t = utf8_trunc(s, width);
    size_t cols = utf8_cols(t);
    if (cols < width) {
        return std::string(width - cols, ' ') + t;
    }
    return t;
}

inline std::string utf8_pad_right(std::string_view s, size_t width) {
    std::string t = utf8_trunc(s, width);
    size_t cols = utf8_cols(t);
    if (cols < width) {
        t.append(width - cols, ' ');
    }
    return t;
}

inline std::string utf8_fit_ellipsis(std::string_view s, size_t width) {
    if (width == 0) return {};
    if (utf8_cols(s) <= width) return utf8_pad_right(s, width);
    if (width == 1) return "…";
    return utf8_trunc(s, width - 1) + "…";
}

inline std::string repeat_utf8(std::string_view glyph, size_t count) {
    std::string out;
    out.reserve(glyph.size() * count);
    for (size_t i = 0; i < count; ++i) out.append(glyph);
    return out;
}

}  // namespace ds
