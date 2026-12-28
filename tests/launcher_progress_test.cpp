#undef NDEBUG
#include "../host/launcher_progress.hpp"

#include <cassert>
#include <cmath>
#include <string>

namespace
{
bool close_to(std::optional<double> value, double wanted)
{
    return value && std::fabs(*value - wanted) < 0.5;
}
}

int main()
{
    c_launcher_progress progress;
    progress.start(100);
    assert(progress.stage().empty() && !progress.counting() && !progress.remaining(200));
    progress.line("Building native game...", 100);
    assert(progress.stage() == "Building the game" && progress.elapsed(130) == 30);
    progress.line("[0/2] Re-checking globbed directories...", 100);
    progress.line("[1/200] Generating gs_wgsl.cpp", 101);
    assert(progress.done() == 1 && progress.total() == 200 && !progress.percent() && !progress.remaining(101));

    // Quick files first, then two seconds each. The estimate follows the slow ones.
    for (int i = 2; i <= 40; ++i) { progress.line("[" + std::to_string(i) + "/200] Building CXX object a.cpp.o", 101 + i * 0.1); }
    for (int i = 41; i <= 100; ++i) { progress.line("[" + std::to_string(i) + "/200] Building CXX object b.cpp.o", 105 + (i - 40) * 2); }
    assert(close_to(progress.remaining(225), 200) && close_to(progress.remaining(235), 190) && close_to(progress.remaining(1000), 0));
    assert(std::fabs(progress.fraction() - 0.5f) < 0.001f);

    // Text that merely looks similar changes nothing.
    for (const char* text : {"", "[", "[x/y] z", "[5/2] z", "[101/200]", "see a/b] c", "100", "%", "150% more", "12%x", "-- [download x% complete]"})
    {
        progress.line(text, 226);
        assert(progress.done() == 100 && progress.total() == 200);
    }
    progress.line("[200/200] Linking CXX executable ps2run", 400);
    assert(!progress.counting() && !progress.remaining(400) && progress.fraction() == 1);

    // Another tool counts from the start, even where the total is a hundred.
    progress.line("[1/100] Building CXX object c.cpp.o", 401);
    assert(progress.done() == 1 && !progress.percent() && !progress.remaining(410));
    progress.line("  7% + disc.iso", 411);
    assert(progress.done() == 7 && progress.percent());
    progress.line("-- [download 45% complete]", 412);
    assert(progress.done() == 45 && progress.percent());

    progress.line("Running discovery round 2/8 for 3600 frames, log in games/a/explore.log...", 500);
    assert(progress.stage() == "Looking for more code, round 2" && !progress.total());
    progress.line("Translating 12 recorded VU1 programs...", 501);
    assert(progress.stage() == "Translating recorded graphics programs");
    progress.line("Translating game code...", 502);
    assert(progress.stage() == "Translating the game");

    using p = c_launcher_progress;
    assert(p::is_percent("  0%") && p::is_percent("100%") && p::is_percent(" 13% - big.iso") && !p::is_percent("101%") && !p::is_percent("a 5%"));
    assert(p::remaining_text(0) == "less than a minute left" && p::remaining_text(31) == "about 1 min left");
    assert(p::remaining_text(59 * 60) == "about 59 min left" && p::remaining_text(3600) == "about 1 h left");
    assert(p::remaining_text(83 * 60) == "about 1 h 25 min left");
}
