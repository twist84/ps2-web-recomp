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
    // Its place in s_patch_result::m_sections from 1 on, 0 outside any section
    std::size_t m_section = 0;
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
// Names two sections that write different values to the same place, or is empty.
std::string section_conflict(const s_patch_result& patches);
// The text of one file that stands for all of them. Lines outside any section come first.
std::string merge_pnach(const std::vector<std::filesystem::path>& files);
s_patch_result apply_patches(const std::filesystem::path& input_elf,
                   const std::filesystem::path& output_elf,
                   const std::filesystem::path& runtime_list,
                   const std::vector<std::filesystem::path>& files,
                   const std::vector<std::string>& selected_sections);

}
