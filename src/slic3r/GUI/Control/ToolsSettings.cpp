// Control tools for settings, presets and filament slots.

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cstddef>
#include <exception>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <wx/colour.h>

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/libslic3r.h"
#include "libslic3r/Model.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"

#include "slic3r/GUI/DeviceCore/DevManager.h"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/PresetComboBoxes.hpp"
#include "slic3r/GUI/Tab.hpp"

#include "ControlCommon.hpp"
#include "ControlProtocol.hpp"
#include "ControlTools.hpp"

namespace Slic3r { namespace Control {

namespace {

enum class Scope { Process, Filament, Printer, Object, Part };

Scope scope_arg(const json& args)
{
    const std::string s = arg_string(args, "scope");
    if (s == "process")
        return Scope::Process;
    if (s == "filament")
        return Scope::Filament;
    if (s == "printer")
        return Scope::Printer;
    if (s == "object")
        return Scope::Object;
    if (s == "part")
        return Scope::Part;
    throw ToolError("Unknown scope \"" + s + "\"; use process, filament, printer, object or part");
}

Preset::Type preset_type_of(Scope scope)
{
    switch (scope) {
    case Scope::Process: return Preset::TYPE_PRINT;
    case Scope::Filament: return Preset::TYPE_FILAMENT;
    case Scope::Printer: return Preset::TYPE_PRINTER;
    default: throw ToolError("This scope has no preset");
    }
}

Preset::Type preset_type_arg(const json& args)
{
    const std::string s = arg_string(args, "type");
    if (s == "process")
        return Preset::TYPE_PRINT;
    if (s == "filament")
        return Preset::TYPE_FILAMENT;
    if (s == "printer")
        return Preset::TYPE_PRINTER;
    throw ToolError("Unknown preset type \"" + s + "\"; use process, filament or printer");
}

const char* type_name(Preset::Type type)
{
    return type == Preset::TYPE_PRINT ? "process" : type == Preset::TYPE_FILAMENT ? "filament" : "printer";
}

PresetBundle& bundle()
{
    PresetBundle* b = GUI::wxGetApp().preset_bundle;
    if (b == nullptr)
        throw ToolError("The presets are not loaded yet");
    return *b;
}

PresetCollection& collection(Preset::Type type)
{
    PresetBundle& b = bundle();
    return type == Preset::TYPE_PRINT ? b.prints : type == Preset::TYPE_FILAMENT ? b.filaments : b.printers;
}

GUI::Tab& tab(Preset::Type type)
{
    GUI::Tab* t = GUI::wxGetApp().get_tab(type);
    if (t == nullptr)
        throw ToolError(std::string("The ") + type_name(type) + " settings tab is not available");
    return *t;
}

const std::vector<std::string>& preset_keys(Preset::Type type)
{
    return type == Preset::TYPE_PRINT ? Preset::print_options() : type == Preset::TYPE_FILAMENT ? Preset::filament_options() :
                                                                                                  Preset::printer_options();
}

bool is_preset_key(Preset::Type type, const std::string& key)
{
    const std::vector<std::string>& keys = preset_keys(type);
    return std::find(keys.begin(), keys.end(), key) != keys.end();
}

std::string lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return s;
}

const char* option_type_name(ConfigOptionType type)
{
    switch (type) {
    case coFloat: return "float";
    case coFloats: return "float per filament/extruder";
    case coInt: return "int";
    case coInts: return "int per filament/extruder";
    case coString: return "string";
    case coStrings: return "strings";
    case coPercent: return "percent";
    case coPercents: return "percents";
    case coFloatOrPercent: return "float or percent";
    case coFloatsOrPercents: return "floats or percents";
    case coPoint: return "point";
    case coPoints: return "points";
    case coBool: return "bool";
    case coBools: return "bool per filament/extruder";
    case coEnum: return "enum";
    case coEnums: return "enums";
    default: return "other";
    }
}

// The value of `key` for filament slot `slot` (1-based) from a full config, where filament
// options hold one entry per slot.
std::string slot_value(const DynamicPrintConfig& full, const std::string& key, int slot)
{
    const ConfigOption* opt = full.option(key);
    if (opt == nullptr)
        return std::string();
    if (opt->is_vector()) {
        const std::vector<std::string> values = static_cast<const ConfigOptionVectorBase*>(opt)->vserialize();
        if (values.empty())
            return std::string();
        return values[std::min<size_t>(values.size() - 1, size_t(slot - 1))];
    }
    return opt->serialize();
}

// --- preset selection, mirroring the sidebar and the plugin host -----------------------------

bool combo_item_is_marker(GUI::PresetComboBox& combo, int item)
{
    const auto marker = reinterpret_cast<std::size_t>(combo.GetClientData(item));
    return marker >= GUI::PresetComboBox::LABEL_ITEM_DISABLED && marker < GUI::PresetComboBox::LABEL_ITEM_MAX;
}

// Resolves the name a dropdown shows (label or alias) to the internal preset name; empty when the
// dropdown does not offer it.
std::string resolve_in_combo(GUI::PresetComboBox& combo, const std::string& requested)
{
    const std::string want = Preset::remove_suffix_modified(requested);
    std::string       found;
    for (int item = 0; item < int(combo.GetCount()); ++item) {
        if (combo_item_is_marker(combo, item))
            continue;
        const wxString    alias      = combo.GetItemAlias(item);
        const std::string alias_name = alias.empty() ? std::string() : Preset::remove_suffix_modified(alias.ToUTF8().data());
        const std::string label_name = Preset::remove_suffix_modified(combo.GetString(item).ToUTF8().data());
        if ((alias_name.empty() || alias_name != want) && label_name != want)
            continue;
        const std::string internal = alias_name.empty() ? label_name : alias_name;
        if (!found.empty() && found != internal)
            throw ToolError("The preset name \"" + requested + "\" is ambiguous; use the full preset name from list_presets");
        found = internal;
    }
    return found;
}

std::string resolve_preset(Preset::Type type, const std::string& requested, GUI::PresetComboBox* combo)
{
    std::string resolved;
    if (combo != nullptr && combo->GetCount() > 0)
        resolved = resolve_in_combo(*combo, requested);
    if (resolved.empty() && collection(type).find_preset(requested, false) != nullptr &&
        (combo == nullptr || combo->GetCount() == 0))
        resolved = requested;
    if (resolved.empty())
        throw ToolError(std::string("No ") + type_name(type) + " preset \"" + requested +
                        "\" is offered for the selected printer; list_presets shows the names");
    return resolved;
}

int check_slot(int slot)
{
    const int count = int(bundle().filament_presets.size());
    if (slot < 1 || slot > count)
        throw ToolError("Filament slot " + std::to_string(slot) + " does not exist; the project has " + std::to_string(count) +
                        " slots (1.." + std::to_string(count) + ")");
    if (bundle().is_mixed_filament(size_t(slot - 1)))
        throw ToolError("Filament slot " + std::to_string(slot) + " is a mixed-colour slot without its own preset");
    return slot;
}

void select_tab_preset(Preset::Type type, const std::string& name)
{
    if (collection(type).get_edited_preset().name == name)
        return;
    // The normal selection path: OrcaSlicer asks about unsaved changes as it does for a click.
    if (!tab(type).select_preset(name) || collection(type).get_edited_preset().name != name)
        throw ToolError(std::string("Switching the ") + type_name(type) + " preset to \"" + name +
                        "\" was cancelled or refused; nothing else was changed");
}

// Makes the filament tab edit the preset of `slot` (1-based).
std::string bind_filament_slot(int slot)
{
    check_slot(slot);
    PresetBundle& b      = bundle();
    Preset*       preset = b.filaments.find_preset(b.filament_presets[size_t(slot - 1)]);
    if (preset == nullptr)
        throw ToolError("Filament slot " + std::to_string(slot) + " has no valid preset");
    select_tab_preset(Preset::TYPE_FILAMENT, preset->name);
    if (GUI::TabPresetComboBox* combo = tab(Preset::TYPE_FILAMENT).get_combo_box())
        combo->set_filament_idx(slot - 1);
    return preset->name;
}

// Assigns a filament preset to a slot, as choosing it in the slot's dropdown does.
std::string assign_slot_preset(int slot, const std::string& requested)
{
    check_slot(slot);
    PresetBundle&                            b      = bundle();
    GUI::Plater&                             p      = plater();
    const size_t                             index  = size_t(slot - 1);
    std::vector<GUI::PlaterPresetComboBox*>& combos = p.sidebar().combos_filament();
    const std::string target = resolve_preset(Preset::TYPE_FILAMENT, requested, index < combos.size() ? combos[index] : nullptr);
    select_tab_preset(Preset::TYPE_FILAMENT, target);
    if (b.filament_presets[index] != target) {
        const bool was_support = GUI::is_support_filament(int(index));
        b.set_filament_preset(index, target);
        p.update_project_dirty_from_presets();
        b.export_selections(*GUI::wxGetApp().app_config);
        p.sidebar().update_dynamic_filament_list();
        if (GUI::is_support_filament(int(index)) != was_support && GUI::wxGetApp().app_config->get("auto_calculate_flush") == "all")
            p.sidebar().auto_calc_flushing_volumes(int(index));
        std::vector<GUI::PlaterPresetComboBox*>& fresh = p.sidebar().combos_filament();
        if (index < fresh.size() && fresh[index] != nullptr)
            fresh[index]->update();
        p.on_filament_change(index);
    }
    if (GUI::TabPresetComboBox* combo = tab(Preset::TYPE_FILAMENT).get_combo_box())
        combo->set_filament_idx(slot - 1);
    return target;
}

std::vector<int> slots_using(const std::string& preset_name)
{
    std::vector<int> slots;
    PresetBundle&    b = bundle();
    for (size_t i = 0; i < b.filament_presets.size(); ++i) {
        const Preset* preset = b.filaments.find_preset(b.filament_presets[i]);
        if (preset != nullptr && preset->name == preset_name)
            slots.push_back(int(i) + 1);
    }
    return slots;
}

// --- tools ----------------------------------------------------------------------------------

json describe_option(const std::string& key, const ConfigOptionDef& def)
{
    json out = json{{"key", key}, {"label", def.full_label.empty() ? def.label : def.full_label}, {"category", def.category},
                    {"type", option_type_name(def.type)}};
    if (!def.sidetext.empty())
        out["unit"] = def.sidetext;
    std::string tooltip = def.tooltip;
    if (tooltip.size() > 400)
        tooltip = tooltip.substr(0, 400) + "...";
    out["tooltip"] = tooltip;
    if (def.min > -FLT_MAX)
        out["min"] = def.min;
    if (def.max < FLT_MAX)
        out["max"] = def.max;
    if (!def.enum_values.empty())
        out["values"] = def.enum_values;
    json scopes = json::array();
    if (is_preset_key(Preset::TYPE_PRINT, key))
        scopes.push_back("process");
    if (is_preset_key(Preset::TYPE_FILAMENT, key))
        scopes.push_back("filament");
    if (is_preset_key(Preset::TYPE_PRINTER, key))
        scopes.push_back("printer");
    if (is_local_setting(key, LocalScope::Object))
        scopes.push_back("object");
    if (is_local_setting(key, LocalScope::Part))
        scopes.push_back("part");
    if (is_local_setting(key, LocalScope::HeightRange))
        scopes.push_back("height_range");
    out["scopes"] = scopes;
    return out;
}

ToolResult describe_settings(const json& args, ToolContext&)
{
    const int limit = std::clamp(arg_int(args, "limit", 30), 1, 200);
    std::vector<std::string> keys;
    if (has_arg(args, "keys")) {
        for (const json& k : args["keys"])
            if (k.is_string())
                keys.push_back(k.get<std::string>());
    } else {
        const std::string query = lower(arg_string(args, "search", std::string()));
        if (query.empty())
            throw ToolError("Give 'keys' or a 'search' text, e.g. \"infill density\" or \"wall\"");
        std::vector<std::string> words;
        for (size_t pos = 0; pos < query.size();) {
            const size_t end = query.find(' ', pos);
            const std::string w = query.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
            if (!w.empty())
                words.push_back(w);
            pos = end == std::string::npos ? query.size() : end + 1;
        }
        std::set<std::string> candidates;
        for (Preset::Type type : {Preset::TYPE_PRINT, Preset::TYPE_FILAMENT, Preset::TYPE_PRINTER})
            candidates.insert(preset_keys(type).begin(), preset_keys(type).end());
        // Key and label matches first, tooltip-only matches after them.
        std::vector<std::string> strong, weak;
        for (const std::string& key : candidates) {
            const ConfigOptionDef* def = print_config_def.get(key);
            if (def == nullptr)
                continue;
            const std::string head = lower(key + " " + def->label + " " + def->full_label + " " + def->category);
            const std::string all  = head + " " + lower(def->tooltip);
            const bool        in_head = std::all_of(words.begin(), words.end(), [&](const std::string& w) { return head.find(w) != std::string::npos; });
            const bool        in_all  = std::all_of(words.begin(), words.end(), [&](const std::string& w) { return all.find(w) != std::string::npos; });
            if (in_head)
                strong.push_back(key);
            else if (in_all)
                weak.push_back(key);
        }
        keys = strong;
        keys.insert(keys.end(), weak.begin(), weak.end());
    }
    const DynamicPrintConfig full = bundle().full_config();
    json list = json::array();
    for (const std::string& key : keys) {
        if (int(list.size()) >= limit)
            break;
        const ConfigOptionDef* def = print_config_def.get(key);
        if (def == nullptr) {
            list.push_back(json{{"key", key}, {"error", "unknown setting"}});
            continue;
        }
        json item = describe_option(key, *def);
        if (full.has(key))
            item["current"] = option_value_string(full, key);
        list.push_back(item);
    }
    ToolResult r;
    r.data = json{{"matches", keys.size()}, {"settings", list}};
    return r;
}

ToolResult get_settings(const json& args, ToolContext&)
{
    const Scope scope = scope_arg(args);
    std::vector<std::string> keys;
    if (has_arg(args, "keys"))
        for (const json& k : args["keys"])
            if (k.is_string())
                keys.push_back(k.get<std::string>());
    ToolResult r;

    if (scope == Scope::Object || scope == Scope::Part) {
        const DynamicPrintConfig& process = bundle().prints.get_edited_preset().config;
        json list = json::array();
        auto describe = [&](const ModelConfig& cfg, json item) {
            item["overrides"] = config_values(cfg.get());
            if (!keys.empty()) {
                json effective = json::object();
                for (const std::string& key : keys)
                    effective[key] = cfg.has(key) ? option_value_string(cfg.get(), key) : option_value_string(process, key);
                item["effective"] = effective;
            }
            list.push_back(item);
        };
        if (scope == Scope::Object) {
            for (size_t idx : select_objects(args.value("objects", json())))
                if (list.size() < 200)
                    describe(model().objects[idx]->config, json{{"id", model().objects[idx]->id().id}, {"name", model().objects[idx]->name}});
        } else {
            for (const PartRef& ref : select_parts(args.value("parts", json()), true))
                if (list.size() < 200) {
                    const ModelVolume& v = *model().objects[ref.object_index]->volumes[ref.volume_index];
                    describe(v.config, json{{"part_id", v.id().id}, {"name", v.name}, {"type", volume_type_name(v.type())}});
                }
        }
        r.data = json{{"scope", arg_string(args, "scope")}, {"items", list}};
        return r;
    }

    const Preset::Type      type = preset_type_of(scope);
    PresetCollection&       coll = collection(type);
    const Preset&           edited = coll.get_edited_preset();
    const DynamicPrintConfig full  = bundle().full_config();
    int                     slot   = 0;
    std::string             preset_name = edited.name;
    if (type == Preset::TYPE_FILAMENT) {
        slot = check_slot(arg_int(args, "slot", 1));
        preset_name = bundle().filament_presets[size_t(slot - 1)];
    }
    // Keys that differ from the saved preset (unsaved edits); for a filament slot, compare its
    // own preset when the tab edits it.
    std::vector<std::string> dirty;
    if (preset_name == edited.name)
        dirty = coll.current_dirty_options();

    if (keys.empty() && !arg_bool(args, "all", false))
        keys = dirty;
    if (arg_bool(args, "all", false))
        keys = preset_keys(type);
    json values = json::object();
    for (const std::string& key : keys) {
        if (!is_preset_key(type, key))
            throw ToolError("'" + key + "' is not a " + std::string(type_name(type)) + " setting; describe_settings shows its scopes");
        values[key] = type == Preset::TYPE_FILAMENT ? slot_value(full, key, slot) : option_value_string(full, key);
    }
    r.data = json{{"scope", type_name(type)}, {"preset", preset_name}, {"unsaved_changes", dirty}, {"values", values}};
    if (slot > 0) {
        r.data["slot"]         = slot;
        r.data["shared_with_slots"] = slots_using(preset_name);
    }
    if (keys.empty())
        r.data["hint"] = "No key was asked for and nothing is changed from the saved preset; pass keys or all: true.";
    return r;
}

ToolResult set_settings(const json& args, ToolContext&)
{
    GUI::Plater& p     = editable_plater();
    const Scope  scope = scope_arg(args);
    if (!has_arg(args, "values") || !args["values"].is_object() || args["values"].empty())
        throw ToolError("'values' must be a non-empty object of {key: value}");
    const json& values = args["values"];
    ToolResult  r;

    if (scope == Scope::Object || scope == Scope::Part) {
        const LocalScope local = scope == Scope::Object ? LocalScope::Object : LocalScope::Part;
        ModelConfig      probe;
        apply_local_settings(probe, values, local);
        std::vector<ModelConfig*> configs;
        if (scope == Scope::Object)
            for (size_t idx : select_objects(args.value("objects", json())))
                configs.push_back(&p.model().objects[idx]->config);
        else
            for (const PartRef& ref : select_parts(args.value("parts", json()), true)) {
                ModelVolume& v = *p.model().objects[ref.object_index]->volumes[ref.volume_index];
                if (v.type() != ModelVolumeType::MODEL_PART && v.type() != ModelVolumeType::PARAMETER_MODIFIER)
                    throw ToolError("Only parts and modifiers take settings; \"" + v.name + "\" is a " + volume_type_name(v.type()));
                configs.push_back(&v.config);
            }
        take_snapshot("Change settings");
        std::vector<std::string> changed;
        for (ModelConfig* cfg : configs)
            changed = apply_local_settings(*cfg, values, local);
        refresh_after_model_change();
        r.data = json{{"changed_items", configs.size()}, {"keys", changed}};
        return r;
    }

    const Preset::Type type = preset_type_of(scope);
    std::string        target;
    if (type == Preset::TYPE_FILAMENT)
        target = bind_filament_slot(arg_int(args, "slot", 1));
    const Preset& saved = collection(type).get_selected_preset();
    std::vector<std::pair<std::string, std::string>> pairs;
    for (auto it = values.begin(); it != values.end(); ++it) {
        if (!is_preset_key(type, it.key()))
            throw ToolError("'" + it.key() + "' is not a " + std::string(type_name(type)) + " setting; describe_settings shows its scopes");
        // null restores the value of the saved preset.
        pairs.emplace_back(it.key(), it.value().is_null() ? option_value_string(saved.config, it.key()) : json_to_config_string(it.value()));
    }
    try {
        tab(type).apply_preset_config_values(pairs);
    } catch (const std::exception& err) {
        throw ToolError(err.what());
    }
    PresetCollection& coll = collection(type);
    json applied = json::object();
    for (const auto& kv : pairs)
        applied[kv.first] = option_value_string(coll.get_edited_preset().config, kv.first);
    r.data = json{{"scope", type_name(type)}, {"preset", coll.get_edited_preset().name}, {"applied", applied},
                  {"unsaved_changes", coll.current_dirty_options()}};
    if (type == Preset::TYPE_FILAMENT)
        r.data["affects_slots"] = slots_using(target);
    return r;
}

ToolResult list_presets(const json& args, ToolContext&)
{
    const Preset::Type type          = preset_type_arg(args);
    const bool         all           = arg_bool(args, "include_incompatible", false);
    const std::string  filter        = lower(arg_string(args, "search", std::string()));
    PresetCollection&  coll          = collection(type);
    const std::string  selected      = coll.get_selected_preset_name();
    json               list          = json::array();
    size_t             matches       = 0;
    for (const Preset& preset : coll) {
        if (!preset.is_visible || (!all && !preset.is_compatible))
            continue;
        if (!filter.empty() && lower(preset.name).find(filter) == std::string::npos && lower(preset.alias).find(filter) == std::string::npos)
            continue;
        ++matches;
        if (list.size() >= 300)
            continue;
        json item = json{{"name", preset.name}, {"kind", preset.is_system ? "system" : preset.is_project_embedded ? "project" : "user"}};
        if (!preset.alias.empty() && preset.alias != preset.name)
            item["shown_as"] = preset.alias;
        if (preset.name == selected)
            item["selected"] = true;
        if (!preset.is_compatible)
            item["compatible"] = false;
        list.push_back(item);
    }
    ToolResult r;
    r.data = json{{"type", type_name(type)}, {"selected", selected}, {"matches", matches}, {"presets", list}};
    if (type == Preset::TYPE_FILAMENT) {
        json slots = json::array();
        for (const std::string& name : bundle().filament_presets)
            slots.push_back(name);
        r.data["slot_presets"] = slots;
    }
    return r;
}

ToolResult select_preset(const json& args, ToolContext&)
{
    editable_plater();
    const Preset::Type type = preset_type_arg(args);
    const std::string  name = arg_string(args, "name");
    std::string        target;
    if (type == Preset::TYPE_FILAMENT) {
        target = assign_slot_preset(arg_int(args, "slot"), name);
    } else {
        target = resolve_preset(type, name, tab(type).get_combo_box());
        select_tab_preset(type, target);
    }
    ToolResult r;
    r.data = json{{"type", type_name(type)}, {"selected", target}};
    if (type == Preset::TYPE_FILAMENT)
        r.data["slot"] = arg_int(args, "slot");
    return r;
}

ToolResult save_preset(const json& args, ToolContext&)
{
    editable_plater();
    const Preset::Type type = preset_type_arg(args);
    const std::string  name = arg_string(args, "name");
    if (name.empty() || name.find_first_of("<>:/\\|?*\"") != std::string::npos)
        throw ToolError("The preset name must not be empty or contain any of <>:/\\|?*\"");
    if (type == Preset::TYPE_FILAMENT)
        bind_filament_slot(arg_int(args, "slot", 1));
    if (const Preset* existing = collection(type).find_preset(name, false);
        existing != nullptr && (existing->is_system || existing->is_default))
        throw ToolError("\"" + name + "\" is a system preset and cannot be overwritten; choose another name");
    tab(type).save_preset(name);
    PresetCollection& coll = collection(type);
    if (coll.get_selected_preset_name() != name)
        throw ToolError("OrcaSlicer did not save the preset (a check in the window may have refused it)");
    ToolResult r;
    r.data = json{{"type", type_name(type)}, {"saved", name}};
    return r;
}

ToolResult list_filaments(const json&, ToolContext&)
{
    PresetBundle&            b      = bundle();
    const DynamicPrintConfig full   = b.full_config();
    std::map<int, int>       objects_per_slot;
    for (const ModelObject* o : model().objects)
        ++objects_per_slot[object_filament(*o)];
    json slots = json::array();
    for (size_t i = 0; i < b.filament_presets.size(); ++i) {
        const int slot = int(i) + 1;
        json      item = json{{"slot", slot},
                              {"preset", b.filament_presets[i]},
                              {"color", slot_value(b.project_config, "filament_colour", slot)},
                              {"type", slot_value(full, "filament_type", slot)},
                              {"objects", objects_per_slot[slot]}};
        if (b.is_mixed_filament(i))
            item["mixed"] = true;
        slots.push_back(item);
    }
    ToolResult r;
    r.data = json{{"slots", slots}};
    return r;
}

ToolResult edit_filament_slots(const json& args, ToolContext&)
{
    GUI::Plater&      p      = editable_plater();
    PresetBundle&     b      = bundle();
    const std::string action = arg_string(args, "action");
    ToolResult        r;
    if (action == "add") {
        if (b.filament_presets.size() >= MAXIMUM_EXTRUDER_NUMBER)
            throw ToolError("The maximum number of filament slots is reached");
        std::string preset;
        if (has_arg(args, "preset"))
            preset = resolve_preset(Preset::TYPE_FILAMENT, arg_string(args, "preset"), nullptr);
        const wxColour color = has_arg(args, "color") ? wxColour(normalize_hex_color(arg_string(args, "color"))) :
                                                        GUI::Plater::get_next_color_for_filament();
        const size_t slot_index = b.num_physical_filaments();
        p.sidebar().add_custom_filament(color, preset);
        if (b.filament_presets.size() <= slot_index)
            throw ToolError("OrcaSlicer did not add the filament slot");
        r.data = json{{"added_slot", slot_index + 1}, {"preset", b.filament_presets[slot_index]}, {"slots", b.filament_presets.size()}};
        return r;
    }
    const int slot = check_slot(arg_int(args, "slot"));
    if (action == "remove") {
        if (b.filament_presets.size() <= 1)
            throw ToolError("The last filament slot cannot be removed");
        const int replace = arg_int(args, "replace_with", 0);
        if (replace != 0)
            check_slot(replace);
        if (replace == slot)
            throw ToolError("'replace_with' must be another slot");
        take_snapshot("Remove filament slot");
        p.sidebar().delete_filament(size_t(slot - 1), replace == 0 ? -1 : replace - 1);
        refresh_after_model_change();
        r.data = json{{"removed_slot", slot}, {"slots", b.filament_presets.size()},
                      {"note", "Slots after the removed one moved down by one."}};
        return r;
    }
    if (action != "set")
        throw ToolError("Unknown action \"" + action + "\"; use add, set or remove");
    if (has_arg(args, "preset"))
        assign_slot_preset(slot, arg_string(args, "preset"));
    if (has_arg(args, "color")) {
        std::vector<GUI::PlaterPresetComboBox*>& combos = p.sidebar().combos_filament();
        if (size_t(slot - 1) >= combos.size() || combos[size_t(slot - 1)] == nullptr)
            throw ToolError("Filament slot " + std::to_string(slot) + " has no colour selector");
        combos[size_t(slot - 1)]->sync_colour_config({normalize_hex_color(arg_string(args, "color"))}, false);
    }
    r.data = json{{"slot", slot}, {"preset", b.filament_presets[size_t(slot - 1)]},
                  {"color", slot_value(b.project_config, "filament_colour", slot)}};
    return r;
}

ToolResult get_ams(const json&, ToolContext&)
{
    DeviceManager* dev = GUI::wxGetApp().getDeviceManager();
    MachineObject* obj = dev == nullptr ? nullptr : dev->get_selected_machine();
    if (obj == nullptr)
        throw ToolError("No printer is connected; connect one in the Device tab first");
    const std::map<int, DynamicPrintConfig> trays = plater().sidebar().build_filament_ams_list(obj);
    PresetBundle&                           b     = bundle();
    json                                    list  = json::array();
    for (const auto& tray : trays) {
        const DynamicPrintConfig& cfg = tray.second;
        auto str = [&cfg](const char* key) {
            const ConfigOptionStrings* opt = cfg.option<ConfigOptionStrings>(key);
            return opt == nullptr || opt->values.empty() ? std::string() : opt->values.front();
        };
        const ConfigOptionBools* exists = cfg.option<ConfigOptionBools>("filament_exist");
        json item = json{{"tray", str("tray_name")}, {"type", str("filament_type")}, {"color", str("filament_colour")},
                         {"loaded", exists == nullptr || exists->values.empty() || exists->values.front()}};
        const std::string filament_id = str("filament_id");
        if (!filament_id.empty()) {
            item["filament_id"] = filament_id;
            if (std::optional<FilamentBaseInfo> info = b.get_filament_by_filament_id(filament_id))
                item["matching_preset"] = info->filament_name;
        }
        list.push_back(item);
    }
    ToolResult r;
    r.data = json{{"printer", obj->get_dev_name()}, {"trays", list}};
    return r;
}

} // namespace

void register_settings_tools(ToolRegistry& reg)
{
    const json scope_schema = json{{"type", "string"}, {"enum", {"process", "filament", "printer", "object", "part"}}};
    const json type_schema  = json{{"type", "string"}, {"enum", {"process", "filament", "printer"}}};
    const json slot_schema  = json{{"type", "integer"}, {"minimum", 1}, {"description", "Filament slot, 1-based"}};
    const json keys_schema  = json{{"type", "array"}, {"items", {{"type", "string"}}}};

    reg.add(make_tool("describe_settings",
                      "Finds settings by words (search) or explains given keys: label, category, unit, tooltip, limits, allowed values, "
                      "current global value and the scopes that accept it (process, filament, printer, object, part, height_range). "
                      "Use it before set_settings to get the exact key.",
                      {{"search", {{"type", "string"}}}, {"keys", keys_schema}, {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 200}}}},
                      {}, true),
            RunOn::Gui, describe_settings);
    reg.add(make_tool("get_settings",
                      "Reads settings. Preset scopes (process, filament with slot, printer) return the given keys, every key with "
                      "all: true, or by default the unsaved edits. Scope object/part returns the overrides of the selected objects or "
                      "parts and, for given keys, the effective value.",
                      {{"scope", scope_schema},
                       {"keys", keys_schema},
                       {"all", {{"type", "boolean"}}},
                       {"slot", slot_schema},
                       {"objects", object_selector_schema("For scope object")},
                       {"parts", part_selector_schema("For scope part")}},
                      {"scope"}, true),
            RunOn::Gui, get_settings);
    reg.add(make_tool("set_settings",
                      "Changes settings the way editing them in OrcaSlicer does. Scope process/printer edits the selected preset, "
                      "filament edits the preset of `slot` (shared by every slot using that preset); the edits stay unsaved until "
                      "save_preset. Scope object/part sets overrides on many objects or parts at once (one undo step). A null value "
                      "restores the saved preset value, or removes the override. Values: numbers, booleans, strings (\"15%\", enum "
                      "names), arrays for per-extruder lists. Some settings ask the user to confirm in OrcaSlicer, as in the window.",
                      {{"scope", scope_schema},
                       {"values", {{"type", "object"}}},
                       {"slot", slot_schema},
                       {"objects", object_selector_schema("For scope object")},
                       {"parts", part_selector_schema("For scope part")}},
                      {"scope", "values"}),
            RunOn::Gui, set_settings);
    reg.add(make_tool("list_presets",
                      "Lists the process, filament or printer presets offered for the selected printer (system, user, project), the "
                      "selected one, and for filament the preset of every slot.",
                      {{"type", type_schema}, {"search", {{"type", "string"}}}, {"include_incompatible", {{"type", "boolean"}}}}, {"type"},
                      true),
            RunOn::Gui, list_presets);
    reg.add(make_tool("select_preset",
                      "Selects a process or printer preset, or assigns a filament preset to a slot. OrcaSlicer asks the user what to do "
                      "with unsaved edits, as in the window.",
                      {{"type", type_schema}, {"name", {{"type", "string"}}}, {"slot", slot_schema}}, {"type", "name"}),
            RunOn::Gui, select_preset);
    reg.add(make_tool("save_preset",
                      "Saves the edited process, printer or filament (of `slot`) preset as a user preset under `name`, so the settings "
                      "can be reused in other projects.",
                      {{"type", type_schema}, {"name", {{"type", "string"}}}, {"slot", slot_schema}}, {"type", "name"}),
            RunOn::Gui, save_preset);
    reg.add(make_tool("list_filaments",
                      "Lists the project's filament slots (1-based): preset, colour, material type, and how many objects use each.",
                      json::object(), {}, true),
            RunOn::Gui, list_filaments);
    reg.add(make_tool("edit_filament_slots",
                      "Adds a filament slot (optional preset and colour \"#RRGGBB\"), sets a slot's preset and/or colour, or removes a "
                      "slot (objects on it move to replace_with, slots after it shift down).",
                      {{"action", {{"type", "string"}, {"enum", {"add", "set", "remove"}}}},
                       {"slot", slot_schema},
                       {"preset", {{"type", "string"}}},
                       {"color", {{"type", "string"}}},
                       {"replace_with", {{"type", "integer"}, {"minimum", 0}}}},
                      {"action"}),
            RunOn::Gui, edit_filament_slots);
    reg.add(make_tool("get_ams",
                      "Reads the AMS trays of the printer connected in the Device tab: tray name (A1, A2, ..., Ext), material type, "
                      "colour, whether it is loaded, and the matching filament preset.",
                      json::object(), {}, true),
            RunOn::Gui, get_ams);
}

}} // namespace Slic3r::Control
