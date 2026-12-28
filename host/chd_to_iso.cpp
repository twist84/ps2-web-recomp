// Unpacks a CHD disc image into an ISO of 2048-byte sectors. ps2ctl builds and runs this.

#include <libchdr/chd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

namespace
{

constexpr std::size_t k_sector = 2048;

struct s_close
{
    void operator()(std::FILE* file) const { std::fclose(file); }
    void operator()(chd_file* image) const { chd_close(image); }
};

// Where the sectors of the data track are
struct s_layout
{
    std::uint64_t m_sectors = 0;
    // What one sector takes in the image, and where its data begins
    std::size_t m_unit = k_sector;
    std::size_t m_offset = 0;
};

std::unique_ptr<std::FILE, s_close> open(const fs::path& path)
{
#ifdef _WIN32
    std::FILE* file = nullptr;
    if (_wfopen_s(&file, path.c_str(), L"rb") != 0) { file = nullptr; }
#else
    std::FILE* file = std::fopen(path.c_str(), "rb");
#endif
    if (!file) { throw std::runtime_error("Cannot open " + path.string()); }
    return std::unique_ptr<std::FILE, s_close>(file);
}

std::string metadata(chd_file* image, std::uint32_t tag)
{
    std::vector<char> text(512);
    std::uint32_t length = 0;
    if (chd_get_metadata(image, tag, 0, text.data(), static_cast<std::uint32_t>(text.size() - 1), &length, nullptr, nullptr) != CHDERR_NONE) { return {}; }
    return text.data();
}

// "TRACK:1 TYPE:MODE2_RAW SUBTYPE:NONE FRAMES:1234"
std::string word(const std::string& text, const std::string& name)
{
    const auto at = (' ' + text).find(' ' + name + ':');
    if (at == std::string::npos) { return {}; }
    const auto begin = at + name.size() + 1;
    return text.substr(begin, text.find(' ', begin) - begin);
}

s_layout find_data(chd_file* image, const chd_header& header)
{
    auto track = metadata(image, CDROM_TRACK_METADATA2_TAG);
    if (track.empty()) { track = metadata(image, CDROM_TRACK_METADATA_TAG); }
    s_layout layout;
    if (track.empty())
    {
        // A DVD is stored as it is.
        if (header.unitbytes != k_sector) { throw std::runtime_error("This CHD holds no CD or DVD"); }
        layout.m_sectors = header.logicalbytes / k_sector;
        return layout;
    }
    layout.m_unit = header.unitbytes;
    layout.m_sectors = std::strtoull(word(track, "FRAMES").c_str(), nullptr, 10);
    const auto type = word(track, "TYPE");
    if (type == "MODE1_RAW") { layout.m_offset = 16; }
    else if (type == "MODE2_RAW") { layout.m_offset = 24; }
    else if (type == "MODE2" || type == "MODE2_FORM_MIX") { layout.m_offset = 8; }
    else if (type != "MODE1" && type != "MODE2_FORM1") { throw std::runtime_error("The first track of this CHD is " + type + ", not data"); }
    return layout;
}

void convert(const fs::path& source, const fs::path& destination)
{
    const auto file = open(source);
    chd_file* opened = nullptr;
    const auto result = chd_open_file(file.get(), CHD_OPEN_READ, nullptr, &opened);
    if (result == CHDERR_REQUIRES_PARENT) { throw std::runtime_error("This CHD only holds the differences to another one. Use a complete image."); }
    if (result != CHDERR_NONE) { throw std::runtime_error(std::string("Cannot read this CHD: ") + chd_error_string(result)); }
    const std::unique_ptr<chd_file, s_close> image(opened);
    const auto& header = *chd_get_header(image.get());
    const auto layout = find_data(image.get(), header);
    if (!layout.m_sectors || layout.m_unit < layout.m_offset + k_sector || !header.hunkbytes || header.hunkbytes % layout.m_unit ||
        layout.m_sectors * layout.m_unit > static_cast<std::uint64_t>(header.totalhunks) * header.hunkbytes)
    {
        throw std::runtime_error("This CHD is damaged");
    }
    std::ofstream output(destination, std::ios::binary | std::ios::trunc);
    if (!output) { throw std::runtime_error("Cannot create " + destination.string()); }
    std::vector<std::uint8_t> hunk(header.hunkbytes);
    const std::uint64_t in_hunk = header.hunkbytes / layout.m_unit;
    int shown = -1;
    for (std::uint64_t sector = 0; sector < layout.m_sectors;)
    {
        const auto read = chd_read(image.get(), static_cast<std::uint32_t>(sector / in_hunk), hunk.data());
        if (read != CHDERR_NONE) { throw std::runtime_error(std::string("Cannot read this CHD: ") + chd_error_string(read)); }
        const auto count = std::min(in_hunk, layout.m_sectors - sector);
        for (std::uint64_t i = 0; i < count; ++i)
        {
            output.write(reinterpret_cast<const char*>(hunk.data() + i * layout.m_unit + layout.m_offset), k_sector);
        }
        if (!output) { throw std::runtime_error("Cannot write " + destination.string() + ". Is the disk full?"); }
        sector += count;
        // The way ps2ctl shows it
        if (const int percent = static_cast<int>(sector * 100 / layout.m_sectors); percent != shown)
        {
            shown = percent;
            std::cout << "\r  " << percent << '%' << (percent == 100 ? "\n" : "") << std::flush;
        }
    }
    output.close();
    if (!output) { throw std::runtime_error("Cannot write " + destination.string() + ". Is the disk full?"); }
}

}

int main(int argc, char** argv)
{
    if (argc != 3)
    {
        std::cerr << "Usage: ps2chd <image.chd> <image.iso>\n";
        return 2;
    }
    try
    {
        convert(argv[1], argv[2]);
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
