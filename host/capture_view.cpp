#include "capture_view.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <map>
#include <iterator>
#include <utility>
#include <vector>

namespace ps2ctl
{
namespace
{

std::string html_escape(std::string_view value)
{
    std::string result;
    for (const char c : value)
    {
        switch (c)
        {
            case '&': result += "&amp;"; break;
            case '<': result += "&lt;"; break;
            case '>': result += "&gt;"; break;
            case '"': result += "&quot;"; break;
            case '\'': result += "&#39;"; break;
            default: result.push_back(c); break;
        }
    }
    return result;
}

std::uint64_t hex_value(const std::vector<std::string>& fields, std::size_t index)
{
    if (index >= fields.size()) throw std::runtime_error("draw record has too few fields");
    std::size_t parsed = 0;
    const unsigned long long value = std::stoull(fields[index], &parsed, 16);
    if (parsed != fields[index].size()) throw std::runtime_error("invalid hexadecimal draw field");
    return value;
}

std::string hex_text(std::uint64_t value, unsigned int width = 0)
{
    std::ostringstream text;
    text << std::uppercase << std::hex << std::setfill('0') << std::setw(static_cast<int>(width)) << value;
    return text.str();
}

std::string psm(std::uint32_t value)
{
    static const std::map<std::uint32_t, std::string_view> names{
        {0x00,"CT32"},{0x01,"CT24"},{0x02,"CT16"},{0x0a,"CT16S"},{0x13,"T8"},{0x14,"T4"},
        {0x1b,"T8H"},{0x24,"T4HL"},{0x2c,"T4HH"},{0x30,"Z32"},{0x31,"Z24"},{0x32,"Z16"},{0x3a,"Z16S"}};
    const auto found = names.find(value);
    return found == names.end() ? hex_text(value, 2) : std::string(found->second);
}

std::string describe_draw(const std::vector<std::string>& fields)
{
    static constexpr std::array<std::string_view, 8> prims{
        "point","line","line strip","triangle","tri strip","tri fan","sprite","?"};
    static constexpr std::array<std::string_view, 4> wraps{
        "repeat","clamp","region clamp","region repeat"};
    static constexpr std::array<std::string_view, 4> tests{"never","always","gequal","greater"};
    static constexpr std::array<std::string_view, 8> alpha_tests{
        "never","always","less","lequal","equal","gequal","greater","notequal"};
    static constexpr std::array<std::string_view, 4> alpha_fail{"keep","fb only","zb only","rgb only"};
    static constexpr std::array<std::string_view, 4> blend_terms{"Cs","Cd","0","?"};
    static constexpr std::array<std::string_view, 4> alpha_terms{"As","Ad","FIX","?"};
    const std::uint64_t prim = hex_value(fields, 4);
    const std::uint64_t frame = hex_value(fields, 5);
    const std::uint64_t zbuf = hex_value(fields, 6);
    const std::uint64_t tex0 = hex_value(fields, 7);
    const std::uint64_t tex1 = hex_value(fields, 8);
    const std::uint64_t clamp = hex_value(fields, 9);
    const std::uint64_t alpha = hex_value(fields, 10);
    const std::uint64_t test = hex_value(fields, 11);
    std::ostringstream out;
    std::vector<std::string> flags;
    for (const auto& [bit, name] : std::array<std::pair<unsigned int, std::string_view>, 6>{
             {{3,"gouraud"},{4,"textured"},{5,"fog"},{6,"blend"},{7,"aa"},{8,"uv"}}})
        if (prim & (1ull << bit)) flags.emplace_back(name);
    out << "<b>prim</b> " << prims[prim & 7];
    for (const auto& flag : flags) out << ' ' << flag;
    out << "<br><b>target</b> fbp " << hex_text(frame & 0x1ff) << " (bp "
        << hex_text((frame & 0x1ff) * 32) << ") fbw " << ((frame >> 16) & 0x3f) << ' '
        << psm((frame >> 24) & 0x3f) << " mask " << hex_text(frame >> 32, 8)
        << "<br><b>z</b> zbp " << hex_text(zbuf & 0x1ff) << ' '
        << psm(0x30 | ((zbuf >> 24) & 0xf)) << ((zbuf >> 32) & 1 ? " no write" : "");
    if (prim & 0x10)
    {
        static constexpr std::array<std::string_view, 4> functions{"modulate","decal","highlight","highlight2"};
        out << "<br><b>texture</b> tbp " << hex_text(tex0 & 0x3fff) << " tbw " << ((tex0 >> 14) & 0x3f)
            << ' ' << psm((tex0 >> 20) & 0x3f) << ' ' << (1u << ((tex0 >> 26) & 15)) << 'x'
            << (1u << ((tex0 >> 30) & 15)) << ' ' << ((tex0 >> 34) & 1 ? "rgba" : "rgb") << ' '
            << functions[(tex0 >> 35) & 3] << ", cbp " << hex_text((tex0 >> 37) & 0x3fff)
            << "<br><b>wrap</b> u " << wraps[clamp & 3] << ' ' << ((clamp >> 4) & 0x3ff) << '-'
            << ((clamp >> 14) & 0x3ff) << ", v " << wraps[(clamp >> 2) & 3] << ' '
            << ((clamp >> 24) & 0x3ff) << '-' << ((clamp >> 34) & 0x3ff) << ", "
            << ((tex1 >> 5) & 1 ? "bilinear" : "nearest");
    }
    if (prim & 0x40)
        out << "<br><b>blend</b> (" << blend_terms[alpha & 3] << " - " << blend_terms[(alpha >> 2) & 3]
            << ") * " << alpha_terms[(alpha >> 4) & 3] << " + " << blend_terms[(alpha >> 6) & 3]
            << ", fix " << ((alpha >> 32) & 0xff);
    std::vector<std::string> tests_found;
    if (test & 1)
        tests_found.push_back("alpha " + std::string(alpha_tests[(test >> 1) & 7]) + " " +
            std::to_string((test >> 4) & 0xff) + " fail " + std::string(alpha_fail[(test >> 12) & 3]));
    if ((test >> 14) & 1) tests_found.push_back("dest alpha " + std::to_string((test >> 15) & 1));
    if ((test >> 16) & 1) tests_found.push_back("z " + std::string(tests[(test >> 17) & 3]));
    if (!tests_found.empty())
    {
        out << "<br><b>tests</b> ";
        for (std::size_t i = 0; i < tests_found.size(); ++i)
        {
            if (i) out << ", ";
            out << tests_found[i];
        }
    }
    out << "<br><b>box</b> " << html_escape(fields.at(12));
    if (prim & 0x10) out << "<br><b>texels</b> " << html_escape(fields.at(13));
    return out.str();
}

std::vector<std::uint8_t> read_file(const std::filesystem::path& path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("cannot open capture image: " + path.string());
    return {std::istreambuf_iterator<char>(input), {}};
}

void write_u32(std::ofstream& output, std::uint32_t value)
{
    for (unsigned int i = 0; i < 4; ++i) output.put(static_cast<char>(value >> (i * 8)));
}

std::string ppm_token(const std::vector<std::uint8_t>& data, std::size_t& at)
{
    while (at < data.size())
    {
        if (std::isspace(data[at])) { ++at; continue; }
        if (data[at] == '#')
        {
            while (at < data.size() && data[at] != '\n') ++at;
            continue;
        }
        break;
    }
    const std::size_t begin = at;
    while (at < data.size() && !std::isspace(data[at]) && data[at] != '#') ++at;
    if (begin == at) throw std::runtime_error("invalid PPM image header");
    return std::string(reinterpret_cast<const char*>(data.data() + begin), at - begin);
}

void convert_ppm_to_bmp(const std::filesystem::path& source, const std::filesystem::path& destination)
{
    const auto data = read_file(source);
    std::size_t at = 0;
    if (ppm_token(data, at) != "P6") throw std::runtime_error("capture image is not a binary PPM: " + source.string());
    const std::uint32_t width = static_cast<std::uint32_t>(std::stoul(ppm_token(data, at)));
    const std::uint32_t height = static_cast<std::uint32_t>(std::stoul(ppm_token(data, at)));
    if (ppm_token(data, at) != "255" || !width || !height || width > 16384 || height > 16384)
        throw std::runtime_error("unsupported PPM dimensions or color depth");
    if (at >= data.size() || !std::isspace(data[at])) throw std::runtime_error("invalid PPM pixel separator");
    if (data[at++] == '\r' && at < data.size() && data[at] == '\n') ++at;
    const std::uint64_t raw_size = static_cast<std::uint64_t>(width) * height * 3;
    const std::uint32_t row_size = (width * 3 + 3) & ~3u;
    const std::uint64_t pixel_size = static_cast<std::uint64_t>(row_size) * height;
    if (raw_size > data.size() - at || pixel_size > 0xffffffffu - 54u)
        throw std::runtime_error("truncated or oversized PPM image");
    std::ofstream out(destination, std::ios::binary | std::ios::trunc);
    if (!out) throw std::runtime_error("cannot create converted image: " + destination.string());
    out.put('B'); out.put('M');
    write_u32(out, static_cast<std::uint32_t>(54 + pixel_size));
    write_u32(out, 0); write_u32(out, 54);
    write_u32(out, 40); write_u32(out, width); write_u32(out, height);
    out.put(1); out.put(0); out.put(24); out.put(0);
    write_u32(out, 0); write_u32(out, static_cast<std::uint32_t>(pixel_size));
    write_u32(out, 2835); write_u32(out, 2835); write_u32(out, 0); write_u32(out, 0);
    std::vector<std::uint8_t> row(row_size, 0);
    for (std::uint32_t y = height; y > 0; --y)
    {
        const std::size_t source_row = at + static_cast<std::size_t>(y - 1) * width * 3;
        for (std::uint32_t x = 0; x < width; ++x)
        {
            row[x * 3] = data[source_row + x * 3 + 2];
            row[x * 3 + 1] = data[source_row + x * 3 + 1];
            row[x * 3 + 2] = data[source_row + x * 3];
        }
        out.write(reinterpret_cast<const char*>(row.data()), static_cast<std::streamsize>(row.size()));
    }
    if (!out) throw std::runtime_error("failed to write converted image: " + destination.string());
}

}

void build_gs_capture_view(const std::filesystem::path& directory)
{
    std::ifstream input(directory / "draws.tsv");
    if (!input) throw std::runtime_error("capture folder has no draws.tsv: " + directory.string());
    std::ostringstream rows;
    for (std::string line; std::getline(input, line);)
    {
        std::vector<std::string> fields;
        std::istringstream split(line);
        for (std::string field; std::getline(split, field, '\t');) fields.push_back(std::move(field));
        if (fields.empty() || fields[0] == "draw") continue;
        if (fields[0] == "image" || fields[0] == "texture")
        {
            const std::filesystem::path image(fields.at(1));
            const std::string label = fields.size() > 2 ? fields[2] + ": " + image.filename().string() : image.filename().string();
            std::string display = image.filename().string();
            if (image.extension() == ".ppm")
            {
                auto bmp = image;
                bmp.replace_extension(".bmp");
                convert_ppm_to_bmp(directory / image, directory / bmp);
                display = bmp.filename().string();
            }
            rows << "<tr class=\"image\"><td colspan=\"3\">" << html_escape(label) << "<br><img src=\""
                 << html_escape(display) << "\"></td></tr>\n";
        }
        else if (fields[0] == "vblank" || fields[0] == "transfer")
        {
            std::string event = line;
            std::replace(event.begin(), event.end(), '\t', ' ');
            rows << "<tr class=\"event\"><td colspan=\"3\">" << html_escape(event) << "</td></tr>\n";
        }
        else
        {
            if (fields.size() < 14) throw std::runtime_error("incomplete GS draw row");
            rows << "<tr><td>" << html_escape(fields[0]) << "</td><td>" << html_escape(fields[1])
                 << " prims</td><td>" << describe_draw(fields) << "</td></tr>\n";
        }
    }
    std::ofstream output(directory / "index.html", std::ios::trunc);
    if (!output) throw std::runtime_error("cannot create capture viewer HTML");
    output << "<!doctype html><meta charset=\"utf-8\"><title>GS capture</title>"
              "<style>body{font:13px monospace;background:#111;color:#ddd}"
              "td{border-bottom:1px solid #333;padding:4px;vertical-align:top}"
              "tr.event td{color:#8ac}tr.image td{color:#ca8}"
              "img{image-rendering:pixelated;max-width:100%;border:1px solid #555}</style><table>\n"
           << rows.str() << "</table>\n";
    if (!output) throw std::runtime_error("failed to write capture viewer HTML");
    std::cout << "wrote " << (directory / "index.html").string() << '\n';
}

}
