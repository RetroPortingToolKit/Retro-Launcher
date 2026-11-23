#pragma once

#include "retcomm/romhacks.hpp"

// A core running inside the hub's window (Retro-Runtime docs/HOST_LIFECYCLE.md, "Running"):
// the picture drawn behind everything, the quick menu as an overlay, input
// from the hub's own gamepads, audio through SDL. The core itself runs in
// retro-core-runner, reached through corelink::CoreLink.
//
// The play overlay -- FPS, TURBO, the volume meter, toasts, the save-state
// browser -- is Retro-Runtime's retro_overlay (docs/OVERLAY.md), so it looks
// the same whichever core is running. This class feeds it events and draws
// its images; it draws none of its own.
//
// Hotkeys while playing, as bound on the settings page (PlayPrefs::hotkeys,
// play.ini [keys] / [combos]); the defaults:
//   Esc / F1      pause menu     Function + Start   (also L3 + R3)
//   F7            save states    Function + R1
//   F3            show FPS       Function + L1
//   Tab (held)    turbo          Function + R2 (toggles on / off)
//   = / -         volume         Function + D-Up / D-Down (keypad +/- too)
// Function is a per-seat pad input (the Configure page; Back / Select by
// default); while it is held that seat sends the game no buttons.

#include "core_link.hpp" // Retro-Runtime: retro_corelink
#include "hub/hub_accessory_link.hpp"
#include "hub/hub_core_settings.hpp"
#include "hub/hub_picture.hpp"
#include "hub/hub_gpu_frames.hpp"
#include "hub/hub_vru.hpp"
#include "hub/hub_vru_mic.hpp"
#include "overlay.hpp"   // Retro-Runtime: retro_overlay
#include "hub/hub_overlay.hpp"
#include "hub/hub_states.hpp"
#include "hub/hub_replay_info.hpp"

#include <SDL3/SDL.h>

#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <array>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace retcomm::hub {

namespace fs = std::filesystem;
namespace corelink = ::retro::corelink;

struct PlayArgs {
    fs::path core;      // <title>_core.so, its .rcore.toml beside it
    // A GAME_PACKAGE core's game shim (<slug>_game.so, the title's generated
    // code; Retro-Runtime docs/CORE_ABI.md): runner --package. Empty for any
    // other core.
    fs::path package;
    std::string rom;
    std::string title_name; // for the quick menu's heading; empty = the core's name
    fs::path title_dir; // empty = the package's directory, else the core's
    // Seat N's Transfer Pak (index N-1): the Game Boy cartridge (runner
    // --tpakN-rom) and its battery save (region tpakN). Empty = no pak.
    std::array<std::string, 4> tpak_rom;
    std::array<fs::path, 4> tpak_save;
    // Seat N's VRU Microphone (index N-1; runner --vruN): the seat reads no
    // pad, and the hub's recognizer speaks to the core over the accessory
    // data link (hub_vru.hpp). vru_device is the SDL recording device's
    // name, "" for the default. The title's vocabulary is read from
    // title_dir (vru::vocabulary_path); exe_dir is where libvosk is looked
    // for first.
    std::array<bool, 4> vru_seat{};
    std::array<std::string, 4> vru_device;
    fs::path exe_dir;
    std::map<std::string, std::string> options;
    std::map<std::string, std::string> default_options;
    bool gl = true;
    bool record_gameplay_diagnostics = false;
    // Extra NAME=value for the runner, which passes its environment on to the
    // core: title-app mode sets RETRO_TITLE_STATE_DIR=<data dir> here.
    std::vector<std::string> env;
    // Which device each seat reads and what its inputs drive
    // (hub_core_settings.hpp): the platform's saved seats, or the defaults.
    PlatformInput input;
    // The overlay's settings, and where the hotkeys write them back (empty =
    // not persisted).
    PlayPrefs prefs;
    fs::path data_dir;
    bool exploration_tour = false;
    bool prepare_base = false;
    std::optional<fs::path> review_entry_state;
    fs::path tour_source_rom;
    std::string tour_source_name;
    fs::path shop_companion_title;
    std::optional<unsigned> shop_mask_slot;
    // How the frame is scaled to the window (hub_core_settings.hpp,
    // "display"): the title's, over its platform's. Presentation only.
    PictureStyle picture;
    // A netplay match (docs/NETPLAY_DIRECT.md): the runner's --net-* flags.
    // Empty = offline. In a match the game never pauses (the menu opens over
    // it and this player's pad goes neutral), and save states and turbo are
    // off; a match that ends is not a fault.
    std::vector<std::string> net_args;
};

class PlaySession {
public:
    PlaySession() = default;
    PlaySession(const PlaySession&) = delete;
    PlaySession& operator=(const PlaySession&) = delete;
    ~PlaySession();

    // runner: the retro-core-runner binary. session_dir: logs and the core's
    // cache. save_dir: where save regions persist.
    bool start(const PlayArgs& args, const fs::path& runner, const fs::path& session_dir,
               const fs::path& save_dir, std::string* error);

