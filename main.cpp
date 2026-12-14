#include "core.hpp"
#include "mft_windows.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <iostream>
#include <mutex>
#include <queue>
#include <set>
#include <thread>

#ifdef _WIN32
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <windows.h>
  #include <shellapi.h>
  #include <conio.h>
  #include <objbase.h>
#else
  #include <dirent.h>
  #include <sys/ioctl.h>
  #include <sys/stat.h>
  #include <sys/statvfs.h>
  #include <termios.h>
  #include <unistd.h>
#endif

namespace ds {

// ---------------------------------------------------------------------------
// Платформенные утилиты
// ---------------------------------------------------------------------------

#ifdef _WIN32

static std::string wide_to_utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
    return out;
}

static std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

static uint64_t filetime_to_unix(const FILETIME& ft) {
    ULARGE_INTEGER ui;
    ui.LowPart = ft.dwLowDateTime;
    ui.HighPart = ft.dwHighDateTime;
    constexpr uint64_t kEpochDiff = 116444736000000000ULL;
    if (ui.QuadPart < kEpochDiff) return 0;
    return (ui.QuadPart - kEpochDiff) / 10000000ULL;
}

static void init_console() {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    SetConsoleTitleW(L"DiskScope C++");
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    if (GetConsoleMode(hOut, &mode)) {
        SetConsoleMode(hOut, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    }
}

static void get_terminal_size(int& width, int& height) {
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &csbi)) {
        width = csbi.srWindow.Right - csbi.srWindow.Left + 1;
        height = csbi.srWindow.Bottom - csbi.srWindow.Top + 1;
    } else {
        width = 100;
        height = 30;
    }
}

static std::string read_key() {
    wint_t c = _getwch();
    if (c == 0 || c == 0xe0) {
        wint_t ext = _getwch();
        switch (ext) {
            case 'H': return "up";
            case 'P': return "down";
            case 'K': return "left";
            case 'M': return "right";
            case 'S': return "delete";
            case 'I': return "pageup";
            case 'Q': return "pagedown";
            default: return "";
        }
    }
    if (c == L'\r') return "enter";
    if (c == L'\b') return "back";
    if (c == 27) return "escape";
    if (c == L' ') return "space";
    if (c < 128) {
        std::string s(1, static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        return s;
    }
    return "";
}

static bool has_key_pressed() {
    return _kbhit() != 0;
}

static bool open_file_os(const std::string& path) {
    std::wstring w = utf8_to_wide(path);
    HINSTANCE res = ShellExecuteW(nullptr, L"open", w.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<intptr_t>(res) > 32;
}

static long empty_recycle_bin_os() {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    SHQUERYRBINFO info{};
    info.cbSize = sizeof(info);
    HRESULT hr = SHQueryRecycleBinW(nullptr, &info);
    if (SUCCEEDED(hr) && info.i64NumItems == 0) {
        CoUninitialize();
        return 0;
    }
    hr = SHEmptyRecycleBinW(nullptr, nullptr, SHERB_NOCONFIRMATION | SHERB_NOPROGRESSUI | SHERB_NOSOUND);
    CoUninitialize();
    return static_cast<long>(hr);
}

struct DriveInfo {
    std::string name;
    uint64_t used = 0;
    uint64_t total = 0;
    uint64_t free = 0;
    bool ok = false;
};

static std::vector<DriveInfo> list_drives() {
    std::vector<DriveInfo> out;
    DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(mask & (1u << i))) continue;
        DriveInfo d;
        d.name = std::string(1, static_cast<char>('A' + i)) + ":\\";
        ULARGE_INTEGER avail{}, total{}, tfree{};
        std::wstring w = utf8_to_wide(d.name);
        if (GetDiskFreeSpaceExW(w.c_str(), &avail, &total, &tfree) && total.QuadPart > 0) {
            d.total = total.QuadPart;
            d.free = avail.QuadPart;
            d.used = total.QuadPart - tfree.QuadPart;
            d.ok = true;
        }
        out.push_back(std::move(d));
    }
    return out;
}

static bool dir_exists(const std::string& path) {
    DWORD attr = GetFileAttributesW(utf8_to_wide(path).c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
}

static std::string normalize_input_path(std::string p) {
    while (!p.empty() && (p.front() == ' ' || p.front() == '"')) p.erase(p.begin());
    while (!p.empty() && (p.back() == ' ' || p.back() == '"')) p.pop_back();
    if (p.empty()) return "C:\\";
    if (p.size() == 1 && std::isalpha(static_cast<unsigned char>(p[0]))) return p + ":\\";
    if (p.size() == 2 && p[1] == ':') return p + "\\";
    return p;
}

#else  // POSIX / Linux

static void init_console() {}

static void get_terminal_size(int& width, int& height) {
    struct winsize ws{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
        width = ws.ws_col;
        height = ws.ws_row;
    } else {
        width = 100;
        height = 30;
    }
}

struct TermRawGuard {
    termios orig{};
    bool active = false;
    TermRawGuard() {
        if (isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &orig) == 0) {
            termios raw = orig;
            raw.c_lflag &= ~(ECHO | ICANON);
            raw.c_cc[VMIN] = 1;
            raw.c_cc[VTIME] = 0;
            tcsetattr(STDIN_FILENO, TCSANOW, &raw);
            active = true;
        }
    }
    ~TermRawGuard() {
        if (active) tcsetattr(STDIN_FILENO, TCSANOW, &orig);
    }
};

