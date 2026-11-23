#include "hub/hub_play.hpp"
#include "hub/hub_overlay.hpp"

#include "imgui.h"

#include "hub/hub_gl.hpp"
#include "hub/hub_title.hpp"
#include "retcomm/romhacks.hpp"
#include "runner_probe.hpp" // Retro-Runtime: probe_runner
#include "state_envelope.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>

namespace retcomm::hub {

namespace {

constexpr std::uint64_t kNsPerSec = 1000000000ull;
constexpr std::uint64_t kFallbackFrameNs = kNsPerSec / 60;
// Audio pacing: keep this much queued; grant only below it.
constexpr double kTargetQueuedMs = 60.0;
constexpr std::uint64_t kPersistEveryNs = 5 * kNsPerSec;
constexpr std::uint32_t kSeats = 4;
// Turbo grants back to back for this long per hub frame, then draws.
constexpr std::uint64_t kTurboBudgetNs = 10 * 1000000ull;
// Turbo with sound, at the game's own pitch: the sound is kept in stretches --
// queued from when the queue is below the low mark until it passes the high
// mark -- and what turbo makes in between is skipped. Each stretch fades in and
// out over kTurboFadeMs so the splices do not click.
constexpr double kTurboSoundLowMs = 40.0;
constexpr double kTurboSoundHighMs = 100.0;
constexpr std::uint32_t kShopBridgeVersion = 0x4d534b01u;
constexpr std::uint32_t kShopReturn = 0x80000000u;
constexpr std::uint32_t kShopVisitActive = 4;

std::uint32_t guest_word(const std::vector<std::uint8_t>& bytes, std::size_t offset) {
    std::uint32_t result = 0;
    for (unsigned index = 0; index < 4; ++index) result = (result << 8) | bytes[offset + index];
    return result;
}

std::vector<std::string> read_shop_destinations(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return {};
    try {
        const auto catalog = nlohmann::json::parse(stream);
        std::vector<std::string> ids;
        if (catalog.at("version") != 1) return {};
        for (const auto& region : catalog.at("regions")) {
            for (const auto& place : region.at("places")) ids.push_back(place.at("id").get<std::string>());
        }
        return ids;
    } catch (const nlohmann::json::exception&) {
        return {};
    }
}

struct RunnerFeatures {
    bool gl = true;
    bool safe_interactive_recording = false;
};

// Keep the existing GL fallback when a version probe fails. Automatic
// diagnostics requires a runner that can record without blocking saves.
RunnerFeatures runner_features(const fs::path& runner) {
    static std::map<std::string, RunnerFeatures> known;
    const std::string key = corelink::path_utf8(runner);
    if (auto it = known.find(key); it != known.end()) return it->second;
    corelink::RunnerVersion v;
    std::string err;
    RunnerFeatures features;
    if (corelink::probe_runner(runner, v, &err)) {
        features.gl = v.gl;
#if defined(RETRO_CORELINK_HAS_SAFE_INTERACTIVE_RECORDING)
        features.safe_interactive_recording = v.safe_interactive_recording;
#endif
    }
    known.emplace(key, features);
    return features;
}
constexpr double kTurboFadeMs = 4.0;
constexpr int kVolumeStep = 10;

// Every connected gamepad, read by position (SOUTH is the bottom face button
// whatever it is labelled), OR-ed together, for the save-state browser --
// never through the player's bindings, so a remap cannot strand the menu.
// `stick_y` is the left stick furthest from centre, rcore sign (up = +).
std::uint32_t physical_pads(std::int16_t& stick_y) {
    struct Map {
        SDL_GamepadButton b;
        std::uint32_t bit;
    };
    static constexpr Map kMap[] = {
        {SDL_GAMEPAD_BUTTON_SOUTH, RCORE_PAD_SOUTH},
        {SDL_GAMEPAD_BUTTON_EAST, RCORE_PAD_EAST},
        {SDL_GAMEPAD_BUTTON_WEST, RCORE_PAD_WEST},
        {SDL_GAMEPAD_BUTTON_NORTH, RCORE_PAD_NORTH},
        {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, RCORE_PAD_L1},
        {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, RCORE_PAD_R1},
        {SDL_GAMEPAD_BUTTON_START, RCORE_PAD_START},
        {SDL_GAMEPAD_BUTTON_BACK, RCORE_PAD_SELECT},
        {SDL_GAMEPAD_BUTTON_DPAD_UP, RCORE_PAD_DPAD_UP},
        {SDL_GAMEPAD_BUTTON_DPAD_DOWN, RCORE_PAD_DPAD_DOWN},
        {SDL_GAMEPAD_BUTTON_DPAD_LEFT, RCORE_PAD_DPAD_LEFT},
        {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, RCORE_PAD_DPAD_RIGHT},
    };
    std::uint32_t buttons = 0;
    int best = 0;
    int count = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&count);
    for (int i = 0; ids && i < count; ++i) {
        SDL_Gamepad* g = SDL_GetGamepadFromID(ids[i]);
        if (!g) continue;
        for (const Map& m : kMap) {
            if (SDL_GetGamepadButton(g, m.b)) buttons |= m.bit;
        }
        const int y = -int(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTY));
        if (std::abs(y) > std::abs(best)) best = y;
    }
    SDL_free(ids);
    stick_y = static_cast<std::int16_t>(std::clamp(best, -32768, 32767));
    return buttons;
}

// The last `n` lines of a text file, for the fault screen.
std::vector<std::string> tail_lines(const fs::path& p, std::size_t n) {
    std::ifstream in(p);
    std::deque<std::string> lines;
    std::string l;
    while (std::getline(in, l)) {
        lines.push_back(l);
        if (lines.size() > n) lines.pop_front();
    }
    return {lines.begin(), lines.end()};
}

} // namespace

PlaySession::~PlaySession() { shutdown(); }

struct PlaySession::ShopRomChoice {
    static void SDLCALL complete(void* context, const char* const* paths, int) {
        std::unique_ptr<std::shared_ptr<ShopRomChoice>> owner(
            static_cast<std::shared_ptr<ShopRomChoice>*>(context));
        auto& choice = **owner;
        std::lock_guard lock(choice.mutex);
        if (paths && paths[0]) choice.path = corelink::utf8_path(paths[0]);
        choice.done = true;
    }

    std::mutex mutex;
    fs::path path;
    bool done = false;
};

bool PlaySession::start(const PlayArgs& args, const fs::path& runner, const fs::path& session_dir,
                        const fs::path& save_dir, std::string* error) {
    args_ = args;
    picture_frame_ = 0;
    prefs_ = args.prefs;
    osd_.set_fps_visible(prefs_.show_fps);
    picture_.set_style(args.picture);
    fs::path actual_save_dir = save_dir;
    const char* content = args.exploration_tour ? "tour" : "campaign mod";
    if (!args.tour_source_name.empty() && args.tour_source_rom.empty()) {
        if (error) *error = "Choose " + args.tour_source_name + " in Mods to launch this " + content + ".";
        return false;
    }
    if (args.exploration_tour || args.prepare_base) {
        std::error_code ec;
        const fs::path temporary = fs::temp_directory_path(ec);
        if (!ec) {
            const fs::path candidate = temporary /
                ((args.exploration_tour ? "retro-tour-" : "retro-source-mod-") +
                 std::to_string(SDL_GetPerformanceCounter()));
            if (fs::create_directory(candidate, ec)) base_workspace_ = candidate;
        }
        if (base_workspace_.empty()) {
            if (error) *error = std::string("Could not create a temporary directory for the ") + content + ".";
            return false;
        }
        if (args.exploration_tour) actual_save_dir = base_workspace_;
    }
    // A title's save states live with its saves: <save_dir>/states/slotNN.rstate.
    states_dir_ = actual_save_dir / "states";
    replays_dir_ = actual_save_dir / "replays";
    corelink::LaunchSpec spec;
    spec.runner = runner;
    spec.core = args.core;
    spec.rom = args.rom;
    if (!args.package.empty()) spec.package = corelink::path_utf8(args.package);
    // A packaged title's game.toml sits beside its shim, not beside the
    // generic core every packaged title shares.
    const fs::path& owner = args.package.empty() ? args.core : args.package;
    spec.title_dir = args.title_dir.empty() ? owner.parent_path() : args.title_dir;
    if (args.prepare_base) {
        const auto tool = retcomm::tour_preparation_tool(spec.title_dir);
        const auto prepared = base_workspace_ / "title";
        corelink::SpawnSpec prep;
        prep.log = base_workspace_ / "prepare.log";
        prep.args = {corelink::path_utf8(tool),
                     "--stock", args.rom, "--prepare-session", corelink::path_utf8(prepared),
                     "--title-package", corelink::path_utf8(spec.title_dir),
                     "--startup-deltas", corelink::path_utf8(tool.parent_path()),
                     args.exploration_tour ? "--tour" : "--campaign", args.options.at(retcomm::kRomhackOption)};
        if (!args.tour_source_name.empty()) {
            prep.args.insert(prep.args.end(), {"--source-rom", corelink::path_utf8(args.tour_source_rom)});
        }
        if (!args.shop_companion_title.empty()) {
            prep.args.insert(prep.args.end(), {"--prepared-companion", corelink::path_utf8(args.shop_companion_title)});
        }
        std::string problem;
        const auto code = corelink::run_to_completion(prep, -1, &problem);
        if (!code || *code != 0) {
            const auto lines = tail_lines(prep.log, 1);
            if (problem.empty() && !lines.empty()) problem = lines.front();
            if (error) *error = std::string("Could not prepare the ") + content + ". " + problem;
            shutdown();
            return false;
        }
        spec.title_dir = prepared;
    }
    spec.session_dir = session_dir;
    spec.gpu_capabilities = gpu_frames_.capabilities();
    spec.cpu_pixel_pairs = Picture::supports_pixel_pairs();
    spec.save_dir = actual_save_dir;
    spec.load_state = args.review_entry_state;
    const RunnerFeatures features = args.gl || args.record_gameplay_diagnostics
        ? runner_features(runner) : RunnerFeatures{};
    spec.gl = args.gl && features.gl;
    if (args.gl && !spec.gl)
        SDL_Log("retro-hub: %s lends no GL context (gl 0); the core runs without one",
                corelink::path_utf8(runner).c_str());
    spec.options = args.options;
    spec.tpak_roms = args.tpak_rom;
    spec.env = args.env;
    spec.extra_args = args.net_args;
    netplay_ = !args.net_args.empty();
    recording_request_.reset();
    diagnostics_recording_ = false;
    diagnostics_pending_ = args.record_gameplay_diagnostics &&
        features.safe_interactive_recording && !netplay_ &&
        std::none_of(args.tpak_rom.begin(), args.tpak_rom.end(),
                     [](const std::string& rom) { return !rom.empty(); }) &&
        std::none_of(args.vru_seat.begin(), args.vru_seat.end(), [](bool active) { return active; });
    for (std::size_t seat = 0; seat < args.tpak_save.size(); ++seat)
        if (!args.exploration_tour && !args.tpak_rom[seat].empty() && !args.tpak_save[seat].empty())
            spec.save_files["tpak" + std::to_string(seat + 1)] = args.tpak_save[seat];
    // The VRU's seat (one at most: Hey You Pikachu's is port 4). The runner
    // is told with --vruN; a vendored link without accessory data cannot be,
    // and the session says so rather than pretending (service_vru).
    stop_vru();
    vru_.seat = -1;
    vru_.vocabulary = vru::Vocabulary{};
    vru_.vocabulary_note.clear();
    vru_.machine = vru::SpeechMachine{};
    vru_.grammar.clear();
    vru_.link_told = false;
    vru_.last_status.clear();
    for (std::size_t seat = 0; seat < args.vru_seat.size(); ++seat)
        if (args.vru_seat[seat] && vru_.seat < 0) vru_.seat = static_cast<int>(seat);
    if (vru_.seat >= 0 && !spec_set_vru_seats(spec, args.vru_seat)) {
        SDL_Log("retro-hub: VRU Microphone on seat %d not started: %s", vru_.seat + 1,
                AccessoryLink::why_unsupported());
    }
    // Port 1 holds a controller from power-on, as on the console; the other
    // seats follow the gamepads actually present at the first grant.
    spec.initial_pads[0].connected = args.vru_seat[0] ? 0 : 1;
    runner_log_ = session_dir / "runner.log";

    if (!start_pause_companion(spec, error)) {
        shutdown();
        return false;
    }
    if (companion_enabled_ && !netplay_ && !args.exploration_tour && !args.tour_source_rom.empty()) {
        const fs::path package = args.title_dir.empty() ? owner.parent_path() : args.title_dir;
        shop_destinations_ = read_shop_destinations(package / "tour-prep/happy-mask-shop.json");
        if (!shop_destinations_.empty()) shop_bases_ = retcomm::scan_romhacks(package);
    }

    if (!SDL_WasInit(SDL_INIT_AUDIO) && !SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        // No audio device is not fatal: pacing falls back to 60 Hz.
        SDL_Log("retro-hub: no audio (%s); the game runs silent", SDL_GetError());
    }
    launch_spec_=spec;
    if (link_.start(spec, error)) return true;
    shutdown();
    return false;
}