    // Every SDL event, before ImGui sees it. Returns true when the event was
    // the session's own (menu toggle) and should not reach ImGui.
    bool handle_event(const SDL_Event& e);
    // Once per hub frame: link messages, pacing and grants, audio, saves.
    void tick(SDL_Window* window);
    // Inside an ImGui frame: the picture behind everything, then whichever
    // overlay applies (loading, quick menu, fault).
    void draw();

    // The player chose to leave (Direct mode then exits the app).
    bool finished() const { return finished_; }
    void shutdown();

    std::uint64_t review_field() const {
        const bool pending = companion_only_target_ && pause_companion_.frames_done() < companion_only_target_;
        return link_.frames_done() + companion_only_fields_ - std::uint64_t(pending)
            + completed_visit_fields_ + (shop_visit_ ? shop_visit_->review_field() : 0);
    }
    std::uint64_t review_granted() const {
        return link_.frames_granted() + companion_only_fields_ + completed_visit_fields_
            + (shop_visit_ ? shop_visit_->review_granted() : 0);
    }
    bool review_ready() const {
        return shop_visit_ ? !shop_pause_on_arrival_ && shop_visit_->review_ready() :
            link_.state() == corelink::LinkState::Ready && !picture_.empty();
    }
    void review_pause(bool pause) { if (shop_visit_) shop_visit_->review_pause(pause); else set_paused(pause); }
    bool review_paused() const { return shop_visit_ ? shop_visit_->review_paused() : paused(); }
    bool review_grant(const rcore_pad& pad);
    std::string review_picture();
    bool review_capture(const fs::path& path);

private:
    void fill_pads(rcore_pad pads[RCORE_MAX_SEATS]);
    void grant(std::uint64_t now);
    void grant_if_due();
    bool audio_queue_full() const;
    double audio_queued_ms() const;
    void keep_turbo_sound(std::int16_t* s, std::size_t frames);
    void end_turbo_stretch();
    void await_late_frame();
    void run_turbo();
    void set_turbo_running(bool on);
    void note_frames(std::uint64_t now);
    void pump_audio();
    void upload_frame();
    bool start_pause_companion(corelink::LaunchSpec& main_spec, std::string* error);
    void service_pause_companion();
    void service_shop_portal(SDL_Window* window);
    void start_shop_visit(const retcomm::InstalledRomhack& destination, const fs::path& source);
    void finish_shop_visit(std::string problem = {});
    void request_companion_snapshot();
    bool grant_gameplay(rcore_pad pads[RCORE_MAX_SEATS]);
    void set_paused(bool paused);
    // A match never pauses: every peer runs on (recomp-ai-rules NETPLAY.md §6).
    bool paused() const { return !netplay_ && (menu_open_ || shop_hold_); }
    void sync_pause();
    void set_volume(int percent);
    void set_show_fps(bool on);
    void save_prefs();
    void open_states();
    void poll_host_combos();
    std::string shortcut_text(HostAction a) const; // "F7 or Function+R1"
    void service_states();
    void toggle_recording();
    void service_replays();
    void draw_replays_page();
    void draw_browser_tabs();
    void open_replays();
    void refresh_replays();
    void finish_replay_preview();
    struct ReplayCard { ReplayInfo info; StatesBrowser::Slot picture; };
    std::vector<ReplayCard> replay_cards_;
    std::optional<ReplayInfo> replay_preview_;
    int replay_view_ = -1;
    bool replays_refresh_ = false;

    void draw_replay_ended();
    corelink::LaunchSpec launch_spec_;
    fs::path replays_dir_, replay_play_;
    std::optional<bool> recording_request_;
    bool diagnostics_pending_ = false;
    bool diagnostics_recording_ = false;
    corelink::ReplayState replay_seen_ = corelink::ReplayState::Idle;
    std::string replay_message_;
    fs::path replay_delete_;

    void draw_overlay();
    void draw_menu();
    void draw_menu_overlay(); // the overlay look (hub_overlay.hpp)
#if defined(__ANDROID__)
    void draw_menu_handle();  // the corner button that opens it on a phone
#endif
    void draw_fault();
    void draw_match_ended();
    void draw_loading();
    void start_vru();
    void service_vru();
    void stop_vru();

