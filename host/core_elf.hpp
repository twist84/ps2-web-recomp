#pragma once

#include <cstdint>
#include <filesystem>

namespace ps2ctl
{

void convert_core_to_elf(const std::filesystem::path& core,
                         const std::filesystem::path& elf);
void convert_dump_to_elf(const std::filesystem::path& dump,
                         std::uint32_t start, std::uint32_t end,
                         std::uint32_t entry, const std::filesystem::path& elf);

}