bool PlaySession::start_pause_companion(corelink::LaunchSpec& main_spec, std::string* error) {
    const auto& companion_title = args_.shop_companion_title.empty() ? main_spec.title_dir : args_.shop_companion_title;
    const fs::path title_dir = companion_title / "pause-companion";
    const fs::path rom = title_dir / "rom.z64";
    std::error_code ec;
    if (!fs::is_regular_file(rom, ec)) return true;
    const fs::path modules = main_spec.core.parent_path() / "pause-companion";
    const fs::path core = modules / main_spec.core.filename();
    const fs::path package = modules / ("worker_game" + main_spec.core.extension().string());
    if (netplay_ || !fs::is_regular_file(core, ec) || !fs::is_regular_file(package, ec)) {
        if (error) *error = netplay_ ? "The Majora's Mask companion needs a local game."
                                    : "The core and package for the Majora's Mask companion are missing.";
        return false;
    }
    std::ifstream inventory_map(title_dir / "inventory.bin", std::ios::binary);
    if (!inventory_map.read(reinterpret_cast<char*>(companion_inventory_map_.data()),
                            companion_inventory_map_.size()) ||
        inventory_map.peek() != std::char_traits<char>::eof()) {
        if (error) *error = "The Majora's Mask companion inventory mapping is incomplete.";
        return false;
    }

    corelink::LaunchSpec worker;
    worker.runner = main_spec.runner;
    worker.core = core;
    worker.package = corelink::path_utf8(package);
    worker.rom = corelink::path_utf8(rom);
    worker.title_dir = title_dir;
    worker.session_dir = main_spec.session_dir / "pause-companion";
    worker.options = main_spec.options;
    worker.options["system.romhack"] = "";
    worker.options["video.present_pipeline"] = "off";
    worker.options["video.aspect"] = "original";
    worker.env.push_back("N64LLR_HDR_OSD=0");
    worker.extra_args = {"--companion-menu"};
    worker.initial_pads[0].struct_size = sizeof(rcore_pad);
    worker.initial_pads[0].connected = 1;
    fs::create_directories(worker.session_dir, ec);
    if (ec || !pause_companion_.start(worker, error)) {
        if (ec && error) *error = ec.message();
        return false;
    }
    main_spec.extra_args.push_back("--companion-menu");
    companion_enabled_ = true;
    // This session routes the owner's controls through two runners. The
    // runner's movie sees only the forwarded controls, after C-Up and the
    // inventory inputs have been removed from the main pad.
    diagnostics_pending_ = false;
    if (args_.record_gameplay_diagnostics) {
        const auto directory = replays_dir_ / "diagnostics";
        fs::create_directories(directory, ec);
        companion_input_start_ns_ = SDL_GetTicksNS();
        const auto stamp = std::chrono::system_clock::now().time_since_epoch().count();
        const auto path = directory / ("companion-" + std::to_string(stamp) + ".tsv");
        if (!ec) companion_inputs_.open(path, std::ios::out | std::ios::binary);
        if (companion_inputs_.is_open() && companion_inputs_) {
            companion_inputs_ << "field\tbuttons\tlx\tly\trx\try\twidth\theight\tmenu\telapsed_ns\toot_pause\n";
            SDL_Log("retro-hub: companion diagnostics %s", corelink::path_utf8(path).c_str());
        } else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "retro-hub: could not open companion diagnostics");
        }
    }
    return true;
}

void PlaySession::service_pause_companion() {
    if (!companion_enabled_ && !args_.shop_mask_slot) return;

    while (auto note = link_.poll_accessory_notify()) {
        const auto& bytes = note->bytes;
        if (note->seat != 0 || note->slot != 1 || bytes.size() < 2 || bytes[0] != 1)
            continue;
        if (bytes.size() == 2) {
            if (bytes[1] != 0 && companion_equip_in_flight_) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "retro-hub: OoT refused a companion equipment request");
                companion_equip_in_flight_.reset();
            }
            continue;
        }
        if (bytes[2] == 3) {
            if (!companion_world_requested_) continue;
            constexpr std::size_t chunk = 320 * 240 * 2 / 3;
            if (bytes.size() == 4 + chunk && bytes[1] == 0 && bytes[3] < 3 &&
                bytes[3] * chunk == companion_world_.size()) {
                companion_world_.insert(companion_world_.end(), bytes.begin() + 4, bytes.end());
                companion_world_requested_ = companion_world_.size() < 3 * chunk;
            } else {
                companion_world_.clear();
                companion_world_requested_ = companion_visible_ = companion_sync_pending_ = false;
                SDL_Log("retro-hub: could not read the OoT pause background");
            }
            continue;
        }
        if ((bytes.size() != 79 && bytes.size() != 91) || bytes[1] != 0) continue;
        if (bytes.size() == 91) {
            shop_has_mailbox_ = true;
            shop_host_ready_ = guest_word(bytes, 79) == kShopBridgeVersion;
            shop_request_ = guest_word(bytes, 83);
            shop_mode_ = guest_word(bytes, 87);
            if (!shop_request_) shop_acknowledge_ = false;
        }
        if (companion_equip_in_flight_ && bytes[4] == 0 &&
            bytes[10] == (*companion_equip_in_flight_)[1]) {
            const auto& equipment = *companion_equip_in_flight_;
            SDL_Log("retro-hub: OoT %s companion item %u on C Button %u",
                    bytes[11] == 1 ? "equipped" : "declined",
                    unsigned(equipment[4]), unsigned(equipment[2]));
            companion_equip_in_flight_.reset();
            companion_sync_pending_ = companion_visible_;
        }
        companion_pause_state_ = static_cast<std::uint16_t>((bytes[2] << 8) | bytes[3]);
        companion_main_paused_ = companion_pause_state_ == 6;
        std::copy_n(bytes.begin() + 12, main_special_.size(), main_special_.begin());
        std::copy_n(bytes.begin() + 21, main_items_.size(), main_items_.begin());
        std::copy_n(bytes.begin() + 24, main_slots_.size(), main_slots_.begin());
        std::copy_n(bytes.begin() + 27, main_inventory_.size(), main_inventory_.begin());
        if (!companion_main_paused_) {
            companion_world_.clear();
            companion_world_requested_ = companion_visible_ = false;
            if (companion_pause_state_ == 0) companion_resume_pending_ = false;
            companion_equips_.clear();
            companion_equip_in_flight_.reset();
        }
    }

    if (!companion_enabled_) return;
    pause_companion_.pump(0);
    if (pause_companion_.state() == corelink::LinkState::Ended) {
        SDL_Log("retro-hub: Majora's Mask companion stopped: %s", pause_companion_.exit_reason().c_str());
        companion_visible_ = companion_ready_ = false;
        companion_equips_.clear();
        companion_equip_in_flight_.reset();
        if (companion_only_target_ && pause_companion_.frames_done() < companion_only_target_)
            --companion_only_fields_;
        companion_only_target_ = 0;
        pause_companion_.stop();
        return;
    }
    while (auto note = pause_companion_.poll_accessory_notify()) {
        const auto& bytes = note->bytes;
        if (note->seat != 0 || note->slot != 1 || bytes.empty() || bytes[0] != 1)
            continue;
        constexpr size_t old_snapshot_bytes = 72;
        constexpr size_t sprite_snapshot_bytes = old_snapshot_bytes + 8;
        const bool valid = (bytes.size() == old_snapshot_bytes || bytes.size() == sprite_snapshot_bytes) && bytes[1] == 0;
        if (companion_sync_sent_) {
            companion_sync_pending_ = companion_sync_sent_ = false;
            if (!valid) {
                companion_visible_ = false;
                SDL_Log("retro-hub: Majora's Mask companion could not update the inventory");
            }
        }
        if (!valid) continue;
        std::copy_n(bytes.begin() + 16, companion_inventory_.size(), companion_inventory_.begin());
        const bool open = bytes[2] == 0 && bytes[3] == 6;
        companion_can_open_ = bytes[3] == 0 && bytes[14] == 0 && bytes[15] == 0;
        // KaleidoScope completes one selected assignment. Its native display
        // may temporarily swap two entries. Only the selected action goes to OoT.
        const bool equipping = bytes[65] == 3 || bytes[65] == 15;
        if (companion_visible_ && open && companion_equipping_ && bytes[65] == 0) {
            const auto item = bytes[67];
            const auto slot = bytes[69];
            const auto button = bytes[71];
            if (bytes[66] == 0 && bytes[68] == 0 && bytes[70] == 0 && button < 3 && slot < 48 && item < 0x50) {
                if (++companion_ticket_ == 0) ++companion_ticket_;
                companion_equips_.push_back({1, companion_ticket_, std::uint8_t(button + 1), slot, item});
            }
        }
        companion_equipping_ = open && equipping;
        companion_sprite_protocol_ = bytes.size() == sprite_snapshot_bytes;
        companion_panel_publish_ = {5};
        if (companion_sprite_protocol_ && companion_equipping_ && bytes[66] == 0 && bytes[67] < 0x50 && bytes[71] < 3) {
            const auto read_s16 = [&bytes](size_t offset) {
                return int(static_cast<std::int16_t>((bytes[offset] << 8) | bytes[offset + 1]));
            };
            const auto item = bytes[67];
            const int button = bytes[71];
            const int x = read_s16(72);
            const int y = read_s16(74);
            if (companion_flight_item_ != item) {
                companion_flight_origin_ = {x, y};
                companion_flight_item_ = item;
            }
            const auto [start_x, start_y] = companion_flight_origin_;
            const int dx = 660 + 240 * button - start_x;
            const int dy = (button == 1 ? 920 : 1100) - start_y;
            const auto length = std::int64_t(dx) * dx + std::int64_t(dy) * dy;
            const auto distance = std::int64_t(x - start_x) * dx + std::int64_t(y - start_y) * dy;
            const int progress = length ? int(std::clamp(distance, std::int64_t(0), length) * 255 / length) : 0;
            // The native OoT icons sit a few authored pixels inside the MM
            // endpoints. Ease to those coordinates over the final flight.
            const int icon_x = 160 + x / 10 + (1 - button * 2) * progress / 255;
            const int icon_y = 120 - y / 10 + (button == 1 ? 6 : 8) * progress / 255;
            const int size = std::clamp(read_s16(78) / 10, 1, 64);
            if (icon_x >= 0 && icon_x + size <= 320 && icon_y >= 0 && icon_y + size <= 240) {
                companion_panel_publish_ = {5, std::uint8_t(icon_x >> 8), std::uint8_t(icon_x),
                    std::uint8_t(icon_y >> 8), std::uint8_t(icon_y), item, std::uint8_t(size),
                    std::uint8_t(std::clamp(read_s16(76), 0, 255)), std::uint8_t(progress)};
            }
        } else {
            companion_flight_item_ = 0xff;
        }
        if (!open) companion_visible_ = false;
        if (open && !companion_ready_)
            SDL_Log("retro-hub: original Majora's Mask pause menu ready");
        companion_ready_ = open;
    }
    if (pause_companion_.take_frame() && companion_visible_ && !companion_sync_pending_) {
        const auto* frame = pause_companion_.frame_info();
        if (frame && frame->width && frame->height && frame->pixel_format == RCORE_PIXEL_RGBA8) {
            constexpr unsigned width = 320, height = 240;
            const auto* pixels = static_cast<const std::uint8_t*>(pause_companion_.frame_pixels());
            companion_panel_.resize(width * height * 2);
            for (unsigned y = 0; y < height; ++y) {
                const auto row = std::size_t(y * frame->height / height) * frame->width;
                for (unsigned x = 0; x < width; ++x) {
                    const auto* src = pixels + 4 * (row + x * frame->width / width);
                    const auto pixel = (src[0] >> 3) << 11 | (src[1] >> 3) << 6 | (src[2] >> 3) << 1 | 1;
                    const auto dst = 2 * (y * width + x);
                    companion_panel_[dst] = static_cast<std::uint8_t>(pixel >> 8);
                    companion_panel_[dst + 1] = static_cast<std::uint8_t>(pixel);
                }
            }
        }
    }
    if (!companion_ready_ && pause_companion_.can_grant()) {
        rcore_pad pads[RCORE_MAX_SEATS]{};
        pads[0].struct_size = sizeof(rcore_pad);
        pads[0].connected = 1;
        if (companion_can_open_) pads[0].buttons = RCORE_PAD_START;
        const std::uint8_t snapshot[] = {0};
        pause_companion_.send_accessory(0, 1, snapshot, sizeof(snapshot));
#if defined(RETCOMM_LINK_PRESENTATION_SIZE)
        pause_companion_.grant(pads, presentation_width_, presentation_height_);
#else
        pause_companion_.grant(pads);
#endif
    }
}

