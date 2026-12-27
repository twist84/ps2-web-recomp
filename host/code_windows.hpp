#pragma once

#include <filesystem>

namespace ps2ctl
{

bool code_windows_exist(const std::filesystem::path& elf,
                       const std::filesystem::path& extra = {});
void list_code_windows(const std::filesystem::path& elf,
                       const std::filesystem::path& extra = {});
std::size_t capture_code_windows(const std::filesystem::path& elf,
                          const std::filesystem::path& dump,
                          const std::filesystem::path& output,
                          const std::filesystem::path& misses = {},
                          const std::filesystem::path& extra = {});
void capture_disc_overlays(const std::filesystem::path& elf,
                           const std::filesystem::path& disc,
                           const std::filesystem::path& output,
                           const std::filesystem::path& extra = {});
std::size_t seed_overlay_functions(const std::filesystem::path& overlays,
                                   const std::filesystem::path& entries);
std::size_t seed_pointer_entries(const std::filesystem::path& elf,
                                 const std::filesystem::path& dump,
                                 const std::filesystem::path& misses,
                                 const std::filesystem::path& windows_extra = {},
                                 const std::filesystem::path& pointer_extra = {},
                                 bool dry_run = false);
void split_code_windows(const std::filesystem::path& old_overlays,
                        const std::filesystem::path& windows_file,
                        const std::filesystem::path& entries,
                        const std::filesystem::path& new_overlays,
                        const std::filesystem::path& dump = {});

}
