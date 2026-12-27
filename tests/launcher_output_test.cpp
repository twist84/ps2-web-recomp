#undef NDEBUG
#include "../host/launcher_output.hpp"

#include <cassert>
#include <string>

int main()
{
    c_launcher_output output;
    output.append("[75/283] unit_002");
    assert(output.take(false).empty());
    output.append("A.cpp.obj\r");
    assert(output.take(false) == "[75/283] unit_002A.cpp.obj\n");
    output.append("\nnext\nprogress\rworking");
    assert(output.take(false) == "next\nprogress\n");
    assert(output.take(true) == "working");

    // What 7-Zip writes for "4%", "5% + disc.iso" and the end of its progress
    output.append("  4%\b\b\b\b    \b\b\b\b  5% + disc.iso\b\b\b              \b\b\bDone\n");
    assert(output.take(false) == "  4%\n  5% + disc.iso\nDone\n");

    const std::string text = "Game \xe6\x97\xa5\xe6\x9c\xac\r\n";
    for (size_t split = 0; split <= text.size(); ++split)
    {
        output.append(text.substr(0, split));
        auto result = output.take(false);
        output.append(text.substr(split));
        result += output.take(true);
        assert(result == "Game \xe6\x97\xa5\xe6\x9c\xac\n");
    }

    std::string burst;
    for (int i = 0; i < 30000; ++i)
    {
        burst += "build step " + std::to_string(i) + "\n";
    }
    output.append(burst);
    const auto tail = output.take(false);
    assert(tail.size() <= 64000 && tail.starts_with("build step "));
    assert(tail.ends_with("build step 29999\n"));
    output.append(std::string(200000, 'a'));
    assert(output.take(true).size() == 64000);
    assert(output.take(true).empty());
}