void PlaySession::service_shop_portal(SDL_Window* window) {
    if (shop_destinations_.empty() || shop_acknowledge_ || !shop_request_) return;
    const std::uint32_t ordinal = shop_request_ >> 8;
    if (!ordinal || ordinal > shop_destinations_.size() || (shop_request_ & 0xff) >= 3) {
        finish_shop_visit("The selected memory is unavailable.");
        return;
    }
    const auto* destination = retcomm::find_romhack(shop_bases_, shop_destinations_[ordinal - 1]);
    if (!destination || !destination->tour || !destination->prepare_locally || !destination->error.empty()) {
        finish_shop_visit("The selected memory is unavailable.");
        return;
    }
    if (!shop_hold_) {
        shop_hold_ = true;
        sync_pause();
    }
    if (!destination->source_rom) {
        start_shop_visit(*destination, {});
        return;
    }
    const auto& source = *destination->source_rom;
    const fs::path source_dir = args_.data_dir / "tour-sources" / source.sha256;
    const TitleRom requirement{{}, true, source.bytes, source.sha256, source.name};
    if (shop_picker_) {
        fs::path chosen;
        {
            std::lock_guard lock(shop_picker_->mutex);
            if (!shop_picker_->done) return;
            chosen = std::move(shop_picker_->path);
        }
        shop_picker_.reset();
        if (chosen.empty()) {
            finish_shop_visit();
            return;
        }
        const auto check = check_rom(chosen, requirement);
        if (!check.ok) {
            finish_shop_visit("Choose the original " + source.name + ". " + check.error);
            return;
        }
        std::string error;
        if (!remember_rom(source_dir, chosen, &error))
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "retro-hub: could not remember tour source: %s", error.c_str());
        start_shop_visit(*destination, chosen);
    } else {
        const auto saved = remembered_rom(source_dir);
        if (!saved.empty() && check_rom(saved, requirement).ok) {
            start_shop_visit(*destination, saved);
            return;
        }
        static const SDL_DialogFileFilter filters[] = {{"Nintendo 64 ROM images", "z64"}};
        const auto props = SDL_CreateProperties();
        const std::string title = "Choose the original " + source.name + " ROM";
        SDL_SetStringProperty(props, SDL_PROP_FILE_DIALOG_TITLE_STRING, title.c_str());
        SDL_SetPointerProperty(props, SDL_PROP_FILE_DIALOG_WINDOW_POINTER, window);
        SDL_SetPointerProperty(props, SDL_PROP_FILE_DIALOG_FILTERS_POINTER,
                               const_cast<SDL_DialogFileFilter*>(filters));
        SDL_SetNumberProperty(props, SDL_PROP_FILE_DIALOG_NFILTERS_NUMBER, 1);
        shop_picker_ = std::make_shared<ShopRomChoice>();
        SDL_ShowFileDialogWithProperties(SDL_FILEDIALOG_OPENFILE, ShopRomChoice::complete,
                                         new std::shared_ptr<ShopRomChoice>(shop_picker_), props);
        SDL_DestroyProperties(props);
    }
}

void PlaySession::start_shop_visit(const retcomm::InstalledRomhack& destination, const fs::path& source) {
    auto args = args_;
    args.exploration_tour = args.prepare_base = true;
    args.options[retcomm::kRomhackOption] = destination.id;
    args.shop_companion_title = launch_spec_.title_dir;
    args.shop_mask_slot = (shop_request_ & 0xff) + 1;
    args.tour_source_rom = source;
    args.tour_source_name = destination.source_rom ? destination.source_rom->name : std::string{};
    args.review_entry_state.reset();
    args.tpak_rom = {};
    args.tpak_save = {};
    const auto pipeline_cache = launch_spec_.session_dir / "rdp_vk_pipeline_cache.bin";
    args.env.push_back("N64LLR_RDP_PIPELINE_CACHE_SEED=" + corelink::path_utf8(pipeline_cache));
    auto visit = std::make_unique<PlaySession>();
    const auto session_dir = launch_spec_.session_dir / ("shop-tour-" + std::to_string(SDL_GetPerformanceCounter()));
    std::error_code ec;
    fs::create_directories(session_dir, ec);
    std::string error;
    if (ec || !visit->start(args, launch_spec_.runner, session_dir, {}, &error)) {
        finish_shop_visit(ec ? ec.message() : error);
        return;
    }
    shop_pause_on_arrival_ = menu_open_;
    shop_visit_ = std::move(visit);
    SDL_Log("retro-hub: entered shop tour %s", destination.id.c_str());
}

void PlaySession::finish_shop_visit(std::string problem) {
    if (shop_visit_) {
        completed_visit_fields_ += shop_visit_->review_field();
        if (shop_visit_->menu_open_ != menu_open_) set_paused(shop_visit_->menu_open_);
        shop_visit_.reset();
        rcore_pad pads[RCORE_MAX_SEATS];
        fill_pads(pads);
        guard_.arm(pads, kSeats);
    }
    shop_hold_ = false;
    shop_pause_on_arrival_ = false;
    shop_acknowledge_ = true;
    if (!problem.empty()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "retro-hub: shop tour: %s", problem.c_str());
        shop_message_ = "Could not enter the memory. " + problem;
        shop_message_until_ = SDL_GetTicksNS() + 6 * kNsPerSec;
    }
    sync_pause();
}

void PlaySession::request_companion_snapshot() {
    if (shop_acknowledge_) {
        const std::uint8_t request[] = {8};
        link_.send_accessory(0, 1, request, sizeof(request));
    } else if (shop_has_mailbox_ && !shop_host_ready_ && (args_.shop_mask_slot || !shop_destinations_.empty())) {
        const std::uint8_t request[] = {7, static_cast<std::uint8_t>(args_.shop_mask_slot.value_or(0))};
        link_.send_accessory(0, 1, request, sizeof(request));
    } else {
        const std::uint8_t request[] = {0};
        link_.send_accessory(0, 1, request, sizeof(request));
    }
}

bool PlaySession::handle_event(const SDL_Event& e) {
    if (shop_visit_) return shop_visit_->handle_event(e);
    if (shop_hold_) return false;
    // A KEY_UP lost to a focus change must not leave turbo stuck on.
    if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST) turbo_key_ = turbo_ = false;
    if (link_.state() != corelink::LinkState::Ready) return false;
    // The browser, while open, has the keyboard and the pads to itself.

    // The keyboard shortcuts as bound (PlayPrefs::hotkeys, the settings
    // page's Hotkeys panel); F1 and keypad +/- always work too. Controller
    // shortcuts are read each frame in poll_host_combos().
    const HostHotkeys& hk = prefs_.hotkeys;
    auto is = [&](HostAction a) {
        const SDL_Scancode k = hk.key[static_cast<size_t>(a)];
        return k != SDL_SCANCODE_UNKNOWN && e.key.scancode == k;
    };
    // No Guide: Steam (and the OS) keep it for themselves on most setups; the
    // pad's way in is L3 + R3 or the Function combo (poll_host_combos).
    const bool toggle = e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat &&
                        (is(HostAction::Menu) || e.key.key == SDLK_F1);
    if (toggle) {
        set_paused(!menu_open_);
        return true;
    }
    if (menu_open_ && e.type==SDL_EVENT_KEY_DOWN && !e.key.repeat && e.key.key==SDLK_TAB &&
        (menu_page_==MenuPage::States || menu_page_==MenuPage::Replays)) {
        if (toggle_browser_page(menu_page_)==MenuPage::Replays) open_replays(); else open_states();
        return true;
    }
    if (e.type != SDL_EVENT_KEY_DOWN && e.type != SDL_EVENT_KEY_UP) return false;
    const bool down = e.type == SDL_EVENT_KEY_DOWN;
    if (is(HostAction::ShowFps)) {
        if (down && !e.key.repeat) set_show_fps(!prefs_.show_fps);
        return true;
    }
    if (is(HostAction::SaveStates)) {
        if (down && !e.key.repeat) {
            if (menu_open_ && menu_page_!=MenuPage::Main) set_paused(false);
            else open_states();
        }
        return true;
    }
    if (is(HostAction::ReplayRecord)) {
        if (down && !e.key.repeat) toggle_recording();
        return true;
    }
    if (is(HostAction::Turbo)) { // held
        if (menu_open_) return false;
        if (!e.key.repeat) turbo_key_ = down;
        return true;
    }
    if (is(HostAction::VolumeUp) || e.key.key == SDLK_KP_PLUS) {
        if (down) set_volume(prefs_.volume + kVolumeStep);
        return true;
    }
    if (is(HostAction::VolumeDown) || e.key.key == SDLK_KP_MINUS) {
        if (down) set_volume(prefs_.volume - kVolumeStep);
        return true;
    }
    return false;
}

std::string PlaySession::shortcut_text(HostAction a) const {
    const SDL_Scancode k = prefs_.hotkeys.key[static_cast<size_t>(a)];
    const std::string combo = pad_source_label(prefs_.hotkeys.combo[static_cast<size_t>(a)]);
    std::string out = k == SDL_SCANCODE_UNKNOWN ? std::string() : SDL_GetScancodeName(k);
    if (!combo.empty()) out += (out.empty() ? "" : " or ") + std::string("Function+") + combo;
    return out;
}

// The controller shortcuts, on every seat's pad: its Function input held plus
// the action's button (edges, except Turbo, which is held), and L3 + R3
// together for the menu. A seat holding Function sends the game no buttons
// (fill_pads_from_input), so a shortcut never presses one.
void PlaySession::poll_host_combos() {
    const HostHotkeys& hk = prefs_.hotkeys;
    std::array<bool, kHostActionCount> held{};
    bool l3r3 = false;
    for (const SeatPadState& s : seat_pad_states(args_.input)) {
        if (!s.pad) continue;
        if (SDL_GetGamepadButton(s.pad, SDL_GAMEPAD_BUTTON_LEFT_STICK) &&
            SDL_GetGamepadButton(s.pad, SDL_GAMEPAD_BUTTON_RIGHT_STICK))
            l3r3 = true;
        if (!s.function) continue;
        for (int a = 0; a < kHostActionCount; ++a)
            if (pad_source_down(s.pad, hk.combo[static_cast<size_t>(a)])) held[static_cast<size_t>(a)] = true;
    }
    auto edge = [&](HostAction a) {
        return held[static_cast<size_t>(a)] && !combo_prev_[static_cast<size_t>(a)];
    };
    const bool menu = (l3r3 && !l3r3_prev_) || edge(HostAction::Menu);
    l3r3_prev_ = l3r3;
    if (menu) set_paused(!menu_open_);
    if (edge(HostAction::SaveStates)) {
        if (menu_open_ && menu_page_ != MenuPage::Main) set_paused(false);
        else open_states();
    }
    if (edge(HostAction::ReplayRecord)) toggle_recording();
    if (edge(HostAction::ShowFps)) set_show_fps(!prefs_.show_fps);
    if (edge(HostAction::VolumeUp)) set_volume(prefs_.volume + kVolumeStep);
    if (edge(HostAction::VolumeDown)) set_volume(prefs_.volume - kVolumeStep);
    // The combo toggles turbo (the key is held instead).
    if (edge(HostAction::Turbo) && !menu_open_) turbo_pad_ = !turbo_pad_;
    combo_prev_ = held;
}

void PlaySession::set_paused(bool paused) {
    if (paused && !menu_open_) {
        menu_focus_ = true;
        menu_page_ = MenuPage::Main;
        states_view_ = -1;
        states_confirm_ = -1;
    }
    if (!paused && menu_open_) {
        // Closing: whatever is held now stays out of the game until released, so
        // the press that chose Resume (or loaded a slot) is not also the game's.
        rcore_pad pads[RCORE_MAX_SEATS];
        fill_pads(pads);
        guard_.arm(pads, kSeats);
    }
    menu_open_ = paused;
    sync_pause();
}

// Offline the quick menu and the save-state browser pause (HOST_LIFECYCLE.md):
// no grants, no sound.
void PlaySession::sync_pause() {
    const bool want = paused();
    if (want) next_grant_ns_ = 0;
    if (was_paused_ && !want) osd_.restart_fps(); // the pause is not a slow frame
    was_paused_ = want;
    if (!audio_ || want == audio_paused_) return;
    if (want) SDL_PauseAudioStreamDevice(audio_);
    else SDL_ResumeAudioStreamDevice(audio_);
    audio_paused_ = want;
}

void PlaySession::set_volume(int percent) {
    prefs_.volume = std::clamp(percent, 0, 100);
    if (audio_) SDL_SetAudioStreamGain(audio_, float(prefs_.volume) / 100.0f);
    osd_.show_volume(prefs_.volume, SDL_GetTicksNS());
    save_prefs();
}

void PlaySession::set_show_fps(bool on) {
    prefs_.show_fps = on;
    osd_.set_fps_visible(on);
    save_prefs();
}

void PlaySession::save_prefs() {
    if (args_.data_dir.empty()) return;
    std::string err;
    if (!save_play_prefs(args_.data_dir, prefs_, &err)) {
        SDL_Log("retro-hub: play settings not saved: %s", err.c_str());
    }
}

// The hotkey's way in: the quick menu, on its Save states page. A core without
// savestates, or a runner from before link 1.1, gets a toast instead.
void PlaySession::open_states() {
    if (netplay_) {
        osd_.toast("Save states are off during a netplay match", SDL_GetTicksNS(), 3000);
        return;
    }
    const corelink::CoreIdentity& id = link_.identity();
    if (!link_.states_supported()) {
        const std::string why =
            !corelink::link_has_savestates(id.protocol_minor)
                ? "Save states need a newer retro-core-runner"
                                  : id.core_id + " has no save states";
        osd_.toast(why, SDL_GetTicksNS(), 3000);
        return;
    }
    if (!states_configured_) {
        states_.configure(states_dir_, id.core_id, id.sha256);
        states_configured_ = true;
    }
    states_.refresh();
    states_.clear_status();
    if (!menu_open_) set_paused(true);
    menu_page_ = MenuPage::States;
    states_view_ = -1;
    states_confirm_ = -1;
}

void PlaySession::service_states() {
    const std::uint64_t now = SDL_GetTicksNS();
    using Req = StatesBrowser::Request;
    if (state_request_.kind == Req::None) state_request_ = states_.take_request();
    if (state_request_.kind != Req::None && !link_.state_pending()) {
        const bool save = state_request_.kind == Req::Save;
        // The frame in flight finishes first: a state is taken between frames.
        if (link_.state() != corelink::LinkState::Ready) {
            states_.finish(false, save, "the game stopped");
            state_request_ = Req{};
        } else if (link_.can_request_state()) {
            std::vector<std::uint8_t> thumbnail;
            if (save && corelink::link_has_gpu_frames(link_.identity().protocol_minor)) {
                upload_frame();
                if (gpu_frames_.stats().pictures) {
                    std::uint32_t w = 0, h = 0;
                    const auto pixels = picture_.snapshot(w, h);
                    if (!pixels.empty()) thumbnail = retro::state::make_thumbnail(pixels.data(), w, h, w * 4);
                }
            }
            const bool sent = save ? link_.request_save_state(state_request_.path, thumbnail)
                                   : link_.request_load_state(state_request_.path);
            if (sent && diagnostics_recording_ &&
                link_.replay_status().state == corelink::ReplayState::Recording)
                diagnostics_pending_ = true;
            if (!sent) states_.finish(false, save, "the link could not send the request");
            state_request_ = Req{};
        }
    }
    if (std::optional<corelink::StateResult> r = link_.take_state_result()) {
        SDL_Log("retro-hub: state %s %s: %s", r->save ? "save" : "load",
                r->path.string().c_str(), r->ok ? "ok" : r->detail.c_str());
        states_.finish(r->ok, r->save, r->detail);
        if (r->ok) osd_.toast(states_.status(), now);
        if (r->ok && !r->save) next_grant_ns_ = 0;
    }
    // A load that worked puts the player back in the game.
    if (states_.take_loaded()) set_paused(false);
}

