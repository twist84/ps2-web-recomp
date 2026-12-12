#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

namespace ps2ctl
{

int run_web_server(const std::filesystem::path& build, const std::filesystem::path& disc,
                   const std::filesystem::path& game, const std::string& host,
                   std::uint16_t port, const std::filesystem::path& record = {},
                   const std::function<void()>& on_ready = {});

}
