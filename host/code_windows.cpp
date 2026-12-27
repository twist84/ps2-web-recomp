#include "code_windows.hpp"

#include "disc_image.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <iostream>
#include <limits>
#include <map>
#include <set>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace ps2ctl
{
namespace
{

constexpr std::uint32_t k_unit = 0x4000;
constexpr std::uint32_t k_window_cap = 0x400000;
constexpr std::uint32_t k_jr_ra = 0x03E00008;
constexpr std::uint32_t k_overlay_header = 0x40;
constexpr std::uint32_t k_min_image = 0x400;
constexpr std::uint32_t k_max_archive = 64u << 20;

struct s_window
{
    std::uint32_t m_base;
    std::uint32_t m_size;
};

std::uint16_t read_u16(const std::vector<std::uint8_t>& data, std::size_t offset)
{
    if (offset + 2 > data.size()) throw std::runtime_error("truncated ELF program header table");
    return static_cast<std::uint16_t>(data[offset]) |
           static_cast<std::uint16_t>(static_cast<std::uint16_t>(data[offset + 1]) << 8);
}

std::uint32_t read_u32(const std::vector<std::uint8_t>& data, std::size_t offset)
{
    if (offset + 4 > data.size()) throw std::runtime_error("truncated code image");
    return static_cast<std::uint32_t>(data[offset]) |
           (static_cast<std::uint32_t>(data[offset + 1]) << 8) |
           (static_cast<std::uint32_t>(data[offset + 2]) << 16) |
           (static_cast<std::uint32_t>(data[offset + 3]) << 24);
}

std::vector<std::uint8_t> read_file(const std::filesystem::path& path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("cannot open " + path.string());
    input.seekg(0, std::ios::end);
    const std::streamoff length = input.tellg();
    if (length < 0 || static_cast<std::uint64_t>(length) > (512ull << 20))
        throw std::runtime_error("file has an invalid size: " + path.string());
    input.seekg(0, std::ios::beg);
    return {std::istreambuf_iterator<char>(input), {}};
}

// The runtime compares windows in whole units, so their bases round down to one.
// Plain address ranges stay as they are written.
std::vector<s_window> read_extra_windows(const std::filesystem::path& path, bool whole_units = true)
{
    std::vector<s_window> result;
    if (path.empty()) return result;
    std::ifstream input(path);
    if (!input) throw std::runtime_error("cannot open extra window list: " + path.string());
    for (std::string line; std::getline(input, line);)
    {
        const std::size_t comment = line.find('#');
        if (comment != std::string::npos) line.resize(comment);
        std::istringstream words(line);
        std::string base_text, size_text, extra_text;
        // Lines of any other shape are notes.
        if (!(words >> base_text >> size_text) || words >> extra_text) continue;
        std::size_t consumed = 0;
        const unsigned long base = std::stoul(base_text, &consumed, 16);
        if (consumed != base_text.size() || base > 0xfffffffful)
            throw std::runtime_error("invalid extra window base: " + base_text);
        const unsigned long size = std::stoul(size_text, &consumed, 16);
        if (consumed != size_text.size() || size == 0 || size > 0xfffffffful)
            throw std::runtime_error("invalid extra window size: " + size_text);
        result.push_back({static_cast<std::uint32_t>(base) & ~(whole_units ? k_unit - 1 : 0u), static_cast<std::uint32_t>(size)});
    }
    return result;
}

std::vector<s_window> read_windows(const std::filesystem::path& elf,
                                   const std::filesystem::path& extra)
{
    const auto data = read_file(elf);
    if (data.size() < 52 || data[0] != 0x7f || data[1] != 'E' || data[2] != 'L' || data[3] != 'F' ||
        data[4] != 1 || data[5] != 1)
        throw std::runtime_error("not a little-endian ELF32 image: " + elf.string());
    const std::uint32_t phoff = read_u32(data, 28);
    const std::uint16_t phentsize = read_u16(data, 42);
    const std::uint16_t phnum = read_u16(data, 44);
    if (phentsize < 32 || static_cast<std::uint64_t>(phoff) +
        static_cast<std::uint64_t>(phentsize) * phnum > data.size())
        throw std::runtime_error("ELF program header table is out of bounds");
    std::map<std::uint32_t, std::uint32_t> sizes;
    for (std::uint16_t i = 0; i < phnum; ++i)
    {
        const std::size_t at = phoff + static_cast<std::size_t>(i) * phentsize;
        const std::uint32_t type = read_u32(data, at);
        const std::uint32_t address = read_u32(data, at + 8);
        const std::uint32_t file_size = read_u32(data, at + 16);
        const std::uint32_t memory_size = read_u32(data, at + 20);
        const std::uint32_t flags = read_u32(data, at + 24);
        if (type == 1 && file_size == 0 && memory_size != 0 && (flags & 1))
            sizes[address] = std::max(sizes[address], memory_size);
    }
    std::vector<s_window> result;
    for (auto it = sizes.begin(); it != sizes.end(); ++it)
    {
        std::uint32_t size = std::min(it->second, k_window_cap);
        const auto next = std::next(it);
        if (next != sizes.end()) size = std::min(size, next->first - it->first);
        result.push_back({it->first, size});
    }
    auto extras = read_extra_windows(extra);
    result.insert(result.end(), extras.begin(), extras.end());
    std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) { return a.m_base < b.m_base; });
    result.erase(std::unique(result.begin(), result.end(), [](const auto& a, const auto& b)
        { return a.m_base == b.m_base; }), result.end());
    return result;
}

