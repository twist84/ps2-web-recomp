#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace ps2ctl
{

struct s_patch
{
    std::uint8_t m_place;
    std::uint8_t m_bytes;
    std::uint32_t m_address;
    std::uint64_t m_value;
};

struct s_patch_result
{
    std::vector<s_patch> m_patches;
    std::vector<std::string> m_skipped;
    std::size_t m_selected_sections{};
    std::vector<std::string> m_sections;
    std::string m_aspect;
};

std::uint32_t pnach_crc(const std::filesystem::path& elf);
s_patch_result read_pnach(const std::vector<std::filesystem::path>& files,
                          const std::vector<std::string>& selected_sections);
s_patch_result apply_patches(const std::filesystem::path& input_elf,
                   const std::filesystem::path& output_elf,
                   const std::filesystem::path& runtime_list,
                   const std::vector<std::filesystem::path>& files,
                   const std::vector<std::string>& selected_sections);

}
