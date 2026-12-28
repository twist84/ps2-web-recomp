#undef NDEBUG
#include "../host/error_report.hpp"

#include <cassert>
#include <deque>
#include <string>

int main()
{
    using error_report::failing_part, error_report::without_home;
    const auto has = [](const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; };
    std::deque<std::string> lines;
    for (int i = 1; i <= 100; ++i) { lines.push_back("[" + std::to_string(i) + "/300] Building CXX object " + std::to_string(i) + ".o"); }
    lines.push_back("FAILED: launcher.o");
    lines.push_back("cl.exe " + std::string(5000, 'x'));
    lines.push_back("launcher.cpp(12): error C2065: 'nope'");
    for (int i = 101; i <= 140; ++i) { lines.push_back("[" + std::to_string(i) + "/300] Building CXX object " + std::to_string(i) + ".o"); }
    lines.push_back("ninja: build stopped: subcommand failed.");
    const auto text = failing_part(lines);
    assert(has(text, "FAILED: launcher.o\ncl.exe x") && has(text, "error C2065") && has(text, "build stopped"));
    assert(!has(text, " 100.o") && !has(text, " 101.o") && has(text, "...\nFAILED") && text.size() < 2000);

    // A game that crashed has nothing to look for, so the end has to do.
    lines.assign(200, "frame");
    lines.push_back("[ee] halted");
    assert(has(failing_part(lines), "...\nframe\n") && failing_part(lines).ends_with("[ee] halted\n"));
    assert(failing_part(std::deque<std::string>{}).empty());
    // Letters stay whole.
    lines.assign(1, std::string(299, 'a') + "\xc3\xa9\xc3\xa9");
    assert(failing_part(lines) == std::string(299, 'a') + " ...\n");

    assert(without_home("C:\\Users\\me\\ps2 C:/Users/me/x C:\\\\Users\\\\me\\\\y", "C:\\Users\\me\\") == "~\\ps2 ~/x ~\\\\y");
    assert(without_home("/home/me/a /home/me", "/home/me") == "~/a ~" && without_home("/a", "/") == "/a");
}
