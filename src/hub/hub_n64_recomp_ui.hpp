#pragma once

#include "hub/hub_title.hpp"

namespace retcomm::hub {

enum class RecompUiResult { Play, Quit, Error };

// The caller owns the game's runtime, save path, and normal Direct Play flow.
RecompUiResult show_n64_recomp_ui(const TitleInfo& title, const fs::path& data,
                                  const fs::path& assets, std::string& rom,
                                  bool& fullscreen, std::string& error);

} // namespace retcomm::hub