void PlaySession::fill_pads(rcore_pad pads[RCORE_MAX_SEATS]) {
    // The platform's seats: which device each port reads, and its map.
    fill_pads_from_input(args_.input, pads, kSeats);
}

void PlaySession::grant(std::uint64_t) {
    rcore_pad pads[RCORE_MAX_SEATS];
    fill_pads(pads);
    guard_.apply(pads, kSeats);
    // In a match, a player in the menu holds nothing (the game runs on).
    if (netplay_ && menu_open_) {
        for (rcore_pad& p : pads) {
            const std::uint32_t connected = p.connected;
            p = rcore_pad{};
            p.struct_size = sizeof(rcore_pad);
            p.connected = connected;
        }
    }
    grant_gameplay(pads);
}

bool PlaySession::grant_gameplay(rcore_pad pads[RCORE_MAX_SEATS]) {
    const auto requested = pads[0];
    bool companion_only = false;
    if (companion_enabled_) {
        const bool toggle = pads[0].axes[RCORE_AXIS_RY] >= 16384;
        if (toggle && !companion_toggle_held_ && companion_main_paused_ && companion_ready_ &&
            !companion_resume_pending_) {
            companion_visible_ = !companion_visible_;
            companion_sync_pending_ = companion_visible_;
            companion_panel_.clear();
        }
        if (companion_visible_ && (pads[0].buttons & RCORE_PAD_START)) {
            companion_resume_pending_ = true;
            companion_visible_ = companion_sync_pending_ = false;
            companion_panel_.clear();
        }
        companion_toggle_held_ = toggle;
        if (toggle && companion_main_paused_) pads[0].axes[RCORE_AXIS_RY] = 0;
        const std::uint8_t snapshot[] = {0};
        constexpr std::size_t chunk = 320 * 240 * 2 / 3;
        const bool request_world = companion_visible_ && companion_world_.size() != 3 * chunk;
        if (request_world) {
            if (companion_world_requested_) return false;
            const std::uint8_t request[] = {3};
            if (!link_.send_accessory(0, 1, request, sizeof(request))) return false;
            companion_world_requested_ = true;
            pads[0] = {};
            pads[0].struct_size = sizeof(rcore_pad);
            pads[0].connected = 1;
        } else if (companion_visible_) {
            if (!pause_companion_.can_grant()) return false;
            if (companion_sync_pending_) {
                std::vector<std::uint8_t> packet(2 + chunk);
                packet[0] = 4;
                for (unsigned part = 0; part < 3; ++part) {
                    packet[1] = static_cast<std::uint8_t>(part);
                    std::copy_n(companion_world_.begin() + part * chunk, chunk, packet.begin() + 2);
                    if (!pause_companion_.send_accessory(0, 1, packet.data(), packet.size())) {
                        companion_visible_ = companion_sync_pending_ = false;
                        return false;
                    }
                }
                std::array<std::uint8_t, 55> update{};
                update[0] = 2;
                std::copy(companion_inventory_.begin(), companion_inventory_.end(), update.begin() + 1);
                // The ROM preparer supplies the stock slot and the native MM ID.
                // Retain MM-only items, and reflect possession and ammunition for shared items.
                for (unsigned slot = 0; slot < 24; ++slot) {
                    const auto source = companion_inventory_map_[slot * 2];
                    if (source >= 24) continue;
                    const auto id = companion_inventory_map_[slot * 2 + 1];
                    const auto item = main_inventory_[source];
                    auto& target = update[1 + slot];
                    target = item == 0xff ? 0xff : id;
                    if (id == 0x12 && item >= 0x14 && item <= 0x20)
                        target = companion_inventory_map_[48 + item - 0x14];
                    if (source < 16) update[25 + slot] = main_inventory_[24 + source];
                }
                // Seed the native MM page's equipped highlights from OoT.
                // Subsequent changes are requests against those same C slots.
                for (unsigned button = 0; button < 3; ++button) {
                    auto item = std::uint8_t{0xff};
                    auto slot = std::uint8_t{0xff};
                    const auto special = main_special_[button];
                    const auto native = main_items_[button];
                    if (special >= 1 && special <= 4) {
                        item = 0x31 + special;
                    } else if (special >= 0x36 && special <= 0x49) {
                        item = special;
                    }
                    if (item != 0xff) {
                        const auto first = companion_inventory_map_.begin() + 61;
                        const auto found = std::find(first, companion_inventory_map_.end(), item);
                        if (found != companion_inventory_map_.end()) slot = 24 + (found - first);
                    } else if (special == 0x4a || special == 0x4b) {
                        slot = 22 + (special - 0x4a);
                        item = update[1 + slot];
                    } else if (special) {
                        if (const auto found = std::find(update.begin() + 1, update.begin() + 25, special);
                            found != update.begin() + 25) {
                            item = special;
                            slot = found - (update.begin() + 1);
                        }
                    } else if (native >= 0x38 && native <= 0x3a) {
                        item = 0x4a + (native - 0x38);
                        slot = 1; // The elemental-arrow item is equipped in the bow slot.
                    } else if (native != 0xff) {
                        for (unsigned idx = 0; idx < 24; ++idx) {
                            if (idx >= 2 && idx <= 4) continue;
                            if (companion_inventory_map_[2 * idx] != main_slots_[button]) continue;
                            item = update[1 + idx];
                            if (item != 0xff) slot = idx;
                            break;
                        }
                    }
                    update[49 + button] = item;
                    update[52 + button] = slot;
                }
                if (!pause_companion_.send_accessory(0, 1, update.data(), update.size())) {
                    companion_visible_ = companion_sync_pending_ = false;
                    return false;
                }
                companion_sync_sent_ = true;
            } else {
                pause_companion_.send_accessory(0, 1, snapshot, sizeof(snapshot));
            }
#if defined(RETCOMM_LINK_PRESENTATION_SIZE)
            if (!pause_companion_.grant(pads, presentation_width_, presentation_height_)) return false;
#else
            if (!pause_companion_.grant(pads)) return false;
#endif
            // The OoT pause state and its displayed picture are retained.
            // A sent request may need several fields to reach a pause update.
            companion_only = companion_panel_.empty() && companion_equips_.empty() && !companion_equip_in_flight_;
            if (companion_only) {
                ++companion_only_fields_;
                companion_only_target_ = pause_companion_.frames_granted();
            } else {
                pads[0] = {};
                pads[0].struct_size = sizeof(rcore_pad);
                pads[0].connected = 1;
            }
        }
        if (!companion_only && !request_world) {
            if (!companion_visible_ && companion_panel_published_ && !companion_resume_pending_) {
                const std::uint8_t dismiss[] = {6};
                if (!link_.send_accessory(0, 1, dismiss, sizeof(dismiss))) return false;
                companion_panel_published_ = false;
            } else if (!companion_equip_in_flight_ && !companion_equips_.empty()) {
                const auto& equipment = companion_equips_.front();
                if (link_.send_accessory(0, 1, equipment.data(), equipment.size())) {
                    companion_equip_in_flight_ = equipment;
                    companion_equips_.pop_front();
                }
            } else if (companion_visible_ && !companion_panel_.empty()) {
                std::vector<std::uint8_t> packet(2 + chunk);
                packet[0] = 4;
                for (unsigned part = 0; part < 3; ++part) {
                    packet[1] = static_cast<std::uint8_t>(part);
                    std::copy_n(companion_panel_.begin() + part * chunk, chunk, packet.begin() + 2);
                    if (!link_.send_accessory(0, 1, packet.data(), packet.size())) return false;
                }
                const size_t publish_size = companion_sprite_protocol_ ? companion_panel_publish_.size() : 1;
                if (!link_.send_accessory(0, 1, companion_panel_publish_.data(), publish_size)) return false;
                companion_panel_published_ = true;
                companion_panel_.clear();
            } else {
                request_companion_snapshot();
            }
            if (companion_equip_in_flight_ || !companion_equips_.empty()) {
                pads[0] = {};
                pads[0].struct_size = sizeof(rcore_pad);
                pads[0].connected = 1;
            } else if (companion_resume_pending_ && companion_main_paused_) {
                // Keep Start down until a native pause update observes it.
                pads[0].buttons |= RCORE_PAD_START;
            }
        }
    } else if (args_.shop_mask_slot) {
        request_companion_snapshot();
    }
#if defined(RETCOMM_LINK_PRESENTATION_SIZE)
    const bool granted = companion_only || link_.grant(pads, presentation_width_, presentation_height_);
#else
    const bool granted = companion_only || link_.grant(pads);
#endif
    if (granted && companion_inputs_.is_open() && companion_inputs_) {
        const auto field = ++companion_input_field_;
        companion_inputs_ << field << '\t' << requested.buttons << '\t'
            << requested.axes[RCORE_AXIS_LX] << '\t' << requested.axes[RCORE_AXIS_LY] << '\t'
            << requested.axes[RCORE_AXIS_RX] << '\t' << requested.axes[RCORE_AXIS_RY] << '\t'
            << presentation_width_ << '\t' << presentation_height_ << '\t'
            << (companion_visible_ && !companion_sync_pending_ ? "mm" : "oot") << '\t'
            << SDL_GetTicksNS() - companion_input_start_ns_ << '\t' << companion_pause_state_ << '\n';
        if (field == 1 || field % 120 == 0) companion_inputs_.flush();
    }
    return granted;
}

// Turbo: grant again as soon as a frame is done, for most of a hub frame, and
// throw the sound away (pump_audio). The machine runs exactly the frames it
// always would; only the host stops holding it back.
void PlaySession::run_turbo() {
    const std::uint64_t until = SDL_GetTicksNS() + kTurboBudgetNs;
    while (link_.state() == corelink::LinkState::Ready && !paused() && !link_.state_pending()) {
        if (link_.can_grant()) grant(SDL_GetTicksNS());
        link_.pump(1);
        note_frames(SDL_GetTicksNS());
        pump_audio();
        if (SDL_GetTicksNS() >= until) break;
    }
}

// Vsync goes off with turbo and comes back after it. A present that waits for
// the display leaves one grant window per refresh, so a core that takes longer
// than kTurboBudgetNs a frame finished each frame inside the wait and got the
// next grant only on the next refresh: 60 fps on a 60 Hz screen, whatever the
// core could do (n64lle, about 12.5 ms a frame, ran exactly that).
void PlaySession::set_turbo_running(bool on) {
    turbo_running_ = on;
    // Turbo's sound (keep_turbo_sound) starts a stretch afresh; when turbo
    // ends, the stretch in progress fades out before the game's own sound.
    if (!on) end_turbo_stretch();
    turbo_keeping_ = false;
    turbo_tail_.clear();
    if (on) {
        if (audio_) SDL_ClearAudioStream(audio_); // no stale sound
        int interval = 0;
        if (SDL_GL_GetSwapInterval(&interval) && interval != 0 && SDL_GL_SetSwapInterval(0))
            saved_swap_interval_ = interval;
    } else if (saved_swap_interval_) {
        SDL_GL_SetSwapInterval(*saved_swap_interval_);
        saved_swap_interval_.reset();
    }
}

// The link's running totals, for the readout (Retro-Runtime docs/OVERLAY.md):
// frames done give VI, the game's own count FPS, and the runner's run_frame
// time ms/VI. A 2.1 runner sends neither of the last two; those rows read --.
void PlaySession::note_frames(std::uint64_t now) {
    const corelink::FrameStats& s = link_.frame_stats();
    osd_.note_counters(now, {link_.frames_done(), s.game_frame, s.work_ns});
}

double PlaySession::audio_queued_ms() const {
    if (!audio_ || !audio_hz_) return 0.0;
    return SDL_GetAudioStreamQueued(audio_) / (double(audio_hz_) * 4.0) * 1000.0;
}

bool PlaySession::audio_queue_full() const {
    return audio_ && audio_hz_ && audio_queued_ms() >= kTargetQueuedMs;
}

// A frame still running when the hub frame starts would get its successor's
// grant only on the next refresh: one grant window per present, so a core
// whose frames alternate either side of the refresh period (n64lle's Pokemon
// Stadium flyover: about 14 / 18.5 ms a field against 16.7) lost a whole
// refresh on every long one and read 50 fps while averaging above 60. Wait
// for it here, up to half a frame period, so it is shown and the next one is
// granted before this hub frame draws; the present still makes the same
// vsync. Only when the next grant would be due: a full audio queue means
// nothing is gained by waiting.
void PlaySession::await_late_frame() {
    if (paused() || link_.state_pending() || audio_queue_full()) return;
    std::uint32_t num = 0, den = 0;
    const std::uint64_t period =
        link_.frame_rate(num, den) ? std::uint64_t(den) * kNsPerSec / num : kFallbackFrameNs;
    const std::uint64_t until = SDL_GetTicksNS() + period / 2;
    while (link_.state() == corelink::LinkState::Ready &&
           link_.frames_granted() > link_.frames_done()) {
        const std::uint64_t now = SDL_GetTicksNS();
        if (now >= until) break;
        // pump() returns at the first message of any kind; loop to FrameDone.
        link_.pump(int((until - now + 999999) / 1000000));
    }
}