static std::string read_key() {
    TermRawGuard guard;
    unsigned char ch = 0;
    if (read(STDIN_FILENO, &ch, 1) != 1) return "q";
    if (ch == 27) {
        // Проверка escape-последовательности стрелок
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(STDIN_FILENO, &fds);
        timeval tv{0, 20000};
        if (select(STDIN_FILENO + 1, &fds, nullptr, nullptr, &tv) > 0) {
            unsigned char b1 = 0, b2 = 0;
            if (read(STDIN_FILENO, &b1, 1) == 1 && b1 == '[') {
                if (read(STDIN_FILENO, &b2, 1) == 1) {
                    if (b2 == 'A') return "up";
                    if (b2 == 'B') return "down";
                    if (b2 == 'C') return "right";
                    if (b2 == 'D') return "left";
                }
            }
        }
        return "escape";
    }
    if (ch == '\n' || ch == '\r') return "enter";
    if (ch == 127 || ch == '\b') return "back";
    if (ch == ' ') return "space";
    return std::string(1, static_cast<char>(std::tolower(ch)));
}

static bool has_key_pressed() {
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(STDIN_FILENO, &fds);
    timeval tv{0, 0};
    return select(STDIN_FILENO + 1, &fds, nullptr, nullptr, &tv) > 0;
}

static bool open_file_os(const std::string&) { return false; }
static long empty_recycle_bin_os() { return -1; }

struct DriveInfo {
    std::string name;
    uint64_t used = 0;
    uint64_t total = 0;
    uint64_t free = 0;
    bool ok = false;
};

static std::vector<DriveInfo> list_drives() {
    DriveInfo d;
    d.name = "/";
    struct statvfs sv{};
    if (statvfs("/", &sv) == 0 && sv.f_blocks > 0) {
        d.total = static_cast<uint64_t>(sv.f_blocks) * sv.f_frsize;
        d.free = static_cast<uint64_t>(sv.f_bavail) * sv.f_frsize;
        d.used = d.total - static_cast<uint64_t>(sv.f_bfree) * sv.f_frsize;
        d.ok = true;
    }
    return {d};
}

