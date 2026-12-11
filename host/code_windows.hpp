#pragma once

#include <filesystem>

namespace ps2ctl
{

void list_code_windows(const std::filesystem::path& elf,
                       const std::filesystem::path& extra = {});
void capture_code_windows(const std::filesystem::path& elf,
                          const std::filesystem::path& dump,
                          const std::filesystem::path& output,
                          const std::filesystem::path& misses = {},
                          const std::filesystem::path& extra = {});
void capture_disc_overlays(const std::filesystem::path& elf,
                           const std::filesystem::path& disc,
                           const std::filesystem::path& output,
                           const std::filesystem::path& extra = {});

}