void PlaySession::grant_if_due() {
    if (paused() || !link_.can_grant()) return;
    const std::uint64_t now = SDL_GetTicksNS();
    bool due;
    if (audio_ && audio_hz_) {
        // The core's audio clock paces it: grant while the queue is short.
        due = !audio_queue_full();
    } else {
        // No audio to follow: the core's stated frame rate, else 60 Hz.
        std::uint32_t num = 0, den = 0;
        const std::uint64_t period =
            link_.frame_rate(num, den) ? std::uint64_t(den) * kNsPerSec / num : kFallbackFrameNs;
        if (next_grant_ns_ == 0 || now > next_grant_ns_ + 100000000ull) next_grant_ns_ = now;
        due = now >= next_grant_ns_;
        if (due) next_grant_ns_ += period;
    }
    if (!due) return;
    grant(now);
}

void PlaySession::pump_audio() {
    auto& active_link = companion_visible_ ? pause_companion_ : link_;
    const std::uint32_t hz = active_link.audio_rate();
    if (hz && hz != audio_hz_ && SDL_WasInit(SDL_INIT_AUDIO)) {
        const SDL_AudioSpec spec{SDL_AUDIO_S16, 2, static_cast<int>(hz)};
        if (!audio_) {
            audio_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr,
                                               nullptr);
            if (audio_) {
                SDL_SetAudioStreamGain(audio_, float(prefs_.volume) / 100.0f);
                audio_paused_ = true; // opened paused
                sync_pause();
            }
        } else {
            // A guest may change its DAC rate mid-run; SDL resamples.
            SDL_SetAudioStreamFormat(audio_, &spec, nullptr);
        }
        audio_hz_ = hz;
    }
    audio_buf_.resize(4096 * 2);
    for (;;) {
        const std::size_t n = active_link.drain_audio(audio_buf_.data(), 4096);
        if (!n) break;
        if (!audio_) continue;
        if (!turbo_) SDL_PutAudioStreamData(audio_, audio_buf_.data(), static_cast<int>(n * 4));
        else if (prefs_.turbo_sound) keep_turbo_sound(audio_buf_.data(), n);
    }
}

// Turbo makes sound faster than it can be played. Speeding the playback up
// raises its pitch and distorts it; instead the sound stays at its own pitch
// and is kept in stretches, the rest skipped, the way emulators fast-forward.
// A stretch starts (fading in) once the queue is below kTurboSoundLowMs and
// ends (its held-back tail fading out) once it is past kTurboSoundHighMs.
void PlaySession::keep_turbo_sound(std::int16_t* s, std::size_t frames) {
    const double q = audio_queued_ms();
    const std::size_t fade = std::max<std::size_t>(1, static_cast<std::size_t>(audio_hz_ * kTurboFadeMs / 1000.0));
    if (!turbo_keeping_) {
        if (q > kTurboSoundLowMs) return; // still playing the last stretch: skip
        turbo_keeping_ = true;
        const std::size_t in = std::min(fade, frames);
        for (std::size_t i = 0; i < in; ++i) {
            const float g = float(i) / float(in);
            s[2 * i] = static_cast<std::int16_t>(s[2 * i] * g);
            s[2 * i + 1] = static_cast<std::int16_t>(s[2 * i + 1] * g);
        }
    } else if (q > kTurboSoundHighMs) {
        end_turbo_stretch(); // this chunk is skipped
        return;
    }
    // Carry on: the last chunk's tail, then this one less its own tail.
    if (!turbo_tail_.empty())
        SDL_PutAudioStreamData(audio_, turbo_tail_.data(), static_cast<int>(turbo_tail_.size() * 2));
    const std::size_t keep = frames > fade ? frames - fade : 0;
    SDL_PutAudioStreamData(audio_, s, static_cast<int>(keep * 4));
    turbo_tail_.assign(s + keep * 2, s + frames * 2);
}

// The stretch in progress ends: its held-back tail fades out and is queued.
void PlaySession::end_turbo_stretch() {
    if (audio_ && !turbo_tail_.empty()) {
        const std::size_t n = turbo_tail_.size() / 2;
        for (std::size_t i = 0; i < n; ++i) {
            const float g = 1.f - float(i + 1) / float(n);
            turbo_tail_[2 * i] = static_cast<std::int16_t>(turbo_tail_[2 * i] * g);
            turbo_tail_[2 * i + 1] = static_cast<std::int16_t>(turbo_tail_[2 * i + 1] * g);
        }
        SDL_PutAudioStreamData(audio_, turbo_tail_.data(), static_cast<int>(turbo_tail_.size() * 2));
    }
    turbo_tail_.clear();
    turbo_keeping_ = false;
}

void PlaySession::upload_frame() {
    const bool cpu = link_.take_frame();
    const auto* f = cpu ? link_.frame_info() : nullptr;
    // The two transports share the monotonically increasing grant number.
    // Consume and release every GPU picture, but never replace a newer one.
    const auto cutoff = f ? std::max(picture_frame_, f->frame_number) : picture_frame_;
    picture_frame_ = gpu_frames_.pump(link_, picture_, cutoff);
    if (f && f->width && f->height && f->frame_number >= picture_frame_) {
        const bool uploaded = f->pixel_format == RCORE_PIXEL_RGBA8_X2
            ? picture_.upload_pixel_pairs(link_.frame_pixels(), f->width, f->height,
                                           f->aspect_num, f->aspect_den)
            : (picture_.upload(link_.frame_pixels(), f->width, f->height,
                               f->aspect_num, f->aspect_den), true);
        if (uploaded) picture_frame_ = f->frame_number;
        else SDL_Log("retro-hub: exact CPU pixel-pair reconstruction failed");
    }
}

void PlaySession::tick(SDL_Window* window) {
    if (shop_visit_) {
        shop_visit_->tick(window);
        if (shop_pause_on_arrival_ && shop_visit_->shop_mode_ == kShopVisitActive && !shop_visit_->picture_.empty()) {
            shop_visit_->set_paused(true);
            shop_pause_on_arrival_ = false;
        }
        if (shop_visit_->user_quit_) {
            finished_ = true;
        } else if (shop_visit_->shop_request_ == kShopReturn) {
            SDL_Log("retro-hub: returned to Happy Mask Shop from %s",
                    shop_visit_->args_.options.at(retcomm::kRomhackOption).c_str());
            finish_shop_visit();
        } else if (shop_visit_->link_.state() == corelink::LinkState::Ended) {
            finish_shop_visit(shop_visit_->link_.exit_reason());
        }
        return;
    }
    // Physical drawable pixels before Picture's aspect letterbox. Sample after
    // events, before any grant (including turbo), rather than last frame's UI.
    int width = 0, height = 0;
    if (window && !(SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED))
        SDL_GetWindowSizeInPixels(window, &width, &height);
    presentation_width_ = width > 0 && height > 0 ? static_cast<std::uint32_t>(width) : 0;
    presentation_height_ = width > 0 && height > 0 ? static_cast<std::uint32_t>(height) : 0;
    link_.pump(0);
    service_pause_companion();
    service_shop_portal(window);
    if (shop_hold_) {
        upload_frame();
        if (turbo_running_) set_turbo_running(false);
        return;
    }
    const bool ready = link_.state() == corelink::LinkState::Ready;
    if (ready) poll_host_combos();
    if (ready && vru_.seat >= 0) service_vru();
    // Turbo while its key or combo is held, and never behind a menu. Worked
    // out before the Ended check, so a game that stops mid-turbo gets its
    // vsync back (set_turbo_running).
    turbo_ = (turbo_key_ || turbo_pad_) && ready && !paused() && !netplay_;
    if (turbo_ != turbo_running_) set_turbo_running(turbo_);
    osd_.set_turbo(turbo_);
    if (link_.state() == corelink::LinkState::Ended) {
        if (audio_) SDL_PauseAudioStreamDevice(audio_);
        if (companion_inputs_.is_open()) companion_inputs_.close();
        if (states_.busy()) states_.finish(false, false, "the game stopped");
        return;
    }
    if (ready) {
        service_replays();
        service_states();
    }
    sync_pause();
    if (!turbo_) await_late_frame();
    pump_audio();
    note_frames(SDL_GetTicksNS());
    upload_frame();
    if (turbo_) run_turbo();
    else grant_if_due();
    const std::uint64_t now = SDL_GetTicksNS();
    if (now - last_persist_ns_ > kPersistEveryNs) {
        link_.persist_saves();
        last_persist_ns_ = now;
    }
}

void PlaySession::draw() {
    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    ImDrawList* bg = ImGui::GetBackgroundDrawList();
    if (shop_visit_) {
        if (shop_visit_->shop_mode_ >= kShopVisitActive && !shop_visit_->picture_.empty()) {
            shop_visit_->draw();
        } else {
            bg->AddRectFilled(ImVec2(0, 0), disp, IM_COL32_WHITE);
        }
        return;
    }
    bg->AddRectFilled(ImVec2(0, 0), disp, IM_COL32(0, 0, 0, 255));
    // Letterboxed to the core's stated aspect, scaled as the player chose
    // (hub_picture.hpp).
    // The overlay's own flat layer dims the picture; the older menu greys it.
    const bool grey = paused() && !overlay::enabled();
    const ImU32 tint = grey ? IM_COL32(110, 110, 110, 255) : IM_COL32_WHITE;
    picture_.draw(bg, tint);
    switch (link_.state()) {
        case corelink::LinkState::Starting:
        case corelink::LinkState::Idle:
            draw_loading();
            break;
        case corelink::LinkState::Ended:
            if (user_quit_) finished_ = true;
            else if (!link_.exit_code() && link_.replay_status().state==corelink::ReplayState::Complete) draw_replay_ended();
            else if (netplay_ && link_.exit_code() == 4) draw_match_ended();
            else draw_fault();
            break;
        case corelink::LinkState::Ready:
            draw_overlay();
            if (menu_open_ && !shop_hold_) draw_menu();
#if defined(__ANDROID__)
            else if (!shop_hold_) draw_menu_handle();
#endif
            if (SDL_GetTicksNS() < shop_message_until_) {
                const auto size = ImGui::CalcTextSize(shop_message_.c_str());
                const ImVec2 pos((disp.x - size.x) * 0.5f, disp.y - size.y - 24.f);
                bg->AddRectFilled(ImVec2(pos.x - 8.f, pos.y - 5.f),
                                  ImVec2(pos.x + size.x + 8.f, pos.y + size.y + 5.f), IM_COL32(0, 0, 0, 220), 4.f);
                bg->AddText(pos, IM_COL32_WHITE, shop_message_.c_str());
            }
            break;
    }
}

// Retro-Runtime's overlay, as it hands it over: one texture per layer,
// re-uploaded when the layer's pixels change, drawn where place() says, over
// the picture and under the hub's own windows.
void PlaySession::toggle_recording() {
    if (netplay_ || !link_.replays_supported()) {
        osd_.toast("Replay recording needs a compatible runner and core save states",SDL_GetTicksNS());
        return;
    }
    if (link_.replay_pending() || recording_request_) return;
    const auto state=link_.replay_status().state;
    if (state==corelink::ReplayState::Playing) {
        osd_.toast("Recording is off during replay playback",SDL_GetTicksNS()); return;
    }
    diagnostics_pending_ = false;
    diagnostics_recording_ = false;
    recording_request_=state!=corelink::ReplayState::Recording;
}

void PlaySession::service_replays() {
    if (replays_refresh_) { replays_refresh_=false; refresh_replays(); }
    const auto& status=link_.replay_status();
    if (status.state!=replay_seen_) {
        replay_seen_=status.state;
        if (status.state==corelink::ReplayState::Saved) { replay_message_="Replay saved"; finish_replay_preview(); refresh_replays(); }
        else if (status.state==corelink::ReplayState::Failed) { replay_message_=status.detail; replay_preview_.reset(); }
        else if (status.state==corelink::ReplayState::TakenOver) replay_message_="Live input took over";
        else if (status.state==corelink::ReplayState::Recording) replay_message_="Recording replay";
        else replay_message_.clear();
        if (!replay_message_.empty() && !diagnostics_recording_)
            osd_.toast(replay_message_,SDL_GetTicksNS(),3000);
    }
    if (diagnostics_pending_ && !paused() && link_.can_grant()) {
        diagnostics_pending_ = false;
        if (link_.replays_supported() && !recording_request_ &&
            (status.state == corelink::ReplayState::Idle || status.state == corelink::ReplayState::Saved)) {
            diagnostics_recording_ = true;
            recording_request_ = true;
        }
    }
    if (recording_request_ && link_.can_grant()) {
        const bool record=*recording_request_;
        std::error_code ec;
        fs::create_directories(replays_dir_,ec);
        const auto path=replays_dir_/("replay-"+std::to_string(SDL_GetTicksNS())+".route");
        std::optional<ReplayInfo> preview;
        if (record && !ec) {
            ReplayInfo info; info.path=path;
            info.title=args_.title_name.empty() ? corelink::utf8_path(args_.rom).stem().u8string() : args_.title_name;
            info.saved_unix=std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
            link_.frame_rate(info.rate_num,info.rate_den);
            upload_frame(); // same latest completed frame as presentation, before the anchor request
            std::uint32_t w=0,h=0; const auto pixels=picture_.snapshot(w,h);
            if (!pixels.empty()) info.pixels=retro::state::make_thumbnail(pixels.data(),w,h,w*4);
            info.aspect=picture_.aspect(); preview=std::move(info);
        }
#if defined(RETRO_CORELINK_HAS_SAFE_INTERACTIVE_RECORDING)
        const bool sent = !ec && link_.request_recording(record, path, diagnostics_recording_);
#else
        const bool sent = !ec && link_.request_recording(record, path);
#endif
        if (!sent) {
            replay_message_=ec ? ec.message() : "The replay request could not be sent";
            if (!diagnostics_recording_) osd_.toast(replay_message_,SDL_GetTicksNS(),3000);
        }
        else if (record) replay_preview_=std::move(preview);
        recording_request_.reset();
    }
    if (!replay_play_.empty() && link_.can_grant()) {
        if (diagnostics_recording_ && status.state==corelink::ReplayState::Recording) {
            recording_request_ = false;
            diagnostics_pending_ = false;
            return;
        }
        const auto path=replay_play_; replay_play_.clear();
        if (status.state==corelink::ReplayState::Recording) {
            replay_message_="Stop recording before playing a replay"; return;
        }
        auto spec=launch_spec_;
        // Fresh process: a replay never inherits unrecorded core globals.
        for (auto it=spec.env.begin();it!=spec.env.end();) {
            if (it->rfind("RETRO_RECORD_ROUTE=",0)==0 || it->rfind("RETRO_PLAY_ROUTE=",0)==0 ||
                it->rfind("RETRO_ROUTE_",0)==0) it=spec.env.erase(it); else ++it;
        }
        spec.env.push_back("RETRO_PLAY_ROUTE="+corelink::path_utf8(path));
        spec.env.push_back("RETRO_ROUTE_TAKEOVER=1");
        spec.env.push_back("RETRO_ROUTE_VERDICT="+corelink::path_utf8(path)+".play-verdict.json");
        gpu_frames_.release(link_);
        if (audio_) SDL_ClearAudioStream(audio_);
        std::string error;
        if (!link_.restart(spec,&error)) replay_message_=error;
        else { picture_frame_=0; next_grant_ns_=0; replay_seen_=corelink::ReplayState::Idle; set_paused(false); }
    }
}

