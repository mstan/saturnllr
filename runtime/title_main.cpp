#include "launcher_profile.h"
#include "desktop.h"
#include "saturnllr/title.hpp"
#include "sha256.h"
#include "launcher_model.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "recomp_persistence/atomic_file.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

extern "C" int saturn_runner_main(int argc, char **argv);

namespace {

namespace fs = std::filesystem;

constexpr int refresh_rates[] = {90, 120, 144, 165, 180, 240, 360};
constexpr int sample_counts[] = {2, 4, 8, 16};
constexpr int aspect_choices[] = {0,10,16,21,32}; // To nine, except that 10 is 16:10.
constexpr int resolution_choices[] = {0,1,2,3,4,5,6,7,8}; // Times the console's. Zero follows the display.

struct Preferences {
    std::string bios, disc;
    bool widescreen = true;
    int wide_aspect = 0;
    uint64_t test_frames = 0;
    std::string test_frame, test_replay;
    bool diagnostics = true;
    bool interpolation = false;
    bool supersampling = true;
    bool high_resolution = true;
    bool smooth_scaling = false;
    int resolution = 2;
    int target_fps = 120;
    int samples = 2;
    int scale = 3;
    int fullscreen = 0;
    int volume = 100;
    int skip_launcher = 0;
    bool input_saved = false;
    SaturnDesktopInput input[SATURN_INPUT_PORTS];

