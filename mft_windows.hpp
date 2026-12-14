#pragma once

#ifdef _WIN32

#include "core.hpp"

#ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
  #define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace ds {

namespace mft_detail {

inline uint16_t read_u16(const uint8_t* p) {
    uint16_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline uint32_t read_u32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline uint64_t read_u64(const uint8_t* p) {
    uint64_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline int64_t read_i64(const uint8_t* p) {
    int64_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline uint64_t filetime_to_unix_mft(uint64_t ft) {
    constexpr uint64_t kEpochDiff = 116444736000000000ULL;
    if (ft < kEpochDiff) return 0;
    return (ft - kEpochDiff) / 10000000ULL;
}

inline std::string utf16_to_utf8(const uint16_t* data, int len) {
    if (len <= 0) return {};
    int bytes = WideCharToMultiByte(
        CP_UTF8, 0, reinterpret_cast<const wchar_t*>(data), len, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) return {};
    std::string out(static_cast<size_t>(bytes), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, reinterpret_cast<const wchar_t*>(data), len, out.data(), bytes, nullptr, nullptr);
    return out;
}

inline bool apply_fixup(uint8_t* rec, uint32_t rec_size, uint32_t sector_size) {
    if (sector_size == 0 || rec_size < 48) return false;
    uint16_t usa_offset = read_u16(rec + 0x04);
    uint16_t usa_count = read_u16(rec + 0x06);
    if (usa_count < 2 || static_cast<uint32_t>(usa_offset) + usa_count * 2u > rec_size) {
        return false;
    }
    uint16_t usn = read_u16(rec + usa_offset);
    uint32_t sectors = rec_size / sector_size;
    if (usa_count - 1u != sectors) return false;

    for (uint32_t i = 0; i < sectors; ++i) {
        uint8_t* end_word = rec + (i + 1) * sector_size - 2;
        if (read_u16(end_word) != usn) {
            return false;
        }
        std::memcpy(end_word, rec + usa_offset + 2 + i * 2, 2);
    }
    return true;
}

struct DataRun {
    int64_t lcn = -1;       // -1 = sparse run
    uint64_t clusters = 0;
};

inline bool decode_runlist(const uint8_t* p, const uint8_t* end, std::vector<DataRun>& runs) {
    int64_t cur_lcn = 0;
    while (p < end) {
        uint8_t header = *p++;
        if (header == 0) break;
        uint8_t len_bytes = header & 0x0F;
        uint8_t off_bytes = (header >> 4) & 0x0F;
        if (len_bytes == 0 || len_bytes > 8 || off_bytes > 8) return false;
        if (p + len_bytes + off_bytes > end) return false;

        uint64_t clusters = 0;
        for (uint8_t i = 0; i < len_bytes; ++i) {
            clusters |= static_cast<uint64_t>(p[i]) << (i * 8);
        }
        p += len_bytes;

        DataRun run;
        run.clusters = clusters;
        if (off_bytes == 0) {
            run.lcn = -1;  // sparse
        } else {
            int64_t delta = 0;
            for (uint8_t i = 0; i < off_bytes; ++i) {
                delta |= static_cast<int64_t>(p[i]) << (i * 8);
            }
            // Знаковое расширение
            if (p[off_bytes - 1] & 0x80) {
                for (uint8_t i = off_bytes; i < 8; ++i) {
                    delta |= static_cast<int64_t>(0xFF) << (i * 8);
                }
            }
            p += off_bytes;
            cur_lcn += delta;
            if (cur_lcn < 0) return false;
            run.lcn = cur_lcn;
        }
        runs.push_back(run);
    }
    return !runs.empty();
}

inline bool read_exact_at(HANDLE h, uint64_t offset, uint8_t* buf, DWORD size) {
    LARGE_INTEGER li;
    li.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) return false;
    DWORD total = 0;
    while (total < size) {
        DWORD read_now = 0;
        if (!ReadFile(h, buf + total, size - total, &read_now, nullptr) || read_now == 0) {
            return false;
        }
        total += read_now;
    }
    return true;
}

struct MftEntry {
    uint64_t parent = UINT64_MAX;
    uint64_t size = 0;
    uint64_t created = 0;
    uint64_t modified = 0;
    std::string name;
    bool in_use = false;
    bool is_dir = false;
    bool has_size = false;
    uint8_t name_ns = 255;  // 0=POSIX, 1=Win32, 2=DOS, 3=Win32+DOS
};

}  // namespace mft_detail

inline bool is_drive_root(const std::string& path) {
    if (path.size() == 3 &&
        std::isalpha(static_cast<unsigned char>(path[0])) &&
        path[1] == ':' && (path[2] == '\\' || path[2] == '/')) {
        return true;
    }
    if (path.size() == 2 &&
        std::isalpha(static_cast<unsigned char>(path[0])) &&
        path[1] == ':') {
        return true;
    }
    return false;
}

// Пытается мгновенно просканировать NTFS-том через прямое чтение $MFT (как WizTree).
// Возвращает false, если нет прав администратора, ФС не NTFS или это не корень диска.
inline bool try_scan_ntfs_mft(
    const std::string& root_path,
    Tree& out_tree,
    std::atomic<uint64_t>& scanned_count,
    std::atomic<bool>& cancelled,
    std::mutex& status_mtx,
    std::string& current_status) {
    using namespace mft_detail;

    if (!is_drive_root(root_path)) return false;

    char drive_letter = static_cast<char>(std::toupper(static_cast<unsigned char>(root_path[0])));
    std::wstring vol_root = {static_cast<wchar_t>(drive_letter), L':', L'\\', L'\0'};
    wchar_t fs_name[32]{};
    if (!GetVolumeInformationW(vol_root.c_str(), nullptr, 0, nullptr, nullptr, nullptr, fs_name, 32)) {
        return false;
    }
    if (std::wstring(fs_name) != L"NTFS") {
        return false;
    }

    std::wstring dev_path = {L'\\', L'\\', L'.', L'\\', static_cast<wchar_t>(drive_letter), L':', L'\0'};
    HANDLE h = CreateFileW(
        dev_path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    auto close_handle = [&]() { CloseHandle(h); };

    uint8_t boot[512]{};
    if (!read_exact_at(h, 0, boot, sizeof(boot))) {
        close_handle();
        return false;
    }
    if (std::memcmp(boot + 0x03, "NTFS    ", 8) != 0) {
        close_handle();
        return false;
    }

    uint32_t bytes_per_sector = read_u16(boot + 0x0B);
    uint32_t sectors_per_cluster = boot[0x0D];
    uint64_t cluster_size = static_cast<uint64_t>(bytes_per_sector) * sectors_per_cluster;
    int64_t mft_lcn = read_i64(boot + 0x30);
    int8_t clusters_per_rec = static_cast<int8_t>(boot[0x40]);
    if (bytes_per_sector == 0 || cluster_size == 0 || mft_lcn <= 0) {
        close_handle();
        return false;
    }
    uint32_t record_size = (clusters_per_rec > 0)
        ? static_cast<uint32_t>(clusters_per_rec * cluster_size)
        : (1u << (-clusters_per_rec));
    if (record_size < 512 || record_size > 65536) {
        close_handle();
        return false;
    }

    // Читаем запись 0 ($MFT), чтобы получить список фрагментов (data runs) всей таблицы $MFT
    std::vector<uint8_t> rec0(record_size);
    if (!read_exact_at(h, static_cast<uint64_t>(mft_lcn) * cluster_size, rec0.data(), record_size)) {
        close_handle();
        return false;
    }
    if (std::memcmp(rec0.data(), "FILE", 4) != 0) {
        close_handle();
        return false;
    }
    if (!apply_fixup(rec0.data(), record_size, bytes_per_sector)) {
        close_handle();
        return false;
    }

    std::vector<DataRun> mft_runs;
    uint64_t mft_total_size = 0;
    uint32_t off = read_u16(rec0.data() + 0x14);
    while (off + 8 <= record_size) {
        uint32_t attr_type = read_u32(rec0.data() + off);
        if (attr_type == 0xFFFFFFFFu) break;
        uint32_t attr_len = read_u32(rec0.data() + off + 4);
        if (attr_len == 0 || off + attr_len > record_size) break;

        if (attr_type == 0x20u) {
            // Экстремально редкий случай: фрагментированный ATTRIBUTE_LIST в записи 0
            close_handle();
            return false;
        }
        if (attr_type == 0x80u) {
            uint8_t non_res = rec0[off + 0x08];
            uint8_t name_len = rec0[off + 0x09];
            if (non_res == 1 && name_len == 0 && attr_len >= 0x40) {
                uint16_t run_off = read_u16(rec0.data() + off + 0x20);
                mft_total_size = read_u64(rec0.data() + off + 0x30);
                if (run_off < attr_len) {
                    decode_runlist(rec0.data() + off + run_off, rec0.data() + off + attr_len, mft_runs);
                }
                break;
            }
        }
        off += attr_len;
    }

    if (mft_runs.empty() || mft_total_size == 0) {
        close_handle();
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(status_mtx);
        current_status = "Прямое чтение NTFS $MFT (" + format_bytes(mft_total_size) + ")...";
    }

    uint64_t est_records = mft_total_size / record_size;
    std::vector<MftEntry> entries;
    entries.reserve(static_cast<size_t>(std::min<uint64_t>(est_records + 1024, 8000000)));

    // Для extension-записей (base_record != 0) сохраняем $DATA-размер, чтобы прибавить к основной записи
    struct ExtSize {
        uint64_t base_id;
        uint64_t size;
    };
    std::vector<ExtSize> ext_sizes;

    constexpr uint64_t kChunkTarget = 8ULL * 1024 * 1024;  // 8 МБ за одно последовательное чтение
    uint64_t chunk_size = (kChunkTarget / record_size) * record_size;
    if (chunk_size < record_size) chunk_size = record_size;
    std::vector<uint8_t> buf(static_cast<size_t>(chunk_size));

    uint64_t current_record_id = 0;
    uint64_t bytes_read_total = 0;
    uint64_t local_counter = 0;

    for (const auto& run : mft_runs) {
        if (cancelled.load(std::memory_order_relaxed)) break;
        if (bytes_read_total >= mft_total_size) break;

        uint64_t run_bytes = run.clusters * cluster_size;
        if (bytes_read_total + run_bytes > mft_total_size) {
            run_bytes = mft_total_size - bytes_read_total;
        }
        if (run.lcn < 0) {
            current_record_id += run_bytes / record_size;
            bytes_read_total += run_bytes;
            continue;
        }

        uint64_t run_offset = 0;
        while (run_offset < run_bytes && !cancelled.load(std::memory_order_relaxed)) {
            uint64_t to_read = std::min<uint64_t>(chunk_size, run_bytes - run_offset);
            to_read = (to_read / record_size) * record_size;
            if (to_read == 0) break;

            uint64_t disk_off = static_cast<uint64_t>(run.lcn) * cluster_size + run_offset;
            if (!read_exact_at(h, disk_off, buf.data(), static_cast<DWORD>(to_read))) {
                close_handle();
                return false;
            }

            uint64_t recs_in_chunk = to_read / record_size;
            for (uint64_t r = 0; r < recs_in_chunk; ++r) {
                uint8_t* rec = buf.data() + r * record_size;
                uint64_t rec_id = current_record_id++;
                if (rec_id >= entries.size()) {
                    entries.resize(static_cast<size_t>(rec_id + 1));
                }
                ++local_counter;
                if (local_counter >= 4096) {
                    scanned_count.fetch_add(local_counter, std::memory_order_relaxed);
                    local_counter = 0;
                }

                if (std::memcmp(rec, "FILE", 4) != 0) continue;
                uint16_t flags = read_u16(rec + 0x16);
                if (!(flags & 0x01u)) continue;  // запись не используется
                if (!apply_fixup(rec, record_size, bytes_per_sector)) continue;

                uint64_t base_ref = read_u64(rec + 0x20) & 0x0000FFFFFFFFFFFFULL;
                bool is_dir = (flags & 0x02u) != 0;

                MftEntry& ent = entries[static_cast<size_t>(rec_id)];
                if (base_ref == 0) {
                    ent.in_use = true;
                    ent.is_dir = is_dir;
                }

                uint32_t aoff = read_u16(rec + 0x14);
                while (aoff + 8 <= record_size) {
                    uint32_t atype = read_u32(rec + aoff);
                    if (atype == 0xFFFFFFFFu) break;
                    uint32_t alen = read_u32(rec + aoff + 4);
                    if (alen == 0 || aoff + alen > record_size) break;

                    uint8_t non_res = rec[aoff + 0x08];
                    uint8_t name_len = rec[aoff + 0x09];

                    if (atype == 0x10u && non_res == 0 && base_ref == 0 && alen >= 0x18) {
                        uint16_t voff = read_u16(rec + aoff + 0x14);
                        if (aoff + voff + 16 <= record_size) {
                            ent.created = filetime_to_unix_mft(read_u64(rec + aoff + voff));
                            ent.modified = filetime_to_unix_mft(read_u64(rec + aoff + voff + 8));
                        }
                    } else if (atype == 0x30u && non_res == 0 && base_ref == 0 && alen >= 0x18) {
                        uint16_t voff = read_u16(rec + aoff + 0x14);
                        uint32_t vlen = read_u32(rec + aoff + 0x10);
                        if (vlen >= 66 && aoff + voff + vlen <= record_size) {
                            const uint8_t* fn = rec + aoff + voff;
                            uint8_t fn_len = fn[0x40];
                            uint8_t ns = fn[0x41];
                            if (vlen >= 66u + fn_len * 2u) {
                                // Предпочитаем Win32 (1), Win32+DOS (3) или POSIX (0) вместо DOS 8.3 (2)
                                bool better = ent.name.empty() ||
                                              (ent.name_ns == 2 && ns != 2) ||
                                              (ent.name_ns != 1 && ent.name_ns != 3 && (ns == 1 || ns == 3));
                                if (better) {
                                    ent.parent = read_u64(fn) & 0x0000FFFFFFFFFFFFULL;
                                    ent.name_ns = ns;
                                    ent.name = utf16_to_utf8(reinterpret_cast<const uint16_t*>(fn + 0x42), fn_len);
                                }
                            }
                        }
                    } else if (atype == 0x80u && name_len == 0 && !is_dir) {
                        uint64_t dsize = 0;
                        bool valid_data = false;
                        if (non_res == 0 && alen >= 0x18) {
                            dsize = read_u32(rec + aoff + 0x10);
                            valid_data = true;
                        } else if (non_res == 1 && alen >= 0x38) {
                            uint64_t start_vcn = read_u64(rec + aoff + 0x10);
                            if (start_vcn == 0) {
                                dsize = read_u64(rec + aoff + 0x30);
                                valid_data = true;
                            }
                        }
                        if (valid_data) {
                            if (base_ref == 0) {
                                ent.size = dsize;
                                ent.has_size = true;
                            } else {
                                ext_sizes.push_back({base_ref, dsize});
                            }
                        }
                    }
                    aoff += alen;
                }
            }

            run_offset += to_read;
            bytes_read_total += to_read;
        }
    }

    if (local_counter > 0) {
        scanned_count.fetch_add(local_counter, std::memory_order_relaxed);
    }
    close_handle();

    if (cancelled.load(std::memory_order_relaxed)) {
        return true;
    }

    // Присоединяем размеры $DATA из extension-записей к основным записям
    for (const auto& es : ext_sizes) {
        if (es.base_id < entries.size() && entries[static_cast<size_t>(es.base_id)].in_use &&
            !entries[static_cast<size_t>(es.base_id)].has_size &&
            !entries[static_cast<size_t>(es.base_id)].is_dir) {
            entries[static_cast<size_t>(es.base_id)].size = es.size;
            entries[static_cast<size_t>(es.base_id)].has_size = true;
        }
    }

    // Собираем компактное дерево ds::Tree
    {
        std::lock_guard<std::mutex> lk(status_mtx);
        current_status = "Построение дерева...";
    }

    out_tree = Tree{};
    out_tree.root_path = std::string(1, drive_letter) + ":\\";
    out_tree.nodes.reserve(entries.size());
    out_tree.emplace_node("", kInvalidNode, true);  // node 0 = root

    std::vector<uint32_t> mft_to_node(entries.size(), kInvalidNode);
    if (entries.size() > 5) {
        mft_to_node[5] = 0;  // NTFS record 5 = корневая папка '\'
    }

    // Шаг 1: создаём узлы для всех валидных записей (>= 16, без системных мета-файлов NTFS)
    for (size_t i = 16; i < entries.size(); ++i) {
        const auto& e = entries[i];
        if (!e.in_use || e.name.empty()) continue;
        if (e.parent == UINT64_MAX || e.parent >= entries.size()) continue;
        uint32_t nid = out_tree.emplace_node(e.name, kInvalidNode, e.is_dir, e.is_dir ? 0 : e.size, e.created, e.modified);
        mft_to_node[i] = nid;
    }

    // Шаг 2: связываем детей с родителями
    for (size_t i = 16; i < entries.size(); ++i) {
        uint32_t nid = mft_to_node[i];
        if (nid == kInvalidNode) continue;
        uint64_t p_mft = entries[i].parent;
        if (p_mft >= mft_to_node.size()) continue;
        uint32_t p_nid = mft_to_node[static_cast<size_t>(p_mft)];
        if (p_nid == kInvalidNode || p_nid == nid) continue;
        out_tree.nodes[nid].parent = p_nid;
        out_tree.nodes[p_nid].children.push_back(nid);
    }

    out_tree.finalize();
    return true;
}

}  // namespace ds

#endif  // _WIN32
