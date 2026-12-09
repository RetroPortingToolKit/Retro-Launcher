// hub_search: the library search box's matching rule.

#include "hub/hub_search.hpp"

#include <cstdio>

using namespace retcomm::hub;

namespace {

int g_failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

bool m(const char* query) {
    return title_matches_search("Crash Bandicoot 2: Cortex Strikes Back", "crash2-psx",
                                "Naughty Dog Fans", query);
}

} // namespace

int main() {
    check(m(""), "empty query matches");
    check(m("   "), "blank query matches");
    check(search_query_empty("  \t "), "blank query is empty");
    check(!search_query_empty(" a "), "word query is not empty");

    check(m("crash"), "name substring");
    check(m("CRASH"), "name, upper case");
    check(m("bAnDiCoOt"), "name, mixed case");
    check(m("cortex strikes"), "two words of the name");
    check(m("  crash   2  "), "extra spaces ignored");
    check(m("crash2-psx"), "id");
    check(m("2-PSX"), "id substring, upper case");
    check(m("naughty"), "author");
    check(m("crash naughty"), "one word in name, one in author");

    check(!m("spyro"), "absent word");
    check(!m("crash spyro"), "every word must match");
    check(!m("crash bandicoot 3"), "third word absent");
    check(!m("bandicoot2"), "words do not join across a space");

    check(title_matches_search("", "", "", ""), "empty title, empty query");
    check(!title_matches_search("", "", "", "x"), "empty title, word query");
    check(search_contains("abc", "abc"), "whole string");
    check(!search_contains("ab", "abc"), "needle longer than hay");

    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("hub_search: all checks passed\n");
    return 0;
}
