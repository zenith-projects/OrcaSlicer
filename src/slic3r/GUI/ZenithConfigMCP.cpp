#include "slic3r/GUI/ZenithConfigMCP.hpp"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
using zenith_socket = SOCKET;
static constexpr zenith_socket ZENITH_BAD_SOCKET = INVALID_SOCKET;
#else
#  include <arpa/inet.h>
#  include <netinet/in.h>
#  include <sys/socket.h>
#  include <unistd.h>
using zenith_socket = int;
static constexpr zenith_socket ZENITH_BAD_SOCKET = -1;
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include <nlohmann/json.hpp>

#include <wx/bitmap.h>
#include <wx/dcbuffer.h>
#include <wx/dcmemory.h>
#include <wx/display.h>
#include <wx/filename.h>
#include <wx/frame.h>
#include <wx/graphics.h>
#include <wx/region.h>

#include "libslic3r/Config.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "slic3r/GUI/BackgroundSlicingProcess.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/ParamsPanel.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Tab.hpp"

namespace Slic3r { namespace GUI {
namespace {

constexpr int kPort = 13620;

struct Change {
    int         id{0};
    std::string level;
    int         object{-1};
    int         volume{-1};
    int         plate{-1};
    int         slot{0};
    double      z_min{0};
    double      z_max{0};
    std::string family;
    std::string key;
    std::string before;
    std::string after;
    bool        before_present{false};
    bool        reverted{false};
    bool        mutation{true};
    bool        failed{false};
    std::string action;
    std::string summary;
};

std::vector<Change>   g_journal;
int                   g_next_id = 1;
std::function<void()> g_refresh_hud;
std::string           g_project_token;
bool                  g_project_token_ready = false;

struct KeySets {
    std::unordered_set<std::string> process;
    std::unordered_set<std::string> filament;
    std::unordered_set<std::string> printer;
    std::unordered_set<std::string> region;
    std::unordered_set<std::string> object;
    std::unordered_set<std::string> plate;
};

const KeySets& key_sets()
{
    static const KeySets sets = [] {
        KeySets out;
        for (const std::string& key : Preset::print_options()) out.process.insert(key);
        for (const std::string& key : Preset::filament_options()) out.filament.insert(key);
        for (const std::string& key : Preset::printer_options()) out.printer.insert(key);
        for (const std::string& key : PrintRegionConfig().keys()) out.region.insert(key);
        for (const std::string& key : PrintObjectConfig().keys()) out.object.insert(key);
        const char* plate_keys[] = {
            "curr_bed_type", "print_sequence", "spiral_mode", "skirt_start_angle",
            "first_layer_print_sequence", "other_layers_print_sequence",
            "other_layers_print_sequence_nums", "filament_map_mode",
            "imex_parallel_mode", "imex_head_filament_map"
        };
        for (const char* key : plate_keys) out.plate.insert(key);
        return out;
    }();
    return sets;
}

void refresh_hud()
{
    if (g_refresh_hud)
        g_refresh_hud();
}

nlohmann::json fail(const nlohmann::json& id, const std::string& message)
{
    return {{"id", id}, {"ok", false}, {"error", message}};
}

bool is_gcode_key(const std::string& key)
{
    return key.find("gcode") != std::string::npos;
}

bool is_filament_slot_key(const std::string& key)
{
    return key == "extruder" || key.size() > 9 && key.compare(key.size() - 9, 9, "_filament") == 0
        || key.size() > 12 && key.compare(key.size() - 12, 12, "_filament_id") == 0;
}

std::string family_of(const std::string& key)
{
    const KeySets& sets = key_sets();
    if (sets.filament.count(key)) return "filament";
    if (sets.printer.count(key)) return "printer";
    if (sets.process.count(key)) return "process";
    return "";
}

const char* type_name(ConfigOptionType type)
{
    switch (type) {
    case coFloat: return "float";
    case coFloats: return "floats";
    case coInt: return "int";
    case coInts: return "ints";
    case coString: return "string";
    case coStrings: return "strings";
    case coPercent: return "percent";
    case coPercents: return "percents";
    case coFloatOrPercent: return "float_or_percent";
    case coFloatsOrPercents: return "floats_or_percents";
    case coBool: return "bool";
    case coBools: return "bools";
    case coEnum: return "enum";
    case coEnums: return "enums";
    default: return "other";
    }
}

const char* volume_kind(const ModelVolume& volume)
{
    if (volume.is_model_part()) return "part";
    if (volume.is_modifier()) return "modifier";
    if (volume.is_negative_volume()) return "negative";
    if (volume.is_support_blocker()) return "support_blocker";
    if (volume.is_support_enforcer()) return "support_enforcer";
    if (volume.is_precise_seam()) return "seam";
    return "other";
}

int json_int(const nlohmann::json& request, const char* key, int fallback)
{
    if (!request.contains(key) || request[key].is_null()) return fallback;
    const nlohmann::json& value = request[key];
    if (value.is_number_integer()) return value.get<int>();
    if (value.is_number()) return static_cast<int>(value.get<double>());
    if (value.is_string()) {
        try { return std::stoi(value.get<std::string>()); }
        catch (...) {}
    }
    return fallback;
}

double json_double(const nlohmann::json& request, const char* key, double fallback)
{
    if (!request.contains(key) || request[key].is_null()) return fallback;
    const nlohmann::json& value = request[key];
    if (value.is_number()) return value.get<double>();
    if (value.is_string()) {
        try { return std::stod(value.get<std::string>()); }
        catch (...) {}
    }
    return fallback;
}

bool json_bool(const nlohmann::json& request, const char* key)
{
    if (!request.contains(key) || request[key].is_null()) return false;
    const nlohmann::json& value = request[key];
    if (value.is_boolean()) return value.get<bool>();
    if (value.is_number()) return value.get<double>() != 0;
    return false;
}

std::string json_text(const nlohmann::json& request, const char* key)
{
    if (!request.contains(key) || request[key].is_null()) return "";
    const nlohmann::json& value = request[key];
    if (value.is_string()) return value.get<std::string>();
    if (value.is_boolean()) return value.get<bool>() ? "1" : "0";
    return value.dump();
}

std::string project_token()
{
    Plater* plater = wxGetApp().plater();
    if (!plater) return {};
    std::string token = plater->get_project_filename().ToUTF8().data();
    token.push_back('\n');
    token += plater->model().get_backup_path();
    token.push_back('\n');
    token += std::to_string(plater->model().id().id);
    return token;
}

void remember_project_token()
{
    g_project_token = project_token();
    g_project_token_ready = true;
}

void sync_project_session()
{
    const std::string token = project_token();
    if (!g_project_token_ready) {
        g_project_token = token;
        g_project_token_ready = true;
        return;
    }
    if (token == g_project_token)
        return;
    g_project_token = token;
    if (!g_journal.empty()) {
        g_journal.clear();
        g_next_id = 1;
        refresh_hud();
    }
}

struct BackupHold {
    BackupHold() { hold_backup(true); }
    ~BackupHold() { hold_backup(false); }
};

std::string read_value(const DynamicPrintConfig& config, const std::string& key)
{
    if (!config.has(key) || config.option(key) == nullptr)
        return "";
    return config.opt_serialize(key);
}

Preset::Type family_type(const std::string& family)
{
    if (family == "filament") return Preset::TYPE_FILAMENT;
    if (family == "printer") return Preset::TYPE_PRINTER;
    return Preset::TYPE_PRINT;
}

void refresh_preset_ui(Preset::Type type)
{
    if (Tab* tab = wxGetApp().get_tab(type)) {
        tab->reload_config();
        tab->update_dirty();
    }
    if (Plater* plater = wxGetApp().plater()) {
        plater->update_project_dirty_from_presets();
        plater->on_config_change(wxGetApp().preset_bundle->full_config());
    }
}

void refresh_model_ui(int object_index)
{
    if (Plater* plater = wxGetApp().plater()) {
        if (object_index >= 0 && static_cast<size_t>(object_index) < plater->model().objects.size())
            plater->changed_object(object_index);
        plater->update_project_dirty_from_presets();
    }
    if (ParamsPanel* panel = wxGetApp().params_panel())
        panel->notify_object_config_changed();
    for (Tab* tab : wxGetApp().model_tabs_list) {
        if (auto* model_tab = dynamic_cast<TabPrintModel*>(tab))
            model_tab->update_model_config();
    }
}

void sync_visible_bed_type(BedType bed_type)
{
    PresetBundle* bundle = wxGetApp().preset_bundle;
    if (!bundle)
        return;
    bundle->project_config.set_key_value("curr_bed_type", new ConfigOptionEnum<BedType>(bed_type));
    if (Plater* plater = wxGetApp().plater()) {
        plater->sidebar().set_bed_type_accord_combox(bed_type);
        plater->on_config_change(bundle->full_config());
    }
    if (AppConfig* app = wxGetApp().app_config) {
        const std::string encoded = std::to_string(static_cast<int>(bed_type));
        app->set("curr_bed_type", encoded);
        app->set_printer_setting(bundle->printers.get_selected_preset_name(), "curr_bed_type", encoded);
    }
}

void refresh_plate_ui()
{
    if (auto* plate_tab = dynamic_cast<TabPrintModel*>(wxGetApp().get_plate_tab()))
        plate_tab->update_model_config();
    if (ParamsPanel* panel = wxGetApp().params_panel())
        panel->notify_object_config_changed();
    if (Plater* plater = wxGetApp().plater())
        plater->update_project_dirty_from_presets();
}

struct GlobalTarget {
    DynamicPrintConfig* config{nullptr};
    Preset*             preset{nullptr};
    std::string         error;
};

GlobalTarget global_target(const std::string& family, int slot)
{
    GlobalTarget target;
    PresetBundle* bundle = wxGetApp().preset_bundle;
    if (!bundle) {
        target.error = "presets are not loaded";
        return target;
    }
    if (family == "process") {
        target.preset = &bundle->prints.get_edited_preset();
        target.config = &target.preset->config;
        return target;
    }
    if (family == "printer") {
        target.preset = &bundle->printers.get_edited_preset();
        target.config = &target.preset->config;
        return target;
    }
    if (family == "filament") {
        if (slot < 0 || static_cast<size_t>(slot) >= bundle->filament_presets.size()) {
            target.error = "filament slot is out of range";
            return target;
        }
        target.preset = bundle->filaments.find_preset(bundle->filament_presets[slot], false);
        if (!target.preset) {
            target.error = "filament preset was not found";
            return target;
        }
        if (target.preset == &bundle->filaments.get_selected_preset())
            target.config = &bundle->filaments.get_edited_preset().config;
        else
            target.config = &target.preset->config;
        return target;
    }
    target.error = "family must be process, filament, or printer";
    return target;
}

bool edited_preset_config(const std::string& family, const DynamicPrintConfig* config)
{
    PresetBundle* bundle = wxGetApp().preset_bundle;
    if (!bundle || !config) return false;
    if (family == "process") return config == &bundle->prints.get_edited_preset().config;
    if (family == "printer") return config == &bundle->printers.get_edited_preset().config;
    if (family == "filament") return config == &bundle->filaments.get_edited_preset().config;
    return false;
}

bool level_accepts(const std::string& level, const std::string& family, const std::string& key, std::string& error)
{
    if (!print_config_def.has(key)) {
        error = "unknown setting key";
        return false;
    }
    const KeySets& sets = key_sets();
    const bool filament_slot = is_filament_slot_key(key);
    if (level == "global") {
        const std::string owner = family_of(key);
        if (owner.empty() || owner != family) {
            error = "this key does not belong to that preset family";
            return false;
        }
        return true;
    }
    if (level == "plate") {
        if (!sets.plate.count(key)) {
            error = "this key is not a plate setting";
            return false;
        }
        return true;
    }
    if (level == "object") {
        if (sets.object.count(key) || sets.region.count(key) || filament_slot) return true;
        error = "this key cannot be overridden on an object";
        return false;
    }
    if (level == "volume") {
        if (sets.region.count(key) || filament_slot) return true;
        error = "this key belongs on the object, not on a part or modifier";
        return false;
    }
    if (level == "layer") {
        if (key == "layer_height" || sets.region.count(key) || filament_slot) return true;
        error = "this key cannot be overridden on a height range";
        return false;
    }
    error = "level must be global, plate, object, volume, or layer";
    return false;
}

PartPlate* plate_at(int index, std::string& error)
{
    Plater* plater = wxGetApp().plater();
    if (!plater) {
        error = "no project is open";
        return nullptr;
    }
    PartPlateList& plates = plater->get_partplate_list();
    if (index < 0)
        index = plates.get_curr_plate_index();
    PartPlate* plate = plates.get_plate(index);
    if (!plate)
        error = "plate index is out of range";
    return plate;
}

ModelObject* object_at(int object_index, std::string& error)
{
    Plater* plater = wxGetApp().plater();
    if (!plater) {
        error = "no project is open";
        return nullptr;
    }
    Model& model = plater->model();
    if (object_index < 0 || static_cast<size_t>(object_index) >= model.objects.size()) {
        error = "object index is out of range";
        return nullptr;
    }
    return model.objects[object_index];
}

ModelConfig* volume_config(ModelObject& object, int volume_index, std::string& error)
{
    if (volume_index < 0 || static_cast<size_t>(volume_index) >= object.volumes.size()) {
        error = "volume index is out of range";
        return nullptr;
    }
    return &object.volumes[volume_index]->config;
}

ModelConfig* layer_config(ModelObject& object, double z_min, double z_max, bool create, std::string& error)
{
    if (!(z_max > z_min)) {
        error = "layer range end must be above the start";
        return nullptr;
    }
    constexpr double eps = 1e-4;
    for (auto it = object.layer_config_ranges.begin(); it != object.layer_config_ranges.end(); ++it) {
        const t_layer_height_range& range = it->first;
        const bool same = std::abs(range.first - z_min) < eps && std::abs(range.second - z_max) < eps;
        if (same)
            return &it->second;
        if (z_min < range.second - eps && range.first < z_max - eps) {
            error = "layer range overlaps an existing range";
            return nullptr;
        }
    }
    if (!create) {
        error = "layer range was not found";
        return nullptr;
    }
    return &object.layer_config_ranges[{z_min, z_max}];
}

bool write_dynamic(DynamicPrintConfig& config, const std::string& key, const std::string& value, bool erase,
                    std::string& before, std::string& after, bool& before_present, std::string& error)
{
    before_present = config.has(key);
    before = read_value(config, key);
    if (erase) {
        config.erase(key);
        after = "";
        return true;
    }
    ConfigSubstitutionContext context{ForwardCompatibilitySubstitutionRule::Disable};
    try {
        config.set_deserialize(key, value, context);
    } catch (const std::exception& ex) {
        error = ex.what();
        return false;
    }
    after = read_value(config, key);
    return true;
}

bool write_model(ModelConfig& config, const std::string& key, const std::string& value, bool erase,
                 std::string& before, std::string& after, bool& before_present, std::string& error)
{
    before_present = config.has(key);
    before = before_present ? config.opt_serialize(key) : "";
    if (erase) {
        config.erase(key);
        after = "";
        return true;
    }
    ConfigSubstitutionContext context{ForwardCompatibilitySubstitutionRule::Disable};
    try {
        config.set_deserialize(key, value, context);
    } catch (const std::exception& ex) {
        error = ex.what();
        return false;
    }
    after = config.has(key) ? config.opt_serialize(key) : "";
    return true;
}

bool write_plate(PartPlate& plate, const std::string& key, const std::string& value, bool erase,
                 std::string& before, std::string& after, bool& before_present, std::string& warning, std::string& error)
{
    DynamicPrintConfig& config = *plate.config();
    before_present = config.has(key);
    before = read_value(config, key);
    if (key == "curr_bed_type") {
        if (erase)
            plate.reset_bed_type();
        else {
            DynamicPrintConfig scratch;
            ConfigSubstitutionContext context{ForwardCompatibilitySubstitutionRule::Disable};
            try { scratch.set_deserialize(key, value, context); }
            catch (const std::exception& ex) { error = ex.what(); return false; }
            const BedType bed_type = scratch.opt_enum<BedType>(key);
            plate.set_bed_type(bed_type);
            sync_visible_bed_type(bed_type);
        }
    } else if (key == "print_sequence") {
        if (erase)
            plate.set_print_seq(PrintSequence::ByDefault);
        else {
            DynamicPrintConfig scratch;
            ConfigSubstitutionContext context{ForwardCompatibilitySubstitutionRule::Disable};
            try { scratch.set_deserialize(key, value, context); }
            catch (const std::exception& ex) { error = ex.what(); return false; }
            plate.set_print_seq(scratch.opt_enum<PrintSequence>(key));
        }
    } else if (key == "spiral_mode") {
        if (erase)
            plate.set_spiral_vase_mode(false, true);
        else {
            DynamicPrintConfig scratch;
            ConfigSubstitutionContext context{ForwardCompatibilitySubstitutionRule::Disable};
            try { scratch.set_deserialize(key, value, context); }
            catch (const std::exception& ex) { error = ex.what(); return false; }
            if (!scratch.opt_bool(key))
                plate.set_spiral_vase_mode(false, false);
            else {
                plate.config()->set_key_value(key, new ConfigOptionBool(true));
                plate.update_slice_result_valid_state(false);
                warning = "spiral vase is enabled on the plate; walls, top layers and infill were left unchanged";
            }
        }
    } else if (!write_dynamic(config, key, value, erase, before, after, before_present, error)) {
        return false;
    } else {
        plate.update_slice_result_valid_state(false);
        return true;
    }
    after = read_value(*plate.config(), key);
    return true;
}

nlohmann::json slice_status_json(const nlohmann::json& id)
{
    Plater* plater = wxGetApp().plater();
    if (!plater) return fail(id, "no project is open");
    BackgroundSlicingProcess& process = plater->background_process();
    const char* state = "other";
    switch (process.state()) {
    case BackgroundSlicingProcess::STATE_INITIAL: state = "initial"; break;
    case BackgroundSlicingProcess::STATE_IDLE: state = "idle"; break;
    case BackgroundSlicingProcess::STATE_STARTED: state = "started"; break;
    case BackgroundSlicingProcess::STATE_RUNNING: state = "running"; break;
    case BackgroundSlicingProcess::STATE_FINISHED: state = "finished"; break;
    case BackgroundSlicingProcess::STATE_CANCELED: state = "canceled"; break;
    default: break;
    }
    nlohmann::json response = {{"id", id}, {"ok", true}, {"state", state}, {"slicing", plater->is_background_process_slicing()}};
    const Print* print = process.fff_print();
    if (print && process.finished()) {
        const PrintStatistics& stats = print->print_statistics();
        response["finished"] = true;
        response["time"] = stats.estimated_normal_print_time;
        response["silent_time"] = stats.estimated_silent_print_time;
        response["filament_mm"] = stats.total_used_filament;
        response["weight_g"] = stats.total_weight;
    } else {
        response["finished"] = false;
    }
    return response;
}

nlohmann::json start_slice(const nlohmann::json& id, bool restart)
{
    Plater* plater = wxGetApp().plater();
    if (!plater) return fail(id, "no project is open");
    if (plater->background_process().current_printer_technology() != ptFFF)
        return fail(id, "only an FFF plate can be sliced from this channel");
    if (plater->is_background_process_slicing() && !restart)
        return slice_status_json(id);
    if (plater->sidebar().has_broken_mixed_filament())
        return fail(id, "a mixed filament on this plate is incomplete");
    if (plater->plugins_block_slicing())
        return fail(id, "a plugin required by the current presets is missing");
    if (GLCanvas3D* canvas = plater->get_view3D_canvas3D()) {
        if (canvas->get_gizmos_manager().is_in_editing_mode(false))
            return fail(id, "a modeling tool is still open");
    }

    bool fits = true;
    bool validate_error = false;
    plater->validate_current_plate(fits, validate_error);
    if (!fits || validate_error) {
        StringObjectException error = plater->background_process().validate();
        const std::string reason = !error.string.empty() ? error.string
            : (!fits ? "a part is outside the plate or a filament cannot be printed on it" : "the plate is not ready to slice");
        nlohmann::json response = fail(id, reason);
        response["started"] = false;
        return response;
    }

    plater->reslice();
    nlohmann::json response = slice_status_json(id);
    response["started"] = plater->is_background_process_slicing() || response.value("finished", false);
    if (!response["started"].get<bool>()) {
        StringObjectException error = plater->background_process().validate();
        response["ok"] = false;
        response["error"] = error.string.empty() ? "slicing did not start" : error.string;
    }
    return response;
}

bool read_now(const Change& change, std::string& value, bool& present, std::string& error)
{
    if (change.level == "global") {
        GlobalTarget target = global_target(change.family, change.slot);
        if (!target.config) {
            error = target.error;
            return false;
        }
        present = target.config->has(change.key);
        value = read_value(*target.config, change.key);
        return true;
    }
    if (change.level == "plate") {
        PartPlate* plate = plate_at(change.plate, error);
        if (!plate) return false;
        if (change.key == "curr_bed_type") {
            ConfigOptionEnum<BedType> option(plate->get_bed_type(true));
            value = option.serialize();
            present = true;
            return true;
        }
        present = plate->config()->has(change.key);
        value = read_value(*plate->config(), change.key);
        return true;
    }
    ModelObject* object = object_at(change.object, error);
    if (!object) return false;
    ModelConfig* config = nullptr;
    if (change.level == "object")
        config = &object->config;
    else if (change.level == "volume")
        config = volume_config(*object, change.volume, error);
    else if (change.level == "layer")
        config = layer_config(*object, change.z_min, change.z_max, false, error);
    else {
        error = "unknown change level";
        return false;
    }
    if (!config) return false;
    present = config->has(change.key);
    value = present ? config->opt_serialize(change.key) : "";
    return true;
}

bool apply_stored(const Change& change, const std::string& value, bool erase, bool take_snapshot, std::string& error, std::string& warning)
{
    if (take_snapshot) {
        if (Plater* plater = wxGetApp().plater())
            plater->take_snapshot(erase ? "MCP erase" : "MCP set");
    }
    std::string before, after;
    bool before_present = false;
    if (change.level == "global") {
        GlobalTarget target = global_target(change.family, change.slot);
        if (!target.config) {
            error = target.error;
            return false;
        }
        if (!write_dynamic(*target.config, change.key, value, erase, before, after, before_present, error))
            return false;
        if (target.preset && target.config == &target.preset->config)
            target.preset->set_dirty(true);
        refresh_preset_ui(family_type(change.family));
        return true;
    }
    if (change.level == "plate") {
        PartPlate* plate = plate_at(change.plate, error);
        if (!plate) return false;
        if (!write_plate(*plate, change.key, value, erase, before, after, before_present, warning, error))
            return false;
        refresh_plate_ui();
        return true;
    }
    ModelObject* object = object_at(change.object, error);
    if (!object) return false;
    ModelConfig* config = nullptr;
    if (change.level == "object")
        config = &object->config;
    else if (change.level == "volume")
        config = volume_config(*object, change.volume, error);
    else if (change.level == "layer")
        config = layer_config(*object, change.z_min, change.z_max, !erase, error);
    if (!config) return false;
    if (!write_model(*config, change.key, value, erase, before, after, before_present, error))
        return false;
    if (change.level == "layer" && config->empty()) {
        constexpr double eps = 1e-4;
        for (auto it = object->layer_config_ranges.begin(); it != object->layer_config_ranges.end(); ++it) {
            if (std::abs(it->first.first - change.z_min) < eps && std::abs(it->first.second - change.z_max) < eps) {
                object->layer_config_ranges.erase(it);
                break;
            }
        }
    }
    refresh_model_ui(change.object);
    return true;
}

void remember(Change change)
{
    change.id = g_next_id++;
    g_journal.push_back(std::move(change));
    refresh_hud();
}

std::string clip_text(std::string text, size_t max = 80)
{
    if (text.size() <= max)
        return text;
    size_t end = max;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80)
        --end;
    text.resize(end);
    return text + "...";
}

std::string usage_summary(const nlohmann::json& request, const nlohmann::json& response)
{
    const std::string cmd = request.value("cmd", "");
    if (!response.value("ok", false))
        return clip_text(response.value("error", std::string("falhou")));
    if (cmd == "get")
        return request.value("key", "") + " = " + clip_text(response.value("value", ""), 60);
    if (cmd == "set" || cmd == "erase")
        return request.value("key", "") + " (sem mudança)";
    if (cmd == "list_objects") {
        const int count = response.contains("objects") && response["objects"].is_array()
            ? static_cast<int>(response["objects"].size()) : 0;
        return std::to_string(count) + " objetos";
    }
    if (cmd == "list_keys") {
        const int count = response.contains("keys") && response["keys"].is_array()
            ? static_cast<int>(response["keys"].size()) : 0;
        const std::string filter = request.value("contains", "");
        if (!filter.empty())
            return filter + " · " + std::to_string(count);
        return std::to_string(count) + " parâmetros";
    }
    if (cmd == "list_presets")
        return request.value("family", "filament") + " · " + response.value("selected", "");
    if (cmd == "select_preset")
        return request.value("family", "") + " · " + response.value("name", request.value("name", ""));
    if (cmd == "save_preset") {
        std::string text = request.value("family", "") + " · " + response.value("name", request.value("name", ""));
        if (request.contains("values") && request["values"].is_object()) {
            for (const auto& item : request["values"].items()) {
                if (text.size() > 110)
                    break;
                const std::string rendered = item.value().is_string() ? item.value().get<std::string>() : item.value().dump();
                text += " · " + item.key() + "=" + rendered;
            }
        }
        return clip_text(text, 160);
    }
    if (cmd == "open_project")
        return clip_text(request.value("path", ""));
    if (cmd == "slice" || cmd == "slice_status")
        return response.value("state", response.value("reason", "ok"));
    if (cmd == "printer_info") {
        std::string nozzle;
        if (response.contains("nozzle_diameter_mm") && response["nozzle_diameter_mm"].is_array()
            && !response["nozzle_diameter_mm"].empty())
            nozzle = response["nozzle_diameter_mm"].front().dump();
        const std::string frame = response.value("open_frame", false) ? "aberta" : "fechada";
        return response.value("printer", "") + " · bico " + nozzle + " · " + frame;
    }
    if (cmd == "ping")
        return "canal ativo";
    if (cmd == "history") {
        const int count = response.contains("history") && response["history"].is_array()
            ? static_cast<int>(response["history"].size()) : 0;
        return std::to_string(count) + " registros";
    }
    if (cmd == "remove_preset")
        return response.value("removed", "");
    if (cmd == "revert" || cmd == "revert_all")
        return std::to_string(response.value("reverted", 0)) + " desfeitos";
    return cmd;
}

void record_usage(const nlohmann::json& request, const nlohmann::json& response)
{
    if (!request.is_object() || !response.is_object())
        return;
    if (response.value("retry", false))
        return;
    const std::string cmd = request.value("cmd", "");
    if (cmd.empty() || cmd == "revert" || cmd == "revert_all")
        return;
    if ((cmd == "set" || cmd == "erase") && response.value("ok", false) && !response.value("unchanged", false))
        return;
    Change note;
    note.mutation = false;
    note.failed = !response.value("ok", false);
    note.action = (cmd == "save_preset" && json_bool(request, "rename")) ? "rename_preset" : cmd;
    note.summary = usage_summary(request, response);
    remember(std::move(note));
}

PresetCollection* preset_collection(const std::string& family, std::string& error)
{
    PresetBundle* bundle = wxGetApp().preset_bundle;
    if (!bundle) {
        error = "presets are not loaded";
        return nullptr;
    }
    if (family == "process") return &bundle->prints;
    if (family == "filament") return &bundle->filaments;
    if (family == "printer") return &bundle->printers;
    error = "family must be process, filament, or printer";
    return nullptr;
}

std::vector<std::string> discard_unsaved_presets()
{
    std::vector<std::string> warnings;
    PresetBundle* bundle = wxGetApp().preset_bundle;
    if (!bundle) return warnings;
    struct Item { PresetCollection* collection; const char* label; };
    const Item items[] = {
        {&bundle->prints, "process"},
        {&bundle->filaments, "filament"},
        {&bundle->printers, "printer"}
    };
    for (const Item& item : items) {
        if (!item.collection->current_is_dirty()) continue;
        item.collection->discard_current_changes();
        warnings.push_back(std::string(item.label) + " preset edits that were not saved were discarded");
    }
    return warnings;
}

nlohmann::json open_project_cmd(const nlohmann::json& id, const nlohmann::json& request)
{
    const std::string path = json_text(request, "path");
    if (path.empty()) return fail(id, "path is required");
    if (!wxFileExists(wxString::FromUTF8(path)))
        return fail(id, "project file was not found");
    Plater* plater = wxGetApp().plater();
    if (!plater) return fail(id, "no window is open");
    std::vector<std::string> warnings = discard_unsaved_presets();
    if (!plater->up_to_date(false, false)) {
        warnings.push_back("unsaved changes in the open project were discarded");
        plater->up_to_date(true, false);
        plater->up_to_date(true, true);
    }
    plater->load_project(wxString::FromUTF8(path), "<loadall>");
    wxFileName wanted(wxString::FromUTF8(path));
    wxFileName loaded(plater->get_project_filename());
    wanted.Normalize(wxPATH_NORM_ABSOLUTE);
    loaded.Normalize(wxPATH_NORM_ABSOLUTE);
    if (!loaded.FileExists() || loaded.GetFullPath().Lower() != wanted.GetFullPath().Lower())
        return fail(id, "the project was not opened");
    nlohmann::json response = {{"id", id}, {"ok", true}, {"path", std::string(loaded.GetFullPath().ToUTF8())}};
    if (!warnings.empty()) response["warnings"] = warnings;
    return response;
}

nlohmann::json select_preset_cmd(const nlohmann::json& id, const nlohmann::json& request)
{
    std::string error;
    const std::string family = request.value("family", "process");
    PresetCollection* collection = preset_collection(family, error);
    if (!collection) return fail(id, error);
    std::string name = json_text(request, "name");
    if (name.empty()) return fail(id, "name is required");
    Preset* preset = collection->find_preset(name, false);
    if (!preset) {
        const std::string& alias = collection->get_preset_name_by_alias(name);
        if (!alias.empty())
            preset = collection->find_preset(alias, false);
    }
    if (!preset) return fail(id, "preset was not found");
    const std::string target = preset->name;
    std::vector<std::string> warnings = discard_unsaved_presets();
    Tab* tab = wxGetApp().get_tab(family_type(family));
    if (!tab) return fail(id, "the settings tab is not available");
    if (!tab->select_preset(target, false, "", true, true))
        return fail(id, "the preset switch was canceled");
    if (family == "filament" && request.contains("slot")) {
        PresetBundle* bundle = wxGetApp().preset_bundle;
        const int slot = json_int(request, "slot", 0);
        if (slot < 0 || static_cast<size_t>(slot) >= bundle->filament_presets.size())
            return fail(id, "filament slot is out of range");
        bundle->set_filament_preset(static_cast<size_t>(slot), target);
        if (Plater* plater = wxGetApp().plater()) {
            plater->update_project_dirty_from_presets();
            plater->sidebar().update_dynamic_filament_list();
            plater->on_filament_change(static_cast<size_t>(slot));
            plater->on_config_change(bundle->full_config());
        }
        if (wxGetApp().app_config)
            bundle->export_selections(*wxGetApp().app_config);
    }
    nlohmann::json response = {{"id", id}, {"ok", true}, {"name", target}, {"family", family}};
    if (!warnings.empty()) response["warnings"] = warnings;
    return response;
}

void refresh_preset_list(const std::string& family, Tab* tab);

nlohmann::json save_preset_cmd(const nlohmann::json& id, const nlohmann::json& request)
{
    std::string error;
    const std::string family = request.value("family", "process");
    PresetCollection* collection = preset_collection(family, error);
    if (!collection) return fail(id, error);
    const std::string name = json_text(request, "name");
    if (name.empty()) return fail(id, "name is required");
    if (Preset* existing = collection->find_preset(name, false)) {
        if (!existing->can_overwrite() && !existing->is_project_embedded)
            return fail(id, "that name belongs to a read-only preset");
    }
    Tab* tab = wxGetApp().get_tab(family_type(family));
    if (!tab) return fail(id, "the settings tab is not available");
    const bool save_to_project = json_bool(request, "project");
    const Preset& edited = collection->get_edited_preset();
    const std::string previous = edited.name;
    const bool renaming = json_bool(request, "rename") && !previous.empty() && previous != name && edited.is_user();
    if (request.contains("values") && request["values"].is_object()) {
        for (const auto& item : request["values"].items()) {
            if (is_gcode_key(item.key()))
                return fail(id, "gcode settings are not changed from this channel");
            const std::string text = item.value().is_string() ? item.value().get<std::string>() : item.value().dump();
            try {
                tab->apply_preset_config_value(item.key(), text);
            } catch (const std::exception& ex) {
                return fail(id, ex.what());
            }
        }
    }
    tab->save_preset(name, false, save_to_project);
    Preset* saved = collection->find_preset(name, false);
    if (!saved || saved->is_system)
        return fail(id, "the preset was not saved");
    const std::string saved_name = saved->name;
    const std::string saved_inherits = saved->inherits();
    const std::string saved_file = saved->is_project_embedded ? "" : saved->file;
    const bool saved_project = saved->is_project_embedded;
    bool removed = false;
    if (renaming) {
        bool still_used = false;
        for (const Preset& preset : *collection)
            if (preset.name != previous && preset.inherits() == previous)
                still_used = true;
        if (!still_used && collection->delete_preset(previous)) {
            removed = true;
            collection->select_preset_by_name(saved_name, true);
            if (family == "filament") {
                if (PresetBundle* bundle = wxGetApp().preset_bundle) {
                    for (std::string& slot_name : bundle->filament_presets)
                        if (slot_name == previous)
                            slot_name = saved_name;
                }
            }
            tab->update_tab_ui(true);
        }
    }
    nlohmann::json response = {{"id", id}, {"ok", true}, {"name", saved_name}, {"inherits", saved_inherits},
            {"file", saved_file}, {"project", saved_project}};
    if (removed) {
        response["removed"] = previous;
        refresh_preset_list(family, tab);
    }
    return response;
}

void refresh_preset_list(const std::string& family, Tab* tab)
{
    if (PresetBundle* bundle = wxGetApp().preset_bundle) {
        bundle->update_compatible(PresetSelectCompatibleType::Always);
        if (wxGetApp().app_config)
            bundle->export_selections(*wxGetApp().app_config);
    }
    if (tab)
        tab->update_tab_ui(true);
}

nlohmann::json remove_preset_cmd(const nlohmann::json& id, const nlohmann::json& request)
{
    std::string error;
    const std::string family = request.value("family", "filament");
    PresetCollection* collection = preset_collection(family, error);
    if (!collection) return fail(id, error);
    const std::string name = json_text(request, "name");
    if (name.empty()) return fail(id, "name is required");
    Preset* preset = collection->find_preset(name, false);
    if (!preset) return fail(id, "preset was not found");
    if (!preset->can_overwrite())
        return fail(id, "that preset is read-only");
    for (const Preset& other : *collection)
        if (other.name != preset->name && other.inherits() == preset->name)
            return fail(id, "other presets inherit this one");

    const std::string removed_name = preset->name;
    std::string fallback = preset->inherits();
    if (fallback.empty() || !collection->find_preset(fallback, false)) {
        fallback.clear();
        for (const Preset& other : *collection) {
            if (other.name != removed_name && other.is_visible) {
                fallback = other.name;
                break;
            }
        }
    }
    if (fallback.empty())
        return fail(id, "no other preset is available");

    Tab* tab = wxGetApp().get_tab(family_type(family));
    if (!tab) return fail(id, "the settings tab is not available");
    if (collection->get_edited_preset().name == removed_name)
        collection->select_preset_by_name(fallback, true);
    if (!collection->delete_preset(removed_name))
        return fail(id, "the preset was not removed");
    collection->select_preset_by_name(fallback, true);

    if (family == "filament") {
        if (PresetBundle* bundle = wxGetApp().preset_bundle) {
            for (std::string& slot_name : bundle->filament_presets)
                if (slot_name == removed_name)
                    slot_name = collection->get_selected_preset_name();
        }
    }
    refresh_preset_list(family, tab);
    if (collection->find_preset(removed_name, false))
        return fail(id, "the preset is still listed");
    return {{"id", id}, {"ok", true}, {"removed", removed_name}, {"family", family},
            {"selected", collection->get_selected_preset_name()}};
}

double nozzle_written_in_name(const std::string& name)
{
    const std::string mark = " nozzle";
    const size_t pos = name.find(mark);
    if (pos == std::string::npos || pos == 0)
        return 0;
    size_t start = pos;
    while (start > 0) {
        const unsigned char ch = static_cast<unsigned char>(name[start - 1]);
        if (!std::isdigit(ch) && ch != '.')
            break;
        --start;
    }
    if (start == pos)
        return 0;
    try {
        return std::stod(name.substr(start, pos - start));
    } catch (...) {
        return 0;
    }
}

nlohmann::json printer_info_json(const nlohmann::json& id)
{
    PresetBundle* bundle = wxGetApp().preset_bundle;
    if (!bundle)
        return fail(id, "presets are not loaded");
    const Preset& printer = bundle->printers.get_edited_preset();
    const DynamicPrintConfig& config = printer.config;
    auto text = [&](const char* key) { return read_value(config, key); };
    auto flag = [&](const char* key) {
        const ConfigOptionBool* option = config.option<ConfigOptionBool>(key);
        return option && option->value;
    };

    nlohmann::json nozzles = nlohmann::json::array();
    if (const ConfigOptionFloats* option = config.option<ConfigOptionFloats>("nozzle_diameter")) {
        for (double diameter : option->values)
            nozzles.push_back(diameter);
    }
    const bool air = flag("support_air_filtration");
    const bool chamber = flag("support_chamber_temp_control");
    const bool auxiliary = flag("auxiliary_fan");
    const double named = nozzle_written_in_name(printer.name);
    const double selected = nozzles.empty() ? 0.0 : nozzles.front().get<double>();

    nlohmann::json response = {
        {"id", id},
        {"ok", true},
        {"printer", printer.name},
        {"model", text("printer_model")},
        {"variant", text("printer_variant")},
        {"nozzle_diameter_mm", nozzles},
        {"nozzle_type", text("nozzle_type")},
        {"nozzle_hrc", text("nozzle_hrc")},
        {"structure", text("printer_structure")},
        {"open_frame", !chamber},
        {"support_air_filtration", air},
        {"auxiliary_fan", auxiliary},
        {"support_chamber_temp_control", chamber},
        {"support_cooling_filter", flag("support_cooling_filter")},
        {"gcode_flavor", text("gcode_flavor")},
        {"printable_height_mm", text("printable_height")}
    };
    if (named > 0)
        response["nozzle_in_name_mm"] = named;
    if (named > 0 && selected > 0 && std::abs(selected - named) > 0.05)
        response["nozzle_mismatch"] = true;
    return response;
}

nlohmann::json handle(const nlohmann::json& request)
{
    const nlohmann::json id = request.contains("id") ? request["id"] : nullptr;
    const std::string cmd = request.value("cmd", "");
    if (backup_export_busy())
        return {{"id", id}, {"ok", false}, {"retry", true}, {"error", "a project backup is still being saved"}};
    BackupHold hold;
    sync_project_session();

    if (cmd == "ping")
        return {{"id", id}, {"ok", true}, {"port", kPort}};

    if (cmd == "history") {
        nlohmann::json rows = nlohmann::json::array();
        for (const Change& change : g_journal) {
            std::string current;
            bool present = false;
            std::string ignored;
            const bool readable = change.mutation && (change.reverted || read_now(change, current, present, ignored));
            const bool stale = readable && !change.reverted && current != change.after;
            rows.push_back({
                {"id", change.id}, {"level", change.level}, {"object", change.object},
                {"volume", change.volume}, {"plate", change.plate}, {"slot", change.slot},
                {"z_min", change.z_min}, {"z_max", change.z_max}, {"family", change.family},
                {"key", change.key}, {"before", change.before}, {"after", change.after},
                {"action", change.action}, {"summary", change.summary}, {"mutation", change.mutation},
                {"reverted", change.reverted}, {"stale", stale}
            });
        }
        return {{"id", id}, {"ok", true}, {"history", rows}};
    }

    if (cmd == "list_objects") {
        Plater* plater = wxGetApp().plater();
        if (!plater) return fail(id, "no project is open");
        const Model& model = plater->model();
        nlohmann::json objects = nlohmann::json::array();
        for (size_t i = 0; i < model.objects.size(); ++i) {
            const ModelObject* object = model.objects[i];
            nlohmann::json volumes = nlohmann::json::array();
            for (size_t v = 0; v < object->volumes.size(); ++v) {
                const ModelVolume* volume = object->volumes[v];
                volumes.push_back({{"index", v}, {"name", volume->name}, {"kind", volume_kind(*volume)}});
            }
            nlohmann::json ranges = nlohmann::json::array();
            for (const auto& item : object->layer_config_ranges)
                ranges.push_back({{"z_min", item.first.first}, {"z_max", item.first.second}, {"keys", item.second.keys()}});
            objects.push_back({{"index", i}, {"name", object->name}, {"volumes", volumes}, {"layers", ranges}});
        }
        nlohmann::json plates = nlohmann::json::array();
        PartPlateList& plate_list = plater->get_partplate_list();
        for (int i = 0; i < plate_list.get_plate_count(); ++i) {
            PartPlate* plate = plate_list.get_plate(i);
            if (!plate) continue;
            plates.push_back({{"index", i}, {"name", plate->get_plate_name()}, {"keys", plate->config()->keys()}});
        }
        nlohmann::json filaments = nlohmann::json::array();
        if (PresetBundle* bundle = wxGetApp().preset_bundle) {
            const std::string selected = bundle->filaments.get_selected_preset().name;
            for (size_t i = 0; i < bundle->filament_presets.size(); ++i) {
                const Preset* preset = bundle->filaments.find_preset(bundle->filament_presets[i], false);
                filaments.push_back({
                    {"slot", i},
                    {"name", bundle->filament_presets[i]},
                    {"selected", bundle->filament_presets[i] == selected},
                    {"system", preset && preset->is_system},
                    {"project", preset && preset->is_project_embedded}
                });
            }
        }
        return {{"id", id}, {"ok", true}, {"objects", objects}, {"plates", plates},
                {"filaments", filaments}, {"current_plate", plate_list.get_curr_plate_index()}};
    }

    if (cmd == "list_keys") {
        const std::string contains = request.value("contains", "");
        const std::string family = request.value("family", "");
        const std::string level = request.value("level", "");
        nlohmann::json keys = nlohmann::json::array();
        const KeySets& sets = key_sets();
        for (const auto& item : print_config_def.options) {
            const std::string& key = item.first;
            if (!contains.empty() && key.find(contains) == std::string::npos)
                continue;
            const std::string owner = family_of(key);
            if (!family.empty() && (level.empty() || level == "global") && owner != family)
                continue;
            nlohmann::json levels = nlohmann::json::array();
            if (!owner.empty()) levels.push_back("global");
            if (sets.plate.count(key)) levels.push_back("plate");
            if (sets.object.count(key) || sets.region.count(key) || is_filament_slot_key(key)) levels.push_back("object");
            if (sets.region.count(key) || is_filament_slot_key(key)) levels.push_back("volume");
            if (key == "layer_height" || sets.region.count(key) || is_filament_slot_key(key)) levels.push_back("layer");
            if (!level.empty()) {
                bool listed = false;
                for (const nlohmann::json& item_level : levels)
                    if (item_level.is_string() && item_level.get<std::string>() == level)
                        listed = true;
                if (!listed)
                    continue;
            }
            if (is_gcode_key(key))
                continue;
            keys.push_back({
                {"key", key},
                {"label", item.second.label},
                {"type", type_name(item.second.type)},
                {"unit", item.second.sidetext},
                {"category", item.second.category},
                {"family", owner},
                {"levels", levels}
            });
        }
        return {{"id", id}, {"ok", true}, {"keys", keys}};
    }

    if (cmd == "printer_info")
        return printer_info_json(id);

    if (cmd == "list_presets") {
        PresetBundle* bundle = wxGetApp().preset_bundle;
        if (!bundle) return fail(id, "presets are not loaded");
        const std::string family = request.value("family", "filament");
        PresetCollection* collection = nullptr;
        if (family == "process") collection = &bundle->prints;
        else if (family == "printer") collection = &bundle->printers;
        else if (family == "filament") collection = &bundle->filaments;
        else return fail(id, "family must be process, filament, or printer");
        const std::string query = request.value("contains", "");
        int limit = json_int(request, "limit", 40);
        if (limit < 1) limit = 1;
        if (limit > 200) limit = 200;
        nlohmann::json rows = nlohmann::json::array();
        for (auto it = collection->begin(); it != collection->end() && static_cast<int>(rows.size()) < limit; ++it) {
            if (!it->is_visible) continue;
            if (!query.empty() && it->name.find(query) == std::string::npos) continue;
            rows.push_back({{"name", it->name}, {"system", it->is_system}, {"project", it->is_project_embedded}});
        }
        return {{"id", id}, {"ok", true}, {"presets", rows}, {"selected", collection->get_selected_preset().name}};
    }

    if (cmd == "open_project")
        return open_project_cmd(id, request);
    if (cmd == "select_preset")
        return select_preset_cmd(id, request);
    if (cmd == "save_preset")
        return save_preset_cmd(id, request);
    if (cmd == "remove_preset")
        return remove_preset_cmd(id, request);

    if (cmd == "slice_status")
        return slice_status_json(id);
    if (cmd == "slice")
        return start_slice(id, json_bool(request, "restart"));

    if (cmd == "revert" || cmd == "revert_all") {
        std::vector<Change*> targets;
        if (cmd == "revert") {
            const int change_id = json_int(request, "change_id", -1);
            Change* found = nullptr;
            for (Change& change : g_journal)
                if (change.id == change_id)
                    found = &change;
            if (!found || found->reverted)
                return fail(id, "change was not found");
            if (!found->mutation)
                return fail(id, "this entry is not a change");
            targets.push_back(found);
        } else {
            for (auto it = g_journal.rbegin(); it != g_journal.rend(); ++it)
                if (!it->reverted && it->mutation) targets.push_back(&*it);
        }
        if (targets.empty())
            return {{"id", id}, {"ok", true}, {"reverted", 0}, {"conflicts", 0}};
        const bool touches_model = std::any_of(targets.begin(), targets.end(), [](const Change* change) { return change->level != "global"; });
        if (touches_model) {
            if (Plater* plater = wxGetApp().plater())
                plater->take_snapshot("MCP revert");
        }
        int conflicts = 0;
        for (Change* change : targets) {
            std::string current, error, warning;
            bool present = false;
            const bool stale = read_now(*change, current, present, error) && current != change->after;
            if (stale) ++conflicts;
            if (!apply_stored(*change, change->before, !change->before_present, false, error, warning))
                return fail(id, error);
            change->reverted = true;
        }
        refresh_hud();
        return {{"id", id}, {"ok", true}, {"reverted", static_cast<int>(targets.size())}, {"conflicts", conflicts}};
    }

    if (cmd != "get" && cmd != "set" && cmd != "erase")
        return fail(id, "unknown command");

    const std::string level = request.value("level", "global");
    const std::string family = request.value("family", level == "global" ? "process" : "");
    const std::string key = request.value("key", "");
    const int object_index = json_int(request, "object", -1);
    const int volume_index = json_int(request, "volume", -1);
    int plate_index = json_int(request, "plate", -1);
    if (level == "plate" && plate_index < 0) {
        if (Plater* plater = wxGetApp().plater())
            plate_index = plater->get_partplate_list().get_curr_plate_index();
    }
    const int slot = json_int(request, "slot", 0);
    const double z_min = json_double(request, "z_min", 0);
    const double z_max = json_double(request, "z_max", 0);
    if (key.empty()) return fail(id, "key is required");
    if ((cmd == "set" || cmd == "erase") && is_gcode_key(key))
        return fail(id, "gcode settings are not changed from this channel");

    std::string error;
    const std::string resolved_family = family.empty() ? family_of(key) : family;
    if (!level_accepts(level, resolved_family.empty() ? "process" : resolved_family, key, error))
        return fail(id, error);

    if (cmd == "get") {
        Change probe;
        probe.level = level;
        probe.family = resolved_family;
        probe.key = key;
        probe.object = object_index;
        probe.volume = volume_index;
        probe.plate = plate_index;
        probe.slot = slot;
        probe.z_min = z_min;
        probe.z_max = z_max;
        std::string value;
        bool present = false;
        if (!read_now(probe, value, present, error))
            return fail(id, error);
        return {{"id", id}, {"ok", true}, {"value", value}, {"overridden", present}, {"family", family_of(key)}};
    }

    const std::string value = json_text(request, "value");
    std::string before, after, warning;
    bool before_present = false;
    if (level != "global") {
        if (Plater* plater = wxGetApp().plater())
            plater->take_snapshot(cmd == "erase" ? "MCP erase" : "MCP set");
    }

    if (level == "global") {
        GlobalTarget target = global_target(resolved_family, slot);
        if (!target.config) return fail(id, target.error);
        const bool edited = edited_preset_config(resolved_family, target.config);
        if (!edited && target.preset && !target.preset->can_overwrite() && !target.preset->is_project_embedded)
            return fail(id, "this filament slot still uses a read-only preset. Select it in the sidebar first");
        if (cmd != "erase" && edited) {
            before_present = target.config->has(key);
            before = read_value(*target.config, key);
            Tab* tab = wxGetApp().get_tab(family_type(resolved_family));
            if (!tab) return fail(id, "the settings tab is not available");
            try {
                tab->apply_preset_config_value(key, value);
            } catch (const std::exception& ex) {
                return fail(id, ex.what());
            }
            target = global_target(resolved_family, slot);
            after = target.config ? read_value(*target.config, key) : "";
        } else if (!write_dynamic(*target.config, key, value, cmd == "erase", before, after, before_present, error)) {
            return fail(id, error);
        } else if (target.preset && target.config == &target.preset->config) {
            target.preset->set_dirty(true);
            refresh_preset_ui(family_type(resolved_family));
        } else {
            refresh_preset_ui(family_type(resolved_family));
        }
        if (resolved_family == "filament" && target.preset && wxGetApp().preset_bundle) {
            int shared = 0;
            for (const std::string& name : wxGetApp().preset_bundle->filament_presets)
                if (name == target.preset->name) ++shared;
            if (shared > 1)
                warning = "this preset is used by more than one filament slot";
        }
    } else if (level == "plate") {
        PartPlate* plate = plate_at(plate_index, error);
        if (!plate) return fail(id, error);
        if (!write_plate(*plate, key, value, cmd == "erase", before, after, before_present, warning, error))
            return fail(id, error);
        refresh_plate_ui();
    } else {
        ModelObject* object = object_at(object_index, error);
        if (!object) return fail(id, error);
        ModelConfig* config = nullptr;
        if (level == "object")
            config = &object->config;
        else if (level == "volume")
            config = volume_config(*object, volume_index, error);
        else if (level == "layer")
            config = layer_config(*object, z_min, z_max, cmd != "erase", error);
        else
            return fail(id, "level must be global, plate, object, volume, or layer");
        if (!config) return fail(id, error);
        if (!write_model(*config, key, value, cmd == "erase", before, after, before_present, error))
            return fail(id, error);
        if (level == "layer" && config->empty()) {
            constexpr double eps = 1e-4;
            for (auto it = object->layer_config_ranges.begin(); it != object->layer_config_ranges.end(); ++it) {
                if (std::abs(it->first.first - z_min) < eps && std::abs(it->first.second - z_max) < eps) {
                    object->layer_config_ranges.erase(it);
                    break;
                }
            }
        }
        refresh_model_ui(object_index);
    }

    nlohmann::json response = {{"id", id}, {"ok", true}, {"before", before}, {"after", after}};
    if (!warning.empty()) response["warning"] = warning;
    if (before == after) {
        response["unchanged"] = true;
        return response;
    }
    Change change;
    change.level = level;
    change.object = object_index;
    change.volume = volume_index;
    change.plate = plate_index;
    change.slot = slot;
    change.z_min = z_min;
    change.z_max = z_max;
    change.family = resolved_family;
    change.key = key;
    change.action = cmd;
    change.before = before;
    change.after = after;
    change.before_present = before_present;
    remember(std::move(change));
    return response;
}

std::string handle_line(const std::string& line)
{
    nlohmann::json request = nlohmann::json::parse(line, nullptr, false);
    nlohmann::json response;
    if (request.is_discarded() || !request.is_object())
        response = fail(nullptr, "request is not a JSON object");
    else {
        try {
            response = handle(request);
        } catch (const std::exception& ex) {
            response = fail(request.contains("id") ? request["id"] : nullptr, ex.what());
        }
    }
    record_usage(request, response);
    return response.dump();
}

struct Pending {
    std::string             request;
    std::string             response;
    std::mutex              mu;
    std::condition_variable cv;
    bool                    done{false};
};

void serve(zenith_socket client)
{
    std::string buffer;
    char chunk[4096];
    for (;;) {
#ifdef _WIN32
        const int got = ::recv(client, chunk, sizeof(chunk), 0);
#else
        const int got = static_cast<int>(::recv(client, chunk, sizeof(chunk), 0));
#endif
        if (got <= 0) break;
        buffer.append(chunk, chunk + got);
        for (size_t nl = buffer.find('\n'); nl != std::string::npos; nl = buffer.find('\n')) {
            std::string line = buffer.substr(0, nl);
            buffer.erase(0, nl + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            std::string response;
            for (int attempt = 0; attempt < 8; ++attempt) {
                wait_until_backup_idle();
                auto pending = std::make_shared<Pending>();
                pending->request = line;
                wxGetApp().CallAfter([pending] {
                    std::string body = handle_line(pending->request);
                    std::lock_guard<std::mutex> lock(pending->mu);
                    pending->response = std::move(body);
                    pending->done = true;
                    pending->cv.notify_one();
                });
                std::unique_lock<std::mutex> lock(pending->mu);
                if (!pending->cv.wait_for(lock, std::chrono::seconds(90), [&] { return pending->done; })) {
                    response = fail(nullptr, "the window did not answer").dump();
                    break;
                }
                nlohmann::json parsed = nlohmann::json::parse(pending->response, nullptr, false);
                if (parsed.is_object() && parsed.value("retry", false)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    response = pending->response;
                    continue;
                }
                response = std::move(pending->response);
                break;
            }
            response.push_back('\n');
#ifdef _WIN32
            ::send(client, response.data(), static_cast<int>(response.size()), 0);
#else
            ::send(client, response.data(), response.size(), 0);
#endif
        }
    }
#ifdef _WIN32
    ::closesocket(client);
#else
    ::close(client);
#endif
}

void listen_loop()
{
#ifdef _WIN32
    WSADATA data{};
    if (::WSAStartup(MAKEWORD(2, 2), &data) != 0) return;
#endif
    zenith_socket server = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (server == ZENITH_BAD_SOCKET) return;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(kPort);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int yes = 1;
    ::setsockopt(server, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<char*>(&yes), sizeof(yes));
    if (::bind(server, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
#ifdef _WIN32
        ::closesocket(server);
#else
        ::close(server);
#endif
        return;
    }
    ::listen(server, 4);
    for (;;) {
        zenith_socket client = ::accept(server, nullptr, nullptr);
        if (client == ZENITH_BAD_SOCKET) continue;
        serve(client);
    }
}

wxString usage_title(const std::string& action)
{
    if (action == "printer_info") return wxString::FromUTF8("Consultou impressora");
    if (action == "ping") return wxString::FromUTF8("Verificou");
    if (action == "get") return wxString::FromUTF8("Leu");
    if (action == "set") return wxString::FromUTF8("Alterou");
    if (action == "erase") return wxString::FromUTF8("Apagou");
    if (action == "list_objects") return wxString::FromUTF8("Listou peças");
    if (action == "list_keys") return wxString::FromUTF8("Listou parâmetros");
    if (action == "list_presets") return wxString::FromUTF8("Listou presets");
    if (action == "open_project") return wxString::FromUTF8("Abriu projeto");
    if (action == "select_preset") return wxString::FromUTF8("Selecionou preset");
    if (action == "remove_preset") return wxString::FromUTF8("Removeu preset");
    if (action == "rename_preset") return wxString::FromUTF8("Renomeou preset");
    if (action == "save_preset") return wxString::FromUTF8("Criou preset");
    if (action == "slice") return wxString::FromUTF8("Fatou");
    if (action == "slice_status") return wxString::FromUTF8("Consultou fatiamento");
    if (action == "history") return wxString::FromUTF8("Consultou histórico");
    return wxString::FromUTF8(action);
}

struct HudRow {
    int      id{0};
    wxString title;
    wxString detail;
    bool     stale{false};
    bool     reversible{false};
};

struct HudPalette {
    wxColour card;
    wxColour inset;
    wxColour line;
    wxColour text;
    wxColour muted;
    wxColour accent;
    wxColour on_accent;
    wxColour danger;
    wxColour row;
    wxColour row_on;
};

HudPalette hud_palette()
{
    if (wxGetApp().dark_mode()) {
        return {
            wxColour(28, 29, 34), wxColour(20, 21, 25), wxColour(62, 64, 72),
            wxColour(244, 242, 236), wxColour(154, 156, 164), wxColour(232, 168, 92),
            wxColour(42, 28, 12), wxColour(226, 112, 104), wxColour(38, 40, 46), wxColour(52, 55, 64)
        };
    }
    return {
        wxColour(255, 252, 248), wxColour(246, 242, 236), wxColour(72, 66, 58),
        wxColour(32, 30, 28), wxColour(112, 106, 98), wxColour(176, 96, 36),
        wxColour(255, 246, 236), wxColour(176, 64, 56), wxColour(255, 255, 255), wxColour(244, 232, 218)
    };
}

void fill_star(wxGraphicsContext* gc, double cx, double cy, double radius)
{
    wxGraphicsPath path = gc->CreatePath();
    path.MoveToPoint(cx, cy - radius);
    path.AddLineToPoint(cx + radius * 0.28, cy - radius * 0.28);
    path.AddLineToPoint(cx + radius, cy);
    path.AddLineToPoint(cx + radius * 0.28, cy + radius * 0.28);
    path.AddLineToPoint(cx, cy + radius);
    path.AddLineToPoint(cx - radius * 0.28, cy + radius * 0.28);
    path.AddLineToPoint(cx - radius, cy);
    path.AddLineToPoint(cx - radius * 0.28, cy - radius * 0.28);
    path.CloseSubpath();
    gc->FillPath(path);
}

void stroke_undo(wxGraphicsContext* gc, double x, double y, double size)
{
    const double cx = x + size * 0.5;
    const double cy = y + size * 0.52;
    const double radius = size * 0.28;
    wxGraphicsPath arc = gc->CreatePath();
    arc.AddArc(cx, cy, radius, 0.7, 4.0, false);
    gc->StrokePath(arc);
    const double end_x = cx + radius * std::cos(4.0);
    const double end_y = cy + radius * std::sin(4.0);
    wxGraphicsPath head = gc->CreatePath();
    head.MoveToPoint(end_x - size * 0.16, end_y - size * 0.02);
    head.AddLineToPoint(end_x, end_y);
    head.AddLineToPoint(end_x + size * 0.06, end_y + size * 0.18);
    gc->StrokePath(head);
}

class ZenithMcpHud : public wxFrame {
public:
    explicit ZenithMcpHud(wxFrame* owner)
        : wxFrame(owner, wxID_ANY, "", wxDefaultPosition, wxDefaultSize,
                  wxFRAME_SHAPED | wxFRAME_TOOL_WINDOW | wxFRAME_FLOAT_ON_PARENT | wxFRAME_NO_TASKBAR | wxBORDER_NONE)
        , m_owner(owner)
    {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        Bind(wxEVT_ERASE_BACKGROUND, [](wxEraseEvent&) {});
        Bind(wxEVT_PAINT, [this](wxPaintEvent&) { paint(); });
        Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& event) { on_down(event); });
        Bind(wxEVT_MOTION, [this](wxMouseEvent& event) { on_motion(event); });
        Bind(wxEVT_LEFT_UP, [this](wxMouseEvent& event) { on_up(event); });
        Bind(wxEVT_MOUSEWHEEL, [this](wxMouseEvent& event) { on_wheel(event); });
        Bind(wxEVT_CLOSE_WINDOW, [](wxCloseEvent& event) { event.Veto(); });
        m_owner->Bind(wxEVT_MOVE, [this](wxMoveEvent& event) { event.Skip(); follow_owner(); });
        m_owner->Bind(wxEVT_SIZE, [this](wxSizeEvent& event) { event.Skip(); follow_owner(); });
        m_owner->Bind(wxEVT_SHOW, [this](wxShowEvent& event) { event.Skip(); follow_owner(); });
        g_refresh_hud = [this] { rebuild(); };
        fit();
        Show();
        CallAfter([this] { fit(); });
    }

private:
    struct Chrome {
        wxRect header;
        wxRect close_btn;
        wxRect undo_btn;
        wxRect all_btn;
        std::vector<wxRect> rows;
    };

    int corner_radius(const wxSize& size) const
    {
        return std::min(FromDIP(m_open ? 16 : 20), std::min(size.x, size.y) / 2);
    }

    wxSize intended_size() const
    {
        if (m_open)
            return FromDIP(wxSize(360, 440));
        return FromDIP(m_rows.empty() ? wxSize(148, 44) : wxSize(228, 44));
    }

    wxRect visible_area() const
    {
        const wxPoint origin = m_owner->ClientToScreen(wxPoint(0, 0));
        wxRect bounds(origin, m_owner->GetClientSize());
        int display_index = wxDisplay::GetFromWindow(m_owner);
        if (display_index == wxNOT_FOUND)
            display_index = 0;
        const wxRect visible = bounds.Intersect(wxDisplay(display_index).GetClientArea());
        if (!visible.IsEmpty())
            bounds = visible;
        bounds.Deflate(FromDIP(12), FromDIP(12));
        return bounds;
    }

    void apply_shape(const wxSize& size)
    {
        if (size.x < 2 || size.y < 2)
            return;
        // 24-bit, not 32: a colour-key region ignores alpha bitmaps and the
        // window stays a black rectangle behind the rounded paint.
        wxBitmap bitmap(size.x, size.y, 24);
        wxMemoryDC memory(bitmap);
        memory.SetBackground(*wxBLACK_BRUSH);
        memory.Clear();
        memory.SetBrush(*wxWHITE_BRUSH);
        memory.SetPen(*wxTRANSPARENT_PEN);
        const int radius = corner_radius(size);
        memory.DrawRoundedRectangle(0, 0, size.x, size.y, radius);
        memory.SelectObject(wxNullBitmap);
        SetShape(wxRegion(bitmap, *wxBLACK));
    }

    void fit()
    {
        if (m_dragging)
            return;
        wxSize desired = intended_size();
        wxRect screen = visible_area();
        desired.x = std::min(desired.x, std::max(FromDIP(120), screen.width));
        desired.y = std::min(desired.y, std::max(FromDIP(36), screen.height));

        wxPoint pos;
        if (!m_user_placed) {
            pos.x = screen.GetRight() - desired.x + 1;
            pos.y = screen.GetBottom() - desired.y + 1;
        } else {
            const wxRect current = GetScreenRect();
            pos.x = current.GetRight() - desired.x + 1;
            pos.y = current.GetBottom() - desired.y + 1;
            pos.x = std::max(screen.x, std::min(pos.x, screen.GetRight() - desired.x + 1));
            pos.y = std::max(screen.y, std::min(pos.y, screen.GetBottom() - desired.y + 1));
        }
        SetSize(wxRect(pos, desired));
        apply_shape(desired);
        Refresh();
    }

    void follow_owner()
    {
        if (m_user_placed)
            fit();
        else
            fit();
    }

    Chrome layout_of(const wxSize& size) const
    {
        Chrome chrome;
        const int pad = FromDIP(12);
        chrome.header = wxRect(0, 0, size.x, m_open ? FromDIP(52) : size.y);
        if (!m_open)
            return chrome;
        chrome.close_btn = wxRect(size.x - pad - FromDIP(22), FromDIP(15), FromDIP(22), FromDIP(22));
        const int footer = FromDIP(92);
        chrome.undo_btn = wxRect(pad, size.y - footer + FromDIP(8), size.x - pad * 2, FromDIP(32));
        chrome.all_btn = wxRect(pad, chrome.undo_btn.GetBottom() + FromDIP(6), size.x - pad * 2, FromDIP(32));
        const int top = chrome.header.GetBottom() + FromDIP(28);
        const int row_h = FromDIP(48);
        int y = top - m_scroll;
        for (size_t i = 0; i < m_rows.size(); ++i) {
            chrome.rows.emplace_back(pad, y, size.x - pad * 2, row_h - FromDIP(6));
            y += row_h;
        }
        return chrome;
    }

    void paint()
    {
        wxAutoBufferedPaintDC dc(this);
        const HudPalette palette = hud_palette();
        dc.SetBackground(wxBrush(palette.card));
        dc.Clear();
        wxGraphicsContext* gc = wxGraphicsContext::Create(dc);
        if (!gc)
            return;
        const wxSize size = GetClientSize();
        const int radius = corner_radius(size);
        const double edge = FromDIP(1);
        gc->SetBrush(wxBrush(palette.card));
        gc->SetPen(wxPen(palette.line, std::max(1, FromDIP(2))));
        gc->DrawRoundedRectangle(edge, edge, size.x - edge * 2, size.y - edge * 2, std::max(1.0, radius - edge));

        const Chrome chrome = layout_of(size);
        gc->SetBrush(wxBrush(palette.accent));
        gc->SetPen(*wxTRANSPARENT_PEN);
        const double star_box = FromDIP(14);
        fill_star(gc, FromDIP(16) + star_box / 2.0, chrome.header.GetHeight() / 2.0, star_box / 2.0 - 1);

        wxFont title_font = GetFont();
        title_font.SetWeight(wxFONTWEIGHT_SEMIBOLD);
        gc->SetFont(gc->CreateFont(title_font, palette.text));
        const wxString title = m_open
            ? wxString::FromUTF8("Assistente")
            : (m_rows.empty() ? wxString::FromUTF8("IA") : m_rows.back().title);
        gc->DrawText(title, FromDIP(38), FromDIP(m_open ? 16 : 13));

        const wxString count = wxString::Format("%d", static_cast<int>(m_rows.size()));
        wxDouble count_w = 0, count_h = 0;
        gc->GetTextExtent(count, &count_w, &count_h);
        const double badge_w = std::max<double>(FromDIP(22), count_w + FromDIP(12));
        const double badge_x = m_open ? chrome.close_btn.GetLeft() - badge_w - FromDIP(8) : size.x - badge_w - FromDIP(10);
        const double badge_y = (chrome.header.GetHeight() - FromDIP(20)) / 2.0;
        gc->SetBrush(wxBrush(palette.accent));
        gc->DrawRoundedRectangle(badge_x, badge_y, badge_w, FromDIP(20), FromDIP(10));
        gc->SetFont(gc->CreateFont(title_font, palette.on_accent));
        gc->DrawText(count, badge_x + (badge_w - count_w) / 2.0, badge_y + FromDIP(2));

        if (m_open) {
            gc->SetPen(wxPen(palette.muted, std::max(1, FromDIP(1))));
            const double cx = chrome.close_btn.GetX() + chrome.close_btn.width / 2.0;
            const double cy = chrome.close_btn.GetY() + chrome.close_btn.height / 2.0;
            const double arm = FromDIP(4);
            gc->StrokeLine(cx - arm, cy - arm, cx + arm, cy + arm);
            gc->StrokeLine(cx + arm, cy - arm, cx - arm, cy + arm);

            wxFont hint_font = GetFont();
            gc->SetFont(gc->CreateFont(hint_font, palette.muted));
            const wxString hint = m_rows.empty()
                ? wxString::FromUTF8("Nenhuma ferramenta usada ainda.")
                : wxString::FromUTF8("Tudo o que o assistente chamou nesta sessão.");
            gc->DrawText(hint, FromDIP(14), chrome.header.GetBottom() + FromDIP(4));

            wxFont row_font = GetFont();
            wxFont key_font = row_font;
            key_font.SetWeight(wxFONTWEIGHT_SEMIBOLD);
            for (size_t i = 0; i < chrome.rows.size() && i < m_rows.size(); ++i) {
                const wxRect& row = chrome.rows[i];
                if (row.GetBottom() < chrome.header.GetBottom() || row.GetTop() > chrome.undo_btn.GetTop())
                    continue;
                const bool selected = static_cast<int>(i) == m_selected;
                gc->SetBrush(wxBrush(selected ? palette.row_on : palette.row));
                gc->SetPen(*wxTRANSPARENT_PEN);
                gc->DrawRoundedRectangle(row.x, row.y, row.width, row.height, FromDIP(8));
                gc->SetFont(gc->CreateFont(key_font, palette.text));
                gc->DrawText(m_rows[i].title, row.x + FromDIP(10), row.y + FromDIP(4));
                gc->SetFont(gc->CreateFont(row_font, m_rows[i].stale ? palette.danger : palette.muted));
                gc->DrawText(m_rows[i].detail, row.x + FromDIP(10), row.y + FromDIP(22));
            }

            const bool can_undo = m_selected >= 0 && static_cast<size_t>(m_selected) < m_rows.size() && m_rows[m_selected].reversible;
            paint_action(gc, palette, chrome.undo_btn, false, can_undo);
            paint_action(gc, palette, chrome.all_btn, true, m_reversible_count > 0);
        }
        delete gc;
    }

    void paint_action(wxGraphicsContext* gc, const HudPalette& palette, const wxRect& rect, bool danger, bool enabled)
    {
        const wxColour fill = enabled ? (danger ? wxColour(palette.danger.Red(), palette.danger.Green(), palette.danger.Blue(), 36) : palette.inset) : palette.inset;
        gc->SetBrush(wxBrush(fill));
        gc->SetPen(wxPen(danger && enabled ? palette.danger : palette.line, 1));
        gc->DrawRoundedRectangle(rect.x, rect.y, rect.width, rect.height, FromDIP(8));
        gc->SetPen(wxPen(enabled ? (danger ? palette.danger : palette.accent) : palette.muted, std::max(1, FromDIP(1))));
        const int icon = FromDIP(16);
        stroke_undo(gc, rect.x + FromDIP(10), rect.y + (rect.height - icon) / 2.0, icon);
        wxFont font = GetFont();
        font.SetWeight(wxFONTWEIGHT_SEMIBOLD);
        gc->SetFont(gc->CreateFont(font, enabled ? (danger ? palette.danger : palette.text) : palette.muted));
        const wxString label = danger
            ? wxString::FromUTF8("Reverter tudo")
            : wxString::FromUTF8("Desfazer esta");
        gc->DrawText(label, rect.x + FromDIP(34), rect.y + FromDIP(8));
    }

    bool in_header(const wxPoint& point) const
    {
        return layout_of(GetClientSize()).header.Contains(point);
    }

    void on_down(wxMouseEvent& event)
    {
        m_press = event.GetPosition();
        m_press_screen = ClientToScreen(m_press);
        m_drag_origin = GetPosition();
        m_dragging = m_open ? in_header(m_press) : true;
        m_dragged = false;
        if (m_dragging)
            CaptureMouse();
        else
            on_click(m_press);
    }

    void on_motion(wxMouseEvent& event)
    {
        const bool can_drag = !m_open || in_header(event.GetPosition()) || m_dragged;
        SetCursor(can_drag ? wxCursor(wxCURSOR_SIZING) : wxCursor(wxCURSOR_ARROW));
        if (!m_dragging || !event.Dragging())
            return;
        const wxPoint now = ClientToScreen(event.GetPosition());
        const wxPoint delta = now - m_press_screen;
        if (std::abs(delta.x) + std::abs(delta.y) > FromDIP(4))
            m_dragged = true;
        if (m_dragged) {
            m_user_placed = true;
            Move(m_drag_origin + delta);
        }
    }

    void on_up(wxMouseEvent&)
    {
        if (HasCapture())
            ReleaseMouse();
        const bool dragged = m_dragged;
        const wxPoint press = m_press;
        m_dragging = false;
        m_dragged = false;
        if (dragged)
            fit();
        else if (!m_open || in_header(press))
            on_click(press);
    }

    void on_click(const wxPoint& point)
    {
        if (!m_open) {
            set_open(true);
            return;
        }
        const Chrome chrome = layout_of(GetClientSize());
        if (chrome.close_btn.Contains(point)) {
            set_open(false);
            return;
        }
        for (size_t i = 0; i < chrome.rows.size(); ++i) {
            if (chrome.rows[i].Contains(point)) {
                m_selected = static_cast<int>(i);
                Refresh();
                return;
            }
        }
        if (chrome.undo_btn.Contains(point) && m_selected >= 0
            && static_cast<size_t>(m_selected) < m_rows.size() && m_rows[m_selected].reversible)
            revert_selected();
        else if (chrome.all_btn.Contains(point) && m_reversible_count > 0)
            revert_everything();
    }

    void on_wheel(wxMouseEvent& event)
    {
        if (!m_open || m_rows.empty())
            return;
        const int step = FromDIP(48);
        m_scroll = std::max(0, m_scroll - event.GetWheelRotation() / 40 * step / 3);
        const int max_scroll = std::max(0, static_cast<int>(m_rows.size()) * step - FromDIP(220));
        m_scroll = std::min(m_scroll, max_scroll);
        Refresh();
    }

    void reveal_latest()
    {
        const int row_h = FromDIP(48);
        const int visible = FromDIP(220);
        m_scroll = std::max(0, static_cast<int>(m_rows.size()) * row_h - visible);
    }

    void set_open(bool open)
    {
        m_open = open;
        if (open)
            reveal_latest();
        else
            m_scroll = 0;
        fit();
    }

    void rebuild()
    {
        const int previous = m_selected >= 0 && static_cast<size_t>(m_selected) < m_ids.size() ? m_ids[m_selected] : -1;
        m_rows.clear();
        m_ids.clear();
        m_selected = -1;
        m_reversible_count = 0;
        for (const Change& change : g_journal) {
            if (change.reverted)
                continue;
            HudRow row;
            row.id = change.id;
            if (change.mutation) {
                std::string current;
                bool present = false;
                std::string ignored;
                row.reversible = true;
                row.stale = read_now(change, current, present, ignored) && current != change.after;
                row.title = wxString::FromUTF8(change.level + "  ·  " + change.key);
                row.detail = wxString::FromUTF8(change.before + "  →  " + change.after);
                if (row.stale)
                    row.detail += wxString::FromUTF8("   · editado na tela");
                ++m_reversible_count;
            } else {
                row.reversible = false;
                row.stale = change.failed;
                row.title = usage_title(change.action);
                row.detail = wxString::FromUTF8(change.summary);
            }
            if (row.id == previous)
                m_selected = static_cast<int>(m_rows.size());
            m_rows.push_back(std::move(row));
            m_ids.push_back(change.id);
        }
        reveal_latest();
        fit();
        Refresh();
        Update();
    }

    void revert_selected()
    {
        if (m_selected < 0 || static_cast<size_t>(m_selected) >= m_ids.size())
            return;
        handle({{"cmd", "revert"}, {"change_id", m_ids[m_selected]}});
    }

    void revert_everything()
    {
        handle({{"cmd", "revert_all"}});
    }

    wxFrame* m_owner;
    std::vector<HudRow> m_rows;
    std::vector<int> m_ids;
    int m_selected{-1};
    int m_scroll{0};
    int m_reversible_count{0};
    bool m_open{false};
    bool m_user_placed{false};
    bool m_dragging{false};
    bool m_dragged{false};
    wxPoint m_press;
    wxPoint m_press_screen;
    wxPoint m_drag_origin;
};

} // namespace

void clear_zenith_config_journal()
{
    g_journal.clear();
    g_next_id = 1;
    remember_project_token();
    refresh_hud();
}

void start_zenith_config_mcp(wxFrame* main_frame)
{
    static std::once_flag once;
    std::call_once(once, [main_frame] {
        new ZenithMcpHud(main_frame);
        std::thread(listen_loop).detach();
    });
}

}} // namespace Slic3r::GUI