void PlaySession::finish_replay_preview() {
    if (!replay_preview_) return;
    const auto movie=read_replay_info(replay_preview_->path);
    if (!movie.sealed) return;
    std::string error;
    if (!write_replay_preview(*replay_preview_,error)) replay_message_="Replay saved; "+error;
    replay_preview_.reset();
}
void PlaySession::refresh_replays() {
    for (auto& card:replay_cards_) if (card.picture.tex) glDeleteTextures(1,&card.picture.tex);
    replay_cards_.clear();
    for (auto& info:list_replays(replays_dir_)) {
        ReplayCard card; card.picture.exists=true; card.picture.readable=info.sealed;
        card.picture.tex=upload_save_thumbnail(info.pixels);
        card.picture.saved_unix=info.saved_unix;
        card.info=std::move(info); replay_cards_.push_back(std::move(card));
    }
    if (replay_view_>=static_cast<int>(replay_cards_.size())) replay_view_=-1;
}
void PlaySession::open_replays() {
    if (!menu_open_) set_paused(true);
    menu_page_=MenuPage::Replays; replay_view_=-1; replay_delete_.clear(); refresh_replays();
}
void PlaySession::draw_browser_tabs() {
    namespace hov=retcomm::hub::overlay;
    const float width=(ImGui::GetContentRegionAvail().x-10.f)*.5f;
    if (hov::action_button("Save states",menu_page_==MenuPage::States,width)) open_states();
    ImGui::SameLine(0.f,10.f);
    if (hov::action_button("Replays",menu_page_==MenuPage::Replays,width)) open_replays();
    ImGui::Dummy(ImVec2(0.f,8.f));
    ImGui::TextUnformatted(play_menu_page_title(menu_page_));
    ImGui::SameLine(); ImGui::TextDisabled("(Tab: switch page)");
    ImGui::Separator();
}

void PlaySession::draw_overlay() {
    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    std::vector<retro::overlay::Layer> layers = osd_.layers(SDL_GetTicksNS());
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    if (!diagnostics_recording_ && link_.replay_status().state==corelink::ReplayState::Recording) {
        dl->AddCircleFilled(ImVec2(disp.x-88.f,26.f),6.f,IM_COL32(240,48,48,255));
        dl->AddText(ImVec2(disp.x-74.f,18.f),IM_COL32(255,255,255,255),"REC");
    }
    for (const retro::overlay::Layer& l : layers) {
        const retro::overlay::Image& img = *l.image;
        LayerTex& t = layer_tex_[l.id];
        if (!t.tex) {
            glGenTextures(1, &t.tex);
            glBindTexture(GL_TEXTURE_2D, t.tex);
            // Nearest: the overlay is pixel type, drawn at whole multiples.
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            t.rev = ~l.revision;
        }
        if (t.rev != l.revision || t.w != img.width || t.h != img.height) {
            glBindTexture(GL_TEXTURE_2D, t.tex);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, GLsizei(img.width), GLsizei(img.height), 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, img.rgba.data());
            t.rev = l.revision;
            t.w = img.width;
            t.h = img.height;
        }
        const retro::overlay::Rect r = retro::overlay::place(l, disp.x, disp.y);
        dl->AddImage((ImTextureID)(intptr_t)t.tex, ImVec2(r.x, r.y), ImVec2(r.x + r.w, r.y + r.h));
    }
}

void PlaySession::draw_loading() {
    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(disp.x * 0.5f, disp.y * 0.5f), ImGuiCond_Always,
                            ImVec2(0.5f, 0.5f));
    ImGui::Begin("##play_loading", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing);
    const std::string& id = link_.identity().core_id;
    const fs::path& what = args_.package.empty() ? args_.core : args_.package;
    ImGui::Text("Loading %s…", id.empty() ? what.filename().string().c_str() : id.c_str());
    ImGui::End();
}

// The Save states page of the quick menu, in two steps: the twelve slots as
// thumbnails, and, once one is picked, that slot alone with its Save, Load and
// Delete. The hub's own page, so it looks like every other menu and a press in it
// never reaches the game. The runner does the work (service_states).
namespace {

// "Oct 11  16:12", or "" for a time SDL cannot place.
std::string state_time_text(std::int64_t saved_unix) {
    SDL_DateTime dt{};
    if (!SDL_TimeToDateTime(SDL_Time(saved_unix) * 1000000000ll, &dt, true)) return {};
    static const char* kMon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                 "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    char buf[32];
    std::snprintf(buf, sizeof buf, "%s %d  %d:%02d",
                  kMon[(dt.month >= 1 && dt.month <= 12) ? dt.month - 1 : 0], dt.day, dt.hour,
                  dt.minute);
    return buf;
}

void state_status_line(const StatesBrowser& st, bool busy) {
    const std::string& text = st.status();
    if (!busy && text.empty()) return;
    ImGui::TextColored(!busy && st.status_bad() ? ImVec4(1.f, 0.6f, 0.64f, 1.f)
                                                : ImVec4(0.6f, 0.94f, 0.8f, 1.f),
                       "%s", busy ? "Working..." : text.c_str());
}

// A thumbnail, or a placeholder saying why there is none, in [t0, t1].
void draw_state_picture(ImDrawList* dl, const StatesBrowser::Slot& s, ImVec2 t0, ImVec2 t1,
                        float rounding, float aspect = 4.f/3.f, const char* missing = nullptr) {
    if (s.tex) {
        dl->AddRectFilled(t0,t1,IM_COL32(0,0,0,255),rounding);
        const float w=t1.x-t0.x,h=t1.y-t0.y;
        const float pw=std::min(w,h*aspect),ph=pw/aspect;
        t0=ImVec2(t0.x+(w-pw)*.5f,t0.y+(h-ph)*.5f); t1=ImVec2(t0.x+pw,t0.y+ph);
        dl->AddImageRounded(static_cast<ImTextureID>(static_cast<intptr_t>(s.tex)), t0, t1,
                            ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, rounding);
        return;
    }
    dl->AddRectFilled(t0, t1, IM_COL32(255, 255, 255, 14), rounding);
    const char* none = missing ? missing : !s.exists ? "Empty" : s.readable ? "No picture" : "Unreadable";
    const ImVec2 ts = ImGui::CalcTextSize(none);
    dl->AddText(ImVec2((t0.x + t1.x - ts.x) * 0.5f, (t0.y + t1.y - ts.y) * 0.5f),
                IM_COL32(153, 163, 188, 255), none);
}

// Both browsers use the same card and thumbnail treatment.
bool draw_save_card(int id,const StatesBrowser::Slot& picture,ImVec2 size,
                    const std::string& label,const std::string& when,const std::string& detail,
                    float aspect=4.f/3.f,const char* missing=nullptr) {
    namespace hov=retcomm::hub::overlay;
    const ImVec2 p0=ImGui::GetCursorScreenPos(),p1(p0.x+size.x,p0.y+size.y);
    ImGui::PushID(id);
    const bool pressed=hov::nav_button("##slot",size,ImGuiButtonFlags_EnableNav);
    const bool focused=ImGui::IsItemFocused();
    auto* dl=ImGui::GetWindowDrawList();
    hov::card_frame(p0,p1,ImGui::IsItemHovered() || focused,focused && ImGui::GetIO().NavVisible);
    const ImVec2 t0(p0.x+6.f,p0.y+6.f),t1(p1.x-6.f,p0.y+6.f+(size.x-12.f)*.75f);
    draw_state_picture(dl,picture,t0,t1,8.f,aspect,missing);
    const float y=t1.y+5.f;
    const auto ws=ImGui::CalcTextSize(when.c_str());
    const ImVec4 clip(p0.x+10.f,y,p1.x-16.f-ws.x,y+ImGui::GetFontSize()+2.f);
    dl->AddText(nullptr,0.f,ImVec2(p0.x+10.f,y),IM_COL32(233,237,248,255),label.c_str(),nullptr,0.f,&clip);
    dl->AddText(ImVec2(p1.x-10.f-ws.x,y),IM_COL32(153,163,188,255),when.c_str());
    const ImVec4 subclip(p0.x+10.f,y+ImGui::GetTextLineHeightWithSpacing(),p1.x-10.f,p1.y-3.f);
    dl->AddText(nullptr,0.f,ImVec2(subclip.x,subclip.y),IM_COL32(153,163,188,255),detail.c_str(),nullptr,0.f,&subclip);
    if (!picture.mark.empty()) dl->AddText(ImVec2(t0.x+4.f,t0.y+4.f),IM_COL32(245,165,36,255),picture.mark.c_str());
    if (ImGui::IsItemHovered() && !detail.empty()) ImGui::SetTooltip("%s",detail.c_str());
    ImGui::PopID(); return pressed;
}

} // namespace

void PlaySession::draw_replays_page() {
    namespace hov=retcomm::hub::overlay;
    const auto state=link_.replay_status().state;
    if (!replay_message_.empty()) ImGui::TextWrapped("%s",replay_message_.c_str());
    ImGui::BeginDisabled(!link_.replays_supported() || netplay_ || link_.replay_pending());
    if (hov::action_button(state==corelink::ReplayState::Recording ? "Stop recording (F11)" : "Record from here (F11)",true)) toggle_recording();
    ImGui::EndDisabled();
    ImGui::Dummy(ImVec2(0.f,8.f));
    const auto m=hov::metrics(ImGui::GetMainViewport()->Size);
    if (replay_view_>=0 && replay_view_<static_cast<int>(replay_cards_.size())) {
        const auto& card=replay_cards_[replay_view_];
        const auto& info=card.info;
        const float w=std::min(ImGui::GetContentRegionAvail().x,380.f);
        const auto p0=ImGui::GetCursorScreenPos(); ImGui::Dummy(ImVec2(w,w*.75f));
        draw_state_picture(ImGui::GetWindowDrawList(),card.picture,p0,ImVec2(p0.x+w,p0.y+w*.75f),10.f,info.aspect,info.preview_status.c_str());
        ImGui::TextWrapped("%s",info.title.c_str());
        ImGui::TextDisabled("%s  |  %s",state_time_text(info.saved_unix).c_str(),replay_duration(info).c_str());
        ImGui::TextWrapped("%s",info.path.filename().u8string().c_str());
        ImGui::TextWrapped("Play starts a fresh process. Release controls once, then use a button or stick to take over. Playback saves stay private.");
        ImGui::BeginDisabled(!link_.replays_supported() ||
            (state == corelink::ReplayState::Recording && !diagnostics_recording_) || !info.sealed);
        if (hov::action_button("Play",true)) replay_play_=info.path;
        ImGui::EndDisabled(); ImGui::SameLine();
        if (hov::action_button("Export copy",false)) {
            std::error_code ec; const auto dir=replays_dir_/"exports"; fs::create_directories(dir,ec);
            const auto target=dir/(info.path.stem().u8string()+"-"+std::to_string(SDL_GetTicksNS())+".route");
            if (!ec) fs::copy_file(info.path,target,fs::copy_options::none,ec);
            if (!ec && fs::exists(replay_preview_path(info.path)))
                fs::copy_file(replay_preview_path(info.path),replay_preview_path(target),fs::copy_options::none,ec);
            replay_message_=ec ? ec.message() : "Exported copy to replays/exports";
        }
        ImGui::SameLine();
        if (replay_delete_==info.path) {
            if (hov::action_button("Confirm delete",false)) {
                std::error_code ec; fs::remove(info.path,ec);
                if (!ec) fs::remove(replay_preview_path(info.path),ec);
                replay_message_=ec ? ec.message() : "Replay deleted";
                replay_delete_.clear(); replay_view_=-1; replays_refresh_=true;
            }
            ImGui::SameLine(); if (hov::action_button("Cancel",false)) replay_delete_.clear();
        } else if (hov::action_button("Delete",false)) replay_delete_=info.path;
        if (hov::action_button("All replays",false)) { replay_view_=-1; replay_delete_.clear(); }
        return;
    }
    const float gap=10.f,avail=ImGui::GetContentRegionAvail().x;
    const int cols=avail>=520.f ? 4 : 3;
    const float w=(avail-gap*(cols-1))/cols;
    const float h=(w-12.f)*.75f+(m.compact ? 64.f : 72.f);
    const auto origin=ImGui::GetCursorPos();
    const int count=std::max(12,((static_cast<int>(replay_cards_.size())+cols-1)/cols)*cols);
    for (int i=0;i<count;++i) {
        ImGui::SetCursorPos(ImVec2(origin.x+(i%cols)*(w+gap),origin.y+(i/cols)*(h+gap)));
        const bool exists=i<static_cast<int>(replay_cards_.size());
        const StatesBrowser::Slot empty;
        const auto* card=exists ? &replay_cards_[i] : nullptr;
        const bool enabled=exists || (link_.replays_supported() && !netplay_ && state!=corelink::ReplayState::Recording);
        ImGui::BeginDisabled(!enabled);
        const bool picked=draw_save_card(i,card ? card->picture : empty,ImVec2(w,h),
            "Replay "+std::to_string(i+1),card ? state_time_text(card->info.saved_unix) : "",
            card ? replay_duration(card->info)+" - "+card->info.title : "Record new (F11)",
            card ? card->info.aspect : 4.f/3.f,card ? card->info.preview_status.c_str() : nullptr);
        ImGui::EndDisabled();
        if (picked) {
            if (exists) { replay_view_=i; replay_delete_.clear(); }
            else { toggle_recording(); set_paused(false); }
        }
    }
    ImGui::SetCursorPos(ImVec2(origin.x,origin.y+((count+cols-1)/cols)*(h+gap)));
    ImGui::Dummy(ImVec2(0.f,0.f));
}

