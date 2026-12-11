#pragma once

#include <filesystem>

namespace ps2ctl
{

void convert_core_to_elf(const std::filesystem::path& core,
                         const std::filesystem::path& elf);

}