std::uint32_t crc32(const std::vector<std::uint8_t>& data)
{
    std::uint32_t crc = 0xffffffffu;
    for (const std::uint8_t byte : data)
    {
        crc ^= byte;
        for (unsigned int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

std::string image_stem(std::uint32_t base, const std::vector<std::uint8_t>& blob)
{
    std::ostringstream text;
    text << std::uppercase << std::hex << std::setfill('0') << std::setw(8) << base << '_'
         << std::setw(8) << crc32(blob);
    return text.str();
}

bool save_image(const std::filesystem::path& directory, std::uint32_t base,
                const std::vector<std::uint8_t>& blob)
{
    std::filesystem::create_directories(directory);
    const auto path = directory / (image_stem(base, blob) + ".bin");
    if (std::filesystem::exists(path)) return false;
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(blob.data()), static_cast<std::streamsize>(blob.size()));
    if (!output) throw std::runtime_error("cannot write overlay image: " + path.string());
    return true;
}

std::uint32_t captured_extent(const std::vector<std::uint8_t>& dump, std::uint32_t base, std::uint32_t cap)
{
    std::uint32_t size = 0;
    while (size < cap && static_cast<std::uint64_t>(base) + size < dump.size())
    {
        const std::uint32_t amount = std::min(k_unit, cap - size);
        const std::size_t start = static_cast<std::size_t>(base) + size;
        const std::size_t end = std::min(dump.size(), start + amount);
        if (std::all_of(dump.begin() + static_cast<std::ptrdiff_t>(start),
                        dump.begin() + static_cast<std::ptrdiff_t>(end), [](std::uint8_t byte) { return byte == 0; })) break;
        size += static_cast<std::uint32_t>(end - start);
    }
    return size & ~3u;
}

std::vector<std::uint32_t> words(const std::vector<std::uint8_t>& blob)
{
    std::vector<std::uint32_t> result;
    result.reserve(blob.size() / 4);
    for (std::size_t i = 0; i + 4 <= blob.size(); i += 4) result.push_back(read_u32(blob, i));
    return result;
}

bool starts_function(const std::vector<std::uint32_t>& code, std::size_t at)
{
    const std::uint32_t word = code[at];
    if ((word >> 16 == 0x27bd || word >> 16 == 0x67bd) && (word & 0x8000)) return true;
    return at >= 2 && (code[at - 1] == k_jr_ra || code[at - 2] == k_jr_ra) &&
           (at & 3) == 0 && word != 0;
}

std::optional<std::uint32_t> overlay_base(const std::vector<std::uint8_t>& blob,
                                          const std::vector<s_window>& windows)
{
    const auto code = words(blob);
    if (blob.size() >= k_overlay_header && blob[0] == 'M' && blob[1] == 'W' && blob[2] == 'o' && blob[3] == '3')
    {
        const std::uint32_t base = read_u32(blob, 8);
        const std::uint32_t text_size = read_u32(blob, 12);
        if (text_size / 4 > code.size() || k_overlay_header + (text_size & ~3u) > blob.size()) return std::nullopt;
        const auto overlay_code = words(std::vector<std::uint8_t>(blob.begin() + k_overlay_header,
            blob.begin() + k_overlay_header + (text_size & ~3u)));
        if (std::find(overlay_code.begin(), overlay_code.end(), k_jr_ra) != overlay_code.end()) return base;
        return std::nullopt;
    }
    if (std::find(code.begin(), code.end(), k_jr_ra) == code.end()) return std::nullopt;
    std::vector<std::uint32_t> targets;
    for (const std::uint32_t word : code)
        if ((word >> 26) == 3) targets.push_back((word & 0x03ffffffu) << 2);
    std::optional<std::uint32_t> best;
    std::size_t best_hits = 3;
    for (const auto& window : windows)
    {
        std::size_t hits = 0;
        for (const std::uint32_t target : targets)
        {
            if (target < window.m_base || static_cast<std::uint64_t>(target) >=
                static_cast<std::uint64_t>(window.m_base) + code.size() * 4) continue;
            if (starts_function(code, (target - window.m_base) >> 2)) ++hits;
        }
        if (hits > best_hits)
        {
            best = window.m_base;
            best_hits = hits;
        }
    }
    return best;
}

void rename_misses(const std::filesystem::path& misses, const s_window& window,
                   std::uint32_t size, const std::string& stem)
{
    if (misses.empty() || !std::filesystem::is_regular_file(misses)) return;
    std::ifstream input(misses);
    if (!input) throw std::runtime_error("cannot read entry misses: " + misses.string());
    std::vector<std::string> tokens;
    for (std::string token; input >> token;) tokens.push_back(std::move(token));
    bool changed = false;
    for (std::string& token : tokens)
    {
        if (token.find(':') != std::string::npos) continue;
        std::size_t consumed = 0;
        std::uint32_t address = 0;
        try
        {
            const unsigned long value = std::stoul(token, &consumed, 16);
            if (consumed != token.size() || value > 0xfffffffful) continue;
            address = static_cast<std::uint32_t>(value);
        }
        catch (...) { continue; }
        if (address >= window.m_base && static_cast<std::uint64_t>(address) <
            static_cast<std::uint64_t>(window.m_base) + size)
        {
            std::ostringstream replacement;
            replacement << stem << ':' << std::hex << (address - window.m_base);
            token = replacement.str();
            changed = true;
        }
    }
    if (!changed) return;
    std::ofstream output(misses, std::ios::trunc);
    for (const auto& token : tokens) output << token << '\n';
    if (!output) throw std::runtime_error("cannot rewrite entry misses: " + misses.string());
}

}

bool code_windows_exist(const std::filesystem::path& elf, const std::filesystem::path& extra)
{
    return !read_windows(elf, extra).empty();
}

void list_code_windows(const std::filesystem::path& elf, const std::filesystem::path& extra)
{
    for (const auto& window : read_windows(elf, extra))
        std::cout << std::hex << std::nouppercase << std::setfill('0') << std::setw(8) << window.m_base
                  << ' ' << window.m_size << '\n';
}

std::size_t capture_code_windows(const std::filesystem::path& elf, const std::filesystem::path& dump,
                          const std::filesystem::path& output, const std::filesystem::path& misses,
                          const std::filesystem::path& extra)
{
    const auto windows = read_windows(elf, extra);
    const auto memory = read_file(dump);
    const auto fixed = read_extra_windows(extra);
    std::size_t captured = 0;
    for (const auto& window : windows)
    {
        const auto explicit_window = std::find_if(fixed.begin(), fixed.end(), [&](const auto& item)
            { return item.m_base == window.m_base; });
        const std::uint32_t size = explicit_window == fixed.end() ?
            captured_extent(memory, window.m_base, window.m_size) : explicit_window->m_size;
        if (!size || window.m_base >= memory.size()) continue;
        const std::size_t end = std::min(memory.size(), static_cast<std::size_t>(window.m_base) + size);
        std::vector<std::uint8_t> blob(memory.begin() + window.m_base, memory.begin() + static_cast<std::ptrdiff_t>(end));
        if (blob.empty()) continue;
        const std::string stem = image_stem(window.m_base, blob);
        const bool created = save_image(output, window.m_base, blob);
        if (created)
        {
            ++captured;
            std::cout << "captured " << stem << ", " << blob.size() << " bytes\n";
        }
        else if (read_file(output / (stem + ".bin")) != blob) continue;
        rename_misses(misses, window, static_cast<std::uint32_t>(blob.size()), stem);
    }
    return captured;
}

void capture_disc_overlays(const std::filesystem::path& elf, const std::filesystem::path& disc,
                           const std::filesystem::path& output, const std::filesystem::path& extra)
{
    const auto windows = read_windows(elf, extra);
    c_disc_image image(disc);
    std::size_t found = 0;
    std::size_t saved = 0;
    for (const auto& file : image.files())
    {
        if (file.m_size < 8 || file.m_size > k_max_archive) continue;
        const auto header = image.read_range(file, 0, 8);
        if (header[0] != 'A' || header[1] != 'F' || header[2] != 'S' || header[3] != 0) continue;
        const std::uint32_t count = read_u32(header, 4);
        if (count > (file.m_size - 8) / 8) continue;
        const auto table = image.read_range(file, 8, count * 8);
        for (std::uint32_t i = 0; i < count; ++i)
        {
            const std::uint32_t offset = read_u32(table, static_cast<std::size_t>(i) * 8);
            const std::uint32_t length = read_u32(table, static_cast<std::size_t>(i) * 8 + 4);
            if (length < k_min_image || offset > file.m_size || length > file.m_size - offset) continue;
            const auto blob = image.read_range(file, offset, length);
            const auto base = overlay_base(blob, windows);
            if (!base) continue;
            ++found;
            std::vector<std::uint8_t> aligned(blob.begin(), blob.begin() + static_cast<std::ptrdiff_t>(blob.size() & ~3u));
            if (save_image(output, *base, aligned)) ++saved;
        }
    }
    std::cout << found << " overlays in disc archives, " << saved << " new window images\n";
}

std::size_t seed_overlay_functions(const std::filesystem::path& overlays,
                                   const std::filesystem::path& entries)
{
    std::set<std::string> known;
    {
        std::ifstream input(entries);
        for (std::string token; input >> token;) known.insert(std::move(token));
    }
    std::vector<std::filesystem::path> files;
    if (std::filesystem::is_directory(overlays))
    {
        for (const auto& item : std::filesystem::directory_iterator(overlays))
            if (item.is_regular_file() && item.path().extension() == ".bin") files.push_back(item.path());
    }
    std::sort(files.begin(), files.end());
    std::vector<std::string> added;
    constexpr std::size_t max_padding = 4;
    constexpr std::size_t leaf_reach = 256;
    for (const auto& file : files)
    {
        const auto blob = read_file(file);
        const auto code = words(blob);
        std::vector<std::size_t> returns;
        for (std::size_t i = 0; i < code.size(); ++i)
            if (code[i] == k_jr_ra) returns.push_back(i);
        for (std::size_t i = 0; i + 2 < code.size(); ++i)
        {
            const std::uint32_t end = code[i];
            const bool is_end = end == k_jr_ra || (end >> 16) == 0x1000 || (end >> 26) == 2 ||
                ((end & 0xfc1fffffu) == 0x00000008u);
            if (!is_end) continue;
            std::size_t at = i + 2;
            while (at < std::min(code.size(), i + 2 + max_padding) && code[at] == 0) ++at;
            if (at >= code.size()) continue;
            const std::uint32_t word = code[at];
            std::size_t return_index = 0;
            if ((word >> 16) == 0x27bd && (word & 0x8000u))
            {
                // The common framed-function prologue starts after a return or tail transfer.
            }
            else if ((end == k_jr_ra || at > i + 2) && word && word != k_jr_ra)
            {
                return_index = static_cast<std::size_t>(std::upper_bound(returns.begin(), returns.end(), at) - returns.begin());
                if (return_index >= returns.size() || returns[return_index] >= at + leaf_reach) continue;
            }
            else continue;
            std::ostringstream token;
            token << file.stem().string() << ':' << std::hex << (at * 4);
            if (known.insert(token.str()).second) added.push_back(token.str());
        }
    }
    if (!added.empty())
    {
        std::ofstream output(entries, std::ios::app);
        if (!output) throw std::runtime_error("cannot append overlay seeds to " + entries.string());
        for (const auto& token : added) output << token << '\n';
        if (!output) throw std::runtime_error("cannot append overlay seeds to " + entries.string());
    }
    return added.size();
}

std::size_t seed_pointer_entries(const std::filesystem::path& elf,
                                 const std::filesystem::path& dump,
                                 const std::filesystem::path& misses,
                                 const std::filesystem::path& windows_extra,
                                 const std::filesystem::path& pointer_extra,
                                 bool dry_run)
{
    std::vector<s_window> windows = read_windows(elf, windows_extra);
    const auto additional = read_extra_windows(pointer_extra, false);
    windows.insert(windows.end(), additional.begin(), additional.end());
    const auto memory = read_file(dump);
    std::set<std::uint32_t> found;
    const std::size_t word_count = memory.size() / 4;
    for (std::size_t i = 0; i < word_count; ++i)
    {
        const std::uint32_t pointer = read_u32(memory, i * 4);
        if (pointer & 3u) continue;
        for (const auto& window : windows)
        {
            if (pointer < window.m_base || static_cast<std::uint64_t>(pointer) >=
                static_cast<std::uint64_t>(window.m_base) + window.m_size) continue;
            const std::uint64_t target_end = static_cast<std::uint64_t>(pointer) + 4;
            if (target_end <= memory.size() && read_u32(memory, pointer) != 0) found.insert(pointer);
            break;
        }
    }
    if (found.empty()) return 0;
    if (dry_run) return found.size();
    std::ofstream output(misses, std::ios::app);
    if (!output) throw std::runtime_error("cannot append pointer seeds to " + misses.string());
    for (const std::uint32_t address : found) output << std::hex << address << '\n';
    if (!output) throw std::runtime_error("cannot append pointer seeds to " + misses.string());
    return found.size();
}

void split_code_windows(const std::filesystem::path& old_overlays,
                        const std::filesystem::path& windows_file,
                        const std::filesystem::path& entries,
                        const std::filesystem::path& new_overlays,
                        const std::filesystem::path& dump_path)
{
    const auto windows = read_extra_windows(windows_file);
    std::map<std::string, std::vector<std::uint8_t>> old_images;
    if (std::filesystem::is_directory(old_overlays))
    {
        for (const auto& item : std::filesystem::directory_iterator(old_overlays))
            if (item.is_regular_file() && item.path().extension() == ".bin")
                old_images.emplace(item.path().stem().string(), read_file(item.path()));
    }
    std::filesystem::create_directories(new_overlays);
    std::vector<std::uint8_t> dump;
    if (!dump_path.empty()) dump = read_file(dump_path);
    struct s_fresh_window
    {
        std::uint32_t m_size;
        std::string m_stem;
    };
    std::map<std::uint32_t, s_fresh_window> fresh;
    if (!dump.empty())
    {
        for (const auto& window : windows)
        {
            bool covered = false;
            for (const auto& [stem, blob] : old_images)
            {
                const auto separator = stem.find('_');
                if (separator == std::string::npos) continue;
                std::uint32_t old_base = 0;
                try { old_base = static_cast<std::uint32_t>(std::stoul(stem.substr(0, separator), nullptr, 16)); }
                catch (...) { continue; }
                if (window.m_base >= old_base && static_cast<std::uint64_t>(window.m_base) + window.m_size <=
                    static_cast<std::uint64_t>(old_base) + blob.size())
                {
                    covered = true;
                    break;
                }
            }
            if (covered || static_cast<std::uint64_t>(window.m_base) + window.m_size > dump.size()) continue;
            std::vector<std::uint8_t> piece(dump.begin() + window.m_base,
                dump.begin() + static_cast<std::ptrdiff_t>(window.m_base + window.m_size));
            const std::string stem = image_stem(window.m_base, piece);
            const auto path = new_overlays / (stem + ".bin");
            if (!std::filesystem::exists(path))
            {
                std::ofstream output(path, std::ios::binary | std::ios::trunc);
                output.write(reinterpret_cast<const char*>(piece.data()), static_cast<std::streamsize>(piece.size()));
                if (!output) throw std::runtime_error("cannot write split overlay image: " + path.string());
            }
            fresh[window.m_base] = {window.m_size, stem};
        }
    }
    struct s_slice
    {
        std::uint32_t m_base;
        std::uint32_t m_size;
        std::string m_stem;
    };
    std::map<std::string, std::vector<s_slice>> slices;
    for (const auto& [old_stem, blob] : old_images)
    {
        const auto separator = old_stem.find('_');
        if (separator == std::string::npos) continue;
        std::uint32_t old_base = 0;
        try { old_base = static_cast<std::uint32_t>(std::stoul(old_stem.substr(0, separator), nullptr, 16)); }
        catch (...) { continue; }
        for (const auto& window : windows)
        {
            if (window.m_base < old_base) continue;
            const std::uint64_t relative = static_cast<std::uint64_t>(window.m_base) - old_base;
            if (relative + window.m_size > blob.size()) continue;
            std::vector<std::uint8_t> piece(blob.begin() + static_cast<std::ptrdiff_t>(relative),
                blob.begin() + static_cast<std::ptrdiff_t>(relative + window.m_size));
            const std::string stem = image_stem(window.m_base, piece);
            save_image(new_overlays, window.m_base, piece);
            slices[old_stem].push_back({window.m_base, window.m_size, stem});
        }
    }
    std::ifstream entry_input(entries);
    if (!entry_input) throw std::runtime_error("cannot read entry list: " + entries.string());
    std::vector<std::string> output_tokens;
    std::set<std::string> seen;
    std::size_t moved = 0;
    std::size_t dropped = 0;
    for (std::string token; entry_input >> token;)
    {
        const std::size_t colon = token.rfind(':');
        if (colon == std::string::npos)
        {
            if (seen.insert(token).second) output_tokens.push_back(token);
            continue;
        }
        const std::string old_stem = token.substr(0, colon);
        const auto old = old_images.find(old_stem);
        if (old == old_images.end())
        {
            if (seen.insert(token).second) output_tokens.push_back(token);
            continue;
        }
        std::uint32_t offset = 0;
        try
        {
            const std::string_view value(token.data() + colon + 1, token.size() - colon - 1);
            std::size_t consumed = 0;
            const unsigned long parsed = std::stoul(std::string(value), &consumed, 16);
            if (consumed != value.size() || parsed > 0xfffffffful) throw std::runtime_error("bad offset");
            offset = static_cast<std::uint32_t>(parsed);
        }
        catch (...) { if (seen.insert(token).second) output_tokens.push_back(token); continue; }
        const std::size_t separator = old_stem.find('_');
        std::uint32_t old_base = 0;
        try { old_base = static_cast<std::uint32_t>(std::stoul(old_stem.substr(0, separator), nullptr, 16)); }
        catch (...) { if (seen.insert(token).second) output_tokens.push_back(token); continue; }
        const std::uint64_t address = static_cast<std::uint64_t>(old_base) + offset;
        std::string replacement;
        for (const auto& slice : slices[old_stem])
        {
            if (address >= slice.m_base && address < static_cast<std::uint64_t>(slice.m_base) + slice.m_size)
            {
                replacement = slice.m_stem + ':' + [&]
                {
                    std::ostringstream text;
                    text << std::hex << (address - slice.m_base);
                    return text.str();
                }();
                break;
            }
        }
        if (replacement.empty() && !dump.empty())
        {
            for (const auto& [base, window] : fresh)
            {
                if (address < base || address >= static_cast<std::uint64_t>(base) + window.m_size) continue;
                const std::size_t source_at = static_cast<std::size_t>(address - old_base);
                const std::size_t dump_at = static_cast<std::size_t>(address);
                const std::size_t length = std::min<std::size_t>(32, old->second.size() > source_at ? old->second.size() - source_at : 0);
                if (length && dump_at + length <= dump.size() &&
                    std::equal(old->second.begin() + static_cast<std::ptrdiff_t>(source_at),
                               old->second.begin() + static_cast<std::ptrdiff_t>(source_at + length),
                               dump.begin() + static_cast<std::ptrdiff_t>(dump_at)))
                {
                    std::ostringstream text;
                    text << window.m_stem << ':' << std::hex << (address - base);
                    replacement = text.str();
                }
                break;
            }
        }
        if (!replacement.empty())
        {
            if (seen.insert(replacement).second) output_tokens.push_back(replacement);
            ++moved;
        }
        else ++dropped;
    }
    std::ofstream entry_output(entries, std::ios::trunc);
    if (!entry_output) throw std::runtime_error("cannot rewrite entry list: " + entries.string());
    for (const auto& token : output_tokens) entry_output << token << '\n';
    if (!entry_output) throw std::runtime_error("cannot rewrite entry list: " + entries.string());
    std::size_t image_count = 0;
    for (const auto& item : std::filesystem::directory_iterator(new_overlays))
        if (item.is_regular_file() && item.path().extension() == ".bin") ++image_count;
    std::cout << image_count << " images in " << new_overlays.string() << ", " << moved
              << " tokens moved, " << dropped << " outside every window dropped\n";
}

}
