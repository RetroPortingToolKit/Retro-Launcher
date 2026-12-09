#pragma once

// Library search: does a title match what the player typed in the search box?
// Header-only so the unit test needs nothing else from the hub.

#include <cstddef>
#include <string_view>

namespace retcomm::hub {

inline char search_fold(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

inline bool search_is_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

// Case-insensitive (ASCII) substring test; an empty needle is found everywhere.
inline bool search_contains(std::string_view hay, std::string_view needle) {
    if (needle.empty()) return true;
    if (needle.size() > hay.size()) return false;
    for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        size_t k = 0;
        while (k < needle.size() && search_fold(hay[i + k]) == search_fold(needle[k])) ++k;
        if (k == needle.size()) return true;
    }
    return false;
}

// True when the query is empty or only spaces.
inline bool search_query_empty(std::string_view query) {
    for (char c : query)
        if (!search_is_space(c)) return false;
    return true;
}

// The query is split on spaces; every word must appear, case-insensitively, in
// the title's name, its catalog id or its author (any one of them per word).
// "crash 2" finds "Crash Bandicoot 2"; "naughty" finds the titles by that author.
inline bool title_matches_search(std::string_view name, std::string_view id,
                                 std::string_view author, std::string_view query) {
    size_t i = 0;
    while (i < query.size()) {
        while (i < query.size() && search_is_space(query[i])) ++i;
        size_t j = i;
        while (j < query.size() && !search_is_space(query[j])) ++j;
        if (j > i) {
            const std::string_view word = query.substr(i, j - i);
            if (!search_contains(name, word) && !search_contains(id, word) &&
                !search_contains(author, word))
                return false;
        }
        i = j;
    }
    return true;
}

} // namespace retcomm::hub