    Preferences() { widescreen = saturn_title.widescreen; saturn_desktop_default_input(input); }
};

Preferences read_preferences(const std::string &path)
{
    Preferences prefs;
    std::ifstream input(fs::u8path(path));
    for (std::string key; input >> key;) {
        if (key == "bios") input >> std::quoted(prefs.bios);
        else if (key == "disc") input >> std::quoted(prefs.disc);
        else if (key == "aspect") {
            int value = 1;
            if (input >> value) prefs.widescreen = value > 0;
        }
        else if (key == "diagnostics") {
            int value = 1;
            if (input >> value) prefs.diagnostics = value > 0;
        }
        else if (key == "aspect_mode") input >> prefs.wide_aspect;
        else if (key == "interpolation") input >> prefs.interpolation;
        else if (key == "supersampling") input >> prefs.supersampling;
        else if (key == "high_resolution") input >> prefs.high_resolution;
        else if (key == "resolution") input >> prefs.resolution;
        else if (key == "smooth_scaling") input >> prefs.smooth_scaling;
        else if (key == "target_fps") input >> prefs.target_fps;
        else if (key == "samples") input >> prefs.samples;
        else if (key == "scale") input >> prefs.scale;
        else if (key == "fullscreen") input >> prefs.fullscreen;
        else if (key == "volume") input >> prefs.volume;
        else if (key == "skip_launcher") input >> prefs.skip_launcher;
        else if (key == "controller1" || key == "controller2") {
            SaturnDesktopInput &port = prefs.input[key == "controller1" ? 0 : 1];
            std::string guid;
            input >> port.source >> port.deadzone >> port.order >> std::quoted(guid);
            for (int &keycode : port.keys) input >> keycode;
            for (int &binding : port.pad) input >> binding;
            port.source = std::clamp(port.source, int(SATURN_INPUT_NONE), int(SATURN_INPUT_GAMEPAD));
            port.deadzone = std::clamp(port.deadzone, 0, 100);
            port.order = std::max(port.order, 1u);
            if (guid.size() == sizeof(port.guid) - 1)
                std::memcpy(port.guid, guid.c_str(), sizeof(port.guid));
            prefs.input_saved |= bool(input);
        }
        else input.ignore(4096, '\n');
    }
    if (std::find(std::begin(refresh_rates), std::end(refresh_rates), prefs.target_fps) == std::end(refresh_rates))
        prefs.target_fps = 120;
    if (std::find(std::begin(sample_counts), std::end(sample_counts), prefs.samples) == std::end(sample_counts))
        prefs.samples = 2;
    if (std::find(std::begin(aspect_choices),std::end(aspect_choices),prefs.wide_aspect)==std::end(aspect_choices))
        prefs.wide_aspect = 0;
    if (prefs.resolution < 0 || prefs.resolution > 8)
        prefs.resolution = 2;
    return prefs;
}

bool write_preferences(const std::string &path, const Preferences &prefs)
{
    std::ostringstream output;
    output << "bios " << std::quoted(prefs.bios) << "\ndisc " << std::quoted(prefs.disc)
           << "\naspect " << prefs.widescreen << "\naspect_mode " << prefs.wide_aspect
           << "\ndiagnostics " << prefs.diagnostics << "\nscale " << prefs.scale
           << "\ninterpolation " << prefs.interpolation << "\ntarget_fps " << prefs.target_fps
           << "\nsupersampling " << prefs.supersampling << "\nsamples " << prefs.samples
           << "\nhigh_resolution " << prefs.high_resolution << "\nresolution " << prefs.resolution
           << "\nsmooth_scaling " << prefs.smooth_scaling
           << "\nfullscreen " << prefs.fullscreen << "\nvolume " << prefs.volume
           << "\nskip_launcher " << prefs.skip_launcher << '\n';
    for (unsigned i = 0; i < SATURN_INPUT_PORTS; ++i) {
        const SaturnDesktopInput &port = prefs.input[i];
        output << "controller" << i + 1 << ' ' << port.source << ' ' << port.deadzone
               << ' ' << port.order << ' ' << std::quoted(port.guid);
        for (int keycode : port.keys) output << ' ' << keycode;
        for (int binding : port.pad) output << ' ' << binding;
        output << '\n';
    }
    std::string bytes = output.str();
#ifdef _WIN32
    // Match the previous Windows text-stream file bytes.
    std::string native;
    native.reserve(bytes.size());
    for (char byte : bytes) {
        if (byte == '\n') native += '\r';
        native += byte;
    }
    bytes = std::move(native);
#endif
    return output && recomp_atomic_file_store(path.c_str(), bytes.data(), bytes.size());
}

struct ModChoice {
    const char *id, *label, *suffix;
    int Preferences::*value;
    int initial;
    const int *choices;
    int count;
};

struct LauncherMod {
    const char *package, *feature, *package_name, *name, *group, *description;
    bool Preferences::*enabled;
    const ModChoice *option = nullptr;
};
constexpr ModChoice aspect_option{"aspect", "Picture shape", "", &Preferences::wide_aspect,0,
                                  aspect_choices,std::size(aspect_choices)};

#ifdef SATURNLLR_GPU_VIDEO
constexpr ModChoice fps_option{"rate", "Target frame rate", " FPS", &Preferences::target_fps, 120,
                               refresh_rates, std::size(refresh_rates)};
constexpr ModChoice resolution_option{"scale", "Resolution scale", "x", &Preferences::resolution, 2,
                                      resolution_choices, std::size(resolution_choices)};
constexpr ModChoice sampling_option{"samples", "Samples per pixel", "x", &Preferences::samples, 2,
                                    sample_counts, std::size(sample_counts)};
#endif

constexpr LauncherMod launcher_mods[] = {
#if SATURNLLR_TITLE_WIDESCREEN
    {"widescreen", "adaptive-fit", "Widescreen", "Widescreen", "Presentation",
     "Show more of the game. Fit to screen follows your window; turn off for the original picture.",
     &Preferences::widescreen,&aspect_option},
#endif
    {"diagnostics", "record-gameplay", "Diagnostics", "Diagnostics", "Diagnostics",
     "Save a replayable session with controller input, display changes, and a copy of your starting Saturn save.", &Preferences::diagnostics},
    {"smooth-scaling", "smooth-scaling", "Smooth Scaling", "Smooth Scaling", "Presentation",
     "Give every pixel of the picture the same share of your window, so nothing shimmers as it moves. Turn off for the original hard pixel edges.",
     &Preferences::smooth_scaling},
#ifdef SATURNLLR_GPU_VIDEO
    {"internal-resolution", "internal-resolution", "Internal Resolution", "Internal Resolution", "Presentation",
     "Draw the game at a higher resolution than the console, for sharper 3D and smoother edges. Higher scales use more GPU time.",
     &Preferences::high_resolution, &resolution_option},
    {"frame-interpolation", "interpolation", "Frame Interpolation", "Frame Interpolation", "Presentation",
     "Generate motion-interpolated frames between Saturn fields. Adds up to one field of display latency.",
     &Preferences::interpolation, &fps_option},
    {"supersampling", "supersampling", "Supersampling", "Supersampling", "Presentation",
     "Render multiple samples per pixel and average them to smooth edges. Higher settings use more GPU time.",
     &Preferences::supersampling, &sampling_option},
#endif
};

int mod_count(void *) { return sizeof(launcher_mods) / sizeof(*launcher_mods); }

int mod_package(void *context, int index, RecompLauncherCModPackage *out)
{
    if (!out || index < 0 || index >= mod_count(context)) return 0;
    const LauncherMod &mod = launcher_mods[index];
    *out = {};
    std::snprintf(out->id, sizeof(out->id), "%s", mod.package);
    std::snprintf(out->name, sizeof(out->name), "%s", mod.package_name);
    std::snprintf(out->version, sizeof(out->version), "1");
    std::snprintf(out->description, sizeof(out->description), "%s", mod.description);
    out->enabled = static_cast<Preferences *>(context)->*mod.enabled;
    return 1;
}

int mod_feature(void *context, int index, RecompLauncherCModFeature *out)
{
    if (!out || index < 0 || index >= mod_count(context)) return 0;
    const LauncherMod &mod = launcher_mods[index];
    *out = {};
    std::snprintf(out->id, sizeof(out->id), "%s", mod.feature);
    std::snprintf(out->package_id, sizeof(out->package_id), "%s", mod.package);
    std::snprintf(out->package_name, sizeof(out->package_name), "%s", mod.package_name);
    std::snprintf(out->package_version, sizeof(out->package_version), "1");
    std::snprintf(out->name, sizeof(out->name), "%s", mod.name);
    std::snprintf(out->group, sizeof(out->group), "%s", mod.group);
    std::snprintf(out->description, sizeof(out->description), "%s", mod.description);
    out->enabled = static_cast<Preferences *>(context)->*mod.enabled;
    out->option_count = mod.option ? 1 : 0;
    return 1;
}

const LauncherMod *find_mod(const char *package, const char *feature)
{
    if (!package) return nullptr;
    for (const LauncherMod &mod : launcher_mods) {
        if (!std::strcmp(package, mod.package) && (!feature || !std::strcmp(feature, mod.feature)))
            return &mod;
    }
    return nullptr;
}

int enable_mod(void *context, const char *package, const char *feature, int enabled)
{
    const LauncherMod *mod = find_mod(package, feature);
    if (!mod) return 0;
    static_cast<Preferences *>(context)->*mod->enabled = enabled != 0;
    return 1;
}

int mod_option(void *context, const char *package, const char *feature, int index, RecompLauncherCModOption *out)
{
    const LauncherMod *mod = find_mod(package, feature);
    if (!mod || !mod->option || index != 0 || !out) return 0;
    const ModChoice &option = *mod->option;
    *out = {};
    std::snprintf(out->id, sizeof(out->id), "%s", option.id);
    std::snprintf(out->label, sizeof(out->label), "%s", option.label);
    std::snprintf(out->value, sizeof(out->value), "%d", static_cast<Preferences *>(context)->*option.value);
    std::snprintf(out->default_value, sizeof(out->default_value), "%d", option.initial);
    out->type = RECOMP_MOD_OPTION_CHOICE;
    out->choice_count = option.count;
    return 1;
}

int mod_choice(void *, const char *package, const char *feature, const char *id, int index, RecompLauncherCModChoice *out)
{
    const LauncherMod *mod = find_mod(package, feature);
    if (!mod || !mod->option || !id || std::strcmp(id, mod->option->id) || !out ||
        index < 0 || index >= mod->option->count)
        return 0;
    const int value = mod->option->choices[index];
    *out = {};
    std::snprintf(out->value, sizeof(out->value), "%d", value);
    std::snprintf(out->label, sizeof(out->label), "%d%s", value, mod->option->suffix);
    if (mod->option == &aspect_option)
        std::snprintf(out->label,sizeof(out->label),value == 10 ? "16:%d" : value ? "%d:9" : "Fit to screen",value);
#ifdef SATURNLLR_GPU_VIDEO
    if (mod->option == &resolution_option && !value)
        std::snprintf(out->label, sizeof(out->label), "Match display");
#endif
    return 1;
}

int mod_set_option(void *context, const char *package, const char *feature, const char *id, const char *value)
{
    const LauncherMod *mod = find_mod(package, feature);
    if (!mod || !mod->option || !id || !value || std::strcmp(id, mod->option->id)) return 0;
    const ModChoice &option = *mod->option;
    for (int i = 0; i < option.count; ++i) {
        if (std::to_string(option.choices[i]) == value) {
            static_cast<Preferences *>(context)->*option.value = option.choices[i];
            return 1;
        }
    }
    return 0;
}

int enable_mod_package(void *context, const char *package, int enabled)
{
    return enable_mod(context, package, nullptr, enabled);
}

int enable_mod_feature(void *context, const char *package, const char *feature, int enabled)
{
    return feature && enable_mod(context, package, feature, enabled);
}

void launcher_input(RecompLauncherCSettings &settings, const SaturnDesktopInput input[2])
{
    uint32_t selected[SATURN_INPUT_PORTS];
    saturn_desktop_find_gamepads(input, selected);
    for (unsigned i = 0; i < SATURN_INPUT_PORTS; ++i) {
        settings.player_src[i] = input[i].source;
        settings.deadzone[i] = input[i].deadzone;
        std::copy_n(input[i].keys, SATURN_INPUT_BUTTONS, settings.player_key_bind[i]);
        std::copy_n(input[i].pad, SATURN_INPUT_BUTTONS, settings.player_pad_bind[i]);
        std::snprintf(settings.player_gamepad_guid[i], sizeof(settings.player_gamepad_guid[i]), "%s", input[i].guid);
        settings.player_gamepad_instance[i] = selected[i] ? selected[i] + 1 : 0;
    }
}

void save_input(Preferences &prefs, const RecompLauncherCSettings &settings)
{
    for (unsigned i = 0; i < SATURN_INPUT_PORTS; ++i) {
        SaturnDesktopInput &port = prefs.input[i];
        port.source = settings.player_src[i];
        port.deadzone = std::clamp(settings.deadzone[i], 0, 100);
        std::copy_n(settings.player_key_bind[i], SATURN_INPUT_BUTTONS, port.keys);
        std::copy_n(settings.player_pad_bind[i], SATURN_INPUT_BUTTONS, port.pad);
        if (port.source != SATURN_INPUT_GAMEPAD) {
            port.guid[0] = '\0';
            port.order = 1;
            port.instance = 0;
            continue;
        }
        const char *guid = settings.player_gamepad_guid[i];
        if (std::strcmp(port.guid, guid)) {
            std::snprintf(port.guid, sizeof(port.guid), "%.32s", guid);
            port.order = 1;
        }
        const uint32_t instance = settings.player_gamepad_instance[i];
        port.instance = 0;
        if (instance) saturn_desktop_remember_gamepad(&port, instance - 1);
    }
    prefs.input_saved = true;
}

int verify_bios(void *, const char *path, const char *, RecompLauncherCBiosVerify *result)
{
    *result = {};
    if (!path || !*path) {
        std::snprintf(result->detail, sizeof(result->detail), "Choose the original %s BIOS.", saturn_title.bios_name);
        return 1;
    }
    std::vector<uint8_t> bytes(512 * 1024);
    std::ifstream input(fs::u8path(path), std::ios::binary);
    if (input.read(reinterpret_cast<char *>(bytes.data()), bytes.size()) && input.peek() == EOF) {
        uint8_t actual[32];
        recompui_sha256_compute(bytes.data(), bytes.size(), actual);
        char hex[65];
        for (unsigned i = 0; i < 32; ++i) std::snprintf(hex + 2*i, 3, "%02x", actual[i]);
        result->ok = std::strcmp(hex, saturn_title.bios_sha256) == 0;
    }
    std::snprintf(result->detail, sizeof(result->detail), result->ok ? "%s BIOS verified" :
                  "Choose the original %s BIOS.", saturn_title.bios_name);
    return 1;
}

int verify_disc(const char *path, RecompLauncherCDiscVerify *result)
{
    *result = {};
    if (!path || !*path)
        return 1;
    result->verdict = 3;
    if (saturn_title.firmware) {
        RecompLauncherCBiosVerify bios{};
        verify_bios(nullptr, path, nullptr, &bios);
        result->iso_ok = bios.ok;
        result->verdict = bios.ok ? 1 : 3;
        result->serial_status = bios.ok ? RECOMP_SERIAL_LISTED : RECOMP_SERIAL_NOT_LISTED;
        std::snprintf(result->serial, sizeof(result->serial), "%s", saturn_title.bios_name);
        std::snprintf(result->region, sizeof(result->region), "%s", saturn_title.region);
        return 1;
    }
    std::snprintf(result->expected_serials, sizeof(result->expected_serials), "%s %s", saturn_title.product, saturn_title.revision);
    try {
        saturnllr::Disc disc(fs::u8path(path));
        const auto header = disc.read_saturn_header();
        result->track_count = (int)disc.tracks().size();
        std::snprintf(result->serial, sizeof(result->serial), "%s", header.product.c_str());
        result->serial_status = RECOMP_SERIAL_NOT_LISTED;
        saturnllr::validate_title_disc(disc, header);
        result->iso_ok = 1;
        result->verdict = 1;
        result->serial_status = RECOMP_SERIAL_LISTED;
        std::snprintf(result->region, sizeof(result->region), "%s", saturn_title.region);
    } catch (const std::exception &) {
        // The launcher reports an unreadable or unsupported CUE for this path.
    }
    return 1;
}

bool ready_to_play(const Preferences &prefs)
{
    RecompLauncherCBiosVerify bios_result{};
    RecompLauncherCDiscVerify disc_result{};
    if (saturn_title.firmware) {
        verify_bios(nullptr, prefs.disc.c_str(), nullptr, &bios_result);
        return bios_result.ok;
    }
    verify_bios(nullptr, prefs.bios.c_str(), prefs.disc.c_str(), &bios_result);
    verify_disc(prefs.disc.c_str(), &disc_result);
    return bios_result.ok && disc_result.verdict == 1;
}

int play_game(const char *exe, const Preferences &prefs, const std::string &battery, const fs::path &profile)
{
    std::vector<std::string> arguments = {exe, saturn_title.firmware ? prefs.disc : prefs.bios, "--window",
        "--battery", battery, "--window-scale", std::to_string(std::clamp(prefs.scale, 1, 8)),
        "--fullscreen", std::to_string(std::clamp(prefs.fullscreen, 0, 2)),
        "--volume", std::to_string(std::clamp(prefs.volume, 0, 100))};
    if (!saturn_title.firmware) arguments.insert(arguments.end(), {"--disc", prefs.disc});
    if (prefs.test_frames) {
        arguments[2] = "--frames";
        arguments.insert(arguments.begin()+3,std::to_string(prefs.test_frames));
        arguments.emplace_back("--hidden-window");
        for (size_t i=0;i+1<arguments.size();++i)
            if (arguments[i]=="--volume" || arguments[i]=="--fullscreen") arguments[i+1]="0";
        if (!prefs.test_frame.empty()) arguments.insert(arguments.end(),{"--frame",prefs.test_frame});
        if (!prefs.test_replay.empty()) arguments.insert(arguments.end(),{"--pad-replay",prefs.test_replay});
    }
    // Ephemeral native review controls do not change saved player preferences.
#if SATURNLLR_DEBUG_RINGS
    if (const char *port = std::getenv("SATURNLLR_REVIEW_PORT")) {
        arguments.insert(arguments.end(), {"--perf-port", port, "--start-paused"});
        if (const char *replay = std::getenv("SATURNLLR_REVIEW_REPLAY"))
            arguments.insert(arguments.end(), {"--pad-replay", replay});
    }
#endif
    if (prefs.widescreen) {
        arguments.emplace_back("--fit-to-screen");
        if (prefs.wide_aspect == 10) arguments.insert(arguments.end(),{"--fit-viewport","16","10"});
        else if (prefs.wide_aspect) arguments.insert(arguments.end(),{"--fit-viewport",std::to_string(prefs.wide_aspect),"9"});
    }
    if (!prefs.smooth_scaling)
        arguments.emplace_back("--hard-scaling");
#ifdef SATURNLLR_GPU_VIDEO
    if (prefs.high_resolution) {
        arguments.emplace_back("--internal-resolution");
        arguments.emplace_back(prefs.resolution ? std::to_string(prefs.resolution) : "display");
    }
    if (prefs.supersampling) {
        arguments.emplace_back("--supersampling");
        arguments.emplace_back(std::to_string(prefs.samples));
    }
    if (prefs.interpolation) {
        arguments.emplace_back("--interpolation-fps");
        arguments.emplace_back(std::to_string(prefs.target_fps));
    }
#endif
    if (prefs.diagnostics) {
        const fs::path recordings = profile / "diagnostics";
        const fs::path session = recordings / ("session-" + std::to_string(SDL_GetPerformanceCounter()));
        std::error_code error;
        fs::create_directories(recordings, error);
        if (!error && fs::create_directory(session, error)) {
            arguments.emplace_back("--record-diagnostic");
            arguments.emplace_back(session.u8string());
#if SATURNLLR_DEBUG_RINGS
            arguments.emplace_back("--perf");
            arguments.emplace_back((session / "frame-timing.json").u8string());
#endif
        } else {
            std::fputs("Could not create the gameplay recording directory.\n", stderr);
        }
    }
    std::vector<char *> native;
    for (auto &argument : arguments) native.push_back(argument.data());
    native.push_back(nullptr);
    return saturn_runner_with_input((int)arguments.size(), native.data(), prefs.input_saved ? prefs.input : nullptr);
}

struct PlayCheck { unsigned frames=0; bool released=false, announced=false; };
void check_play(void *context, void *model, void *, unsigned phase)
{
    auto &check=*static_cast<PlayCheck *>(context);
    if (phase!=1 || !model || check.released) return;
    auto *launcher=static_cast<LauncherModel *>(model);
    if (!check.announced) {
        std::fprintf(stderr,"Play check: launcher ready=%d image=%d bios=%d preparing=%d\n",
            launcher_model_can_launch(launcher),launcher->rom_present,launcher->setup_bios_ok,launcher->setup_preparing);
        std::fflush(stderr);
        check.announced=true;
    }
    if (!launcher_model_can_launch(launcher)) return;
    if (++check.frames < 4) return;
    ImGuiWindow *window=ImGui::FindWindowByName("##launcher");
    if (!window) return;
    ImGui::FocusWindow(window);
    ImGui::SetFocusID(window->GetID("##play"),window);
    std::fputs("Play check: activating the actual Play item\n",stderr);std::fflush(stderr);
    // Hidden windows have no visible keyboard-navigation cursor. Queue the
    // widget's normal activation, which still runs ButtonBehavior/press_play
    // and the shared launch commit. Do not call the runtime or model action.
    ImGui::ActivateItemByID(window->GetID("##play"));
    check.released=true;
}

int open_launcher(int argc, char **argv, int option_start, bool force_launcher)
{
    std::string initial_bios, initial_disc, battery;
    uint64_t test_frames=0;
    std::string test_frame,test_replay;
    fs::path folder;
    for (int i = option_start; i + 1 < argc; i += 2) {
        const std::string option = argv[i];
        if (option == "--bios") {
            initial_bios = argv[i + 1];
        } else if (option == "--disc") {
            initial_disc = argv[i + 1];
        } else if (option == "--battery") {
            battery = argv[i + 1];
        } else if (option == "--profile-dir") {
            folder = fs::u8path(argv[i + 1]);
        } else if (option == "--test-play") {
            char *end=nullptr;
            test_frames=std::strtoull(argv[i+1],&end,10);
            if (!test_frames || !end || *end) return 2;
        } else if (option == "--frame") {
            test_frame=argv[i+1];
        } else if (option == "--pad-replay") {
            test_replay=argv[i+1];
        } else {
            std::fprintf(stderr, "Unknown launcher option %s\n", argv[i]);
            return 2;
        }
    }
    if ((argc - option_start) % 2 != 0) {
        std::fputs("Pass paths after --bios, --disc, --battery and --profile-dir.\n", stderr);
        return 2;
    }
    if (folder.empty()) {
        char *storage = SDL_GetPrefPath(saturn_title.profile_namespace, saturn_title.name);
        if (!storage) {
            std::fprintf(stderr, "Could not open the game preferences directory. %s\n", SDL_GetError());
            return 2;
        }
        folder = fs::u8path(storage);
        SDL_free(storage);
    } else {
        std::error_code error;
        fs::create_directories(folder, error);
        if (error) {
            std::fprintf(stderr, "Could not create the game profile directory. %s\n", error.message().c_str());
            return 2;
        }
    }
    const std::string settings_path = (folder / "launcher-settings.txt").u8string();
    const std::string ui_config_path = (folder / "config.ini").u8string();
    if (battery.empty()) battery = (folder / (std::string(saturn_title.name) + ".battery")).u8string();
    Preferences prefs = read_preferences(settings_path);
    prefs.test_frames=test_frames; prefs.test_frame=test_frame; prefs.test_replay=test_replay;
    if (prefs.bios.empty()) prefs.bios = initial_bios;
    if (prefs.disc.empty()) prefs.disc = initial_disc;
    if (saturn_title.firmware && prefs.disc.empty()) prefs.disc = initial_bios;
    if (!force_launcher && !test_frames && prefs.skip_launcher && ready_to_play(prefs))
        return play_game(argv[0], prefs, battery, folder);

    SDL_SetMainReady();
    if (test_frames) { std::fputs("Play check: initializing controllers\n",stderr);std::fflush(stderr); }
    const bool pads_ready = SDL_InitSubSystem(SDL_INIT_GAMEPAD);
    if (test_frames) { std::fputs("Play check: opening shared launcher\n",stderr);std::fflush(stderr); }
    recomp_launcher_set_preserve_sdl(pads_ready);
    if (pads_ready && !prefs.input_saved) {
        int count;
        SDL_JoystickID *ids = SDL_GetGamepads(&count);
        for (int i = 0; ids && i < count && i < SATURN_INPUT_PORTS; ++i)
            if (saturn_desktop_remember_gamepad(&prefs.input[i], ids[i]))
                prefs.input[i].source = SATURN_INPUT_GAMEPAD;
        SDL_free(ids);
    }

    RecompLauncherCSettings settings{};
    settings.window_scale = std::clamp(prefs.scale, 1, 8);
    settings.fullscreen = std::clamp(prefs.fullscreen, 0, 2);
    settings.volume = std::clamp(prefs.volume, 0, 100);
    settings.skip_launcher = prefs.skip_launcher != 0;
    std::snprintf(settings.bios_path, sizeof(settings.bios_path), "%s", prefs.bios.c_str());
    launcher_input(settings, prefs.input);
    RecompLauncherCSettings defaults = settings;
    SaturnDesktopInput input_defaults[SATURN_INPUT_PORTS];
    saturn_desktop_default_input(input_defaults);
    for (unsigned i = 0; i < SATURN_INPUT_PORTS; ++i) {
        std::copy_n(input_defaults[i].keys, SATURN_INPUT_BUTTONS, defaults.player_key_bind[i]);
        std::copy_n(input_defaults[i].pad, SATURN_INPUT_BUTTONS, defaults.player_pad_bind[i]);
        defaults.deadzone[i] = input_defaults[i].deadzone;
    }
    defaults.window_scale = 3;
    defaults.fullscreen = 0;
    defaults.volume = 100;
    defaults.skip_launcher = 0;

    RecompLauncherCModProvider mods{};
    mods.ctx = &prefs;
    mods.package_count = mod_count;
    mods.package_get = mod_package;
    mods.set_enabled = enable_mod_package;
    mods.feature_count = mod_count;
    mods.feature_get = mod_feature;
    mods.feature_enable = enable_mod_feature;
    mods.feature_option_get = mod_option;
    mods.feature_choice_get = mod_choice;
    mods.feature_set_option = mod_set_option;

    RecompLauncherCGameInfo game{};
    launcher_profile_apply("saturn", &game);
    game.name = saturn_title.name;
    game.region = saturn_title.region;
    game.num_players = saturn_title.players;
    game.mods = &mods;
    game.settings_bindings = 1;
    game.default_settings = &defaults;
    game.bios_name = "Sega Saturn BIOS";
    game.bios_verify_for_rom = verify_bios;
    game.disc_verify = verify_disc;
    static const char *const firmware_patterns[] = {"*.bin", "*.rom"};
    if (saturn_title.firmware) {
        game.has_bios = 0;
        game.bios_verify_for_rom = nullptr;
        game.rom_noun = "BIOS";
        game.rom_patterns = firmware_patterns;
        game.num_rom_patterns = 2;
        game.rom_filter_desc = "Sega Saturn BIOS (.bin .rom)";
    }
    game.boxart_path = saturn_title.cover;
    game.config_path = ui_config_path.c_str();
    game.host_persists_paths = 1;
    game.linear_filter_hidden = 1;

    char selected[4096] = {};
    PlayCheck check;
    if (test_frames) {
        recomp_launcher_set_window_hidden(1);
        recomp_launcher_set_host_frame_hook(check_play,&check);
    }
    const int result = recomp_launcher_run_window(game.name, &settings, &game, nullptr,
                                                  prefs.disc.c_str(), selected, sizeof(selected));
    recomp_launcher_set_host_frame_hook(nullptr,nullptr);
    recomp_launcher_set_window_hidden(0);
    recomp_launcher_set_preserve_sdl(0);
    if (result != RECOMP_LAUNCHER_RESULT_LAUNCH && result != RECOMP_LAUNCHER_RESULT_QUIT) {
        if (pads_ready) SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
        std::fputs("The launcher could not open.\n", stderr);
        return 2;
    }
    prefs.bios = settings.bios_path;
    if (result == RECOMP_LAUNCHER_RESULT_LAUNCH) prefs.disc = selected;
    save_input(prefs, settings);
    prefs.scale = settings.window_scale;
    prefs.fullscreen = settings.fullscreen;
    prefs.volume = settings.volume;
    prefs.skip_launcher = settings.skip_launcher != 0;
    if (!write_preferences(settings_path, prefs))
        std::fprintf(stderr, "Could not save launcher settings at %s.\n", settings_path.c_str());
    if (result == RECOMP_LAUNCHER_RESULT_QUIT) {
        if (pads_ready) SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
        return 0;
    }

    if (!ready_to_play(prefs)) {
        if (pads_ready) SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
        std::fputs(saturn_title.firmware ? "Choose the supported Saturn BIOS before Play.\n" :
                   "Choose the supported disc and Saturn BIOS before Play.\n", stderr);
        return 2;
    }
    return play_game(argv[0], prefs, battery, folder);
}

} // namespace

int main(int argc, char **argv)
{
    if (argc < 2)
        return open_launcher(argc, argv, argc, false);
    if (std::strcmp(argv[1], "--launcher") == 0)
        return open_launcher(argc, argv, 2, true);
    if (std::strcmp(argv[1], "--bios") == 0 || std::strcmp(argv[1], "--disc") == 0 ||
        std::strcmp(argv[1], "--battery") == 0 || std::strcmp(argv[1], "--profile-dir") == 0 ||
        std::strcmp(argv[1], "--test-play") == 0)
        return open_launcher(argc, argv, 1, false);
    return saturn_runner_main(argc, argv);
}
