#pragma once

// Where Libretro's Named_Boxarts live. thumbnails.libretro.com is the primary
// host; libretro-thumbnails on GitHub carries the same files and serves them
// when the primary is down or missing a file.

#include <string>
#include <vector>

namespace retcomm::hub {

// "Sony - PlayStation" -> "Sony_-_PlayStation" (libretro-thumbnails repo name).
inline std::string libretro_github_repo(std::string system) {
    for (char& c : system)
        if (c == ' ') c = '_';
    return system;
}

// Box-art URLs for one sanitized file name, in the order to try them.
// `encode` percent-encodes one path segment. github_first puts GitHub ahead
// of the primary host, for when the primary has already been seen failing.
template <typename Encode>
std::vector<std::string> libretro_boxart_urls(const std::string& system, const std::string& file,
                                              Encode encode, bool github_first = false) {
    std::string primary = "https://thumbnails.libretro.com/" + encode(system) +
                          "/Named_Boxarts/" + encode(file);
    std::string github = "https://raw.githubusercontent.com/libretro-thumbnails/" +
                         libretro_github_repo(system) + "/master/Named_Boxarts/" + encode(file);
    if (github_first) return {github, primary};
    return {primary, github};
}

// libretro-thumbnails stores duplicate covers as git symlinks, and
// raw.githubusercontent.com serves a symlink as its target's file name
// ("Covert Ops - Nuclear Dawn (USA).png"), not the image. Returns that name
// when `body` is one (a bare .png name in the same folder), else "".
inline std::string libretro_symlink_target(std::string body) {
    while (!body.empty() && (body.back() == '\n' || body.back() == '\r')) body.pop_back();
    if (body.empty() || body.size() > 255) return {};
    if (body.size() < 5 || body.compare(body.size() - 4, 4, ".png") != 0) return {};
    for (char c : body)
        if (c == '/' || c == '\\' || c == '\0' || c == '\n') return {};
    return body;
}

} // namespace retcomm::hub