static bool dir_exists(const std::string& path) {
    struct stat st{};
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

static std::string normalize_input_path(std::string p) {
    while (!p.empty() && (p.front() == ' ' || p.front() == '"')) p.erase(p.begin());
    while (!p.empty() && (p.back() == ' ' || p.back() == '"')) p.pop_back();
    if (p.empty()) {
        const char* home = std::getenv("HOME");
        return home ? std::string(home) : "/";
    }
    return p;
}

#endif

// ---------------------------------------------------------------------------
// Многопоточный сканер с динамической очередью папок (Work Queue)
// ---------------------------------------------------------------------------

struct ChildBatch {
    std::string name;
    uint64_t size = 0;
    uint64_t created = 0;
    uint64_t modified = 0;
    bool is_dir = false;
};

class FastScanner {
public:
    std::atomic<bool> cancelled{false};
    std::atomic<bool> done{false};
    std::atomic<uint64_t> scanned_count{0};
    std::string scan_mode = "walk";

    std::string get_current() const {
        std::lock_guard<std::mutex> lk(status_mtx_);
        return current_path_;
    }

    Tree scan(const std::string& root_path) {
        Tree tree;
#ifdef _WIN32
        if (try_scan_ntfs_mft(root_path, tree, scanned_count, cancelled, status_mtx_, current_path_)) {
            scan_mode = "NTFS MFT";
            done.store(true, std::memory_order_release);
            return tree;
        }
        scan_mode = "FindFirstFileExW";
#endif
        tree.root_path = root_path;
        tree.nodes.reserve(65536);
        tree.emplace_node("", kInvalidNode, true);

        unsigned hw = std::thread::hardware_concurrency();
        unsigned nworkers = std::clamp(hw == 0 ? 4u : hw, 2u, 16u);

        std::queue<uint32_t> q;
        q.push(0);

        std::mutex q_mtx;
        std::condition_variable q_cv;
        size_t active = 0;

        auto worker = [&]() {
            std::vector<ChildBatch> local_entries;
            local_entries.reserve(256);
            uint64_t local_count = 0;

            while (!cancelled.load(std::memory_order_relaxed)) {
                uint32_t dir_id = kInvalidNode;
                std::string dir_path;
                {
                    std::unique_lock<std::mutex> lk(q_mtx);
                    q_cv.wait(lk, [&]() {
                        return cancelled.load(std::memory_order_relaxed) || !q.empty() || active == 0;
                    });
                    if (cancelled.load(std::memory_order_relaxed) || (q.empty() && active == 0)) {
                        break;
                    }
                    dir_id = q.front();
                    q.pop();
                    dir_path = tree.full_path(dir_id);
                    ++active;
                }

                // Обновляем отображаемый путь не на каждый файл (минимум contention)
                if ((local_count & 127) == 0) {
                    std::lock_guard<std::mutex> lk(status_mtx_);
                    current_path_ = dir_path;
                }

                local_entries.clear();
                uint32_t errs = read_dir_entries(dir_path, local_entries, local_count);

                if (local_count >= 64) {
                    scanned_count.fetch_add(local_count, std::memory_order_relaxed);
                    local_count = 0;
                }

                {
                    std::lock_guard<std::mutex> lk(q_mtx);
                    tree.nodes[dir_id].errors += errs;
                    tree.nodes[dir_id].children.reserve(local_entries.size());
                    for (auto& e : local_entries) {
                        uint32_t cid = tree.emplace_node(
                            std::move(e.name), dir_id, e.is_dir, e.size, e.created, e.modified);
                        tree.nodes[dir_id].children.push_back(cid);
                        if (e.is_dir) {
                            q.push(cid);
                        }
                    }
                    --active;
                }
                q_cv.notify_all();
            }
            if (local_count > 0) {
                scanned_count.fetch_add(local_count, std::memory_order_relaxed);
            }
        };

        std::vector<std::thread> threads;
        threads.reserve(nworkers);
        for (unsigned i = 0; i < nworkers; ++i) {
            threads.emplace_back(worker);
        }
        for (auto& t : threads) {
            t.join();
        }

        if (!cancelled.load(std::memory_order_relaxed)) {
            tree.finalize();
        }
        done.store(true, std::memory_order_release);
        return tree;
    }

private:
    mutable std::mutex status_mtx_;
    std::string current_path_;

    uint32_t read_dir_entries(const std::string& dir_path, std::vector<ChildBatch>& out, uint64_t& local_count) {
#ifdef _WIN32
        std::wstring pattern = utf8_to_wide(dir_path);
        if (!pattern.empty() && pattern.back() != L'\\' && pattern.back() != L'/') {
            pattern.push_back(L'\\');
        }
        pattern.push_back(L'*');

        // Максимально быстрый стандартный API Windows: без 8.3 имён + большой буфер ядра
        WIN32_FIND_DATAW ffd{};
        HANDLE h = FindFirstFileExW(
            pattern.c_str(),
            FindExInfoBasic,
            &ffd,
            FindExSearchNameMatch,
            nullptr,
            FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE) {
            return 1;
        }
        do {
            if (cancelled.load(std::memory_order_relaxed)) break;
            if (ffd.cFileName[0] == L'.' &&
                (ffd.cFileName[1] == L'\0' || (ffd.cFileName[1] == L'.' && ffd.cFileName[2] == L'\0'))) {
                continue;
            }
            ++local_count;
            // Пропускаем симлинки и точки соединения (junctions / reparse points)
            if (ffd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
                continue;
            }
            ChildBatch b;
            b.name = wide_to_utf8(ffd.cFileName);
            b.is_dir = (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if (!b.is_dir) {
                ULARGE_INTEGER sz;
                sz.LowPart = ffd.nFileSizeLow;
                sz.HighPart = ffd.nFileSizeHigh;
                b.size = sz.QuadPart;
            }
            b.created = filetime_to_unix(ffd.ftCreationTime);
            b.modified = filetime_to_unix(ffd.ftLastWriteTime);
            out.push_back(std::move(b));
        } while (FindNextFileW(h, &ffd));
        FindClose(h);
        return 0;
#else
        DIR* dp = opendir(dir_path.c_str());
        if (!dp) return 1;
        while (dirent* ent = readdir(dp)) {
            if (cancelled.load(std::memory_order_relaxed)) break;
            const char* name = ent->d_name;
            if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
                continue;
            }
            ++local_count;
            std::string full = dir_path;
            if (!full.empty() && full.back() != '/') full.push_back('/');
            full.append(name);
            struct stat st{};
            if (lstat(full.c_str(), &st) != 0) continue;
            if (S_ISLNK(st.st_mode)) continue;
            ChildBatch b;
            b.name = name;
            b.is_dir = S_ISDIR(st.st_mode);
            if (!b.is_dir && S_ISREG(st.st_mode)) {
                b.size = static_cast<uint64_t>(st.st_size);
            }
            b.created = static_cast<uint64_t>(st.st_ctime);
            b.modified = static_cast<uint64_t>(st.st_mtime);
            out.push_back(std::move(b));
        }
        closedir(dp);
        return 0;
#endif
    }
};

// ---------------------------------------------------------------------------
// Удаление (итеративное, с живым прогрессом, без пересканирования диска)
// ---------------------------------------------------------------------------

struct DeleteProgress {
    uint64_t total_est = 0;
    uint64_t removed_bytes = 0;
    uint64_t removed_count = 0;
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point last_draw{};

    void tick(const std::string& cur_path, bool force = false) {
        auto now = std::chrono::steady_clock::now();
        if (!force && last_draw.time_since_epoch().count() != 0) {
            auto diff = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_draw).count();
            if (diff < 80) return;
        }
        last_draw = now;

        int w = 100, h = 30;
        get_terminal_size(w, h);
        double elapsed = std::chrono::duration<double>(now - t0).count();
        double ratio = total_est ? std::min(1.0, static_cast<double>(removed_bytes) / static_cast<double>(total_est)) : 0.0;
        int pct = static_cast<int>(ratio * 100.0 + 0.5);
        int bar_w = std::clamp(w - 20, 12, 48);
        int filled = std::clamp(static_cast<int>(ratio * bar_w + 0.5), 0, bar_w);

        char tbuf[32];
        std::snprintf(tbuf, sizeof(tbuf), "%.1f сек", elapsed);

        std::cout << "\x1b[H"
                  << "\x1b[1;91mDISKSCOPE C++\x1b[0m  \x1b[90m│\x1b[0m  \x1b[1;97mУДАЛЕНИЕ БЕЗ КОРЗИНЫ...\x1b[0m\x1b[K\n"
                  << "\x1b[90m" << repeat_utf8("─", static_cast<size_t>(std::max(1, w - 1))) << "\x1b[0m\x1b[K\n"
                  << " \x1b[91m" << repeat_utf8("█", static_cast<size_t>(filled))
                  << "\x1b[90m" << repeat_utf8("░", static_cast<size_t>(bar_w - filled))
                  << "\x1b[0m  \x1b[1;97m" << pct << "%\x1b[0m\x1b[K\n\n"
                  << " Удалено: \x1b[1;97m" << format_bytes(removed_bytes) << "\x1b[0m / "
                  << format_bytes(total_est)
                  << "  \x1b[90m│\x1b[0m  Объектов: \x1b[1m" << removed_count << "\x1b[0m"
                  << "  \x1b[90m│\x1b[0m  Время: \x1b[1;93m" << tbuf << "\x1b[0m\x1b[K\n"
                  << " \x1b[90m" << utf8_fit_ellipsis(cur_path, static_cast<size_t>(std::max(10, w - 3))) << "\x1b[0m\x1b[K\n"
                  << std::flush;
    }
};

