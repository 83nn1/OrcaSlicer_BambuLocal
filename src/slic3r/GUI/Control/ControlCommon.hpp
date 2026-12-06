#pragma once

// GUI-side helpers shared by the control tools: finding objects and parts from a selector,
// refreshing the GUI after a model change, and describing model items as JSON. Everything here
// must be called on the GUI thread.

#include <cstddef>
#include <string>
#include <vector>

#include "ControlProtocol.hpp"

namespace Slic3r {

class ConfigBase;
class Model;
class ModelConfig;
class ModelObject;
class ModelVolume;
enum class ModelVolumeType : int;

namespace GUI {
class Plater;
}

namespace Control {

// The plater, ready for a command that changes the project. Throws ToolError when the window is
// not available, a project is loading, only a G-code file is shown, or a job (arrange, orient)
// is still running. Closes an open gizmo first, as switching tools in the window does.
GUI::Plater& editable_plater();
// The plater for a read-only command.
GUI::Plater& plater();
Model&       model();

// Rebuilds the object list from the model, re-assigns objects to plates by position and refreshes
// the 3D scene and the background processing. Called once after a batch of model changes.
void refresh_after_model_change();

// One model part (or modifier, ...) of an object.
struct PartRef
{
    size_t object_index;
    size_t volume_index;
};

// Resolves an object selector to object indices (sorted, unique). Selector fields, all of which
// must match: ids, indices, names, name_pattern (wildcards), name_regex, plate (1-based),
// filament (1-based), all. Throws ToolError for an empty selector or when nothing matches.
std::vector<size_t> select_objects(const json& selector);
// A selector that must name exactly one object.
size_t select_object(const json& selector);

// Resolves a part selector: {"objects": <object selector>, "part_ids", "part_indices",
// "part_names", "part_pattern", "part_types"}. Without part_types only model parts match unless
// default_all_types is set.
std::vector<PartRef> select_parts(const json& selector, bool default_all_types = false);

// Names used for ModelVolumeType in the API: part, modifier, negative, support_enforcer,
// support_blocker, seam (precise seam modifiers), other.
std::string     volume_type_name(ModelVolumeType type);
ModelVolumeType volume_type_from_name(const std::string& name);

// 1-based filament of an object (1 when unset) and of a part (0 = same as the object).
int object_filament(const ModelObject& object);
int part_filament(const ModelVolume& volume);
// Number of filament slots of the project.
int filament_count();

// 1-based plate the object's first instance belongs to, 0 when it lies off all plates.
int object_plate(size_t object_index);

json object_summary(size_t object_index, bool with_parts);
json part_summary(const ModelObject& object, size_t volume_index);

// Bounding box of the object's first instance in world coordinates, as {min:[...], max:[...], size:[...]}.
json object_world_box(const ModelObject& object);

// Config value as its serialized string.
std::string option_value_string(const ConfigBase& config, const std::string& key);

// Settings that can be set on one object, part or height range, as in the object list.
enum class LocalScope { Object, Part, HeightRange };
bool is_local_setting(const std::string& key, LocalScope scope);
// Applies {key: value, ...} to an object, part or height range config. A null value removes the
// key, so the object falls back to the process preset. The filament ("extruder") is not set here.
// Validates every key and value first and throws ToolError without changing anything when one is
// wrong. Returns the keys that were set or removed.
std::vector<std::string> apply_local_settings(ModelConfig& config, const json& settings, LocalScope scope);
// The config as {key: value string}.
json config_values(const ConfigBase& config, bool skip_extruder = true);

// Index of the object in the model, or throws ToolError.
size_t object_index_of(const ModelObject* object);

// Takes an undo snapshot named "Claude: <what>".
void take_snapshot(const std::string& what);

}} // namespace Slic3r::Control
