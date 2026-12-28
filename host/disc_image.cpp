#include "disc_image.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <iostream>
#include <stdexcept>
#include <system_error>

namespace ps2ctl
{
namespace
{

constexpr std::uint64_t k_sector_size = 2048;
constexpr std::uint64_t k_raw_sector_size = 2352;
constexpr std::array<std::uint8_t, 12> k_sync = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff,
                                                  0xff, 0xff, 0xff, 0xff, 0xff, 0x00};

std::uint32_t read_u32_le(const std::uint8_t* data)
{
    return static_cast<std::uint32_t>(data[0]) |
           (static_cast<std::uint32_t>(data[1]) << 8) |
           (static_cast<std::uint32_t>(data[2]) << 16) |
           (static_cast<std::uint32_t>(data[3]) << 24);
}

std::string ascii_upper(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c)
    {
        return static_cast<char>(std::toupper(c));
    });
    return value;
}

std::string iso_name(const std::uint8_t* record, std::size_t length)
{
    if (length < 34) return {};
    const std::size_t name_length = record[32];
    if (33 + name_length > length) return {};
    if (name_length == 1 && (record[33] == 0 || record[33] == 1)) return {};
    std::string name(reinterpret_cast<const char*>(record + 33), name_length);
    const auto version = name.find(';');
    if (version != std::string::npos) name.resize(version);
    return name;
}

}

c_disc_image::c_disc_image(const std::filesystem::path& path)
    : m_path(path), m_stream(path, std::ios::binary), m_size(0)
{
    if (!m_stream) throw std::runtime_error("cannot open disc image: " + path.string());
    m_stream.seekg(0, std::ios::end);
    const std::streamoff length = m_stream.tellg();
    if (length < 0) throw std::runtime_error("cannot determine disc image size");
    m_size = static_cast<std::uint64_t>(length);

    const auto read_pvd = [&](std::uint64_t sector, std::uint32_t base) -> std::optional<s_layer>
    {
        const auto block = read(sector * k_sector_size, k_sector_size);
        if (block.size() != k_sector_size || block[0] != 1 ||
            std::string(reinterpret_cast<const char*>(block.data() + 1), 5) != "CD001")
        {
            return std::nullopt;
        }
        const std::uint32_t sectors = read_u32_le(block.data() + 80);
        const std::uint8_t* root = block.data() + 156;
        if (root[0] < 34 || root[0] > static_cast<std::size_t>(block.data() + block.size() - root))
        {
            throw std::runtime_error("invalid ISO9660 root directory record");
        }
        std::string volume(reinterpret_cast<const char*>(block.data() + 40), 32);
        while (!volume.empty() && (volume.back() == ' ' || volume.back() == '\0')) volume.pop_back();
        return s_layer{base, sectors, read_u32_le(root + 2), read_u32_le(root + 10), volume};
    };

    auto first = read_pvd(16, 0);
    if (!first) throw std::runtime_error("not an ISO9660 image: missing primary volume descriptor");
    m_layers.push_back(*first);
    const std::uint64_t end = std::min<std::uint64_t>(first->m_sectors, m_size / k_sector_size);
    for (std::uint64_t sector = end; sector < std::min(end + 64, m_size / k_sector_size); ++sector)
    {
        const auto second = read_pvd(sector, static_cast<std::uint32_t>(sector - 16));
        if (second)
        {
            m_layers.push_back(*second);
            break;
        }
    }
}

std::vector<std::uint8_t> c_disc_image::read(std::uint64_t offset, std::size_t size)
{
    if (offset > m_size || size > m_size - offset)
        throw std::runtime_error("disc image read exceeds file bounds");
    std::vector<std::uint8_t> bytes(size);
    m_stream.clear();
    m_stream.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!m_stream || !m_stream.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size)))
        throw std::runtime_error("disc image read failed");
    return bytes;
}

