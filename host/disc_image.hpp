#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace ps2ctl
{

struct s_disc_file
{
    std::string m_path;
    std::uint32_t m_layer;
    std::uint64_t m_offset;
    std::uint32_t m_size;
};

struct s_disc_layer
{
    std::string m_volume;
    std::uint32_t m_base;
    std::uint32_t m_sectors;
};

class c_disc_image
{
public:
    explicit c_disc_image(const std::filesystem::path& path);

    std::vector<s_disc_file> files();
    std::vector<s_disc_layer> layers() const;
    std::optional<s_disc_file> find(std::string path);
    void extract(const s_disc_file& entry, const std::filesystem::path& destination);
    std::vector<std::uint8_t> read_range(const s_disc_file& entry, std::uint32_t offset,
                                         std::uint32_t size);

private:
    struct s_layer
    {
        std::uint32_t m_base;
        std::uint32_t m_sectors;
        std::uint32_t m_root_sector;
        std::uint32_t m_root_size;
        std::string m_volume;
    };

    std::vector<std::uint8_t> read(std::uint64_t offset, std::size_t size);
    void walk(const s_layer& layer, std::uint32_t sector, std::uint32_t size,
              const std::string& prefix, std::vector<s_disc_file>& entries,
              std::vector<std::uint32_t>& visited);

    std::filesystem::path m_path;
    std::ifstream m_stream;
    std::uint64_t m_size;
    std::vector<s_layer> m_layers;
};

// True for an image of 2048-byte sectors, which needs no conversion.
bool is_plain_image(const std::filesystem::path& path);
// progress gets the percentage copied, whenever that changes.
void make_iso(const std::filesystem::path& source, const std::filesystem::path& destination,
              const std::function<void(int)>& progress = {});

}