static bool delete_tree_os(const std::string& path, DeleteProgress& prog, std::string& err) {
#ifdef _WIN32
    std::wstring wroot = utf8_to_wide(path);
    DWORD attr = GetFileAttributesW(wroot.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) {
        err = "Файл не найден";
        return false;
    }
    if (!(attr & FILE_ATTRIBUTE_DIRECTORY) || (attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(wroot.c_str(), GetFileExInfoStandard, &fad)) {
            ULARGE_INTEGER sz;
            sz.LowPart = fad.nFileSizeLow;
            sz.HighPart = fad.nFileSizeHigh;
            prog.removed_bytes += sz.QuadPart;
        }
        if (attr & FILE_ATTRIBUTE_DIRECTORY) {
            if (!RemoveDirectoryW(wroot.c_str())) {
                err = "Не удалось удалить каталог";
                return false;
            }
        } else {
            if (!DeleteFileW(wroot.c_str())) {
                err = "Не удалось удалить файл";
                return false;
            }
        }
        ++prog.removed_count;
        prog.tick(path);
        return true;
    }

    // Итеративный обход каталогов для удаления снизу вверх
    std::vector<std::wstring> stack{wroot};
    std::vector<std::wstring> dirs_postorder;
    while (!stack.empty()) {
        std::wstring cur = std::move(stack.back());
        stack.pop_back();
        dirs_postorder.push_back(cur);
        std::wstring pat = cur;
        if (!pat.empty() && pat.back() != L'\\' && pat.back() != L'/') pat.push_back(L'\\');
        pat.push_back(L'*');
        WIN32_FIND_DATAW ffd{};
        HANDLE h = FindFirstFileExW(pat.c_str(), FindExInfoBasic, &ffd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (ffd.cFileName[0] == L'.' &&
                (ffd.cFileName[1] == L'\0' || (ffd.cFileName[1] == L'.' && ffd.cFileName[2] == L'\0'))) {
                continue;
            }
            std::wstring child = cur + L"\\" + ffd.cFileName;
            if ((ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(ffd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                stack.push_back(std::move(child));
            } else if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                RemoveDirectoryW(child.c_str());
                ++prog.removed_count;
                prog.tick(wide_to_utf8(child));
            } else {
                ULARGE_INTEGER sz;
                sz.LowPart = ffd.nFileSizeLow;
                sz.HighPart = ffd.nFileSizeHigh;
                if (DeleteFileW(child.c_str())) {
                    prog.removed_bytes += sz.QuadPart;
                    ++prog.removed_count;
                }
                prog.tick(wide_to_utf8(child));
            }
        } while (FindNextFileW(h, &ffd));
        FindClose(h);
    }
    for (auto it = dirs_postorder.rbegin(); it != dirs_postorder.rend(); ++it) {
        RemoveDirectoryW(it->c_str());
        ++prog.removed_count;
        prog.tick(wide_to_utf8(*it));
    }
    return true;
#else
    struct stat st{};
    if (lstat(path.c_str(), &st) != 0) {
        err = "Файл не найден";
        return false;
    }
    if (!S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode)) {
        if (unlink(path.c_str()) != 0) {
            err = "Не удалось удалить файл";
            return false;
        }
        prog.removed_bytes += static_cast<uint64_t>(st.st_size);
        ++prog.removed_count;
        prog.tick(path);
        return true;
    }
    std::vector<std::string> stack{path};
    std::vector<std::string> dirs_postorder;
    while (!stack.empty()) {
        std::string cur = std::move(stack.back());
        stack.pop_back();
        dirs_postorder.push_back(cur);
        DIR* dp = opendir(cur.c_str());
        if (!dp) continue;
        while (dirent* ent = readdir(dp)) {
            const char* name = ent->d_name;
            if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) continue;
            std::string child = cur + "/" + name;
            struct stat cst{};
            if (lstat(child.c_str(), &cst) != 0) continue;
            if (S_ISDIR(cst.st_mode) && !S_ISLNK(cst.st_mode)) {
                stack.push_back(std::move(child));
            } else {
                if (unlink(child.c_str()) == 0) {
                    if (S_ISREG(cst.st_mode)) prog.removed_bytes += static_cast<uint64_t>(cst.st_size);
                    ++prog.removed_count;
                }
                prog.tick(child);
            }
        }
        closedir(dp);
    }
    for (auto it = dirs_postorder.rbegin(); it != dirs_postorder.rend(); ++it) {
        rmdir(it->c_str());
        ++prog.removed_count;
        prog.tick(*it);
    }
    return true;
