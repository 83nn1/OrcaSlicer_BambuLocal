// Control tools for objects, parts, height ranges and plates.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <exception>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <boost/filesystem.hpp>
#include <boost/filesystem/operations.hpp>
#include <Eigen/Geometry>

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/Format/ProjectStrategy.hpp"
#include "libslic3r/Format/STL.hpp"
#include "libslic3r/Geometry.hpp"
#include "libslic3r/libslic3r.h"
#include "libslic3r/Model.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/Jobs/Job.hpp"
#include "slic3r/GUI/Jobs/Worker.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Selection.hpp"

#include "ControlCommon.hpp"
#include "ControlProtocol.hpp"
#include "ControlTools.hpp"

namespace Slic3r { namespace Control {

namespace {

constexpr double DEG = PI / 180.;

json round3(const Vec3d& v)
{
    auto r = [](double x) { return std::round(x * 1000.) / 1000.; };
    return json::array({r(v.x()), r(v.y()), r(v.z())});
}

void check_filament(int filament, bool allow_zero)
{
    const int count = filament_count();
    if (filament < (allow_zero ? 0 : 1) || filament > count)
        throw ToolError("Filament " + std::to_string(filament) + " does not exist; the project has " + std::to_string(count) +
                        " filament slots (1.." + std::to_string(count) + ")" + (allow_zero ? ", 0 means the object's filament" : "") +
                        ". Add slots with edit_filament_slots first.");
}

// Applies a world-space transformation to every instance of the object, about the instance's
// bounding box center.
void transform_instances_about_center(ModelObject& object, const Transform3d& world)
{
    for (size_t i = 0; i < object.instances.size(); ++i) {
        ModelInstance* inst   = object.instances[i];
        const Vec3d    center = object.instance_bounding_box(i).center();
        const Transform3d m   = Geometry::translation_transform(center) * world * Geometry::translation_transform(-center) * inst->get_matrix();
        inst->set_transformation(Geometry::Transformation(m));
    }
    object.invalidate_bounding_box();
}

Transform3d rotation_xyz_deg(const Vec3d& deg)
{
    Transform3d r = Transform3d::Identity();
    r.linear()    = (Eigen::AngleAxisd(deg.z() * DEG, Vec3d::UnitZ()) * Eigen::AngleAxisd(deg.y() * DEG, Vec3d::UnitY()) *
                  Eigen::AngleAxisd(deg.x() * DEG, Vec3d::UnitX()))
                     .toRotationMatrix();
    return r;
}

// Rotation that turns the world direction `down` to -Z.
Transform3d rotation_to_bottom(Vec3d down)
{
    if (down.norm() < 1e-9)
        throw ToolError("'normal' must not be a zero vector");
    down.normalize();
    Transform3d r = Transform3d::Identity();
    r.linear()    = Eigen::Quaterniond::FromTwoVectors(down, -Vec3d::UnitZ()).toRotationMatrix();
    return r;
}

// Outward normal (world orientation, without the offset) of the largest flat face of the
// instance's convex hull.
Vec3d largest_face_normal(const ModelObject& object, size_t instance_idx)
{
    TriangleMesh parts;
    const Transform3d inst = object.instances[instance_idx]->get_transformation().get_matrix_no_offset();
    for (const ModelVolume* volume : object.volumes) {
        if (!volume->is_model_part())
            continue;
        TriangleMesh hull = volume->get_convex_hull();
        hull.transform(inst * volume->get_matrix());
        parts.merge(hull);
    }
    if (parts.empty())
        throw ToolError("Object \"" + object.name + "\" has no printable part");
    const TriangleMesh hull = parts.convex_hull_3d();

    std::vector<std::pair<Vec3d, double>> faces; // normal, area
    for (const stl_triangle_vertex_indices& tri : hull.its.indices) {
        const Vec3d a = hull.its.vertices[tri[0]].cast<double>();
        const Vec3d b = hull.its.vertices[tri[1]].cast<double>();
        const Vec3d c = hull.its.vertices[tri[2]].cast<double>();
        Vec3d       n = (b - a).cross(c - a);
        const double area = 0.5 * n.norm();
        if (area < 1e-9)
            continue;
        n.normalize();
        auto it = std::find_if(faces.begin(), faces.end(), [&n](const auto& f) { return f.first.dot(n) > 0.9999; });
        if (it == faces.end())
            faces.emplace_back(n, area);
        else
            it->second += area;
    }
    if (faces.empty())
        throw ToolError("Object \"" + object.name + "\" has no flat face");
    return std::max_element(faces.begin(), faces.end(), [](const auto& l, const auto& r) { return l.second < r.second; })->first;
}

std::vector<size_t> objects_arg(const json& args, const char* key = "objects")
{
    if (!has_arg(args, key))
        throw ToolError(std::string("'") + key + "' (an object selector) is required");
    return select_objects(args[key]);
}

std::string expand_name(const std::string& pattern, const std::string& old_name, size_t n)
{
    std::string out;
    for (size_t i = 0; i < pattern.size(); ++i) {
        if (pattern.compare(i, 3, "{n}") == 0) {
            out += std::to_string(n);
            i += 2;
        } else if (pattern.compare(i, 6, "{name}") == 0) {
            out += old_name;
            i += 5;
        } else
            out += pattern[i];
    }
    return out;
}

void select_in_canvas(const std::vector<size_t>& objects)
{
    GUI::GLCanvas3D* canvas = plater().get_view3D_canvas3D();
    if (canvas == nullptr)
        return;
    GUI::Selection& selection = canvas->get_selection();
    selection.clear();
    for (size_t idx : objects)
        selection.add_object((unsigned int) idx, false);
    if (GUI::ObjectList* list = GUI::wxGetApp().obj_list())
        list->update_selections();
    canvas->set_as_dirty();
}

// --- plates ---------------------------------------------------------------------------------

std::string bed_type_name(BedType type)
{
    if (type == btDefault)
        return "default";
    for (const auto& [name, value] : ConfigOptionEnum<BedType>::get_enum_values())
        if (value == int(type))
            return name;
    return "unknown";
}

std::string print_sequence_name(PrintSequence seq)
{
    if (seq == PrintSequence::ByDefault)
        return "default";
    return seq == PrintSequence::ByObject ? "by object" : "by layer";
}

GUI::PartPlate& plate_arg(const json& args, const char* key = "plate")
{
    GUI::PartPlateList& plates = plater().get_partplate_list();
    const int           plate  = arg_int(args, key);
    if (plate < 1 || plate > plates.get_plate_count())
        throw ToolError("Plate " + std::to_string(plate) + " does not exist; the project has " + std::to_string(plates.get_plate_count()) +
                        " plates (numbered from 1)");
    return *plates.get_plate(plate - 1);
}

json plate_summary(int index)
{
    GUI::PartPlateList& plates = plater().get_partplate_list();
    GUI::PartPlate&     plate  = *plates.get_plate(index);
    const BoundingBoxf3 box    = plate.get_build_volume();
    const Vec3d         origin = plate.get_origin();
    json out = json{{"plate", index + 1},
                    {"name", plate.get_plate_name()},
                    {"current", index == plates.get_curr_plate_index()},
                    {"objects", plate.get_objects_on_this_plate().size()},
                    {"origin", json::array({origin.x(), origin.y()})},
                    {"size", json::array({box.size().x(), box.size().y()})},
                    {"bed_type", bed_type_name(plate.get_bed_type())},
                    {"print_sequence", print_sequence_name(plate.get_print_seq())},
                    {"spiral_vase", plate.get_spiral_vase_mode()},
                    {"sliced", plate.is_slice_result_valid()},
                    {"locked", plate.is_locked()}};
    return out;
}

// --- tools ----------------------------------------------------------------------------------

ToolResult list_objects(const json& args, ToolContext&)
{
    const ModelObjectPtrs& objects = model().objects;
    std::vector<size_t>    indices;
    if (has_arg(args, "objects"))
        indices = select_objects(args["objects"]);
    else
        for (size_t i = 0; i < objects.size(); ++i)
            indices.push_back(i);
    const int  offset     = std::max(0, arg_int(args, "offset", 0));
    const int  limit      = std::clamp(arg_int(args, "limit", 200), 1, 2000);
    const bool with_parts = arg_bool(args, "with_parts", false);

    json list = json::array();
    for (size_t i = size_t(offset); i < indices.size() && list.size() < size_t(limit); ++i)
        list.push_back(object_summary(indices[i], with_parts));
    ToolResult r;
    r.data = json{{"total_objects_in_project", objects.size()}, {"matching", indices.size()}, {"offset", offset}, {"returned", list.size()},
                  {"objects", list}};
    if (size_t(offset) + list.size() < indices.size())
        r.data["next_offset"] = offset + list.size();
    return r;
}

ToolResult get_object_details(const json& args, ToolContext&)
{
    const size_t       idx    = select_object(args.value("object", json()));
    const ModelObject& object = *model().objects[idx];
    json               out    = object_summary(idx, true);
    out["settings"]           = config_values(object.config.get());
    out["box"]                = object_world_box(object);

    double volume_mm3 = 0.;
    for (const ModelVolume* v : object.volumes)
        if (v->is_model_part())
            volume_mm3 += std::abs(its_volume(v->mesh().its) * v->get_matrix().linear().determinant());
    if (!object.instances.empty())
        volume_mm3 *= std::abs(object.instances.front()->get_matrix().linear().determinant());
    out["volume_mm3"] = std::round(volume_mm3 * 10.) / 10.;

    json instances = json::array();
    for (const ModelInstance* inst : object.instances) {
        const Geometry::Transformation& t = inst->get_transformation();
        instances.push_back(json{{"offset", round3(t.get_offset())},
                                 {"rotation_deg", round3(t.get_rotation() / DEG)},
                                 {"scale", round3(t.get_scaling_factor())},
                                 {"printable", inst->printable}});
    }
    out["instance_list"] = instances;

    json parts = json::array();
    for (size_t i = 0; i < object.volumes.size(); ++i) {
        json part           = part_summary(object, i);
        part["settings"]    = config_values(object.volumes[i]->config.get());
        const BoundingBoxf3 box = object.instances.empty() ? object.volumes[i]->mesh().bounding_box() :
                                                             object.volumes[i]->mesh().transformed_bounding_box(
                                                                 object.instances.front()->get_matrix() * object.volumes[i]->get_matrix());
        part["box"] = json{{"min", round3(box.min)}, {"max", round3(box.max)}, {"size", round3(box.size())}};
        part["triangles"] = object.volumes[i]->mesh().its.indices.size();
        parts.push_back(part);
    }
    out["part_list"] = parts;

    json ranges = json::array();
    for (const auto& [range, config] : object.layer_config_ranges)
        ranges.push_back(json{{"z_from", range.first}, {"z_to", range.second}, {"settings", config_values(config.get(), false)}});
    out["height_ranges"] = ranges;

    ToolResult r;
    r.data = out;
    return r;
}

ToolResult assign_filaments(const json& args, ToolContext&)
{
    GUI::Plater& p = editable_plater();
    if (!has_arg(args, "assignments") || !args["assignments"].is_array() || args["assignments"].empty())
        throw ToolError("'assignments' must be a non-empty array of {objects|parts, filament}");

    struct Change
    {
        std::vector<size_t>  objects;
        std::vector<PartRef> parts;
        int                  filament;
    };
    std::vector<Change> changes;
    for (const json& a : args["assignments"]) {
        Change c;
        const bool has_objects = has_arg(a, "objects");
        const bool has_parts   = has_arg(a, "parts");
        if (has_objects == has_parts)
            throw ToolError("Each assignment needs either 'objects' or 'parts': " + a.dump());
        c.filament = arg_int(a, "filament");
        check_filament(c.filament, has_parts);
        if (has_objects)
            c.objects = select_objects(a["objects"]);
        else
            c.parts = select_parts(a["parts"]);
        changes.push_back(std::move(c));
    }

    take_snapshot("Change filaments");
    Model&      m = model();
    size_t      object_count = 0, part_count = 0;
    for (const Change& c : changes) {
        for (size_t idx : c.objects) {
            ModelObject& object = *m.objects[idx];
            object.config.set("extruder", c.filament);
            // As in the object list: parts follow the object's filament again.
            for (ModelVolume* v : object.volumes)
                if (v->type() == ModelVolumeType::MODEL_PART && v->config.has("extruder"))
                    v->config.erase("extruder");
            ++object_count;
        }
        for (const PartRef& ref : c.parts) {
            ModelVolume& v = *m.objects[ref.object_index]->volumes[ref.volume_index];
            if (v.type() != ModelVolumeType::MODEL_PART && v.type() != ModelVolumeType::PARAMETER_MODIFIER)
                throw ToolError("Only parts and modifiers have a filament; \"" + v.name + "\" is a " + volume_type_name(v.type()));
            v.config.set("extruder", c.filament);
            ++part_count;
        }
    }
    refresh_after_model_change();
    (void) p;
    ToolResult r;
    r.data = json{{"objects_changed", object_count}, {"parts_changed", part_count}};
    return r;
}

ToolResult rename(const json& args, ToolContext&)
{
    editable_plater();
    const std::string pattern = arg_string(args, "name");
    if (pattern.empty())
        throw ToolError("'name' must not be empty");
    Model& m = model();
    json   renamed = json::array();
    if (has_arg(args, "parts")) {
        const std::vector<PartRef> parts = select_parts(args["parts"], true);
        take_snapshot("Rename parts");
        size_t n = 0;
        for (const PartRef& ref : parts) {
            ModelVolume& v = *m.objects[ref.object_index]->volumes[ref.volume_index];
            v.name         = expand_name(pattern, v.name, ++n);
            renamed.push_back(json{{"part_id", v.id().id}, {"name", v.name}});
        }
    } else {
        const std::vector<size_t> objects = objects_arg(args);
        take_snapshot("Rename objects");
        size_t n = 0;
        for (size_t idx : objects) {
            ModelObject& o = *m.objects[idx];
            o.name         = expand_name(pattern, o.name, ++n);
            renamed.push_back(json{{"id", o.id().id}, {"name", o.name}});
        }
    }
    refresh_after_model_change();
    ToolResult r;
    r.data = json{{"renamed", renamed.size()}, {"items", renamed.size() > 50 ? json("(more than 50, not listed)") : renamed}};
    return r;
}

ToolResult delete_objects(const json& args, ToolContext&)
{
    GUI::Plater&        p       = editable_plater();
    std::vector<size_t> objects = objects_arg(args);
    take_snapshot(objects.size() == 1 ? "Delete object" : "Delete objects");
    if (GUI::GLCanvas3D* canvas = p.get_view3D_canvas3D())
        canvas->get_selection().clear();
    std::sort(objects.rbegin(), objects.rend());
    for (size_t idx : objects) {
        if (p.model().objects[idx]->is_cut())
            GUI::wxGetApp().obj_list()->invalidate_cut_info_for_object(int(idx));
        p.model().delete_object(idx);
        p.get_partplate_list().notify_instance_removed(int(idx), -1);
    }
    refresh_after_model_change();
    ToolResult r;
    r.data = json{{"deleted", objects.size()}, {"remaining", p.model().objects.size()}};
    return r;
}

ToolResult remove_parts(const json& args, ToolContext&)
{
    editable_plater();
    if (!has_arg(args, "parts"))
        throw ToolError("'parts' (a part selector) is required");
    std::vector<PartRef> parts = select_parts(args["parts"], true);
    Model&               m     = model();
    // An object must keep at least one model part.
    std::map<size_t, int> removed_model_parts;
    for (const PartRef& ref : parts)
        if (m.objects[ref.object_index]->volumes[ref.volume_index]->is_model_part())
            ++removed_model_parts[ref.object_index];
    for (const auto& [obj_idx, count] : removed_model_parts) {
        const ModelObject& o = *m.objects[obj_idx];
        const int total = int(std::count_if(o.volumes.begin(), o.volumes.end(), [](const ModelVolume* v) { return v->is_model_part(); }));
        if (count >= total)
            throw ToolError("This would remove every part of \"" + o.name + "\"; delete the object with delete_objects instead");
    }
    take_snapshot("Remove parts");
    if (GUI::GLCanvas3D* canvas = plater().get_view3D_canvas3D())
        canvas->get_selection().clear();
    std::sort(parts.begin(), parts.end(), [](const PartRef& l, const PartRef& r) {
        return l.object_index != r.object_index ? l.object_index < r.object_index : l.volume_index > r.volume_index;
    });
    for (const PartRef& ref : parts)
        m.objects[ref.object_index]->delete_volume(ref.volume_index);
    std::set<size_t> touched;
    for (const PartRef& ref : parts)
        touched.insert(ref.object_index);
    for (size_t idx : touched)
        m.objects[idx]->ensure_on_bed();
    refresh_after_model_change();
    ToolResult r;
    r.data = json{{"removed", parts.size()}};
    return r;
}

ToolResult transform_objects(const json& args, ToolContext&)
{
    editable_plater();
    const std::vector<size_t> objects = objects_arg(args);
    const bool drop  = arg_bool(args, "drop_to_bed", true);
    const bool has_center = has_arg(args, "center"), has_move = has_arg(args, "move"), has_rotate = has_arg(args, "rotate"),
               has_scale = has_arg(args, "scale"), has_size = has_arg(args, "size");
    if (!has_center && !has_move && !has_rotate && !has_scale && !has_size)
        throw ToolError("Give at least one of move, center, rotate, scale or size");
    if (has_scale && has_size)
        throw ToolError("Give either 'scale' or 'size', not both");
    if (has_center && objects.size() > 1)
        throw ToolError("'center' places one object; use 'move' or arrange for several");

    take_snapshot("Transform objects");
    Model& m = model();
    for (size_t idx : objects) {
        ModelObject& object = *m.objects[idx];
        if (object.instances.empty())
            continue;
        if (has_scale || has_size) {
            Vec3d factor = Vec3d::Ones();
            if (has_scale) {
                const json& s = args["scale"];
                if (s.is_number())
                    factor = Vec3d::Constant(s.get<double>());
                else {
                    const std::vector<double> v = arg_doubles(args, "scale", 3);
                    factor                      = Vec3d(v[0], v[1], v[2]);
                }
            } else {
                const json& s = args["size"];
                if (!s.is_array() || s.size() != 3)
                    throw ToolError("'size' must be [x, y, z] in mm; use null for an axis that should scale along");
                const Vec3d current = object.instance_bounding_box(0).size();
                double      uniform = 0.;
                for (int a = 0; a < 3; ++a)
                    if (!s[a].is_null()) {
                        if (!s[a].is_number() || s[a].get<double>() <= 0.)
                            throw ToolError("'size' entries must be positive numbers or null");
                        factor[a] = s[a].get<double>() / current[a];
                        if (uniform == 0.)
                            uniform = factor[a];
                    }
                if (uniform == 0.)
                    throw ToolError("'size' needs at least one number");
                for (int a = 0; a < 3; ++a)
                    if (s[a].is_null())
                        factor[a] = uniform;
            }
            if ((factor.array() <= 0.).any())
                throw ToolError("Scale factors must be positive");
            transform_instances_about_center(object, Geometry::scale_transform(factor));
        }
        if (has_rotate) {
            const std::vector<double> v = arg_doubles(args, "rotate", 3);
            transform_instances_about_center(object, rotation_xyz_deg(Vec3d(v[0], v[1], v[2])));
        }
        Vec3d delta = Vec3d::Zero();
        if (has_move) {
            const std::vector<double> v = arg_doubles(args, "move", 3);
            delta += Vec3d(v[0], v[1], v[2]);
        }
        if (has_center) {
            const json& c = args["center"];
            if (!c.is_array() || c.size() < 2 || !c[0].is_number() || !c[1].is_number())
                throw ToolError("'center' must be [x, y] in world mm");
            const Vec3d now = object.instance_bounding_box(0).center();
            delta.x() += c[0].get<double>() - now.x();
            delta.y() += c[1].get<double>() - now.y();
        }
        if (delta != Vec3d::Zero())
            for (ModelInstance* inst : object.instances)
                inst->set_offset(inst->get_offset() + delta);
        object.invalidate_bounding_box();
        if (drop)
            object.ensure_on_bed();
    }
    refresh_after_model_change();
    json result = json::array();
    for (size_t idx : objects)
        if (result.size() < 50)
            result.push_back(json{{"id", m.objects[idx]->id().id}, {"box", object_world_box(*m.objects[idx])}});
    ToolResult r;
    r.data = json{{"transformed", objects.size()}, {"objects", result}};
    return r;
}

ToolResult lay_flat(const json& args, ToolContext&)
{
    editable_plater();
    const std::vector<size_t> objects = objects_arg(args);
    std::optional<Vec3d>      normal;
    if (has_arg(args, "normal")) {
        const std::vector<double> v = arg_doubles(args, "normal", 3);
        normal                      = Vec3d(v[0], v[1], v[2]);
    }
    take_snapshot("Lay on face");
    Model& m = model();
    for (size_t idx : objects) {
        ModelObject& object = *m.objects[idx];
        for (size_t i = 0; i < object.instances.size(); ++i) {
            const Vec3d       down   = normal ? *normal : largest_face_normal(object, i);
            const Vec3d       center = object.instance_bounding_box(i).center();
            ModelInstance*    inst   = object.instances[i];
            const Transform3d mat    = Geometry::translation_transform(center) * rotation_to_bottom(down) *
                                    Geometry::translation_transform(-center) * inst->get_matrix();
            inst->set_transformation(Geometry::Transformation(mat));
            object.invalidate_bounding_box();
        }
        object.ensure_on_bed();
    }
    refresh_after_model_change();
    ToolResult r;
    r.data = json{{"laid_flat", objects.size()}};
    return r;
}

ToolResult run_job_on(const json& args, ToolContext& ctx, bool arrange)
{
    ctx.gui([&]() {
        GUI::Plater& p = editable_plater();
        if (arrange && has_arg(args, "plate")) {
            GUI::PartPlate& plate = plate_arg(args);
            p.select_plate(plate.get_index());
            p.set_prepare_state(GUI::Job::PREPARE_STATE_MENU);
        } else {
            std::vector<size_t> objects;
            if (has_arg(args, "objects"))
                objects = select_objects(args["objects"]);
            else if (!arrange)
                for (size_t i = 0; i < p.model().objects.size(); ++i)
                    objects.push_back(i);
            if (p.model().objects.empty())
                throw ToolError("The project has no objects");
            select_in_canvas(objects);
            p.set_prepare_state(GUI::Job::PREPARE_STATE_DEFAULT);
        }
        if (arrange)
            p.arrange();
        else
            p.orient();
    });
    wait_for_plater_jobs(ctx);
    ToolResult r;
    ctx.gui([&]() {
        GUI::Plater& p = plater();
        p.set_prepare_state(GUI::Job::PREPARE_STATE_DEFAULT);
        refresh_after_model_change();
        json plates = json::array();
        for (int i = 0; i < p.get_partplate_list().get_plate_count(); ++i)
            plates.push_back(json{{"plate", i + 1}, {"objects", p.get_partplate_list().get_plate(i)->get_objects_on_this_plate().size()}});
        int off_plate = 0;
        for (size_t i = 0; i < p.model().objects.size(); ++i)
            if (object_plate(i) == 0)
                ++off_plate;
        r.data = json{{"done", true}, {"plates", plates}, {"objects_off_plates", off_plate}};
    });
    return r;
}

TriangleMesh primitive_mesh(const std::string& shape, const Vec3d& size)
{
    if ((size.array() <= 0.).any())
        throw ToolError("'size' must be positive in every axis");
    indexed_triangle_set its;
    if (shape == "box")
        its = its_make_cube(size.x(), size.y(), size.z());
    else if (shape == "cylinder")
        its = its_make_cylinder(0.5 * size.x(), size.z(), 2. * PI / 90.);
    else if (shape == "cone")
        its = its_make_cone(0.5 * size.x(), size.z(), 2. * PI / 90.);
    else if (shape == "sphere")
        its = its_make_sphere(0.5 * size.x(), 2. * PI / 90.);
    else
        throw ToolError("Unknown shape \"" + shape + "\"; use box, cylinder, cone, sphere or file");
    TriangleMesh mesh(std::move(its));
    if (shape == "cylinder" || shape == "cone" || shape == "sphere") {
        // Scale to an ellipse when x and y differ.
        mesh.scale(Vec3f(1.f, float(size.y() / size.x()), shape == "sphere" ? float(size.z() / size.x()) : 1.f));
    }
    mesh.translate(-mesh.bounding_box().center().cast<float>());
    return mesh;
}

ToolResult add_part(const json& args, ToolContext&)
{
    editable_plater();
    const size_t     obj_idx = select_object(args.value("object", json()));
    ModelObject&     object  = *model().objects[obj_idx];
    const ModelVolumeType type = volume_type_from_name(arg_string(args, "type", std::string("modifier")));
    const std::string shape    = arg_string(args, "shape", std::string("box"));
    if (object.instances.empty())
        throw ToolError("The object has no instance");

    TriangleMesh mesh;
    std::string  default_name;
    if (shape == "file") {
        const std::string path = arg_string(args, "path");
        if (!boost::filesystem::exists(path))
            throw ToolError("File not found: " + path);
        Model loaded;
        try {
            loaded = Model::read_from_file(path, nullptr, nullptr, LoadStrategy::LoadModel);
        } catch (const std::exception& err) {
            throw ToolError("Cannot read " + path + ": " + err.what());
        }
        for (const ModelObject* o : loaded.objects)
            mesh.merge(o->mesh());
        if (mesh.empty())
            throw ToolError("The file holds no mesh: " + path);
        mesh.translate(-mesh.bounding_box().center().cast<float>());
        default_name = boost::filesystem::path(path).stem().string();
    } else {
        Vec3d size(10., 10., 10.);
        if (has_arg(args, "size")) {
            const std::vector<double> v = arg_doubles(args, "size", 3);
            size                        = Vec3d(v[0], v[1], v[2]);
        }
        mesh         = primitive_mesh(shape, size);
        default_name = shape;
    }

    const BoundingBoxf3 box    = object.instance_bounding_box(0);
    Vec3d               center = box.center();
    if (has_arg(args, "position")) {
        const std::vector<double> v = arg_doubles(args, "position", 3);
        center                      = Vec3d(v[0], v[1], v[2]);
    }
    Transform3d rotation = Transform3d::Identity();
    if (has_arg(args, "rotate")) {
        const std::vector<double> v = arg_doubles(args, "rotate", 3);
        rotation                    = rotation_xyz_deg(Vec3d(v[0], v[1], v[2]));
    }
    int filament = arg_int(args, "filament", 0);
    check_filament(filament, true);
    std::optional<json> settings;
    if (has_arg(args, "settings")) {
        if (type != ModelVolumeType::PARAMETER_MODIFIER && type != ModelVolumeType::MODEL_PART)
            throw ToolError("Only parts and modifiers take settings");
        settings = args["settings"];
        // Validate before anything changes.
        ModelConfig probe;
        apply_local_settings(probe, *settings, LocalScope::Part);
    }

    take_snapshot("Add part");
    ModelVolume* volume = object.add_volume(std::move(mesh), type, true);
    // world = instance * volume * mesh; the part should sit at `center`, aligned with the bed.
    const Geometry::Transformation& inst = object.instances.front()->get_transformation();
    const Transform3d               inv  = inst.get_matrix_no_offset().inverse();
    volume->set_transformation(Geometry::translation_transform(inv * (center - inst.get_offset())) * inv * rotation);
    volume->name                          = arg_string(args, "name", default_name);
    volume->source.is_from_builtin_objects = shape != "file";
    if (type == ModelVolumeType::MODEL_PART || type == ModelVolumeType::PARAMETER_MODIFIER)
        volume->config.set("extruder", filament);
    if (settings)
        apply_local_settings(volume->config, *settings, LocalScope::Part);
    object.sort_volumes(true);
    if (type == ModelVolumeType::MODEL_PART)
        object.ensure_on_bed();
    object.invalidate_bounding_box();
    refresh_after_model_change();
    ToolResult r;
    r.data = json{{"part_id", volume->id().id}, {"object", object_summary(obj_idx, true)}};
    return r;
}

ToolResult set_height_range(const json& args, ToolContext&)
{
    editable_plater();
    const size_t obj_idx = select_object(args.value("object", json()));
    ModelObject& object  = *model().objects[obj_idx];
    const double z_from  = arg_double(args, "z_from");
    const double z_to    = arg_double(args, "z_to");
    if (z_from < 0. || z_to <= z_from)
        throw ToolError("Need 0 <= z_from < z_to (mm above the bed)");
    const t_layer_height_range range{z_from, z_to};
    for (const auto& [other, cfg] : object.layer_config_ranges)
        if (other != range && other.first < z_to - EPSILON && z_from < other.second - EPSILON)
            throw ToolError("The range overlaps the existing range " + std::to_string(other.first) + " - " + std::to_string(other.second) +
                            "; remove it first or use matching limits");
    const json settings = args.value("settings", json::object());
    ModelConfig probe;
    apply_local_settings(probe, settings, LocalScope::HeightRange);
    int filament = arg_int(args, "filament", 0);
    check_filament(filament, true);

    take_snapshot("Set height range");
    auto it = object.layer_config_ranges.find(range);
    if (it == object.layer_config_ranges.end()) {
        DynamicPrintConfig defaults;
        const double layer_height = object.config.has("layer_height") ?
                                        object.config.opt_float("layer_height") :
                                        GUI::wxGetApp().preset_bundle->prints.get_edited_preset().config.opt_float("layer_height");
        defaults.set_key_value("layer_height", new ConfigOptionFloat(layer_height));
        defaults.set_key_value("extruder", new ConfigOptionInt(0));
        it = object.layer_config_ranges.emplace(range, ModelConfig()).first;
        it->second.assign_config(defaults);
    }
    apply_local_settings(it->second, settings, LocalScope::HeightRange);
    if (has_arg(args, "filament"))
        it->second.set("extruder", filament);
    refresh_after_model_change();
    ToolResult r;
    r.data = json{{"z_from", z_from}, {"z_to", z_to}, {"settings", config_values(it->second.get(), false)}};
    return r;
}

ToolResult remove_height_ranges(const json& args, ToolContext&)
{
    editable_plater();
    const size_t obj_idx = select_object(args.value("object", json()));
    ModelObject& object  = *model().objects[obj_idx];
    const bool   all     = !has_arg(args, "z_from") && !has_arg(args, "z_to");
    const double z_from  = arg_double(args, "z_from", 0.);
    const double z_to    = arg_double(args, "z_to", 1e9);
    std::vector<t_layer_height_range> remove;
    for (const auto& [range, cfg] : object.layer_config_ranges)
        if (all || (range.first < z_to - EPSILON && z_from < range.second - EPSILON))
            remove.push_back(range);
    if (remove.empty())
        throw ToolError("No height range of \"" + object.name + "\" lies in that span");
    take_snapshot("Remove height ranges");
    for (const t_layer_height_range& range : remove)
        object.layer_config_ranges.erase(range);
    refresh_after_model_change();
    ToolResult r;
    r.data = json{{"removed", remove.size()}, {"remaining", object.layer_config_ranges.size()}};
    return r;
}

ToolResult list_plates(const json&, ToolContext&)
{
    GUI::PartPlateList& plates = plater().get_partplate_list();
    json                list   = json::array();
    for (int i = 0; i < plates.get_plate_count(); ++i)
        list.push_back(plate_summary(i));
    ToolResult r;
    r.data = json{{"plates", list}};
    return r;
}

ToolResult edit_plate(const json& args, ToolContext&)
{
    GUI::Plater&      p      = editable_plater();
    const std::string action = arg_string(args, "action");
    ToolResult        r;
    if (action == "add") {
        const int index = p.add_plate();
        if (index < 0)
            throw ToolError("No further plate can be added");
        refresh_after_model_change();
        r.data = plate_summary(index);
        return r;
    }
    GUI::PartPlate& plate = plate_arg(args);
    const int       index = plate.get_index();
    if (action == "delete") {
        if (p.get_partplate_list().get_plate_count() <= 1)
            throw ToolError("The last plate cannot be deleted");
        const size_t objects = plate.get_objects_on_this_plate().size();
        if (objects > 0 && !arg_bool(args, "delete_objects", false))
            throw ToolError("Plate " + std::to_string(index + 1) + " holds " + std::to_string(objects) +
                            " objects, which would be deleted with it; move them first or pass delete_objects: true");
        p.delete_plate(index);
        refresh_after_model_change();
        r.data = json{{"deleted_plate", index + 1}, {"plates", p.get_partplate_list().get_plate_count()}};
        return r;
    }
    if (action == "select") {
        p.select_plate(index);
        r.data = plate_summary(index);
        return r;
    }
    if (action != "set")
        throw ToolError("Unknown action \"" + action + "\"; use add, delete, select or set");

    std::optional<BedType>       bed_type;
    std::optional<PrintSequence> sequence;
    if (has_arg(args, "bed_type")) {
        const std::string name = arg_string(args, "bed_type");
        BedType           bt   = btDefault;
        if (name != "default" && !ConfigOptionEnum<BedType>::from_string(name, bt)) {
            std::string names;
            for (const auto& [n, v] : ConfigOptionEnum<BedType>::get_enum_values())
                names += (names.empty() ? "" : ", ") + n;
            throw ToolError("Unknown bed type \"" + name + "\"; use default or one of " + names);
        }
        bed_type = bt;
    }
    if (has_arg(args, "print_sequence")) {
        const std::string name = arg_string(args, "print_sequence");
        if (name == "default")
            sequence = PrintSequence::ByDefault;
        else if (name == "by layer")
            sequence = PrintSequence::ByLayer;
        else if (name == "by object")
            sequence = PrintSequence::ByObject;
        else
            throw ToolError("print_sequence must be default, by layer or by object");
    }
    p.take_snapshot("Claude: Plate settings");
    if (has_arg(args, "name"))
        p.rename_plate(index, arg_string(args, "name"));
    if (bed_type)
        plate.set_bed_type(*bed_type);
    if (sequence)
        plate.set_print_seq(*sequence);
    if (has_arg(args, "spiral_vase")) {
        const json& v = args["spiral_vase"];
        if (v.is_null() || (v.is_string() && v.get<std::string>() == "default"))
            plate.set_spiral_vase_mode(false, true);
        else
            plate.set_spiral_vase_mode(arg_bool(args, "spiral_vase"), false);
    }
    p.update_project_dirty_from_presets();
    p.set_plater_dirty(true);
    p.config_change_notification(*plate.config(), std::string("print_sequence"));
    p.update();
    r.data = plate_summary(index);
    return r;
}

ToolResult move_to_plate(const json& args, ToolContext&)
{
    editable_plater();
    const std::vector<size_t> objects = objects_arg(args);
    GUI::PartPlate&           target  = plate_arg(args);
    GUI::PartPlateList&       plates  = plater().get_partplate_list();
    take_snapshot("Move to plate");
    Model& m = model();
    for (size_t idx : objects) {
        ModelObject& object = *m.objects[idx];
        for (size_t i = 0; i < object.instances.size(); ++i) {
            ModelInstance* inst  = object.instances[i];
            const int      from  = plates.find_instance_belongs(int(idx), int(i));
            Vec3d          delta = target.get_origin();
            if (from >= 0)
                delta -= plates.get_plate(from)->get_origin();
            else
                delta = target.get_build_volume().center() - object.instance_bounding_box(i).center();
            delta.z() = 0.;
            inst->set_offset(inst->get_offset() + delta);
        }
        object.invalidate_bounding_box();
    }
    refresh_after_model_change();
    ToolResult r;
    r.data = json{{"moved", objects.size()}, {"plate", plate_summary(target.get_index())}};
    return r;
}

ToolResult export_stl(const json& args, ToolContext&)
{
    const std::vector<size_t> objects = objects_arg(args);
    const std::string         path    = arg_string(args, "path");
    boost::filesystem::path   target(path);
    if (!target.is_absolute() || target.extension() != ".stl")
        throw ToolError("'path' must be an absolute path ending in .stl");
    TriangleMesh mesh;
    for (size_t idx : objects) {
        const ModelObject& object = *model().objects[idx];
        // -1: every instance, in world coordinates.
        mesh.merge(GUI::Plater::combine_mesh_fff(object, -1));
    }
    if (mesh.empty())
        throw ToolError("The selected objects hold no printable mesh");
    if (!store_stl(path.c_str(), &mesh, true))
        throw ToolError("Cannot write " + path);
    ToolResult r;
    r.data = json{{"path", path}, {"triangles", mesh.its.indices.size()}, {"size", round3(mesh.bounding_box().size())}};
    return r;
}

} // namespace

void register_object_tools(ToolRegistry& reg)
{
    const json objects = object_selector_schema("Which objects");
    const json one     = object_selector_schema("Selector that names exactly one object");
    const json vec3    = json{{"type", "array"}, {"items", {{"type", "number"}}}, {"minItems", 3}, {"maxItems", 3}};

    reg.add(make_tool("list_objects",
                      "Lists the project's objects with id, name, plate, filament, part count, size and center (mm, world). Pages through "
                      "large projects with offset/limit; `objects` filters with a selector.",
                      {{"objects", object_selector_schema("Optional filter; all objects when left out")},
                       {"offset", {{"type", "integer"}, {"minimum", 0}}},
                       {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 2000}, {"description", "Default 200"}}},
                       {"with_parts", {{"type", "boolean"}, {"description", "Also list every object's parts"}}}},
                      {}, true),
            RunOn::Gui, list_objects);
    reg.add(make_tool("get_object_details",
                      "Everything about one object: its own setting overrides, parts (type, filament, settings, box, paint), height "
                      "ranges, instances (offset, rotation, scale), bounding box and printable volume in mm3.",
                      {{"object", one}}, {"object"}, true),
            RunOn::Gui, get_object_details);
    reg.add(make_tool("assign_filaments",
                      "Assigns filament slots (1-based) to objects or parts in one undo step. Each assignment is {objects: selector, "
                      "filament} or {parts: part selector, filament}; a part takes 0 to follow its object again. Setting an object's "
                      "filament resets its parts to follow it, as the object list does. Use many assignments in one call for large "
                      "projects.",
                      {{"assignments",
                        {{"type", "array"},
                         {"items",
                          {{"type", "object"},
                           {"properties",
                            {{"objects", object_selector_schema("Objects to colour")},
                             {"parts", part_selector_schema("Parts or modifiers to colour")},
                             {"filament", {{"type", "integer"}, {"minimum", 0}}}}},
                           {"required", {"filament"}}}}}}},
                      {"assignments"}),
            RunOn::Gui, assign_filaments);
    reg.add(make_tool("rename",
                      "Renames objects (or parts with `parts`). `name` may contain {n} (1, 2, ... in selector order) and {name} (the old "
                      "name).",
                      {{"objects", objects}, {"parts", part_selector_schema("Parts to rename instead of objects")}, {"name", {{"type", "string"}}}},
                      {"name"}),
            RunOn::Gui, rename);
    reg.add(make_tool("delete_objects", "Deletes objects from the project (undo restores them).", {{"objects", objects}}, {"objects"}, false,
                      true),
            RunOn::Gui, delete_objects);
    reg.add(make_tool("remove_parts",
                      "Removes parts, modifiers, negative volumes or support enforcers/blockers from objects. Every part type matches "
                      "unless part_types is given. An object keeps at least one part.",
                      {{"parts", part_selector_schema("Parts to remove")}}, {"parts"}, false, true),
            RunOn::Gui, remove_parts);
    reg.add(make_tool("transform_objects",
                      "Moves, rotates and scales objects (all their instances). Order: scale/size, rotate, then move/center. Rotation and "
                      "scaling happen about each instance's bounding-box center; the object is dropped onto the bed afterwards unless "
                      "drop_to_bed is false.",
                      {{"objects", objects},
                       {"move", {{"type", "array"}, {"items", {{"type", "number"}}}, {"description", "[dx, dy, dz] mm"}}},
                       {"center", {{"type", "array"}, {"items", {{"type", "number"}}}, {"description", "[x, y] world mm of the bounding-box center (one object)"}}},
                       {"rotate", {{"type", "array"}, {"items", {{"type", "number"}}}, {"description", "[rx, ry, rz] degrees about world X, then Y, then Z"}}},
                       {"scale", {{"description", "Factor, or [sx, sy, sz]"}}},
                       {"size", {{"type", "array"}, {"description", "Target [x, y, z] in mm; null for an axis keeps proportions"}}},
                       {"drop_to_bed", {{"type", "boolean"}}}},
                      {"objects"}),
            RunOn::Gui, transform_objects);
    reg.add(make_tool("lay_flat",
                      "Rotates objects so a face lies on the bed: by default the largest flat face of the convex hull, or the face whose "
                      "outward normal (world direction, current placement) is given.",
                      {{"objects", objects}, {"normal", vec3}}, {"objects"}),
            RunOn::Gui, lay_flat);
    reg.add(make_tool("auto_orient", "Runs OrcaSlicer's auto-orientation on the objects (all when left out) and waits for it.",
                      {{"objects", objects}}),
            RunOn::Worker, [](const json& args, ToolContext& ctx) { return run_job_on(args, ctx, false); });
    reg.add(make_tool("arrange",
                      "Runs OrcaSlicer's arrange and waits for it: all objects over all plates, only the selected `objects`, or only the "
                      "objects of one `plate`. Uses the arrange spacing set in OrcaSlicer.",
                      {{"objects", objects}, {"plate", {{"type", "integer"}, {"minimum", 1}}}}),
            RunOn::Worker, [](const json& args, ToolContext& ctx) { return run_job_on(args, ctx, true); });
    reg.add(make_tool("add_part",
                      "Adds a part, modifier, negative volume or support enforcer/blocker to one object: a primitive (box, cylinder, "
                      "cone, sphere of `size` [x, y, z] mm) or a mesh file. `position` is the world center (default: the object's "
                      "center). A modifier changes the settings inside it, e.g. {\"settings\": {\"sparse_infill_density\": \"80%\", "
                      "\"wall_loops\": 6}} to reinforce a load-bearing region.",
                      {{"object", one},
                       {"type", {{"type", "string"}, {"enum", {"part", "modifier", "negative", "support_enforcer", "support_blocker"}}}},
                       {"shape", {{"type", "string"}, {"enum", {"box", "cylinder", "cone", "sphere", "file"}}}},
                       {"size", vec3},
                       {"position", vec3},
                       {"rotate", vec3},
                       {"path", {{"type", "string"}, {"description", "Mesh file (STL, OBJ, 3MF, STEP) for shape=file"}}},
                       {"name", {{"type", "string"}}},
                       {"filament", {{"type", "integer"}, {"minimum", 0}}},
                       {"settings", {{"type", "object"}, {"description", "Setting overrides {key: value} for a part or modifier"}}}},
                      {"object"}),
            RunOn::Gui, add_part);
    reg.add(make_tool("set_height_range",
                      "Creates or updates a height range of one object (z in mm above the bed) with its own settings, e.g. a different "
                      "layer_height or more walls between z_from and z_to. Ranges must not overlap.",
                      {{"object", one},
                       {"z_from", {{"type", "number"}}},
                       {"z_to", {{"type", "number"}}},
                       {"settings", {{"type", "object"}}},
                       {"filament", {{"type", "integer"}, {"minimum", 0}}}},
                      {"object", "z_from", "z_to"}),
            RunOn::Gui, set_height_range);
    reg.add(make_tool("remove_height_ranges",
                      "Removes the height ranges of one object that overlap z_from..z_to, or all of them when no span is given.",
                      {{"object", one}, {"z_from", {{"type", "number"}}}, {"z_to", {{"type", "number"}}}}, {"object"}, false, true),
            RunOn::Gui, remove_height_ranges);
    reg.add(make_tool("list_plates",
                      "Lists the plates (numbered from 1) with name, object count, origin and size (world mm), bed type, print "
                      "sequence, spiral vase and whether the plate is sliced.",
                      json::object(), {}, true),
            RunOn::Gui, list_plates);
    reg.add(make_tool("edit_plate",
                      "Adds, deletes or selects a plate, or sets a plate's name, bed_type (\"default\" follows the printer), "
                      "print_sequence (default, by layer, by object) and spiral_vase (true, false or \"default\").",
                      {{"action", {{"type", "string"}, {"enum", {"add", "delete", "select", "set"}}}},
                       {"plate", {{"type", "integer"}, {"minimum", 1}}},
                       {"name", {{"type", "string"}}},
                       {"bed_type", {{"type", "string"}}},
                       {"print_sequence", {{"type", "string"}}},
                       {"spiral_vase", {{"description", "true, false or \"default\""}}},
                       {"delete_objects", {{"type", "boolean"}, {"description", "Allow deleting a plate that still holds objects"}}}},
                      {"action"}),
            RunOn::Gui, edit_plate);
    reg.add(make_tool("move_to_plate",
                      "Moves objects to another plate, keeping their position relative to the plate. Run arrange with that plate "
                      "afterwards when they overlap.",
                      {{"objects", objects}, {"plate", {{"type", "integer"}, {"minimum", 1}}}}, {"objects", "plate"}),
            RunOn::Gui, move_to_plate);
    reg.add(make_tool("export_stl",
                      "Writes the objects as one binary STL in world coordinates (negative volumes subtracted), e.g. for a strength "
                      "analysis in a CAD/FEM program.",
                      {{"objects", objects}, {"path", {{"type", "string"}, {"description", "Absolute path ending in .stl"}}}},
                      {"objects", "path"}),
            RunOn::Gui, export_stl);
}

}} // namespace Slic3r::Control
