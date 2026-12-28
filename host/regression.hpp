#pragma once

#include <filesystem>
#include <string>

namespace ps2ctl
{

std::string sha256_file(const std::filesystem::path& file);

}
