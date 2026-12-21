// sceUtilitySavedata*: the PSP's save-data dialog, backed by PSP-layout
// folders on the host (see save_data/savedata_store.hpp).
//
// Load, save, delete, sizes and the list modes are answered from those
// folders; each game uses its own few. <prefix>_TRACE_SAVEDATA prints every
// request, which is how to find out which a game asks for.
// No save-data UI is drawn: modes that would show a list act as if the player
// confirmed the first entry. Every mode, the failures included, reports QUIT
// after a few polls; see utility_dialog.hpp.
#include "../profile.hpp"
#include "hle_common.hpp"
#include "utility_dialog.hpp"

#include "crypto_keys.hpp"
#include "save_data/savedata_crypto.hpp"
#include "save_data/savedata_store.hpp"
#include "save_data/save_transfer.hpp"

#include "psprecomp/common.hpp"

#include <algorithm>
#include <cctype>
#include <system_error>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

namespace portablekit {
namespace {

// SceUtilitySavedataParam, after the common dialog header.
namespace param {
constexpr std::uint32_t kMode = 0x30u;
constexpr std::uint32_t kOverwrite = 0x38u;
constexpr std::uint32_t kGameName = 0x3Cu;      // char[13]
constexpr std::uint32_t kSaveName = 0x4Cu;      // char[20]
constexpr std::uint32_t kSaveNameList = 0x60u;  // pointer to char[20] entries, "" terminated
constexpr std::uint32_t kFileName = 0x64u;      // char[13]
constexpr std::uint32_t kDataBuf = 0x74u;
constexpr std::uint32_t kDataBufSize = 0x78u;
constexpr std::uint32_t kDataSize = 0x7Cu;
constexpr std::uint32_t kTitle = 0x80u;          // char[128]
constexpr std::uint32_t kSavedataTitle = 0x100u; // char[128]
constexpr std::uint32_t kDetail = 0x180u;        // char[1024]
constexpr std::uint32_t kParentalLevel = 0x580u;
constexpr std::uint32_t kIcon0 = 0x584u;  // {buf, bufSize, size, unknown}
constexpr std::uint32_t kIcon1 = 0x594u;
constexpr std::uint32_t kPic1 = 0x5A4u;
constexpr std::uint32_t kSnd0 = 0x5B4u;
constexpr std::uint32_t kFocus = 0x5C8u;
constexpr std::uint32_t kMsFree = 0x5D0u;
constexpr std::uint32_t kMsData = 0x5D4u;
constexpr std::uint32_t kUtilityData = 0x5D8u;
constexpr std::uint32_t kKey = 0x5DCu;  // char[16], firmware 2.00 and later
constexpr std::uint32_t kSecureVersion = 0x5ECu;
// LIST: a pointer to {maxCount, resultCount, entries}. Read off a game's own
// request (the only pointer in the block past the names), not recalled.
constexpr std::uint32_t kIdList = 0x5F4u;
// FILES: a pointer to {maxSecure, maxNormal, maxSystem, resultSecure,
// resultNormal, resultSystem, secureEntries, normalEntries, systemEntries}.
// Read off a game's own request (the pointer after kIdList), not recalled.
constexpr std::uint32_t kFileList = 0x5F8u;
constexpr std::uint32_t kMinimumSizeWithKey = 0x5ECu;
} // namespace param

enum Mode : std::uint32_t {
    kAutoLoad = 0,
    kAutoSave = 1,
    kLoad = 2,
    kSave = 3,
    kListLoad = 4,
    kListSave = 5,
    kListDelete = 6,
    kDelete = 7,
    kSizes = 8,
    kAutoDelete = 9,
    kSingleDelete = 10,
    kList = 11,
    kFiles = 12,
    kMakeDataSecure = 13,
    kMakeData = 14,
    kReadDataSecure = 15,
    kReadData = 16,
    kWriteDataSecure = 17,
    kWriteData = 18,
    kEraseSecure = 19,
    kErase = 20,
    kDeleteData = 21,
    kGetSize = 22,
};

const char *mode_name(std::uint32_t mode) {
    static const char *const names[] = {"AUTOLOAD", "AUTOSAVE", "LOAD", "SAVE", "LISTLOAD", "LISTSAVE",
                                        "LISTDELETE", "DELETE", "SIZES", "AUTODELETE", "SINGLEDELETE", "LIST",
                                        "FILES", "MAKEDATASECURE", "MAKEDATA", "READDATASECURE", "READDATA",
                                        "WRITEDATASECURE", "WRITEDATA", "ERASESECURE", "ERASE", "DELETEDATA",
                                        "GETSIZE"};
    return mode < std::size(names) ? names[mode] : "UNKNOWN";
}

// Result codes written to the parameter block's result field.
namespace result {
constexpr std::uint32_t kOk = 0u;
constexpr std::uint32_t kLoadDataBroken = 0x80110306u;
constexpr std::uint32_t kLoadNoData = 0x80110307u;
constexpr std::uint32_t kLoadParam = 0x80110308u;
constexpr std::uint32_t kDeleteNoData = 0x80110347u;
constexpr std::uint32_t kSaveAccessError = 0x80110385u;
constexpr std::uint32_t kSaveParam = 0x80110388u;
constexpr std::uint32_t kSizesNoData = 0x801103C7u;
} // namespace result

constexpr std::uint32_t kClusterSize = 0x8000u;
constexpr std::uint32_t kFreeClusters = 0x8000u;  // 1 GiB

struct SavedataState {
    std::filesystem::path memory_stick;
    DialogLifecycle dialog;
};

SavedataState &state() {
    static SavedataState s;
    return s;
}

bool trace_savedata() {
    static const bool enabled = portablekit::env("TRACE_SAVEDATA") != nullptr;
    return enabled;
}

std::string hex_bytes(const savedata::Block &block) {
    std::string text;
    char digits[3];
    for (const std::uint8_t b : block) {
        std::snprintf(digits, sizeof digits, "%02x", b);
        text += digits;
    }
    return text;
}

// "<>" stands for "no save name": the folder is the game name alone.
std::string save_name_at(const psprecomp::GuestMemory &memory, std::uint32_t address) {
    std::string name = read_cstring(memory, address, 20u);
    return name == "<>" ? std::string{} : name;
}

std::vector<std::string> save_name_list(const psprecomp::GuestMemory &memory, std::uint32_t list) {
    std::vector<std::string> names;
    if (list == 0u) return names;
    for (std::uint32_t i = 0; i < 64u; ++i) {
        const std::uint32_t entry = list + i * 20u;
        if (memory.load8(entry) == 0u) break;
        names.push_back(save_name_at(memory, entry));
    }
    return names;
}

std::vector<std::uint8_t> read_guest(const psprecomp::GuestMemory &memory, std::uint32_t address, std::uint32_t size) {
    std::vector<std::uint8_t> bytes(size);
    for (std::uint32_t i = 0; i < size; ++i) bytes[i] = memory.load8(address + i);
    return bytes;
}

// {buf, bufSize, size, unknown}: the bytes the game supplies for an icon file.
std::vector<std::uint8_t> read_file_data(const psprecomp::GuestMemory &memory, std::uint32_t field) {
    const std::uint32_t buffer = memory.load32(field);
    const std::uint32_t size = std::min(memory.load32(field + 8u), memory.load32(field + 4u));
    if (buffer == 0u || size == 0u) return {};
    return read_guest(memory, buffer, size);
}

savedata::SaveFiles files_for(const psprecomp::GuestMemory &memory, std::uint32_t params, const std::string &save_name) {
    savedata::SaveFiles files;
    files.game_name = read_cstring(memory, params + param::kGameName, 13u);
    files.save_name = save_name;
    files.file_name = read_cstring(memory, params + param::kFileName, 13u);
    if (memory.load32(params + dialog_common::kSizeOffset) > param::kMinimumSizeWithKey) {
        savedata::Block key{};
        for (std::uint32_t i = 0; i < key.size(); ++i) key[i] = memory.load8(params + param::kKey + i);
        if (!savedata::is_zero(key)) {
            // Without the console's keys the save is kept unencrypted; the
            // game cannot tell, since it only ever sees the plain data. The
            // key is still remembered, so the save can be encrypted for a PSP
            // once keys are added.
            if (savedata_keys_available()) files.key = key;
            // The menu's Import checks saves with it.
            savedata::remember_game_key(files.game_name, key);
        }
    }
    return files;
}

void log_request(const psprecomp::GuestMemory &memory, std::uint32_t params) {
    const std::uint32_t mode = memory.load32(params + param::kMode);
    std::cerr << "[savedata] " << mode_name(mode) << " (" << mode << ")"
              << " game=\"" << read_cstring(memory, params + param::kGameName, 13u) << "\""
              << " save=\"" << read_cstring(memory, params + param::kSaveName, 20u) << "\""
              << " file=\"" << read_cstring(memory, params + param::kFileName, 13u) << "\"";
    if (trace_savedata()) {
        const std::uint32_t size = memory.load32(params + dialog_common::kSizeOffset);
        std::cerr << " size=" << psprecomp::hex32(size)
                  << " buf=" << psprecomp::hex32(memory.load32(params + param::kDataBuf))
                  << " bufSize=" << psprecomp::hex32(memory.load32(params + param::kDataBufSize))
                  << " dataSize=" << psprecomp::hex32(memory.load32(params + param::kDataSize))
                  << " overwrite=" << memory.load32(params + param::kOverwrite)
                  << " focus=" << memory.load32(params + param::kFocus)
                  << " icon0=" << memory.load32(params + param::kIcon0 + 8u)
                  << " icon1=" << memory.load32(params + param::kIcon1 + 8u)
                  << " pic1=" << memory.load32(params + param::kPic1 + 8u)
                  << " snd0=" << memory.load32(params + param::kSnd0 + 8u);
        if (size > param::kMinimumSizeWithKey) {
            savedata::Block key{};
            for (std::uint32_t i = 0; i < key.size(); ++i) key[i] = memory.load8(params + param::kKey + i);
            std::cerr << " key=" << hex_bytes(key)
                      << " secureVersion=" << memory.load32(params + param::kSecureVersion);
        }
        const auto names = save_name_list(memory, memory.load32(params + param::kSaveNameList));
        if (!names.empty()) {
            std::cerr << " list=[";
            for (std::size_t i = 0; i < names.size(); ++i) std::cerr << (i ? "," : "") << "\"" << names[i] << "\"";
            std::cerr << "]";
        }
    }
    std::cerr << "\n";
}

std::uint32_t do_load(psprecomp::GuestMemory &memory, std::uint32_t params, const std::string &save_name) {
    const auto files = files_for(memory, params, save_name);
    const std::uint32_t buffer = memory.load32(params + param::kDataBuf);
    const std::uint32_t capacity = memory.load32(params + param::kDataBufSize);
    if (files.game_name.empty() || files.file_name.empty() || buffer == 0u) return result::kLoadParam;

    const auto loaded = savedata::load_save(state().memory_stick, files);
    if (loaded.status == savedata::LoadStatus::NoData) {
        std::cerr << "[savedata] no save data in " << savedata::save_folder(state().memory_stick, files).string() << "\n";
        return result::kLoadNoData;
    }
    if (loaded.status == savedata::LoadStatus::Broken) {
        std::cerr << "[savedata] broken save in " << savedata::save_folder(state().memory_stick, files).string()
                  << ": " << loaded.reason << "\n";
        return result::kLoadDataBroken;
    }
    const auto &data = loaded.contents.data;
    const auto count = static_cast<std::uint32_t>(std::min<std::size_t>(data.size(), capacity));
    memory.copy_in(buffer, std::span<const std::uint8_t>(data.data(), count));
    memory.store32(params + param::kDataSize, count);
    write_cstring(memory, params + param::kTitle, loaded.contents.title, 128u);
    write_cstring(memory, params + param::kSavedataTitle, loaded.contents.savedata_title, 128u);
    write_cstring(memory, params + param::kDetail, loaded.contents.detail, 1024u);
    std::cerr << "[savedata] loaded " << count << " bytes from "
              << savedata::save_folder(state().memory_stick, files).string()
              << (files.key ? " (decrypted)" : "") << "\n";
    // An encrypted file is padded with zeros to a multiple of 16 bytes, so a
    // buffer the size the game saved leaves up to 15 zero bytes behind. Only
    // data that does not fit is worth saying.
    const bool cut = data.size() > capacity &&
                     (data.size() - capacity >= 16u ||
                      std::any_of(data.begin() + capacity, data.end(), [](std::uint8_t b) { return b != 0u; }));
    if (cut)
        std::cerr << "[savedata] " << files.file_name << " holds " << data.size() << " bytes; the buffer takes "
                  << capacity << "\n";
    return result::kOk;
}

std::uint32_t do_save(psprecomp::GuestMemory &memory, std::uint32_t params, const std::string &save_name) {
    const auto files = files_for(memory, params, save_name);
    const std::uint32_t buffer = memory.load32(params + param::kDataBuf);
    const std::uint32_t size = memory.load32(params + param::kDataSize);
    if (files.game_name.empty() || files.file_name.empty() || buffer == 0u) return result::kSaveParam;

    savedata::SaveContents contents;
    contents.data = read_guest(memory, buffer, size);
    contents.title = read_cstring(memory, params + param::kTitle, 128u);
    contents.savedata_title = read_cstring(memory, params + param::kSavedataTitle, 128u);
    contents.detail = read_cstring(memory, params + param::kDetail, 1024u);
    contents.parental_level = memory.load8(params + param::kParentalLevel);
    contents.icon0 = read_file_data(memory, params + param::kIcon0);
    contents.icon1 = read_file_data(memory, params + param::kIcon1);
    contents.pic1 = read_file_data(memory, params + param::kPic1);
    contents.snd0 = read_file_data(memory, params + param::kSnd0);

    std::string error;
    if (!savedata::write_save(state().memory_stick, files, contents, error)) {
        std::cerr << "[savedata] save failed: " << error << "\n";
        return result::kSaveAccessError;
    }
    std::cerr << "[savedata] saved " << size << " bytes to " << savedata::save_folder(state().memory_stick, files).string()
              << (files.key ? " (encrypted)" : "") << "\n";
    return result::kOk;
}

std::uint32_t do_delete(psprecomp::GuestMemory &memory, std::uint32_t params, const std::string &save_name) {
    const auto files = files_for(memory, params, save_name);
    if (!savedata::delete_save(state().memory_stick, files)) return result::kDeleteNoData;
    std::cerr << "[savedata] deleted " << savedata::save_folder(state().memory_stick, files).string() << "\n";
    return result::kOk;
}

void write_size_string(psprecomp::GuestMemory &memory, std::uint32_t address, std::uint64_t kilobytes) {
    const std::string text = kilobytes >= 1024u * 1024u ? std::to_string(kilobytes / (1024u * 1024u)) + " GB"
                             : kilobytes >= 1024u     ? std::to_string(kilobytes / 1024u) + " MB"
                                                      : std::to_string(kilobytes) + " KB";
    write_cstring(memory, address, text, 8u);
}

// SIZES: free space on the stick, the space an existing save takes, and the
// space the requested save would need.
std::uint32_t do_sizes(psprecomp::GuestMemory &memory, std::uint32_t params) {
    std::uint32_t outcome = result::kOk;
    if (const std::uint32_t free = memory.load32(params + param::kMsFree); free != 0u) {
        memory.store32(free, kClusterSize);
        memory.store32(free + 4u, kFreeClusters);
        const std::uint64_t free_kb = static_cast<std::uint64_t>(kClusterSize) * kFreeClusters / 1024u;
        memory.store32(free + 8u, static_cast<std::uint32_t>(free_kb));
        write_size_string(memory, free + 12u, free_kb);
    }
    if (const std::uint32_t data = memory.load32(params + param::kMsData); data != 0u) {
        savedata::SaveFiles files;
        files.game_name = read_cstring(memory, data, 13u);
        files.save_name = save_name_at(memory, data + 16u);
        const std::uint64_t bytes = savedata::save_size(state().memory_stick, files);
        const std::uint32_t info = data + 36u;
        const auto clusters = static_cast<std::uint32_t>((bytes + kClusterSize - 1u) / kClusterSize);
        memory.store32(info, clusters);
        memory.store32(info + 4u, static_cast<std::uint32_t>((bytes + 1023u) / 1024u));
        write_size_string(memory, info + 8u, (bytes + 1023u) / 1024u);
        memory.store32(info + 16u, static_cast<std::uint32_t>((bytes + 1023u) / 1024u));
        write_size_string(memory, info + 20u, (bytes + 1023u) / 1024u);
        if (bytes == 0u) outcome = result::kSizesNoData;
    }
    if (const std::uint32_t needed = memory.load32(params + param::kUtilityData); needed != 0u) {
        std::uint64_t bytes = memory.load32(params + param::kDataSize) + 16u;
        for (const std::uint32_t field : {param::kIcon0, param::kIcon1, param::kPic1, param::kSnd0})
            bytes += memory.load32(params + field + 8u);
        bytes += 0x2000u;  // PARAM.SFO and directory entries
        const auto clusters = static_cast<std::uint32_t>((bytes + kClusterSize - 1u) / kClusterSize);
        const std::uint64_t kb = static_cast<std::uint64_t>(clusters) * kClusterSize / 1024u;
        memory.store32(needed, clusters);
        memory.store32(needed + 4u, static_cast<std::uint32_t>(kb));
        write_size_string(memory, needed + 8u, kb);
        memory.store32(needed + 16u, static_cast<std::uint32_t>(kb));
        write_size_string(memory, needed + 20u, kb);
    }
    return outcome;
}

// Picks the save a list dialog would land on when the player just confirms:
// for loading and deleting the first listed save that exists, for saving the
// first listed name.
std::optional<std::string> pick_from_list(psprecomp::GuestMemory &memory, std::uint32_t params, bool must_exist) {
    const auto names = save_name_list(memory, memory.load32(params + param::kSaveNameList));
    for (const auto &name : names) {
        if (!must_exist || savedata::save_exists(state().memory_stick, files_for(memory, params, name))) return name;
    }
    if (!must_exist) return save_name_at(memory, params + param::kSaveName);
    return std::nullopt;
}

// A save name pattern as LIST takes it: '?' stands for any one character.
bool name_matches(std::string_view pattern, std::string_view name) {
    if (pattern.size() != name.size()) return false;
    for (std::size_t i = 0; i < name.size(); ++i)
        if (pattern[i] != '?' && pattern[i] != name[i]) return false;
    return true;
}

// LIST: which saves of this game match the save name, up to the list's
// capacity. Each entry is a folder mode word, three 16-byte date records
// (created, accessed, modified) and the 20-byte save name. Only the count has
// been seen used, by a game with no saves yet; the entry layout is the
// documented one, not traced.
std::uint32_t do_list(psprecomp::GuestMemory &memory, std::uint32_t params) {
    const std::uint32_t list = memory.load32(params + param::kIdList);
    if (list == 0u || !memory.contains(list, 12u)) return result::kLoadParam;
    const std::uint32_t capacity = memory.load32(list);
    const std::uint32_t entries = memory.load32(list + 8u);
    const std::string game_name = read_cstring(memory, params + param::kGameName, 13u);
    const std::string pattern = save_name_at(memory, params + param::kSaveName);
    std::vector<std::pair<std::string, std::filesystem::file_time_type>> found;
    std::error_code error;
    for (const auto &entry : std::filesystem::directory_iterator(savedata::savedata_root(state().memory_stick), error)) {
        if (!entry.is_directory()) continue;
        const std::string folder = entry.path().filename().string();
        if (!folder.starts_with(game_name)) continue;
        const std::string save = folder.substr(game_name.size());
        if (!name_matches(pattern, save)) continue;
        found.emplace_back(save, entry.last_write_time(error));
    }
    std::sort(found.begin(), found.end());
    constexpr std::uint32_t kEntrySize = 4u + 3u * 16u + 20u;
    std::uint32_t count = 0u;
    for (const auto &[save, written] : found) {
        if (count >= capacity || entries == 0u) break;
        const std::uint32_t at = entries + count * kEntrySize;
        if (!memory.contains(at, kEntrySize)) break;
        memory.store32(at, 0x11FFu);  // a folder, readable and writable
        // file_time_type's clock is not the system clock everywhere, and not
        // every standard library converts between them; offset by now.
        const auto system_time = std::chrono::system_clock::now() +
                                 std::chrono::duration_cast<std::chrono::system_clock::duration>(
                                     written - std::filesystem::file_time_type::clock::now());
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(system_time.time_since_epoch());
        const std::time_t time = static_cast<std::time_t>(seconds.count());
        std::tm tm{};
#if defined(_WIN32)
        localtime_s(&tm, &time);
#else
        localtime_r(&time, &tm);
#endif
        for (std::uint32_t record = 0; record < 3u; ++record) {
            const std::uint32_t date = at + 4u + record * 16u;
            memory.store16(date, static_cast<std::uint16_t>(tm.tm_year + 1900));
            memory.store16(date + 2u, static_cast<std::uint16_t>(tm.tm_mon + 1));
            memory.store16(date + 4u, static_cast<std::uint16_t>(tm.tm_mday));
            memory.store16(date + 6u, static_cast<std::uint16_t>(tm.tm_hour));
            memory.store16(date + 8u, static_cast<std::uint16_t>(tm.tm_min));
            memory.store16(date + 10u, static_cast<std::uint16_t>(tm.tm_sec));
            memory.store32(date + 12u, 0u);
        }
        write_cstring(memory, at + 52u, save, 20u);
        ++count;
    }
    memory.store32(list + 4u, count);
    if (trace_savedata())
        std::cerr << "[savedata] LIST " << game_name << pattern << ": " << count << " of " << found.size()
                  << " matching saves\n";
    return result::kOk;
}

std::uint32_t run_request(psprecomp::GuestMemory &memory, std::uint32_t params) {
    const std::uint32_t mode = memory.load32(params + param::kMode);
    const std::string save_name = save_name_at(memory, params + param::kSaveName);
    switch (mode) {
    case kAutoLoad:
    case kLoad:
        return do_load(memory, params, save_name);
    case kAutoSave:
    case kSave:
        return do_save(memory, params, save_name);
    case kListLoad: {
        const auto chosen = pick_from_list(memory, params, true);
        if (!chosen) return result::kLoadNoData;
        write_cstring(memory, params + param::kSaveName, *chosen, 20u);
        return do_load(memory, params, *chosen);
    }
    case kListSave: {
        const auto chosen = pick_from_list(memory, params, false);
        write_cstring(memory, params + param::kSaveName, *chosen, 20u);
        return do_save(memory, params, *chosen);
    }
    case kListDelete: {
        const auto chosen = pick_from_list(memory, params, true);
        if (!chosen) return result::kDeleteNoData;
        write_cstring(memory, params + param::kSaveName, *chosen, 20u);
        return do_delete(memory, params, *chosen);
    }
    case kDelete:
    case kAutoDelete:
    case kSingleDelete:
        return do_delete(memory, params, save_name);
    case kSizes:
    // GETSIZE asks the same question as SIZES and is answered from the same
    // three blocks of the parameter: what the card has free, what the save
    // already on it takes, and what this one would need. What the two modes
    // do differently on a PSP is not established here; what is established
    // is that a game asks GETSIZE while checking the memory stick, and that
    // answering it with a parameter error puts an error dialog on the screen
    // and stops the game there.
    case kGetSize:
        return do_sizes(memory, params);
    case kList:
        return do_list(memory, params);
    // The dialog-free modes: MAKEDATA creates the save and writes its file,
    // WRITEDATA writes a file of an existing one, READDATA reads one back. With
    // no dialog to show they do what SAVE and LOAD do. Seen from one game
    // (Hot Shots Golf: Open Tee 2 makes its first save with MAKEDATASECURE);
    // what they do differently on a PSP for a save that already exists, or
    // with more than one file, is not established here.
    case kMakeDataSecure:
    case kMakeData:
    case kWriteDataSecure:
    case kWriteData:
        return do_save(memory, params, save_name);
    case kReadDataSecure:
    case kReadData:
        return do_load(memory, params, save_name);
    case kFiles: {
        // FILES lists the files of one save. With no save yet it succeeds with
        // an empty list. Hot Shots Golf: Open Tee 2 asks at its title right
        // after an AUTOLOAD found no data, and again before its first save:
        // a parameter error kept its title retrying and ignoring the pad, and
        // "no data" made it report "Save failed". Listing an existing save is
        // not implemented yet and still reports a parameter error.
        const auto files = files_for(memory, params, save_name);
        const std::uint32_t list = memory.load32(params + param::kFileList);
        if (trace_savedata() && list != 0u) {
            std::cerr << "[savedata] FILES list 0x" << psprecomp::hex32(list) << ":";
            for (std::uint32_t i = 0; i < 9u; ++i) std::cerr << " " << psprecomp::hex32(memory.load32(list + i * 4u));
            std::cerr << "\n";
        }
        if (!files.game_name.empty() && list != 0u &&
            !std::filesystem::is_directory(savedata::save_folder(state().memory_stick, files))) {
            // A game asks FILES before it creates its first save (Hot Shots
            // Golf: Open Tee 2, after the player names a new game) and shows
            // "Save failed" on any error, "no data" included. An empty list:
            // the three result counts after the three maximums are zero.
            for (std::uint32_t i = 3; i < 6u; ++i) memory.store32(list + i * 4u, 0u);
            std::cerr << "[savedata] FILES: no save yet, 0 files\n";
            return 0u;
        }
        if (files.game_name.empty() || list == 0u) return result::kLoadParam;
        // An existing save: its data files, in the secure list (the one Hot
        // Shots Golf: Open Tee 2 asks for, with room for 30 and none for the
        // other two). An entry is the PSP's file status record (0x58 bytes:
        // mode, attributes, a 64-bit size, three dates, reserved words) and
        // a 16-byte name. Dates are left zero. The game reads this before it
        // loads or rewrites its save; a parameter error made it report both
        // "Load failed" and "Save failed".
        constexpr std::uint32_t kEntryBytes = 0x58u + 16u;
        const std::uint32_t max_secure = memory.load32(list);
        const std::uint32_t entries = memory.load32(list + 6u * 4u);
        std::vector<std::pair<std::string, std::uintmax_t>> found;
        std::error_code error;
        for (const auto &entry :
             std::filesystem::directory_iterator(savedata::save_folder(state().memory_stick, files), error)) {
            if (!entry.is_regular_file()) continue;
            std::string name = entry.path().filename().string();
            std::string upper = name;
            for (char &c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            if (upper == "PARAM.SFO" || upper == "ICON0.PNG" || upper == "ICON1.PMF" || upper == "ICON1.PNG" ||
                upper == "PIC1.PNG" || upper == "SND0.AT3")
                continue;
            found.emplace_back(std::move(name), entry.file_size());
        }
        std::sort(found.begin(), found.end());
        std::uint32_t count = 0;
        for (const auto &[name, size] : found) {
            if (count >= max_secure || entries == 0u) break;
            const std::uint32_t at = entries + count * kEntryBytes;
            for (std::uint32_t i = 0; i < kEntryBytes; i += 4u) memory.store32(at + i, 0u);
            memory.store32(at + 0x00u, 0x21FFu);  // a regular file, rwx
            memory.store32(at + 0x08u, static_cast<std::uint32_t>(size));
            memory.store32(at + 0x0Cu, static_cast<std::uint32_t>(static_cast<std::uint64_t>(size) >> 32));
            write_cstring(memory, at + 0x58u, name, 16u);
            ++count;
        }
        memory.store32(list + 3u * 4u, count);
        memory.store32(list + 4u * 4u, 0u);
        memory.store32(list + 5u * 4u, 0u);
        std::cerr << "[savedata] FILES: " << count << " file(s)";
        for (std::uint32_t i = 0; i < count; ++i) std::cerr << " " << found[i].first;
        std::cerr << "\n";
        return 0u;
    }
    default:
        // Not used by this game. Report a parameter error so the guest takes
        // its failure path instead of reading results that were never written.
        std::cerr << "[savedata] mode " << mode << " (" << mode_name(mode) << ") is not implemented\n";
        if (trace_savedata()) {
            // What the game put in the block past the names, so a mode can be
            // implemented from what a game sends rather than from memory.
            const std::uint32_t size = memory.load32(params);
            for (std::uint32_t offset = 0x580u; offset + 4u <= std::min<std::uint32_t>(size, 0x800u); offset += 4u)
                if (const std::uint32_t word = memory.load32(params + offset); word != 0u) {
                    std::cerr << "[savedata]   +" << psprecomp::hex32(offset) << " = " << psprecomp::hex32(word);
                    // A pointer into RAM: what it points at, too.
                    if (memory.contains(word, 16u))
                        for (std::uint32_t i = 0; i < 4u; ++i)
                            std::cerr << (i == 0u ? " -> " : " ") << psprecomp::hex32(memory.load32(word + i * 4u));
                    std::cerr << "\n";
                }
        }
        return result::kLoadParam;
    }
}

} // namespace

void register_savedata(HleRegistrar &hle, const std::filesystem::path &memory_stick) {
    state().memory_stick = memory_stick;
    savedata::set_memory_stick(memory_stick);

    hle.add("sceUtility", "sceUtilitySavedataInitStart", [](Runtime &rt, AllegrexContext &ctx) {
        auto &memory = rt.memory();
        const std::uint32_t params = arg(ctx, 0);
        // A new request while one is still active replaces it rather than
        // failing: the earlier request's work is already done.
        if (state().dialog.active())
            std::cerr << "[savedata] InitStart while a dialog is active (status " << state().dialog.status() << ")\n";
        log_request(memory, params);
        const std::uint32_t outcome = run_request(memory, params);
        memory.store32(params + dialog_common::kResultOffset, outcome);
        if (outcome != result::kOk || trace_savedata())
            std::cerr << "[savedata] result " << psprecomp::hex32(outcome) << "\n";
        state().dialog.start();
        kernel().finish(ctx, 0u);
    });

    hle.add("sceUtility", "sceUtilitySavedataUpdate", [](Runtime &, AllegrexContext &ctx) {
        (void)state().dialog.poll();
        kernel().finish(ctx, 0u);
    });

    hle.add("sceUtility", "sceUtilitySavedataGetStatus", [](Runtime &, AllegrexContext &ctx) {
        const std::uint32_t status = state().dialog.poll();
        if (trace_savedata()) std::cerr << "[savedata] status " << status << "\n";
        kernel().finish(ctx, status);
    });

    hle.add("sceUtility", "sceUtilitySavedataShutdownStart", [](Runtime &, AllegrexContext &ctx) {
        if (!state().dialog.active()) {
            kernel().finish(ctx, kErrorUtilityInvalidStatus);
            return;
        }
        if (!state().dialog.shutdown())
            std::cerr << "[savedata] ShutdownStart before the dialog finished\n";
        kernel().finish(ctx, 0u);
    });
}

} // namespace portablekit