void c_disc_image::walk(const s_layer& layer, std::uint32_t sector, std::uint32_t size,
                        const std::string& prefix, std::vector<s_disc_file>& entries,
                        std::vector<std::uint32_t>& visited)
{
    if (std::find(visited.begin(), visited.end(), sector) != visited.end()) return;
    visited.push_back(sector);
    const std::uint64_t absolute = (static_cast<std::uint64_t>(layer.m_base) + sector) * k_sector_size;
    const std::size_t rounded = (static_cast<std::size_t>(size) + k_sector_size - 1) / k_sector_size * k_sector_size;
    const auto data = read(absolute, rounded);
    std::size_t offset = 0;
    while (offset < size)
    {
        const std::uint8_t record_length = data[offset];
        if (record_length == 0)
        {
            offset = (offset / k_sector_size + 1) * k_sector_size;
            continue;
        }
        if (record_length < 34 || record_length > size - offset)
            throw std::runtime_error("invalid ISO9660 directory record");
        const std::uint8_t* record = data.data() + offset;
        offset += record_length;
        const std::string name = iso_name(record, record_length);
        if (name.empty()) continue;
        const std::uint32_t child_sector = read_u32_le(record + 2);
        const std::uint32_t child_size = read_u32_le(record + 10);
        const std::string path = prefix.empty() ? name : prefix + "/" + name;
        if ((record[25] & 2) != 0)
            walk(layer, child_sector, child_size, path, entries, visited);
        else
            entries.push_back({path, static_cast<std::uint32_t>(&layer - m_layers.data()),
                               (static_cast<std::uint64_t>(layer.m_base) + child_sector) * k_sector_size,
                               child_size});
    }
}

std::vector<s_disc_file> c_disc_image::files()
{
    std::vector<s_disc_file> entries;
    for (const s_layer& layer : m_layers)
    {
        std::vector<std::uint32_t> visited;
        walk(layer, layer.m_root_sector, layer.m_root_size, {}, entries, visited);
    }
    return entries;
}

std::vector<s_disc_layer> c_disc_image::layers() const
{
    std::vector<s_disc_layer> result;
    result.reserve(m_layers.size());
    for (const s_layer& layer : m_layers)
        result.push_back({layer.m_volume, layer.m_base, layer.m_sectors});
    return result;
}

std::optional<s_disc_file> c_disc_image::find(std::string path)
{
    std::replace(path.begin(), path.end(), '\\', '/');
    while (!path.empty() && path.front() == '/') path.erase(path.begin());
    const std::string wanted = ascii_upper(path);
    for (const s_disc_file& entry : files())
        if (ascii_upper(entry.m_path) == wanted) return entry;
    return std::nullopt;
}

void c_disc_image::extract(const s_disc_file& entry, const std::filesystem::path& destination)
{
    std::filesystem::create_directories(destination.parent_path());
    std::ofstream output(destination, std::ios::binary | std::ios::trunc);
    if (!output) throw std::runtime_error("cannot create extracted file: " + destination.string());
    m_stream.clear();
    m_stream.seekg(static_cast<std::streamoff>(entry.m_offset), std::ios::beg);
    std::vector<char> buffer(1u << 20);
    std::uint32_t remaining = entry.m_size;
    while (remaining)
    {
        const std::size_t amount = std::min<std::size_t>(remaining, buffer.size());
        if (!m_stream.read(buffer.data(), static_cast<std::streamsize>(amount)))
            throw std::runtime_error("disc extraction read failed: " + entry.m_path);
        output.write(buffer.data(), static_cast<std::streamsize>(amount));
        if (!output) throw std::runtime_error("disc extraction write failed: " + entry.m_path);
        remaining -= static_cast<std::uint32_t>(amount);
    }
}

std::vector<std::uint8_t> c_disc_image::read_range(const s_disc_file& entry,
                                                   std::uint32_t offset,
                                                   std::uint32_t size)
{
    if (offset > entry.m_size || size > entry.m_size - offset)
        throw std::runtime_error("disc subfile range exceeds file bounds: " + entry.m_path);
    return read(entry.m_offset + offset, size);
}

