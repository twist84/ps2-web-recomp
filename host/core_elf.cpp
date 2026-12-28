#include "core_elf.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

#ifdef PS2CTL_HAS_ZLIB
#include <zlib.h>
#endif

namespace ps2ctl
{
namespace
{

struct s_core_segment
{
    std::uint32_t m_address;
    std::vector<std::uint8_t> m_data;
};

std::vector<std::uint8_t> read_file(const std::filesystem::path& path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("cannot open CORE image: " + path.string());
    input.seekg(0, std::ios::end);
    const std::streamoff size = input.tellg();
    if (size < 6 || static_cast<std::uint64_t>(size) > (512ull << 20))
        throw std::runtime_error("CORE image has an invalid size");
    input.seekg(0, std::ios::beg);
    return {std::istreambuf_iterator<char>(input), {}};
}

std::uint16_t read_u16(const std::vector<std::uint8_t>& data, std::size_t offset)
{
    if (offset + 2 > data.size()) throw std::runtime_error("truncated CORE section table");
    return static_cast<std::uint16_t>(data[offset]) |
           static_cast<std::uint16_t>(static_cast<std::uint16_t>(data[offset + 1]) << 8);
}

std::uint32_t read_u32(const std::vector<std::uint8_t>& data, std::size_t offset)
{
    if (offset + 4 > data.size()) throw std::runtime_error("truncated CORE section table");
    return static_cast<std::uint32_t>(data[offset]) |
           (static_cast<std::uint32_t>(data[offset + 1]) << 8) |
           (static_cast<std::uint32_t>(data[offset + 2]) << 16) |
           (static_cast<std::uint32_t>(data[offset + 3]) << 24);
}

std::vector<std::uint8_t> unpack_core(const std::vector<std::uint8_t>& source)
{
#ifndef PS2CTL_HAS_ZLIB
    (void)source;
    throw std::runtime_error("this build has no zlib support for GT3/GT4 CORE images");
#else
    const std::uint32_t expected = read_u32(source, 2);
    if (expected == 0 || expected > (512u << 20)) throw std::runtime_error("CORE image declares an invalid output size");
    std::vector<std::uint8_t> result(expected);
    z_stream stream{};
    stream.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(source.data() + 6));
    stream.avail_in = static_cast<uInt>(source.size() - 6);
    stream.next_out = reinterpret_cast<Bytef*>(result.data());
    stream.avail_out = static_cast<uInt>(result.size());
    if (inflateInit2(&stream, -MAX_WBITS) != Z_OK) throw std::runtime_error("cannot initialize CORE decompressor");
    const int status = inflate(&stream, Z_FINISH);
    const std::uint64_t produced = stream.total_out;
    inflateEnd(&stream);
    if (status != Z_STREAM_END || produced != expected)
        throw std::runtime_error("CORE decompression size does not match its header");
    return result;
#endif
}

std::vector<s_core_segment> read_sections(const std::vector<std::uint8_t>& image,
                                          std::uint32_t& entry)
{
    std::size_t offset = 0;
    for (unsigned int i = 0; i < 2; ++i)
    {
        const std::uint16_t length = read_u16(image, offset);
        if (offset + 2ull + length > image.size()) throw std::runtime_error("CORE header exceeds decompressed data");
        offset += 2u + length;
    }
    if (offset + 8 > image.size()) throw std::runtime_error("CORE section table is truncated");
    const std::int32_t count = static_cast<std::int32_t>(read_u32(image, offset));
    entry = read_u32(image, offset + 4);
    offset += 8;
    if (count <= 0 || count > 4096) throw std::runtime_error("CORE has an invalid section count");
    std::vector<s_core_segment> segments;
    segments.reserve(static_cast<std::size_t>(count));
    for (std::int32_t i = 0; i < count; ++i)
    {
        const std::uint32_t address = read_u32(image, offset);
        const std::uint32_t size = read_u32(image, offset + 4);
        offset += 8;
        if (offset + size > image.size()) throw std::runtime_error("CORE section exceeds decompressed data");
        segments.push_back({address, {image.begin() + offset, image.begin() + offset + size}});
        offset += size;
    }
    if (offset != image.size()) throw std::runtime_error("CORE section table has trailing data");
    std::sort(segments.begin(), segments.end(), [](const auto& left, const auto& right)
    {
        if (left.m_address != right.m_address) return left.m_address < right.m_address;
        return left.m_data.size() > right.m_data.size();
    });
    std::vector<s_core_segment> merged;
    for (s_core_segment& segment : segments)
    {
        if (merged.empty())
        {
            merged.push_back(std::move(segment));
            continue;
        }
        s_core_segment& previous = merged.back();
        const std::uint64_t previous_end = static_cast<std::uint64_t>(previous.m_address) + previous.m_data.size();
        if (segment.m_address >= previous_end)
        {
            merged.push_back(std::move(segment));
            continue;
        }
        const std::size_t overlap = static_cast<std::size_t>(previous_end - segment.m_address);
        const std::size_t compare = std::min(overlap, segment.m_data.size());
        const std::size_t previous_offset = segment.m_address - previous.m_address;
        if (!std::equal(segment.m_data.begin(), segment.m_data.begin() + compare,
                        previous.m_data.begin() + previous_offset))
            throw std::runtime_error("CORE sections overlap with different bytes");
        if (segment.m_data.size() > overlap)
            previous.m_data.insert(previous.m_data.end(), segment.m_data.begin() + overlap, segment.m_data.end());
    }
    return merged;
}

void write_u16(std::vector<std::uint8_t>& output, std::size_t offset, std::uint16_t value)
{
    output[offset] = static_cast<std::uint8_t>(value);
    output[offset + 1] = static_cast<std::uint8_t>(value >> 8);
}

void write_u32(std::vector<std::uint8_t>& output, std::size_t offset, std::uint32_t value)
{
    for (unsigned int i = 0; i < 4; ++i)
        output[offset + i] = static_cast<std::uint8_t>(value >> (i * 8));
}

std::vector<std::uint8_t> make_elf(std::uint32_t entry, const std::vector<s_core_segment>& segments)
{
    if (segments.empty() || segments.size() > 0xffffu) throw std::runtime_error("CORE has no usable sections");
    constexpr std::size_t elf_header_size = 52;
    constexpr std::size_t program_header_size = 32;
    const std::size_t headers_end = elf_header_size + program_header_size * segments.size();
    std::size_t offset = (headers_end + 0xfffu) & ~static_cast<std::size_t>(0xfffu);
    std::vector<std::uint8_t> output(offset, 0);
    const std::array<std::uint8_t, 16> ident{0x7f, 'E', 'L', 'F', 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    std::copy(ident.begin(), ident.end(), output.begin());
    write_u16(output, 16, 2);
    write_u16(output, 18, 8);
    write_u32(output, 20, 1);
    write_u32(output, 24, entry);
    write_u32(output, 28, elf_header_size);
    write_u32(output, 36, 0x20924001u);
    write_u16(output, 40, elf_header_size);
    write_u16(output, 42, program_header_size);
    write_u16(output, 44, static_cast<std::uint16_t>(segments.size()));
    write_u16(output, 46, 40);
    for (std::size_t i = 0; i < segments.size(); ++i)
    {
        const s_core_segment& segment = segments[i];
        const std::size_t padding = (128u - (offset & 127u)) & 127u;
        output.resize(output.size() + padding, 0);
        offset += padding;
        const std::uint32_t file_offset = static_cast<std::uint32_t>(offset);
        if (segment.m_data.size() > 0xffffffffu || offset + segment.m_data.size() > 0xffffffffu)
            throw std::runtime_error("CORE output exceeds ELF32 limits");
        output.insert(output.end(), segment.m_data.begin(), segment.m_data.end());
        const std::size_t header = elf_header_size + i * program_header_size;
        write_u32(output, header, 1);
        write_u32(output, header + 4, file_offset);
        write_u32(output, header + 8, segment.m_address);
        write_u32(output, header + 12, segment.m_address);
        write_u32(output, header + 16, static_cast<std::uint32_t>(segment.m_data.size()));
        write_u32(output, header + 20, static_cast<std::uint32_t>(segment.m_data.size()));
        write_u32(output, header + 24, 7);
        write_u32(output, header + 28, 0x80);
        offset += segment.m_data.size();
    }
    return output;
}

}

void convert_core_to_elf(const std::filesystem::path& core,
                         const std::filesystem::path& elf)
{
    const auto compressed = read_file(core);
    const auto image = unpack_core(compressed);
    std::uint32_t entry = 0;
    const auto segments = read_sections(image, entry);
    auto output = make_elf(entry, segments);
    std::filesystem::create_directories(elf.parent_path());
    std::ofstream file(elf, std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char*>(output.data()), static_cast<std::streamsize>(output.size()));
    if (!file) throw std::runtime_error("cannot write converted CORE ELF");
    const auto address = [](std::uint64_t value)
    {
        std::ostringstream text;
        text << "0x" << std::hex << std::setfill('0') << std::setw(8) << value;
        return text.str();
    };
    for (const auto& segment : segments)
        std::cout << address(segment.m_address) << '-' << address(segment.m_address + std::uint64_t{segment.m_data.size()}) << '\n';
    std::cout << "entry " << address(entry) << " -> " << elf.string() << '\n';
}

void convert_dump_to_elf(const std::filesystem::path& dump,
                         std::uint32_t start, std::uint32_t end,
                         std::uint32_t entry, const std::filesystem::path& elf)
{
    if (start >= end || entry < start || entry >= end)
        throw std::runtime_error("entry must lie inside a non-empty dump range");
    const auto image = read_file(dump);
    if (end > image.size()) throw std::runtime_error("dump range exceeds the RAM image");
    s_core_segment segment{start, {image.begin() + start, image.begin() + end}};
    const auto output = make_elf(entry, {segment});
    std::filesystem::create_directories(elf.parent_path());
    std::ofstream file(elf, std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char*>(output.data()), static_cast<std::streamsize>(output.size()));
    if (!file) throw std::runtime_error("cannot write dump ELF");
}

}
