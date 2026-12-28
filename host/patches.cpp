#include "patches.hpp"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>

namespace ps2ctl
{
namespace
{

constexpr std::size_t k_max_elf_size = 512u << 20;
constexpr std::size_t k_max_pnach_size = 16u << 20;
constexpr std::size_t k_code_cave_padding = 16;

struct s_segment
{
    std::uint32_t m_vaddr;
    std::uint32_t m_offset;
    std::uint32_t m_file_size;
    std::uint32_t m_memory_size;
};

struct s_code_cave
{
    std::uint32_t m_address;
    std::vector<std::uint8_t> m_bytes;
};

std::string lower_ascii(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c)
    {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

std::vector<std::uint8_t> read_file(const std::filesystem::path& path, std::size_t limit)
{
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("cannot open " + path.string());
    input.seekg(0, std::ios::end);
    const std::streamoff length = input.tellg();
    if (length < 0 || static_cast<std::uint64_t>(length) > limit)
        throw std::runtime_error("file exceeds supported size: " + path.string());
    input.seekg(0, std::ios::beg);
    return {std::istreambuf_iterator<char>(input), {}};
}

std::uint16_t read_u16(const std::vector<std::uint8_t>& data, std::size_t offset)
{
    if (offset + 2 > data.size()) throw std::runtime_error("truncated ELF header");
    return static_cast<std::uint16_t>(data[offset]) |
           static_cast<std::uint16_t>(static_cast<std::uint16_t>(data[offset + 1]) << 8);
}

std::uint32_t read_u32(const std::vector<std::uint8_t>& data, std::size_t offset)
{
    if (offset + 4 > data.size()) throw std::runtime_error("truncated ELF header");
    return static_cast<std::uint32_t>(data[offset]) |
           (static_cast<std::uint32_t>(data[offset + 1]) << 8) |
           (static_cast<std::uint32_t>(data[offset + 2]) << 16) |
           (static_cast<std::uint32_t>(data[offset + 3]) << 24);
}

void write_u16(std::vector<std::uint8_t>& data, std::size_t offset, std::uint16_t value)
{
    if (offset + 2 > data.size()) throw std::runtime_error("ELF write exceeds file bounds");
    data[offset] = static_cast<std::uint8_t>(value);
    data[offset + 1] = static_cast<std::uint8_t>(value >> 8);
}

void write_u32(std::vector<std::uint8_t>& data, std::size_t offset, std::uint32_t value)
{
    if (offset + 4 > data.size()) throw std::runtime_error("ELF write exceeds file bounds");
    for (unsigned int i = 0; i < 4; ++i)
        data[offset + i] = static_cast<std::uint8_t>(value >> (i * 8));
}

std::uint64_t parse_integer(std::string_view value, int base)
{
    if (base == 16 && value.size() >= 2 && value[0] == '0' &&
        (value[1] == 'x' || value[1] == 'X')) value.remove_prefix(2);
    std::uint64_t parsed = 0;
    const auto [ptr, error] = std::from_chars(value.data(), value.data() + value.size(), parsed, base);
    if (error != std::errc{} || ptr != value.data() + value.size())
        throw std::runtime_error("invalid numeric patch field");
    return parsed;
}

std::string trim(std::string_view value)
{
    const auto begin = value.find_first_not_of(" \t\r\n");
    if (begin == std::string_view::npos) return {};
    const auto end = value.find_last_not_of(" \t\r\n");
    return std::string(value.substr(begin, end - begin + 1));
}

std::vector<std::string> split_fields(std::string_view line)
{
    std::vector<std::string> result;
    std::size_t begin = 0;
    for (;;)
    {
        const auto end = line.find(',', begin);
        result.push_back(trim(line.substr(begin, end == std::string_view::npos ? end : end - begin)));
        if (end == std::string_view::npos) break;
        begin = end + 1;
    }
    return result;
}

std::uint8_t patch_width(const std::string& type, std::uint32_t& address, const std::string& path,
                        std::size_t line, std::vector<std::string>& skipped)
{
    if (type == "byte") return 1;
    if (type == "short" || type == "beshort") return 2;
    if (type == "word" || type == "beword") return 4;
    if (type == "double" || type == "bedouble") return 8;
    if (type == "extended")
    {
        const std::uint32_t kind = address >> 28;
        if (kind < 3)
        {
            address &= 0x0fffffffu;
            return static_cast<std::uint8_t>(1u << kind);
        }
    }
    skipped.push_back(path + ":" + std::to_string(line) + " unsupported " + type + " patch");
    return 0;
}

std::vector<s_segment> load_segments(const std::vector<std::uint8_t>& elf,
                                     std::uint32_t& phoff, std::uint16_t& phentsize,
                                     std::uint16_t& phnum)
{
    if (elf.size() < 52 || elf[0] != 0x7f || elf[1] != 'E' || elf[2] != 'L' || elf[3] != 'F' ||
        elf[4] != 1 || elf[5] != 1)
        throw std::runtime_error("patch input is not a little-endian ELF32 file");
    phoff = read_u32(elf, 28);
    phentsize = read_u16(elf, 42);
    phnum = read_u16(elf, 44);
    if (phentsize < 32 || static_cast<std::uint64_t>(phoff) +
        static_cast<std::uint64_t>(phentsize) * phnum > elf.size())
        throw std::runtime_error("ELF program header table is out of bounds");
    std::vector<s_segment> segments;
    for (std::uint16_t i = 0; i < phnum; ++i)
    {
        const std::size_t offset = static_cast<std::size_t>(phoff) + static_cast<std::size_t>(i) * phentsize;
        if (read_u32(elf, offset) != 1) continue;
        segments.push_back({read_u32(elf, offset + 8), read_u32(elf, offset + 4),
                            read_u32(elf, offset + 16), read_u32(elf, offset + 20)});
    }
    return segments;
}

bool mapped_to_file(const s_patch& patch, const std::vector<s_segment>& segments,
                    std::uint32_t& file_offset)
{
    const std::uint64_t end = static_cast<std::uint64_t>(patch.m_address) + patch.m_bytes;
    for (const s_segment& segment : segments)
    {
        const std::uint64_t start = segment.m_vaddr;
        const std::uint64_t file_end = start + segment.m_file_size;
        if (patch.m_address >= start && end <= file_end)
        {
            file_offset = segment.m_offset + (patch.m_address - segment.m_vaddr);
            return true;
        }
    }
    return false;
}

bool overlaps_load_memory(const s_patch& patch, const std::vector<s_segment>& segments)
{
    const std::uint64_t first = patch.m_address;
    const std::uint64_t last = first + patch.m_bytes;
    for (const s_segment& segment : segments)
    {
        const std::uint64_t start = segment.m_vaddr;
        const std::uint64_t end = start + segment.m_memory_size;
        if (first < end && start < last) return true;
    }
    return false;
}

std::vector<s_code_cave> find_code_caves(const std::vector<s_patch>& patches,
                                        const std::vector<s_segment>& segments)
{
    std::map<std::uint32_t, std::uint8_t> bytes;
    for (const s_patch& patch : patches)
    {
        if (overlaps_load_memory(patch, segments)) continue;
        for (std::uint8_t i = 0; i < patch.m_bytes; ++i)
            bytes[patch.m_address + i] = static_cast<std::uint8_t>(patch.m_value >> (i * 8));
    }
    std::vector<s_code_cave> blocks;
    for (const auto& [address, value] : bytes)
    {
        if (blocks.empty() || static_cast<std::uint64_t>(address) >
            static_cast<std::uint64_t>(blocks.back().m_address) + blocks.back().m_bytes.size() + k_code_cave_padding)
        {
            blocks.push_back({address, {value}});
            continue;
        }
        auto& block = blocks.back();
        const std::size_t end = static_cast<std::size_t>(address - block.m_address);
        if (block.m_bytes.size() < end) block.m_bytes.resize(end, 0);
        if (block.m_bytes.size() == end) block.m_bytes.push_back(value);
        else block.m_bytes[end] = value;
    }
    for (s_code_cave& block : blocks) block.m_bytes.resize(block.m_bytes.size() + k_code_cave_padding, 0);
    return blocks;
}

void add_segments(std::vector<std::uint8_t>& elf, std::uint32_t old_phoff,
                  std::uint16_t phentsize, std::uint16_t old_phnum,
                  const std::vector<s_code_cave>& blocks)
{
    if (blocks.empty()) return;
    if (blocks.size() + old_phnum > 0xffffu)
        throw std::runtime_error("too many patch code-cave segments");
    std::vector<std::uint8_t> table(elf.begin() + old_phoff,
        elf.begin() + old_phoff + static_cast<std::size_t>(phentsize) * old_phnum);
    for (const s_code_cave& block : blocks)
    {
        while ((elf.size() & 15u) != (block.m_address & 15u)) elf.push_back(0);
        const std::uint32_t offset = static_cast<std::uint32_t>(elf.size());
        elf.insert(elf.end(), block.m_bytes.begin(), block.m_bytes.end());
        const std::size_t record = table.size();
        table.resize(record + phentsize, 0);
        write_u32(table, record, 1);
        write_u32(table, record + 4, offset);
        write_u32(table, record + 8, block.m_address);
        write_u32(table, record + 12, block.m_address);
        write_u32(table, record + 16, static_cast<std::uint32_t>(block.m_bytes.size()));
        write_u32(table, record + 20, static_cast<std::uint32_t>(block.m_bytes.size()));
        write_u32(table, record + 24, 7);
        write_u32(table, record + 28, 16);
    }
    while ((elf.size() & 3u) != 0) elf.push_back(0);
    if (elf.size() > 0xffffffffu) throw std::runtime_error("patched ELF exceeds ELF32 file limits");
    write_u32(elf, 28, static_cast<std::uint32_t>(elf.size()));
    write_u16(elf, 44, static_cast<std::uint16_t>(old_phnum + blocks.size()));
    elf.insert(elf.end(), table.begin(), table.end());
}

}

std::uint32_t pnach_crc(const std::filesystem::path& path)
{
    const auto elf = read_file(path, k_max_elf_size);
    std::uint32_t result = 0;
    for (std::size_t offset = 0; offset + 4 <= elf.size(); offset += 4)
        result ^= static_cast<std::uint32_t>(elf[offset]) |
                  (static_cast<std::uint32_t>(elf[offset + 1]) << 8) |
                  (static_cast<std::uint32_t>(elf[offset + 2]) << 16) |
                  (static_cast<std::uint32_t>(elf[offset + 3]) << 24);
    return result;
}

// Gives each line with its number, as it is in the file.
template <typename F>
static void each_line(const std::filesystem::path& path, F&& take)
{
    const auto contents = read_file(path, k_max_pnach_size);
    std::string text(contents.begin(), contents.end());
    if (text.starts_with("\xef\xbb\xbf")) text.erase(0, 3);
    std::size_t begin = 0;
    std::size_t number = 0;
    while (begin <= text.size())
    {
        const auto end = text.find_first_of("\r\n", begin);
        take(std::string_view(text).substr(begin, end == std::string::npos ? end : end - begin), ++number);
        if (end == std::string::npos) break;
        begin = end + 1;
        if (text[end] == '\r' && begin < text.size() && text[begin] == '\n') ++begin;
    }
}

static std::string without_comment(std::string_view line) { return trim(line.substr(0, line.find("//"))); }

static bool is_section(const std::string& line) { return line.size() >= 2 && line.front() == '[' && line.back() == ']'; }

static std::string section_name(const std::string& line) { return trim(std::string_view(line).substr(1, line.size() - 2)); }

std::string merge_pnach(const std::vector<std::filesystem::path>& files)
{
    std::string outside, inside;
    for (const auto& path : files)
    {
        bool in_section = false;
        each_line(path, [&](std::string_view raw, std::size_t)
        {
            const auto line = without_comment(raw);
            if (is_section(line)) in_section = !section_name(line).empty();
            if (is_section(line) && !in_section) return;
            (in_section ? inside : outside).append(raw).push_back('\n');
        });
    }
    if (outside.size() + inside.size() > k_max_pnach_size) throw std::runtime_error("the PNACH files are too large together");
    return outside + inside;
}

std::string section_conflict(const s_patch_result& patches)
{
    struct s_write { std::uint8_t m_value; std::size_t m_section; };
    std::map<std::uint32_t, s_write> writes;
    for (const auto& patch : patches.m_patches)
    {
        // What a section changes of the lines outside is meant that way.
        if (!patch.m_section) continue;
        for (unsigned i = 0; i < patch.m_bytes; ++i)
        {
            const auto byte = static_cast<std::uint8_t>(patch.m_value >> (8 * i));
            const auto [it, inserted] = writes.emplace(patch.m_address + i, s_write{byte, patch.m_section});
            if (inserted || it->second.m_value == byte) continue;
            if (it->second.m_section != patch.m_section)
            {
                return "[" + patches.m_sections[it->second.m_section - 1] + "] and [" + patches.m_sections[patch.m_section - 1] +
                    "] change the same place in the game. Choose only one of them.";
            }
            it->second.m_value = byte;
        }
    }
    return {};
}

s_patch_result read_pnach(const std::vector<std::filesystem::path>& files,
                          const std::vector<std::string>& selected_sections)
{
    const std::set<std::string> wanted(selected_sections.begin(), selected_sections.end());
    s_patch_result result{};
    std::set<std::string> found_sections;
    for (const auto& path : files)
    {
        std::string section;
        std::size_t place_of_section = 0;
        each_line(path, [&](std::string_view raw, std::size_t number)
        {
            const std::string line = without_comment(raw);
            if (is_section(line))
            {
                section = section_name(line);
                if (!section.empty() && std::find(result.m_sections.begin(), result.m_sections.end(), section) == result.m_sections.end())
                {
                    result.m_sections.push_back(section);
                }
                place_of_section = section.empty() ? 0 : static_cast<std::size_t>(
                    std::find(result.m_sections.begin(), result.m_sections.end(), section) - result.m_sections.begin()) + 1;
                if (wanted.contains(section)) found_sections.insert(section);
            }
            else if (section.empty() || wanted.contains(section))
            {
                if (lower_ascii(line).starts_with("gsaspectratio="))
                {
                    const auto aspect = trim(line.substr(14));
                    if (aspect == "4:3" || aspect == "16:9" || aspect == "21:9" || aspect == "32:9")
                    {
                        if (!result.m_aspect.empty() && result.m_aspect != aspect)
                            throw std::runtime_error("select only one display aspect ratio");
                        result.m_aspect = aspect;
                    }
                }
                if (line.size() >= 6 && lower_ascii(line.substr(0, 6)) == "patch=")
                {
                    const auto fields = split_fields(std::string_view(line).substr(6));
                    if (fields.size() != 5)
                    {
                        result.m_skipped.push_back(path.string() + ":" + std::to_string(number) + " malformed");
                    }
                    else if (lower_ascii(fields[1]) != "ee")
                    {
                        result.m_skipped.push_back(path.string() + ":" + std::to_string(number) + " " + fields[1] + " patch");
                    }
                    else
                    {
                        try
                        {
                            const auto place = parse_integer(fields[0], 10);
                            std::uint64_t raw_address = parse_integer(fields[2], 16);
                            std::uint64_t value = parse_integer(fields[4], 16);
                            if (place > 2 || raw_address > 0xffffffffu)
                                throw std::runtime_error("out-of-range patch field");
                            std::uint32_t address = static_cast<std::uint32_t>(raw_address);
                            const std::string type = lower_ascii(fields[3]);
                            const std::uint8_t width = patch_width(type, address, path.string(), number, result.m_skipped);
                            if (width)
                            {
                                if (type == "beshort" || type == "beword" || type == "bedouble")
                                {
                                    std::uint64_t swapped = 0;
                                    for (std::uint8_t i = 0; i < width; ++i)
                                        swapped = (swapped << 8) | ((value >> (i * 8)) & 0xffu);
                                    value = swapped;
                                }
                                const std::uint64_t mask = width == 8 ? UINT64_MAX : ((1ull << (width * 8)) - 1);
                                result.m_patches.push_back({static_cast<std::uint8_t>(place), width,
                                    address & 0x1fffffffu, value & mask, place_of_section});
                            }
                        }
                        catch (const std::exception&)
                        {
                            result.m_skipped.push_back(path.string() + ":" + std::to_string(number) + " malformed");
                        }
                    }
                }
            }
        });
    }
    result.m_selected_sections = found_sections.size();
    return result;
}

s_patch_result apply_patches(const std::filesystem::path& input_elf,
                   const std::filesystem::path& output_elf,
                   const std::filesystem::path& runtime_list,
                   const std::vector<std::filesystem::path>& files,
                   const std::vector<std::string>& selected_sections)
{
    std::vector<std::uint8_t> elf = read_file(input_elf, k_max_elf_size);
    auto parsed = read_pnach(files, selected_sections);
    for (const auto& name : selected_sections)
    {
        if (std::find(parsed.m_sections.begin(), parsed.m_sections.end(), name) == parsed.m_sections.end())
            throw std::runtime_error("unknown PNACH section: " + name);
    }
    if (parsed.m_patches.empty())
    {
        for (const auto& name : parsed.m_sections) std::cout << "  [" << name << "]\n";
        for (const auto& skipped : parsed.m_skipped) std::cout << "Skipped " << skipped << '\n';
        throw std::runtime_error("no supported writes selected. Select a PNACH section first.");
    }
    // Before either output is opened.
    if (const auto conflict = section_conflict(parsed); !conflict.empty()) throw std::runtime_error(conflict);
    std::uint32_t phoff = 0;
    std::uint16_t phentsize = 0, phnum = 0;
    const auto segments = load_segments(elf, phoff, phentsize, phnum);
    std::size_t in_file = 0;
    for (const s_patch& patch : parsed.m_patches)
    {
        std::uint32_t offset = 0;
        if (!mapped_to_file(patch, segments, offset)) continue;
        if (static_cast<std::uint64_t>(offset) + patch.m_bytes > elf.size())
            throw std::runtime_error("patch file offset exceeds ELF bounds");
        for (std::uint8_t i = 0; i < patch.m_bytes; ++i)
            elf[offset + i] = static_cast<std::uint8_t>(patch.m_value >> (i * 8));
        ++in_file;
    }
    const auto blocks = find_code_caves(parsed.m_patches, segments);
    add_segments(elf, phoff, phentsize, phnum, blocks);
    std::filesystem::create_directories(output_elf.parent_path());
    std::ofstream output(output_elf, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(elf.data()), static_cast<std::streamsize>(elf.size()));
    if (!output) throw std::runtime_error("cannot write patched ELF");
    std::ofstream runtime(runtime_list, std::ios::trunc);
    if (!runtime) throw std::runtime_error("cannot write runtime patch list");
    for (const s_patch& patch : parsed.m_patches)
        runtime << static_cast<unsigned>(patch.m_place) << ' ' << std::hex << std::uppercase
                << patch.m_address << std::dec << ' ' << static_cast<unsigned>(patch.m_bytes) << ' '
                << std::hex << std::uppercase << patch.m_value << std::dec << '\n';
    if (!runtime) throw std::runtime_error("cannot write runtime patch list");
    std::cout << parsed.m_patches.size() << " patches, " << in_file << " in the executable, "
              << blocks.size() << " external code-cave segments\n";
    for (const auto& name : parsed.m_sections)
    {
        const bool used = std::find(selected_sections.begin(), selected_sections.end(), name) != selected_sections.end();
        std::cout << (used ? "Applied [" : "Left out [") << name << "]\n";
    }
    if (!parsed.m_aspect.empty()) std::cout << "Meant for a " << parsed.m_aspect << " screen\n";
    for (const std::string& skipped : parsed.m_skipped) std::cout << "Skipped " << skipped << '\n';
    return parsed;
}

}