bool is_plain_image(const std::filesystem::path& path)
{
    std::ifstream input(path, std::ios::binary);
    std::array<std::uint8_t, k_sync.size()> start{};
    input.read(reinterpret_cast<char*>(start.data()), start.size());
    return input && start != k_sync;
}

void make_iso(const std::filesystem::path& source, const std::filesystem::path& destination,
              const std::function<void(int)>& progress)
{
    std::filesystem::path data_path = source;
    if (ascii_upper(source.extension().string()) == ".CUE")
    {
        std::ifstream cue(source);
        std::string line;
        bool found = false;
        while (std::getline(cue, line))
        {
            line.erase(0, std::min(line.find_first_not_of(" \t"), line.size()));
            if (ascii_upper(line.substr(0, std::min<std::size_t>(4, line.size()))) != "FILE") continue;
            const auto first = line.find('"');
            const auto second = first == std::string::npos ? first : line.find('"', first + 1);
            std::string filename;
            if (first != std::string::npos && second != std::string::npos)
                filename = line.substr(first + 1, second - first - 1);
            else
            {
                const auto begin = line.find_first_not_of(" \t", 4);
                const auto end = line.find_first_of(" \t", begin);
                if (begin != std::string::npos) filename = line.substr(begin, end - begin);
            }
            if (!filename.empty())
            {
                data_path = source.parent_path() / filename;
                found = true;
                break;
            }
        }
        if (!found) throw std::runtime_error("cue sheet names no data file");
    }

    // Opening the destination empties it, so never let it be the source.
    std::error_code same;
    if (std::filesystem::equivalent(data_path, destination, same))
        throw std::runtime_error("the disc image and the ISO to write are the same file");
    std::ifstream input(data_path, std::ios::binary);
    if (!input) throw std::runtime_error("cannot open disc data: " + data_path.string());
    std::array<std::uint8_t, k_raw_sector_size> first{};
    input.read(reinterpret_cast<char*>(first.data()), first.size());
    const std::streamsize first_size = input.gcount();
    input.clear();
    input.seekg(0, std::ios::beg);
    std::filesystem::create_directories(destination.parent_path());
    std::ofstream output(destination, std::ios::binary | std::ios::trunc);
    if (!output) throw std::runtime_error("cannot create ISO: " + destination.string());

    const bool raw = first_size == static_cast<std::streamsize>(first.size()) &&
        std::equal(k_sync.begin(), k_sync.end(), first.begin());
    const auto length = std::filesystem::file_size(data_path);
    int shown = -1;
    const auto report = [&](std::uint64_t copied)
    {
        const int percent = length ? static_cast<int>(copied * 100 / length) : 100;
        if (progress && percent != shown) progress(shown = percent);
    };
    if (!raw)
    {
        std::vector<char> buffer(1u << 20);
        std::uint64_t copied = 0;
        while (input)
        {
            input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
            output.write(buffer.data(), input.gcount());
            if (!output) throw std::runtime_error("disc image copy failed");
            report(copied += static_cast<std::uint64_t>(input.gcount()));
        }
        if (!input.eof() || copied != length) throw std::runtime_error("disc image copy failed");
        return;
    }
    if (length % k_raw_sector_size != 0)
        std::cerr << "Leaving out the partial final sector of " << data_path.string() << ".\n";
    const std::size_t data_offset = first[15] == 1 ? 16 : 24;
    std::array<char, k_raw_sector_size> sector{};
    std::uint64_t copied = 0;
    while (input.read(sector.data(), sector.size()))
    {
        copied += k_raw_sector_size;
        output.write(sector.data() + data_offset, k_sector_size);
        if (!output) throw std::runtime_error("raw disc conversion write failed");
        report(copied);
    }
    if (!input.eof()) throw std::runtime_error("raw disc conversion read failed");
}

}