void PlaySession::draw_states_page(const retcomm::hub::overlay::Metrics& m) {
    namespace hov = retcomm::hub::overlay;
    const bool busy = states_.busy();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    // ---- one slot, alone ---------------------------------------------------------
    if (states_view_ >= 0) {
        const int i = states_view_;
        const StatesBrowser::Slot& s = states_.slot(i);
        const float avail = ImGui::GetContentRegionAvail().x;
        const bool wide = avail >= 520.f;
        const float pic_w = wide ? std::min(avail * 0.46f, 380.f) : std::min(avail, 260.f);
        const float pic_h = pic_w * 0.75f; // the thumbnails are 160 x 120
        {
            const ImVec2 t0 = ImGui::GetCursorScreenPos();
            ImGui::Dummy(ImVec2(pic_w, pic_h));
            draw_state_picture(dl, s, t0, ImVec2(t0.x + pic_w, t0.y + pic_h), 10.f);
        }
        if (wide) ImGui::SameLine(0.f, 20.f);
        else ImGui::Dummy(ImVec2(0.f, 10.f));

        ImGui::BeginGroup();
        ImGui::SetWindowFontScale(1.4f);
        ImGui::Text("Slot %d", i + 1);
        ImGui::SetWindowFontScale(1.f);
        if (s.exists && s.readable) {
            const std::string when = state_time_text(s.saved_unix);
            ImGui::TextColored(ImVec4(0.6f, 0.64f, 0.74f, 1.f), "Saved %s", when.c_str());
            ImGui::TextColored(ImVec4(0.6f, 0.64f, 0.74f, 1.f), "Frame %llu",
                               static_cast<unsigned long long>(s.frame));
        } else {
            ImGui::TextColored(ImVec4(0.6f, 0.64f, 0.74f, 1.f), "%s",
                               s.exists ? "This file cannot be read" : "Nothing saved here yet");
        }
        if (!s.mark.empty()) ImGui::TextColored(ImVec4(0.96f, 0.65f, 0.14f, 1.f), "%s", s.mark.c_str());
        ImGui::Dummy(ImVec2(0.f, 8.f));
        state_status_line(states_, busy);
        ImGui::Dummy(ImVec2(0.f, 6.f));

        if (states_confirm_ == i) {
            // Asked first: overwriting or deleting cannot be undone.
            ImGui::Text(states_confirm_delete_ ? "Delete this slot?" : "Overwrite this slot?");
            if (hov::action_button(states_confirm_delete_ ? "Delete" : "Overwrite", true)) {
                if (states_confirm_delete_) {
                    states_.remove(i);
                    states_view_ = -1;
                } else {
                    states_.ask(StatesBrowser::Request::Save, i);
                }
                states_confirm_ = -1;
            }
            ImGui::SameLine();
            if (hov::action_button("Cancel", false)) states_confirm_ = -1;
        } else {
            ImGui::BeginDisabled(busy);
            if (hov::action_button(s.exists ? "Save over this slot" : "Save here", true)) {
                if (s.exists) {
                    states_confirm_ = i;
                    states_confirm_delete_ = false;
                } else {
                    states_.ask(StatesBrowser::Request::Save, i);
                }
            }
            ImGui::BeginDisabled(!(s.exists && s.readable));
            if (hov::action_button("Load", false)) states_.ask(StatesBrowser::Request::Load, i);
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled(!s.exists);
            if (hov::action_button("Delete", false)) {
                states_confirm_ = i;
                states_confirm_delete_ = true;
            }
            ImGui::EndDisabled();
            ImGui::EndDisabled();
        }
        ImGui::EndGroup();
        ImGui::Dummy(ImVec2(0.f, 12.f));
        if (hov::action_button("All slots", false)) {
            states_view_ = -1;
            states_confirm_ = -1;
        }
        return;
    }

    // ---- the slots ---------------------------------------------------------------
    state_status_line(states_, busy);
    const float gap = 10.f;
    const float avail = ImGui::GetContentRegionAvail().x;
    const int cols = avail >= 520.f ? 4 : 3;
    const float w = (avail - gap * static_cast<float>(cols - 1)) / static_cast<float>(cols);
    const float card_h = (w - 12.f) * 0.75f + (m.compact ? 64.f : 72.f);
    const ImVec2 origin = ImGui::GetCursorPos();
    int pick = -1;
    for (int i = 0; i < StatesBrowser::kSlots; ++i) {
        const StatesBrowser::Slot& s = states_.slot(i);
        const int col = i % cols, row = i / cols;
        ImGui::SetCursorPos(ImVec2(origin.x + static_cast<float>(col) * (w + gap),
                                   origin.y + static_cast<float>(row) * (card_h + gap)));
        ImGui::BeginDisabled(busy);
        const bool pressed=draw_save_card(i,s,ImVec2(w,card_h),"Slot "+std::to_string(i+1),
            s.exists && s.readable ? state_time_text(s.saved_unix) : "",
            s.exists && s.readable ? "Frame "+std::to_string(s.frame) : "");
        if (ImGui::IsItemFocused()) states_.selected=i;
        if (pressed) pick=i;
        ImGui::EndDisabled();
    }
    const int rows = (StatesBrowser::kSlots + cols - 1) / cols;
    ImGui::SetCursorPos(ImVec2(origin.x, origin.y + static_cast<float>(rows) * (card_h + gap)));
    ImGui::Dummy(ImVec2(0.f, 0.f));
    if (pick >= 0) {
        states_.selected = pick;
        states_view_ = pick;
        states_confirm_ = -1;
        states_.clear_status();
    }
}

// The quick menu as the overlay (docs/OVERLAY_UI.md): a flat dark layer over
// the picture, the choices on a rail, what the game is doing in cards beside it.
void PlaySession::draw_menu_overlay() {
    namespace hov = retcomm::hub::overlay;
    const hov::Metrics m = hov::metrics(ImGui::GetMainViewport()->Size);
    if (menu_focus_) ImGui::SetNextWindowFocus();
    hov::begin("##quick_menu", 1.f);
    const corelink::CoreIdentity& id = link_.identity();
    const std::string core_label = id.core_id + (id.core_version.empty() ? "" : " " + id.core_version);
    hov::top_bar(m, menu_page_==MenuPage::Main ? "Quick menu" : std::string("Quick menu / ")+play_menu_page_title(menu_page_), args_.title_name.empty() ? core_label : args_.title_name,
                 netplay_ ? "Live" : "Paused");

    bool focus_first = menu_focus_ && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    std::vector<hov::RailItem> items;
    items.push_back({"Resume", {}, false, true, false});
    items.push_back({"Save states", {}, false, link_.states_supported() && !netplay_, false, menu_page_==MenuPage::States});
    items.push_back({"Show FPS", prefs_.show_fps ? "On" : "Off", false, true, false});
    items.push_back({"Replays", {}, false, link_.replays_supported() && !netplay_, false, menu_page_==MenuPage::Replays});
    items.push_back({args_.exploration_tour ? "End Tour" : "Close game", {}, true, true, true});
    const int picked = hov::rail(m, "##qm_rail", items, &focus_first);
    if (menu_focus_ && !focus_first) menu_focus_ = false;
    switch (picked) {
    case 0:
        set_paused(false);
        break;
    case 1:
        open_states();
        break;
    case 2:
        set_show_fps(!prefs_.show_fps);
        break;
    case 3:
        open_replays();
        break;
    case 4:
        user_quit_ = true;
        link_.stop();
        break;
    default:
        break;
    }

    const float panel_x = m.pad + m.rail_w + 16.f;
    if (hov::begin_panel(m, "##qm_panel", panel_x)) {
        if (menu_page_ != MenuPage::Main) {
            draw_browser_tabs();
            if (menu_page_==MenuPage::Replays) draw_replays_page();
            else draw_states_page(m);
        } else {
            if (netplay_) {
                hov::banner("The game is not paused. It keeps running behind this menu, and your "
                            "controller sends nothing until you close it.");
            } else {
                hov::begin_card("##qm_state", "State");
                hov::muted("Paused. The game is stopped while this menu is open.");
                hov::end_card();
                ImGui::Dummy(ImVec2(0.f, 10.f));
            }
            hov::begin_card("##qm_core", "Core");
            hov::kv("Core", core_label);
            hov::kv("Frames run", std::to_string(link_.frames_done()));
            if (id.engine_dirty) hov::kv("Build", "dev build");
            hov::end_card();
            ImGui::Dummy(ImVec2(0.f, 10.f));
            hov::begin_card("##qm_sound", "Sound");
            int vol = prefs_.volume;
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.f, m.compact ? 8.f : 12.f));
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::SliderInt("##volume", &vol, 0, 100, "Volume %d%%")) {
                prefs_.volume = vol;
                if (audio_) SDL_SetAudioStreamGain(audio_, float(vol) / 100.0f);
            }
            if (ImGui::IsItemDeactivatedAfterEdit()) save_prefs();
            ImGui::PopStyleVar();
            hov::end_card();
        }
        hov::end_panel();
    }

    const bool on_states = menu_page_ != MenuPage::Main;
    hov::legend(m, {{"A", "Select"}, {"B", on_states ? "Back" : "Resume"}},
                {{"L3 + R3", "Open / close"}});
    hov::end();

    // B steps back, from wherever the focus is: off the Save states page, then
    // out of the menu.
    if (menu_open_ && ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) {
        if (menu_page_==MenuPage::States && states_view_ >= 0) {
            states_view_ = -1; // out of one slot, to the slots
            states_confirm_ = -1;
        } else if (menu_page_==MenuPage::Replays && replay_view_>=0) {
            replay_view_=-1; replay_delete_.clear();
        } else if (on_states) {
            menu_page_ = MenuPage::Main;
        } else {
            set_paused(false);
        }
    }
}

#if defined(__ANDROID__)
// A phone has no L3 + R3 and no F1: a small, faint button in the corner opens the
// menu (the left-edge swipe is the library's, and a game may use the screen).
void PlaySession::draw_menu_handle() {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    constexpr float kSize = 52.f;
    ImGui::SetNextWindowPos(ImVec2(vp->Pos.x + 12.f, vp->Pos.y + 12.f));
    ImGui::SetNextWindowSize(ImVec2(kSize, kSize));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.f, 0.f));
    ImGui::Begin("##menu_handle", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::PopStyleVar();
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const bool tapped = ImGui::InvisibleButton("##open", ImVec2(kSize, kSize));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImU32 col = IM_COL32(255, 255, 255, ImGui::IsItemActive() ? 200 : 90);
    const ImVec2 c(p0.x + kSize * 0.5f, p0.y + kSize * 0.5f);
    dl->AddCircleFilled(c, kSize * 0.5f - 4.f, IM_COL32(0, 0, 0, 110));
    for (int i = -1; i <= 1; ++i)
        dl->AddLine(ImVec2(c.x - 10.f, c.y + 7.f * float(i)), ImVec2(c.x + 10.f, c.y + 7.f * float(i)),
                    col, 2.f);
    ImGui::End();
    if (tapped) set_paused(true);
}
#endif

