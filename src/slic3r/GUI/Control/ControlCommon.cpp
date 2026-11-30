#include "ControlCommon.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <exception>
#include <regex>
#include <set>
#include <string>
#include <vector>

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"

#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosManager.hpp"
#include "slic3r/GUI/Jobs/Worker.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Selection.hpp"

#include "ControlProtocol.hpp"

namespace Slic3r { namespace Control {

GUI::Plater& plater()
{
    GUI::GUI_App& app = GUI::wxGetApp();
    if (app.is_closing() || app.plater() == nullptr || app.mainframe == nullptr)
        throw ToolError("The OrcaSlicer main window is not available");
    return *app.plater();
}

Model& model() { return plater().model(); }

GUI::Plater& editable_plater()
{
    GUI::Plater& p = plater();
    if (p.is_loading_project())
        throw ToolError("OrcaSlicer is still loading a project, try again in a moment");
    if (p.only_gcode_mode())
        throw ToolError("OrcaSlicer shows a G-code file only; open or create a project first");
    if (!p.get_ui_job_worker().is_idle())
        throw ToolError("OrcaSlicer is still running a job (arrange, orient, ...), try again in a moment");
    // A gizmo keeps its own copy of the edited object; close it as switching tools would.
    if (GUI::GLCanvas3D* canvas = p.get_view3D_canvas3D();
        canvas != nullptr && !canvas->get_gizmos_manager().check_gizmos_closed_except(GUI::GLGizmosManager::Undefined))
        canvas->get_gizmos_manager().reset_all_states();
    return p;
}

void refresh_after_model_change()
{
    GUI::Plater& p = plater();
    if (GUI::GLCanvas3D* canvas = p.get_view3D_canvas3D())
        canvas->get_selection().clear();
    for (ModelObject* object : p.model().objects)
        object->invalidate_bounding_box();
    // Rebuilds the list from the model and calls Plater::update(), which reloads the scene and
    // applies the model to the background processing. notify_partplate re-assigns every instance
    // to the plate it now lies on.
    if (GUI::ObjectList* list = GUI::wxGetApp().obj_list())
        list->reload_all_plates(true);
    else
        p.update();
    p.set_plater_dirty(true);
}

void take_snapshot(const std::string& what) { plater().take_snapshot("Claude: " + what); }

size_t object_index_of(const ModelObject* object)
{
    const ModelObjectPtrs& objects = model().objects;
    auto                   it      = std::find(objects.begin(), objects.end(), object);
    if (it == objects.end())
        throw ToolError("The object is no longer part of the project");
    return size_t(it - objects.begin());
}

int filament_count()
{
    const PresetBundle* bundle = GUI::wxGetApp().preset_bundle;
    return bundle == nullptr ? 1 : std::max<int>(1, int(bundle->filament_presets.size()));
}

int object_filament(const ModelObject& object)
{
    return object.config.has("extruder") ? std::max(1, object.config.extruder()) : 1;
}

int part_filament(const ModelVolume& volume) { return volume.config.has("extruder") ? volume.config.extruder() : 0; }

int object_plate(size_t object_index)
{
    const int plate = plater().get_partplate_list().find_instance_belongs(int(object_index), 0);
    return plate < 0 ? 0 : plate + 1;
}

std::string volume_type_name(ModelVolumeType type)
{
    switch (type) {
    case ModelVolumeType::MODEL_PART: return "part";
    case ModelVolumeType::PARAMETER_MODIFIER: return "modifier";
    case ModelVolumeType::NEGATIVE_VOLUME: return "negative";
    case ModelVolumeType::SUPPORT_ENFORCER: return "support_enforcer";
    case ModelVolumeType::SUPPORT_BLOCKER: return "support_blocker";
    default: return is_precise_seam(type) ? "seam" : "other";
    }
}

ModelVolumeType volume_type_from_name(const std::string& name)
{
    if (name == "part")
        return ModelVolumeType::MODEL_PART;
    if (name == "modifier")
        return ModelVolumeType::PARAMETER_MODIFIER;
    if (name == "negative")
        return ModelVolumeType::NEGATIVE_VOLUME;
    if (name == "support_enforcer")
        return ModelVolumeType::SUPPORT_ENFORCER;
    if (name == "support_blocker")
        return ModelVolumeType::SUPPORT_BLOCKER;
    throw ToolError("Unknown part type \"" + name + "\"; use part, modifier, negative, support_enforcer or support_blocker");
}

static std::vector<std::string> string_list(const json& selector, const char* key)
{
    std::vector<std::string> out;
    if (!has_arg(selector, key))
        return out;
    const json& v = selector[key];
    if (v.is_string())
        out.push_back(v.get<std::string>());
    else if (v.is_array())
        for (const json& item : v) {
            if (!item.is_string())
                throw ToolError(std::string("'") + key + "' must contain strings");
            out.push_back(item.get<std::string>());
        }
    else
        throw ToolError(std::string("'") + key + "' must be a string or an array of strings");
    return out;
}

static std::vector<long long> number_list(const json& selector, const char* key)
{
    std::vector<long long> out;
    if (!has_arg(selector, key))
        return out;
    const json& v = selector[key];
    if (v.is_number_integer())
        out.push_back(v.get<long long>());
    else if (v.is_array())
        for (const json& item : v) {
            if (!item.is_number_integer())
                throw ToolError(std::string("'") + key + "' must contain integers");
            out.push_back(item.get<long long>());
        }
    else
        throw ToolError(std::string("'") + key + "' must be an integer or an array of integers");
    return out;
}

static std::regex make_regex(const std::string& pattern)
{
    try {
        return std::regex(pattern, std::regex::ECMAScript | std::regex::icase);
    } catch (const std::regex_error& err) {
        throw ToolError("Invalid regular expression \"" + pattern + "\": " + err.what());
    }
}

std::vector<size_t> select_objects(const json& selector)
{
    if (!selector.is_object())
        throw ToolError("An object selector must be a JSON object, e.g. {\"ids\": [12]} or {\"name_pattern\": \"Bolt*\"}");

    const ModelObjectPtrs& objects = model().objects;

    const std::vector<long long>   ids      = number_list(selector, "ids");
    const std::vector<long long>   indices  = number_list(selector, "indices");
    const std::vector<std::string> names    = string_list(selector, "names");
    const std::string              pattern  = arg_string(selector, "name_pattern", std::string());
    const std::string              regex_s  = arg_string(selector, "name_regex", std::string());
    const int                      plate    = arg_int(selector, "plate", 0);
    const int                      filament = arg_int(selector, "filament", 0);
    const bool                     all      = arg_bool(selector, "all", false);

    if (!all && ids.empty() && indices.empty() && names.empty() && pattern.empty() && regex_s.empty() && plate == 0 && filament == 0)
        throw ToolError("The object selector is empty; give ids, indices, names, name_pattern, name_regex, plate, filament or all");

    for (long long index : indices)
        if (index < 0 || index >= (long long) objects.size())
            throw ToolError("Object index " + std::to_string(index) + " is out of range; the project has " +
                            std::to_string(objects.size()) + " objects");

    std::set<long long>   id_set(ids.begin(), ids.end());
    std::set<long long>   index_set(indices.begin(), indices.end());
    std::set<std::string> name_set(names.begin(), names.end());
    std::regex            re;
    if (!regex_s.empty())
        re = make_regex(regex_s);

    std::vector<size_t> result;
    for (size_t i = 0; i < objects.size(); ++i) {
        const ModelObject& object = *objects[i];
        if (!id_set.empty() && id_set.count((long long) object.id().id) == 0)
            continue;
        if (!index_set.empty() && index_set.count((long long) i) == 0)
            continue;
        if (!name_set.empty() && name_set.count(object.name) == 0)
            continue;
        if (!pattern.empty() && !glob_match(pattern, object.name))
            continue;
        if (!regex_s.empty() && !std::regex_search(object.name, re))
            continue;
        if (filament != 0 && object_filament(object) != filament)
            continue;
        if (plate != 0 && object_plate(i) != plate)
            continue;
        result.push_back(i);
    }
    if (result.empty())
        throw ToolError("No object matches the selector " + selector.dump());
    if (!id_set.empty() && result.size() < id_set.size() && index_set.empty() && name_set.empty() && pattern.empty() &&
        regex_s.empty() && plate == 0 && filament == 0) {
        std::set<long long> found;
        for (size_t i : result)
            found.insert((long long) objects[i]->id().id);
        std::string missing;
        for (long long id : id_set)
            if (found.count(id) == 0)
                missing += (missing.empty() ? "" : ", ") + std::to_string(id);
        throw ToolError("No object has the id(s) " + missing + "; list_objects shows the current ids");
    }
    return result;
}

size_t select_object(const json& selector)
{
    std::vector<size_t> found = select_objects(selector);
    if (found.size() != 1)
        throw ToolError("The selector must name exactly one object, but " + std::to_string(found.size()) + " match " + selector.dump());
    return found.front();
}

std::vector<PartRef> select_parts(const json& selector, bool default_all_types)
{
    if (!selector.is_object())
        throw ToolError("A part selector must be a JSON object, e.g. {\"objects\": {\"ids\": [12]}, \"part_indices\": [0]}");
    if (!has_arg(selector, "objects"))
        throw ToolError("A part selector needs 'objects', the object selector of the objects whose parts are meant");

    const std::vector<size_t>      object_indices = select_objects(selector["objects"]);
    const std::vector<long long>   ids            = number_list(selector, "part_ids");
    const std::vector<long long>   indices        = number_list(selector, "part_indices");
    const std::vector<std::string> names          = string_list(selector, "part_names");
    const std::string              pattern        = arg_string(selector, "part_pattern", std::string());
    std::vector<std::string>       type_names     = string_list(selector, "part_types");

    std::set<ModelVolumeType> types;
    for (const std::string& name : type_names)
        types.insert(volume_type_from_name(name));
    if (types.empty() && !default_all_types)
        types.insert(ModelVolumeType::MODEL_PART);

    std::set<long long>   id_set(ids.begin(), ids.end());
    std::set<long long>   index_set(indices.begin(), indices.end());
    std::set<std::string> name_set(names.begin(), names.end());

    std::vector<PartRef> result;
    const ModelObjectPtrs& objects = model().objects;
    for (size_t obj_idx : object_indices) {
        const ModelObject& object = *objects[obj_idx];
        for (size_t vol_idx = 0; vol_idx < object.volumes.size(); ++vol_idx) {
            const ModelVolume& volume = *object.volumes[vol_idx];
            if (!types.empty() && types.count(volume.type()) == 0)
                continue;
            if (!id_set.empty() && id_set.count((long long) volume.id().id) == 0)
                continue;
            if (!index_set.empty() && index_set.count((long long) vol_idx) == 0)
                continue;
            if (!name_set.empty() && name_set.count(volume.name) == 0)
                continue;
            if (!pattern.empty() && !glob_match(pattern, volume.name))
                continue;
            result.push_back({obj_idx, vol_idx});
        }
    }
    if (result.empty())
        throw ToolError("No part matches the selector " + selector.dump());
    return result;
}

static json vec3(const Vec3d& v)
{
    auto r = [](double x) { return std::round(x * 1000.) / 1000.; };
    return json::array({r(v.x()), r(v.y()), r(v.z())});
}

json object_world_box(const ModelObject& object)
{
    if (object.instances.empty())
        return json(nullptr);
    const BoundingBoxf3 box = object.instance_bounding_box(0);
    return json{{"min", vec3(box.min)}, {"max", vec3(box.max)}, {"size", vec3(box.size())}};
}

json part_summary(const ModelObject& object, size_t volume_index)
{
    const ModelVolume& volume = *object.volumes[volume_index];
    json               part   = json{{"id", volume.id().id},
                                     {"index", volume_index},
                                     {"name", volume.name},
                                     {"type", volume_type_name(volume.type())},
                                     {"filament", part_filament(volume)}};
    std::vector<std::string> keys = volume.config.keys();
    keys.erase(std::remove(keys.begin(), keys.end(), "extruder"), keys.end());
    if (!keys.empty())
        part["settings"] = keys;
    std::vector<std::string> paint;
    if (!volume.mmu_segmentation_facets.empty())
        paint.emplace_back("color");
    if (!volume.supported_facets.empty())
        paint.emplace_back("support");
    if (!volume.seam_facets.empty())
        paint.emplace_back("seam");
    if (!volume.fuzzy_skin_facets.empty())
        paint.emplace_back("fuzzy_skin");
    if (!paint.empty())
        part["paint"] = paint;
    return part;
}

json object_summary(size_t object_index, bool with_parts)
{
    const ModelObject& object = *model().objects[object_index];
    json               out    = json{{"id", object.id().id},
                                     {"index", object_index},
                                     {"name", object.name},
                                     {"plate", object_plate(object_index)},
                                     {"filament", object_filament(object)},
                                     {"parts", object.volumes.size()},
                                     {"instances", object.instances.size()}};
    if (!object.instances.empty()) {
        const BoundingBoxf3 box = object.instance_bounding_box(0);
        out["size"]             = vec3(box.size());
        out["center"]           = vec3(box.center());
        out["printable"]        = object.instances.front()->printable;
    }
    std::vector<std::string> keys = object.config.keys();
    keys.erase(std::remove(keys.begin(), keys.end(), "extruder"), keys.end());
    if (!keys.empty())
        out["settings"] = keys;
    if (!object.layer_config_ranges.empty())
        out["height_ranges"] = object.layer_config_ranges.size();
    if (with_parts) {
        json parts = json::array();
        for (size_t i = 0; i < object.volumes.size(); ++i)
            parts.push_back(part_summary(object, i));
        out["part_list"] = parts;
    }
    return out;
}

bool is_local_setting(const std::string& key, LocalScope scope)
{
    static const std::set<std::string> region_keys = [] {
        const std::vector<std::string> keys = PrintRegionConfig().keys();
        return std::set<std::string>(keys.begin(), keys.end());
    }();
    static const std::set<std::string> object_keys = [] {
        const std::vector<std::string> keys = PrintObjectConfig().keys();
        return std::set<std::string>(keys.begin(), keys.end());
    }();
    if (key == "extruder")
        return false;
    switch (scope) {
    case LocalScope::Object: return region_keys.count(key) > 0 || object_keys.count(key) > 0;
    case LocalScope::Part: return region_keys.count(key) > 0;
    case LocalScope::HeightRange: return region_keys.count(key) > 0 || key == "layer_height";
    }
    return false;
}

static const char* local_scope_name(LocalScope scope)
{
    switch (scope) {
    case LocalScope::Object: return "an object";
    case LocalScope::Part: return "a part";
    case LocalScope::HeightRange: return "a height range";
    }
    return "";
}

static void check_limits(const ConfigOptionDef& def, const ConfigOption& opt)
{
    std::vector<double> values;
    switch (def.type) {
    case coFloat:
    case coPercent: values.push_back(opt.getFloat()); break;
    case coInt: values.push_back(opt.getInt()); break;
    case coFloats:
    case coPercents:
        for (double v : static_cast<const ConfigOptionFloats&>(opt).values)
            values.push_back(v);
        break;
    case coInts:
        for (int v : static_cast<const ConfigOptionInts&>(opt).values)
            values.push_back(v);
        break;
    default: return;
    }
    for (double v : values)
        if (v < def.min || v > def.max)
            throw ToolError("Value " + opt.serialize() + " of '" + def.opt_key + "' is outside the allowed range " +
                            std::to_string(def.min) + " .. " + std::to_string(def.max));
}

std::vector<std::string> apply_local_settings(ModelConfig& config, const json& settings, LocalScope scope)
{
    if (!settings.is_object())
        throw ToolError("'settings' must be an object of {key: value}");
    DynamicPrintConfig        values;
    std::vector<std::string>  removed;
    ConfigSubstitutionContext ctx(ForwardCompatibilitySubstitutionRule::Disable);
    for (auto it = settings.begin(); it != settings.end(); ++it) {
        const std::string& key = it.key();
        if (key == "extruder")
            throw ToolError("Set the filament with assign_filaments, not through 'extruder'");
        if (!is_local_setting(key, scope))
            throw ToolError("'" + key + "' cannot be set on " + local_scope_name(scope) +
                            (print_config_def.get(key) == nullptr ? " (unknown setting; describe_settings lists them)" :
                                                                    " (it is a process, filament or printer setting only)"));
        if (it.value().is_null()) {
            removed.push_back(key);
            continue;
        }
        const std::string text = json_to_config_string(it.value());
        try {
            if (!values.set_deserialize_nothrow(key, text, ctx))
                throw ToolError("Invalid value \"" + text + "\" for '" + key + "'");
        } catch (const ToolError&) {
            throw;
        } catch (const std::exception& err) {
            throw ToolError("Invalid value \"" + text + "\" for '" + key + "': " + err.what());
        }
        if (const ConfigOptionDef* def = print_config_def.get(key); def != nullptr && values.option(key) != nullptr)
            check_limits(*def, *values.option(key));
    }
    std::vector<std::string> changed = values.keys();
    config.apply(values);
    for (const std::string& key : removed)
        config.erase(key);
    changed.insert(changed.end(), removed.begin(), removed.end());
    return changed;
}

json config_values(const ConfigBase& config, bool skip_extruder)
{
    json out = json::object();
    for (const std::string& key : config.keys())
        if (!(skip_extruder && key == "extruder"))
            out[key] = option_value_string(config, key);
    return out;
}

std::string option_value_string(const ConfigBase& config, const std::string& key)
{
    const ConfigOption* opt = config.option(key);
    return opt == nullptr ? std::string() : opt->serialize();
}

}} // namespace Slic3r::Control