#endif
}

// ---------------------------------------------------------------------------
// Консольный интерфейс (без мерцания)
// ---------------------------------------------------------------------------

static std::string format_date(uint64_t ts) {
    if (ts == 0) return "-";
    time_t t = static_cast<time_t>(ts);
    struct tm tmbuf{};
#ifdef _WIN32
    localtime_s(&tmbuf, &t);
#else
    localtime_r(&t, &tmbuf);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%d.%m.%Y %H:%M", &tmbuf);
    return buf;
}

static std::string fit_ascii(const std::string& s, int width) {
    if (width <= 0) return {};
    return utf8_fit_ellipsis(s, static_cast<size_t>(width));
}

struct ScanMeta {
    std::string mode = "walk";
    double elapsed_sec = 0.0;
};

static bool scan_ui(const std::string& path, Tree& out_tree, ScanMeta& meta) {
    FastScanner scanner;
    auto t0 = std::chrono::steady_clock::now();
    std::thread worker([&]() {
        out_tree = scanner.scan(path);
    });

    std::cout << "\x1b[2J\x1b[H";
    while (!scanner.done.load(std::memory_order_acquire)) {
        int w = 100, h = 30;
        get_terminal_size(w, h);
        auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        char tbuf[32];
        std::snprintf(tbuf, sizeof(tbuf), "%.1f сек", elapsed);
        std::cout << "\x1b[H"
                  << "\x1b[1;96mDISKSCOPE C++\x1b[0m  \x1b[90m│\x1b[0m  СКАНИРОВАНИЕ\x1b[K\n"
                  << "\x1b[90m" << repeat_utf8("─", static_cast<size_t>(std::max(1, w - 1))) << "\x1b[0m\x1b[K\n"
                  << "Объектов: \x1b[1m" << scanner.scanned_count.load(std::memory_order_relaxed) << "\x1b[0m"
                  << "  \x1b[90m│\x1b[0m  Время: \x1b[1;93m" << tbuf << "\x1b[0m\x1b[K\n"
                  << "\x1b[90m" << fit_ascii(scanner.get_current(), w - 1) << "\x1b[0m\x1b[K\n\n"
                  << "\x1b[7m Esc \x1b[0m отмена\x1b[K\n"
                  << std::flush;
        for (int i = 0; i < 6; ++i) {
            if (scanner.done.load(std::memory_order_acquire)) break;
            if (has_key_pressed() && read_key() == "escape") {
                scanner.cancelled.store(true, std::memory_order_relaxed);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
    }
    worker.join();
    meta.mode = scanner.scan_mode;
    meta.elapsed_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    return !scanner.cancelled.load(std::memory_order_relaxed);
}

struct FrameState {
    uint32_t node_id = 0;
    int selected = 0;
    int offset = 0;
};

static const char* share_color(double share) {
    if (share >= 0.20) return "\x1b[91m";  // ярко-красный
    if (share >= 0.05) return "\x1b[93m";  // жёлтый
    if (share >= 0.01) return "\x1b[96m";  // голубой
    return "\x1b[90m";                     // серый для мелочи
}

static void run_tui(const std::string& start_path) {
    Tree tree;
    ScanMeta meta;
    if (!scan_ui(start_path, tree, meta)) return;

    std::vector<FrameState> stack{{0, 0, 0}};
    std::set<uint32_t> marked;
    std::string message;

    std::cout << "\x1b[?1049h\x1b[?25l";  // alternate screen buffer + скрыть курсор
    while (!stack.empty()) {
        auto& st = stack.back();
        const Node& node = tree.nodes[st.node_id];

        std::vector<uint32_t> visible;
        visible.reserve(node.children.size());
        for (uint32_t cid : node.children) {
            if (!tree.nodes[cid].deleted) visible.push_back(cid);
        }

        int w = 100, h = 30;
        get_terminal_size(w, h);
        int rows = std::max(1, h - 10);
        if (visible.empty()) {
            st.selected = 0;
            st.offset = 0;
        } else {
            st.selected = std::clamp(st.selected, 0, static_cast<int>(visible.size()) - 1);
            st.offset = std::min(st.offset, st.selected);
            if (st.selected >= st.offset + rows) {
                st.offset = st.selected - rows + 1;
            }
        }

        std::string sep = repeat_utf8("─", static_cast<size_t>(std::max(1, w - 1)));
        char tbuf[32];
        std::snprintf(tbuf, sizeof(tbuf), "%.2fс", meta.elapsed_sec);

        std::string cur_path = utf8_fit_ellipsis(tree.full_path(st.node_id), static_cast<size_t>(std::max(10, w - 4)));

        // Заголовок
        std::cout << "\x1b[H"
                  << "\x1b[1;96m DISKSCOPE C++\x1b[0m  "
                  << "\x1b[90m[" << meta.mode << " · " << tbuf << "]\x1b[0m"
                  << "  \x1b[90m│\x1b[0m  Размер: \x1b[1;97m" << format_bytes(node.size) << "\x1b[0m"
                  << "  \x1b[90m│\x1b[0m  Объектов: \x1b[1m" << visible.size() << "\x1b[0m"
                  << (node.errors ? "  \x1b[91m│ Ошибок: " + std::to_string(node.errors) + "\x1b[0m" : "")
                  << "\x1b[K\n"
                  << "\x1b[1;97m " << cur_path << "\x1b[0m\x1b[K\n"
                  << "\x1b[90m" << sep << "\x1b[0m\x1b[K\n";

        // Ширины колонок в ПЕЧАТНЫХ КОЛОНКАХ (UTF-8), а не в байтах!
        // Префикс: " [ ] ▸ " = 7 колонок
        constexpr int kPrefixCols = 7;
        constexpr int kSizeCols = 10;
        constexpr int kPctCols = 7;
        constexpr int kGaps = 3;  // пробелы между колонками
        int avail = std::max(24, w - 1 - kPrefixCols - kSizeCols - kPctCols - kGaps);
        int name_w = std::clamp(avail * 55 / 100, 14, 40);
        int bar_w = std::max(6, avail - name_w);

        // Заголовки колонок
        std::cout << "\x1b[90m"
                  << "       "
                  << utf8_pad_right("Имя", static_cast<size_t>(name_w)) << " "
                  << utf8_pad_left("Размер", kSizeCols) << " "
                  << utf8_pad_left("Доля", kPctCols) << " "
                  << "Заполненность"
                  << "\x1b[0m\x1b[K\n";

        int end = std::min(static_cast<int>(visible.size()), st.offset + rows);
        for (int i = st.offset; i < end; ++i) {
            uint32_t cid = visible[i];
            const Node& ch = tree.nodes[cid];
            double share = node.size ? static_cast<double>(ch.size) / static_cast<double>(node.size) : 0.0;
            int filled = std::clamp(static_cast<int>(share * bar_w + 0.5), 0, bar_w);
            int empty = bar_w - filled;

            bool is_sel = (i == st.selected);
            bool is_mark = (marked.count(cid) != 0);

            std::string chk = is_mark ? "[●]" : "[ ]";
            std::string mk = ch.is_dir ? "▸" : " ";
            std::string name_col = utf8_fit_ellipsis(ch.name, static_cast<size_t>(name_w));
            std::string size_col = utf8_pad_left(format_bytes(ch.size), kSizeCols);

            char pbuf[16];
            std::snprintf(pbuf, sizeof(pbuf), "%5.1f%%", share * 100.0);
            std::string pct_col = utf8_pad_left(pbuf, kPctCols);

            std::string bar_filled = repeat_utf8("█", static_cast<size_t>(filled));
            std::string bar_empty = repeat_utf8("░", static_cast<size_t>(empty));

            if (is_sel) {
                // Выделенная строка: ровная инверсия на всю ширину
                std::cout << "\x1b[7;1m " << chk << " " << mk << " "
                          << name_col << " " << size_col << " " << pct_col << " "
                          << bar_filled << bar_empty
                          << "\x1b[K\x1b[0m\n";
            } else {
                const char* scol = share_color(share);
                const char* chk_col = is_mark ? "\x1b[96;1m" : "\x1b[90m";
                const char* mk_col = ch.is_dir ? "\x1b[96m" : "\x1b[90m";
                const char* nm_col = is_mark ? "\x1b[96;1m" : (ch.is_dir ? "\x1b[1;97m" : "\x1b[37m");
                std::cout << " "
                          << chk_col << chk << "\x1b[0m "
                          << mk_col << mk << "\x1b[0m "
                          << nm_col << name_col << "\x1b[0m "
                          << scol << size_col << "\x1b[0m "
                          << scol << pct_col << "\x1b[0m "
                          << scol << bar_filled << "\x1b[90m" << bar_empty << "\x1b[0m"
                          << "\x1b[K\n";
            }
        }
        for (int i = end - st.offset; i < rows; ++i) {
            std::cout << "\x1b[K\n";
        }

        // Подвал
        std::cout << "\x1b[90m" << sep << "\x1b[0m\x1b[K\n";
        if (!visible.empty()) {
            const Node& ch = tree.nodes[visible[st.selected]];
            std::cout << " \x1b[90mСоздан:\x1b[0m " << format_date(ch.created)
                      << "  \x1b[90m│  Изменён:\x1b[0m " << format_date(ch.modified)
                      << "  \x1b[90m│  Отмечено:\x1b[0m \x1b[96;1m" << marked.size() << "\x1b[0m"
                      << "\x1b[K\n";
        } else {
            std::cout << "\x1b[K\n";
        }

        std::cout << " \x1b[7m Space \x1b[0m отметить  "
                  << "\x1b[7m Enter/→ \x1b[0m открыть  "
                  << "\x1b[7m ←/Bksp \x1b[0m назад  "
                  << "\x1b[7m X \x1b[0m удалить  "
                  << "\x1b[7m B \x1b[0m корзина  "
                  << "\x1b[7m R \x1b[0m обновить  "
                  << "\x1b[7m Q \x1b[0m выход"
                  << "\x1b[K\n";

        if (!message.empty()) {
            std::cout << " \x1b[1;93m" << message << "\x1b[0m\x1b[K" << std::flush;
        } else {
            std::cout << "\x1b[K" << std::flush;
        }
        message.clear();

        std::string k = read_key();
        if (k == "q") break;
        if (k == "up" && !visible.empty()) st.selected = std::max(0, st.selected - 1);
        else if (k == "down" && !visible.empty()) st.selected = std::min(static_cast<int>(visible.size()) - 1, st.selected + 1);
        else if (k == "pageup" && !visible.empty()) st.selected = std::max(0, st.selected - rows);
        else if (k == "pagedown" && !visible.empty()) st.selected = std::min(static_cast<int>(visible.size()) - 1, st.selected + rows);
        else if (k == "space" && !visible.empty()) {
            uint32_t cid = visible[st.selected];
            if (marked.count(cid)) {
                marked.erase(cid);
            } else {
                marked.insert(cid);
                st.selected = std::min(st.selected + 1, static_cast<int>(visible.size()) - 1);
            }
        } else if ((k == "back" || k == "left") && stack.size() > 1) {
            marked.clear();
            stack.pop_back();
        } else if ((k == "enter" || k == "right") && !visible.empty()) {
            uint32_t cid = visible[st.selected];
            if (tree.nodes[cid].is_dir) {
                marked.clear();
                stack.push_back({cid, 0, 0});
            } else {
                if (!open_file_os(tree.full_path(cid))) {
                    message = "Не удалось открыть файл.";
                }
            }
        } else if (k == "x" && !visible.empty()) {
            std::vector<uint32_t> targets;
            if (!marked.empty()) {
                for (uint32_t cid : marked) targets.push_back(cid);
            } else {
                targets.push_back(visible[st.selected]);
            }

            std::cout << "\x1b[2J\x1b[H"
                      << "УДАЛЕНИЕ БЕЗ КОРЗИНЫ: ВОССТАНОВИТЬ НЕЛЬЗЯ\n\n";
            uint64_t total_est = 0;
            for (uint32_t cid : targets) {
                std::string fp = tree.full_path(cid);
                std::cout << "  " << fp << " (" << format_bytes(tree.nodes[cid].size) << ")\n";
                total_est += tree.nodes[cid].size;
            }
            std::cout << "\nОбъектов: " << targets.size()
                      << "; размер: " << format_bytes(total_est)
                      << "\nНажмите Y для подтверждения, любую другую клавишу для отмены.\n" << std::flush;
            if (read_key() == "y") {
                DeleteProgress prog;
                prog.total_est = total_est;
                std::cout << "\x1b[2J\x1b[H";
                prog.tick("Подготовка...", true);
                uint64_t fails = 0;
                for (uint32_t cid : targets) {
                    std::string fp = tree.full_path(cid);
                    std::string err;
                    if (delete_tree_os(fp, prog, err)) {
                        tree.mark_deleted_and_subtract(cid, tree.nodes[cid].size);
                    } else {
                        ++fails;
                    }
                }
                prog.tick("Готово", true);
                marked.clear();
                message = "Удалено без рескана: " + format_bytes(prog.removed_bytes) +
                          " (" + std::to_string(prog.removed_count) + " ф.), ошибок: " + std::to_string(fails);
            }
        } else if (k == "b") {
            std::cout << "\x1b[2J\x1b[H"
                      << "ОЧИСТКА КОРЗИНЫ НА ВСЕХ ДИСКАХ\n"
                      << "Файлы будут удалены безвозвратно. Нажмите Y для подтверждения.\n" << std::flush;
            if (read_key() == "y") {
                long res = empty_recycle_bin_os();
                message = (res == 0) ? "Корзина очищена. Нажмите R для обновления."
                                     : "Не удалось очистить корзину.";
            }
        } else if (k == "r") {
            marked.clear();
            if (!scan_ui(tree.root_path, tree, meta)) break;
            stack = {{0, 0, 0}};
        }
    }
    std::cout << "\x1b[0m\x1b[?25h\x1b[?1049l" << std::flush;
}

}  // namespace ds

int main(int argc, char** argv) {
    ds::init_console();

    if (argc >= 2) {
        std::string target = ds::normalize_input_path(argv[1]);
        if (!ds::dir_exists(target)) {
            std::cerr << "Ошибка: каталог не найден: " << target << "\n";
            return 2;
        }
        // Режим --bench <path>: быстрый замер скорости сканирования без TUI
        if (argc >= 3 && std::string(argv[2]) == "--bench") {
            ds::FastScanner scanner;
            auto t0 = std::chrono::steady_clock::now();
            ds::Tree tree = scanner.scan(target);
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - t0)
                          .count();
            std::cout << "Path: " << target << "\n"
                      << "Mode: " << scanner.scan_mode << "\n"
                      << "Nodes: " << tree.nodes.size() << "\n"
                      << "Total size: " << ds::format_bytes(tree.nodes[0].size) << "\n"
                      << "Errors: " << tree.nodes[0].errors << "\n"
                      << "Elapsed: " << ms << " ms\n";
            return 0;
        }
        ds::run_tui(target);
        return 0;
    }

    auto drives = ds::list_drives();
    std::cout << "ДОСТУПНЫЕ ДИСКИ\n\n"
              << "Диск    Занято / Всего        Свободно\n";
    for (const auto& d : drives) {
        if (d.ok) {
            double pct = d.total ? (static_cast<double>(d.free) * 100.0 / static_cast<double>(d.total)) : 0.0;
            std::printf("%-8s%s / %s   %5.1f%%\n",
                        d.name.c_str(),
                        ds::format_bytes(d.used).c_str(),
                        ds::format_bytes(d.total).c_str(),
                        pct);
        } else {
            std::printf("%-8sнедоступен\n", d.name.c_str());
        }
    }
    std::cout << "\nВведите диск или путь к папке (по умолчанию C:\\): " << std::flush;
    std::string line;
    std::getline(std::cin, line);
    std::string target = ds::normalize_input_path(line);
    if (!ds::dir_exists(target)) {
        std::cout << "Каталог не найден: " << target << "\n";
        return 1;
    }
    ds::run_tui(target);
    return 0;
}