void PlaySession::draw_menu() {
    if (overlay::enabled()) {
        draw_menu_overlay();
        return;
    }
    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(disp.x * 0.5f, disp.y * 0.5f), ImGuiCond_Always,
                            ImVec2(0.5f, 0.5f));
    ImGui::Begin("Paused", nullptr,
                 ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoMove);
    const corelink::CoreIdentity& id = link_.identity();
    ImGui::Text("%s %s%s", id.core_id.c_str(), id.core_version.c_str(),
                id.engine_dirty ? "  (dev build)" : "");
    ImGui::TextDisabled("frame %llu", static_cast<unsigned long long>(link_.frames_done()));
    ImGui::Separator();
    if (menu_page_==MenuPage::Replays || menu_page_==MenuPage::States) {
        draw_browser_tabs();
        if (menu_page_==MenuPage::Replays) draw_replays_page();
        else {
            draw_states_page(overlay::metrics(ImGui::GetMainViewport()->Size));
        }
        if (ImGui::Button("Back")) menu_page_=MenuPage::Main;
        ImGui::End(); return;
    }
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    if (ImGui::Button("Replays", ImVec2(220,0))) open_replays();
    if (ImGui::Button("Resume", ImVec2(220, 0))) set_paused(false);
    ImGui::BeginDisabled(!link_.states_supported());
    if (ImGui::Button("Save states", ImVec2(220, 0))) {
        set_paused(false);
        open_states();
    }
    ImGui::EndDisabled();
    bool fps = prefs_.show_fps;
    if (ImGui::Checkbox("Show FPS", &fps)) set_show_fps(fps);
    int vol = prefs_.volume;
    ImGui::SetNextItemWidth(220);
    if (ImGui::SliderInt("##volume", &vol, 0, 100, "Volume %d%%")) {
        prefs_.volume = vol;
        if (audio_) SDL_SetAudioStreamGain(audio_, float(vol) / 100.0f);
    }
    if (ImGui::IsItemDeactivatedAfterEdit()) save_prefs();
    if (ImGui::Button(args_.exploration_tour ? "End Tour" : "Close game", ImVec2(220, 0))) {
        user_quit_ = true;
        link_.stop();
    }
    ImGui::Separator();
    ImGui::TextDisabled("%s: FPS  \xC2\xB7  %s: turbo", shortcut_text(HostAction::ShowFps).c_str(),
                        shortcut_text(HostAction::Turbo).c_str());
    ImGui::TextDisabled("%s / %s: volume", shortcut_text(HostAction::VolumeUp).c_str(),
                        shortcut_text(HostAction::VolumeDown).c_str());
    ImGui::TextDisabled("%s: save states", shortcut_text(HostAction::SaveStates).c_str());
    ImGui::TextDisabled("%s or L3+R3: this menu", shortcut_text(HostAction::Menu).c_str());
    ImGui::End();
}

void PlaySession::draw_replay_ended() {
    const auto size=ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(size.x*.5f,size.y*.5f),ImGuiCond_Always,ImVec2(.5f,.5f));
    ImGui::Begin("Replay complete",nullptr,ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings);
    ImGui::Text("All %llu recorded fields matched.",static_cast<unsigned long long>(link_.replay_status().fields));
    ImGui::TextUnformatted("Playback saves stayed private.");
    if (ImGui::Button("Close")) finished_=true;
    ImGui::End();
}

void PlaySession::draw_fault() {
    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(disp.x * 0.5f, disp.y * 0.5f), ImGuiCond_Always,
                            ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(disp.x * 0.8f, disp.y * 0.7f), ImGuiCond_Always);
    ImGui::Begin("The game stopped", nullptr,
                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoCollapse |
                     ImGuiWindowFlags_NoMove);
    ImGui::TextWrapped("Exit code %d. %s", link_.exit_code(),
                       link_.exit_reason().empty() ? "The runner gave no reason."
                                                   : link_.exit_reason().c_str());
    ImGui::TextDisabled("Saves were written before this screen appeared.");
    for (const corelink::LinkEvent& e : link_.events) {
        if (e.kind == RCORE_EVENT_FAULT || e.kind == RCORE_EVENT_DISPATCH_MISS) {
            ImGui::TextWrapped("%s at frame %llu, 0x%08llx: %s",
                               e.kind == RCORE_EVENT_FAULT ? "FAULT" : "DISPATCH_MISS",
                               static_cast<unsigned long long>(e.frame_number),
                               static_cast<unsigned long long>(e.guest_address), e.detail.c_str());
        }
    }
    ImGui::Separator();
    ImGui::TextDisabled("%s", runner_log_.string().c_str());
    ImGui::BeginChild("##runner_log", ImVec2(0, -ImGui::GetFrameHeightWithSpacing() * 1.5f),
                      ImGuiChildFlags_Borders);
    if (!fault_log_loaded_) {
        fault_log_ = tail_lines(runner_log_, 40);
        fault_log_loaded_ = true;
    }
    for (const std::string& l : fault_log_) ImGui::TextUnformatted(l.c_str());
    ImGui::EndChild();
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    if (ImGui::Button("Close", ImVec2(220, 0))) finished_ = true;
    ImGui::End();
}

// The runner ends a match with exit 4 and one sentence (refused, a player
// gone): an ordinary end, not the fault screen.
void PlaySession::draw_match_ended() {
    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(disp.x * 0.5f, disp.y * 0.5f), ImGuiCond_Always,
                            ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(560.f, disp.x * 0.9f), 0.f), ImGuiCond_Always);
    ImGui::Begin("The match ended", nullptr,
                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoCollapse |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize);
    std::string why = link_.exit_reason();
    if (why.rfind("netplay: ", 0) == 0) why = why.substr(9);
    if (!why.empty()) why[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(why[0])));
    ImGui::TextWrapped("%s.", why.empty() ? "The match is over" : why.c_str());
    ImGui::Dummy(ImVec2(0, 6));
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    if (ImGui::Button("Back to the lobby", ImVec2(220, 0))) finished_ = true;
    ImGui::End();
}

bool PlaySession::review_grant(const rcore_pad& pad) {
    if (shop_visit_) return shop_visit_->review_grant(pad);
    if (shop_hold_) return false;
    if (!paused() || !link_.can_grant()) return false;
    rcore_pad pads[RCORE_MAX_SEATS]{};
    for (auto& seat : pads) seat.struct_size = sizeof(rcore_pad);
    pads[0] = pad;
    return grant_gameplay(pads);
}

std::string PlaySession::review_picture() {
    if (shop_visit_) return shop_visit_->review_picture();
    std::uint32_t width = 0, height = 0;
    auto pixels = picture_.snapshot(width, height);
    if (pixels.empty()) return {};
    auto ppm = "P6\n" + std::to_string(width) + ' ' + std::to_string(height) + "\n255\n";
    ppm.reserve(ppm.size() + std::size_t(width) * height * 3);
    for (std::size_t i = 0; i + 3 < pixels.size(); i += 4)
        ppm.append(reinterpret_cast<const char*>(pixels.data() + i), 3);
    return ppm;
}

bool PlaySession::review_capture(const fs::path& path) {
    const auto ppm = review_picture();
    if (ppm.empty()) return false;
    std::ofstream file(path, std::ios::binary);
    file.write(ppm.data(), static_cast<std::streamsize>(ppm.size()));
    file.close();
    return bool(file);
}

void PlaySession::shutdown() {
    shop_picker_.reset();
    shop_visit_.reset();
    shop_destinations_.clear();
    shop_bases_.clear();
    shop_hold_ = shop_pause_on_arrival_ = shop_acknowledge_ = shop_has_mailbox_ = shop_host_ready_ = false;
    shop_request_ = shop_mode_ = 0;
    completed_visit_fields_ = 0;
    shop_message_until_ = 0;
    turbo_ = turbo_key_ = turbo_pad_ = false;
    if (turbo_running_) set_turbo_running(false);
    stop_vru();
    for (auto& card:replay_cards_) if (card.picture.tex) glDeleteTextures(1,&card.picture.tex);
    replay_cards_.clear();
    states_.release();
    gpu_frames_.release(link_);
    const auto gpu_stats = gpu_frames_.stats();
    if (gpu_stats.imports || gpu_stats.refused)
        SDL_Log("retro-hub: GPU presentation imports=%llu pictures=%llu releases=%llu refused=%llu",
                static_cast<unsigned long long>(gpu_stats.imports),
                static_cast<unsigned long long>(gpu_stats.pictures),
                static_cast<unsigned long long>(gpu_stats.releases),
                static_cast<unsigned long long>(gpu_stats.refused));
    if (link_.state() != corelink::LinkState::Idle) link_.stop();
    if (pause_companion_.state() != corelink::LinkState::Idle) pause_companion_.stop();
    if (companion_inputs_.is_open()) companion_inputs_.close();
    companion_input_field_ = 0;
    companion_pause_state_ = 0;
    companion_only_fields_ = companion_only_target_ = 0;
    companion_equips_.clear();
    companion_equip_in_flight_.reset();
    companion_world_.clear();
    companion_world_requested_ = false;
    companion_panel_.clear();
    companion_panel_publish_ = {5};
    companion_flight_item_ = 0xff;
    companion_sprite_protocol_ = false;
    companion_panel_published_ = false;
    companion_resume_pending_ = false;
    finish_replay_preview();
    if (!base_workspace_.empty()) {
        std::error_code ec;
        fs::remove_all(base_workspace_, ec);
        if (ec)
            SDL_Log("retro-hub: could not remove tour data: %s", ec.message().c_str());
        base_workspace_.clear();
    }
    if (audio_) {
        SDL_DestroyAudioStream(audio_);
        audio_ = nullptr;
    }
    picture_.release();
    for (auto& [id, t] : layer_tex_) {
        if (t.tex) glDeleteTextures(1, &t.tex);
    }
    layer_tex_.clear();
}

// ---- the VRU Microphone -------------------------------------------------------
//
// The companion's loop (n64lle tools/vru_client.py voice_worker), in the hub:
// every dictionary the core reports goes to the machine and, when the active
// phrases change, to the recognizer as its grammar; every recognizer event
// goes to the machine, whose messages go to the core at (seat, slot 0).

void PlaySession::start_vru() {
    if (vru_.started || vru_.seat < 0) return;
    vru_.started = true;
    const std::size_t seat = static_cast<std::size_t>(vru_.seat);
    const fs::path& owner = args_.package.empty() ? args_.core : args_.package;
    const fs::path title_dir = args_.title_dir.empty() ? owner.parent_path() : args_.title_dir;
    const fs::path vocab = vru::vocabulary_path(title_dir);
    std::string err;
    if (vru::load_vocabulary(vocab, vru_.vocabulary, &err)) {
        SDL_Log("retro-hub: VRU vocabulary: %zu entries from %s", vru_.vocabulary.entries.size(),
                vocab.string().c_str());
    } else {
        vru_.vocabulary_note = "vocabulary " + err + " at " + vocab.string();
        SDL_Log("retro-hub: VRU %s", vru_.vocabulary_note.c_str());
        osd_.toast("VRU Microphone: " + vru_.vocabulary_note, SDL_GetTicksNS(), 5000);
    }
    vru_.machine.set_vocabulary(&vru_.vocabulary);
    vru::Microphone::Config c;
    c.device = args_.vru_device[seat];
    c.model_dir = vru::vosk_model_dir(args_.data_dir);
    c.exe_dir = args_.exe_dir;
    c.data_dir = args_.data_dir;
    if (!vru_.mic.start(c, &err)) {
        SDL_Log("retro-hub: VRU microphone not started: %s", err.c_str());
        osd_.toast("VRU Microphone: " + err, SDL_GetTicksNS(), 5000);
        return;
    }
    SDL_Log("retro-hub: VRU microphone on seat %d: %s%s", vru_.seat + 1,
            vru_.mic.device_name().c_str(),
            vru_.mic.device_fell_back() ? " (the chosen device is not connected)" : "");
}

void PlaySession::service_vru() {
    if (!accessory_.supported()) {
        if (!vru_.link_told) {
            vru_.link_told = true;
            osd_.toast(std::string("VRU Microphone is off: ") + AccessoryLink::why_unsupported(),
                       SDL_GetTicksNS(), 6000);
            SDL_Log("retro-hub: VRU Microphone is off: %s", AccessoryLink::why_unsupported());
        }
        return;
    }
    start_vru();
    const auto seat = static_cast<std::uint32_t>(vru_.seat);
    const std::uint64_t now = SDL_GetTicksNS();
    // The core's dictionaries, every one that arrived.
    while (std::optional<AccessoryMessage> m = accessory_.poll()) {
        if (m->seat != seat) continue;
        vru::Dictionary d;
        std::string err;
        if (!vru::parse_dictionary(m->bytes, d, &err)) {
            SDL_Log("retro-hub: VRU: unreadable notify from seat %u: %s", m->seat + 1, err.c_str());
            continue;
        }
        vru_.machine.dictionary(d);
    }
    const std::vector<std::string> names = vru_.machine.active_names();
    if (names != vru_.grammar) {
        vru_.grammar = names;
        vru_.mic.set_grammar(names, false);
    }
    // The recognizer's own state, when it changes (the model loading, the
    // library missing), once per change.
    if (vru_.mic.running()) {
        const std::string st = vru_.mic.recognizer_status();
        if (st != vru_.last_status) {
            vru_.last_status = st;
            if (st != "ready" && st != "starting")
                osd_.toast("VRU recognizer: " + st, now, 5000);
        }
    }
    for (const vru::SpeechEvent& e : vru_.mic.take_events()) {
        const vru::SpeechMachine::Outcome o = vru_.machine.event(e);
        for (const std::string& msg : o.messages) {
            if (!accessory_.send(seat, 0, msg))
                SDL_Log("retro-hub: VRU: message not sent: %s", msg.c_str());
        }
        if (!o.note.empty()) osd_.toast(o.note, now, 2500);
    }
}

void PlaySession::stop_vru() {
    if (!vru_.started) return;
    // A capture in flight is cancelled for the core, when it can still hear.
    for (const std::string& msg : vru_.machine.abandon().messages)
        if (link_.state() == corelink::LinkState::Ready)
            accessory_.send(static_cast<std::uint32_t>(vru_.seat), 0, msg);
    vru_.mic.stop();
    vru_.started = false;
}

} // namespace retcomm::hub