    corelink::CoreLink link_;
    corelink::CoreLink pause_companion_;
    struct ShopRomChoice;
    std::shared_ptr<ShopRomChoice> shop_picker_;
    std::unique_ptr<PlaySession> shop_visit_;
    std::vector<std::string> shop_destinations_;
    std::vector<retcomm::InstalledRomhack> shop_bases_;
    bool shop_acknowledge_ = false;
    bool shop_hold_ = false;
    bool shop_pause_on_arrival_ = false;
    bool shop_has_mailbox_ = false;
    bool shop_host_ready_ = false;
    std::uint32_t shop_request_ = 0;
    std::uint32_t shop_mode_ = 0;
    std::uint64_t completed_visit_fields_ = 0;
    std::string shop_message_;
    std::uint64_t shop_message_until_ = 0;
    bool companion_enabled_ = false;
    bool companion_ready_ = false;
    bool companion_visible_ = false;
    bool companion_main_paused_ = false;
    bool companion_resume_pending_ = false;
    bool companion_toggle_held_ = false;
    bool companion_can_open_ = false;
    bool companion_sync_pending_ = false;
    bool companion_sync_sent_ = false;
    bool companion_world_requested_ = false;
    std::vector<std::uint8_t> companion_world_;
    std::vector<std::uint8_t> companion_panel_;
    std::array<std::uint8_t, 9> companion_panel_publish_{5};
    std::array<int, 2> companion_flight_origin_{};
    std::uint8_t companion_flight_item_ = 0xff;
    bool companion_sprite_protocol_ = false;
    bool companion_panel_published_ = false;
    std::uint64_t companion_only_fields_ = 0;
    std::uint64_t companion_only_target_ = 0;
    std::ofstream companion_inputs_;
    std::uint64_t companion_input_field_ = 0;
    std::uint64_t companion_input_start_ns_ = 0;
    std::uint16_t companion_pause_state_ = 0;
    std::array<std::uint8_t, 85> companion_inventory_map_{};
    std::array<std::uint8_t, 40> main_inventory_{};
    std::array<std::uint8_t, 3> main_special_{}, main_items_{}, main_slots_{};
    std::array<std::uint8_t, 48> companion_inventory_{};
    bool companion_equipping_ = false;
    std::uint8_t companion_ticket_ = 0;
    std::deque<std::array<std::uint8_t, 5>> companion_equips_;
    std::optional<std::array<std::uint8_t, 5>> companion_equip_in_flight_;
    PlayArgs args_;
    fs::path base_workspace_;
    std::uint32_t presentation_width_ = 0, presentation_height_ = 0;
    bool menu_open_ = false;
    bool menu_focus_ = false; // the menu just opened: put the nav ring on it
    bool netplay_ = false;
    bool finished_ = false;
    bool user_quit_ = false;

    // The core's frame, scaled as args_.picture says.
    Picture picture_;
    GpuFrames gpu_frames_;
    std::uint64_t picture_frame_ = 0;

    // Audio: an SDL stream fed from the link's ring; its fill level paces
    // grants (the core states no frame rate; its audio clock stands in).
    SDL_AudioStream* audio_ = nullptr;
    std::uint32_t audio_hz_ = 0;
    std::vector<std::int16_t> audio_buf_;

    // Pacing before audio exists: a fixed 60 Hz.
    std::uint64_t next_grant_ns_ = 0;
    std::uint64_t last_persist_ns_ = 0;

    fs::path runner_log_;
    std::vector<std::string> fault_log_; // runner.log's tail, read once
    bool fault_log_loaded_ = false;

    // The overlay (Retro-Runtime retro_overlay) and one texture per layer.
    retro::overlay::Osd osd_;
    StatesBrowser states_;  // the quick menu's Save states page (hub_states.hpp)
    retro::overlay::InputGuard guard_;
    struct LayerTex {
        unsigned int tex = 0;
        std::uint64_t rev = 0;
        std::uint32_t w = 0, h = 0;
    };
    std::map<std::uint32_t, LayerTex> layer_tex_;
    fs::path states_dir_;
    bool states_configured_ = false;
    // The quick menu is two pages: the main one and the save-state browser.
    using MenuPage = PlayMenuPage;
    MenuPage menu_page_ = MenuPage::Main;
    int states_view_ = -1;    // the slot shown alone, -1 = the twelve slots
    int states_confirm_ = -1; // a slot waiting for "Overwrite?" / "Delete?"
    bool states_confirm_delete_ = false;
    void draw_states_page(const retcomm::hub::overlay::Metrics& m);
    StatesBrowser::Request state_request_; // waiting for a gap between frames

    // The VRU Microphone, when a seat holds one: the title's vocabulary, the
    // companion's state machine, the microphone and the link's data channel.
    struct Vru {
        int seat = -1;                 // the one VRU seat (0-3); -1 = none
        vru::Vocabulary vocabulary;
        std::string vocabulary_note;   // why none, naming the path looked at
        vru::SpeechMachine machine;
        vru::Microphone mic;
        std::vector<std::string> grammar; // what the mic last got
        bool started = false;
        bool link_told = false;        // the "no accessory data" toast shown
        std::string last_status;       // the recognizer's, as last toasted
    };
    Vru vru_;
    AccessoryLink accessory_{link_};

    PlayPrefs prefs_;
    bool turbo_ = false;          // turbo in effect this frame
    bool turbo_key_ = false;      // its key held
    bool turbo_pad_ = false;      // toggled by its Function combo
    // Turbo's sound (keep_turbo_sound): whether a stretch is being kept, and
    // its last few milliseconds, held back to fade out when it ends.
    bool turbo_keeping_ = false;
    std::vector<std::int16_t> turbo_tail_;
    bool turbo_running_ = false;  // what tick() last put in force
    std::optional<int> saved_swap_interval_; // vsync to put back when turbo ends
    std::array<bool, kHostActionCount> combo_prev_{}; // last frame's combos
    bool l3r3_prev_ = false;
    bool audio_paused_ = true;    // the SDL stream's state, as last set
    bool was_paused_ = false;
};

} // namespace retcomm::hub
