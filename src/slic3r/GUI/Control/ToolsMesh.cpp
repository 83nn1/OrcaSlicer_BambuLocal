// Control tools that change meshes: painting by rules, cut, split, boolean, repair, simplify and
// text. Each one follows what the matching tool in the window does to the model.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <boost/filesystem.hpp>
#include <Eigen/Geometry>

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/CutUtils.hpp"
#include "libslic3r/Emboss.hpp"
#include "libslic3r/EmbossShape.hpp"
#include "libslic3r/ExPolygon.hpp"
#include "libslic3r/Geometry.hpp"
#include "libslic3r/libslic3r.h"
#include "libslic3r/MeshBoolean.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/QuadricEdgeCollapse.hpp"
#include "libslic3r/TextConfiguration.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/Utils.hpp"

#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/Plater.hpp"

#include "ControlCommon.hpp"
#include "ControlProtocol.hpp"
#include "ControlTools.hpp"

namespace Slic3r { namespace Control {

namespace {

constexpr double DEG = PI / 180.;

Vec3d vec3_arg(const json& args, const char* key)
{
    const std::vector<double> v = arg_doubles(args, key, 3);
    return Vec3d(v[0], v[1], v[2]);
}

Transform3d rotation_xyz_deg(const Vec3d& deg)
{
    Transform3d r = Transform3d::Identity();
    r.linear()    = (Eigen::AngleAxisd(deg.z() * DEG, Vec3d::UnitZ()) * Eigen::AngleAxisd(deg.y() * DEG, Vec3d::UnitY()) *
                  Eigen::AngleAxisd(deg.x() * DEG, Vec3d::UnitX()))
                     .toRotationMatrix();
    return r;
}

bool keep_painting() { return GUI::wxGetApp().app_config->get_bool("keep_painting"); }

// --- paint ----------------------------------------------------------------------------------

struct PaintRule
{
    std::optional<double> z_min, z_max;
    std::optional<Vec3d>  box_min, box_max;
    std::optional<Vec3d>  direction; // world, normalized
    double                max_angle_cos = -2.;

    bool matches(const Vec3d& centroid, const Vec3d& normal) const
    {
        if (z_min && centroid.z() < *z_min)
            return false;
        if (z_max && centroid.z() > *z_max)
            return false;
        if (box_min && (centroid.array() < box_min->array()).any())
            return false;
        if (box_max && (centroid.array() > box_max->array()).any())
            return false;
        if (direction && normal.dot(*direction) < max_angle_cos)
            return false;
        return true;
    }
};

PaintRule paint_rule(const json& args)
{
    PaintRule rule;
    if (has_arg(args, "z_min"))
        rule.z_min = arg_double(args, "z_min");
    if (has_arg(args, "z_max"))
        rule.z_max = arg_double(args, "z_max");
    if (has_arg(args, "box_min"))
        rule.box_min = vec3_arg(args, "box_min");
    if (has_arg(args, "box_max"))
        rule.box_max = vec3_arg(args, "box_max");
    if (has_arg(args, "facing")) {
        Vec3d d = vec3_arg(args, "facing");
        if (d.norm() < 1e-9)
            throw ToolError("'facing' must not be a zero vector");
        rule.direction     = d.normalized();
        rule.max_angle_cos = std::cos(std::clamp(arg_double(args, "max_angle", 30.), 0., 180.) * DEG);
    }
    return rule;
}

FacetsAnnotation& paint_layer(ModelVolume& volume, const std::string& layer)
{
    if (layer == "color")
        return volume.mmu_segmentation_facets;
    if (layer == "support")
        return volume.supported_facets;
    if (layer == "seam")
        return volume.seam_facets;
    if (layer == "fuzzy_skin")
        return volume.fuzzy_skin_facets;
    throw ToolError("Unknown paint layer \"" + layer + "\"; use color, support, seam or fuzzy_skin");
}

EnforcerBlockerType paint_state(const json& args, const std::string& layer)
{
    if (arg_bool(args, "clear", false))
        return EnforcerBlockerType::NONE;
    if (layer == "color") {
        const int filament = arg_int(args, "filament");
        if (filament < 1 || filament > filament_count())
            throw ToolError("Filament " + std::to_string(filament) + " does not exist; the project has " + std::to_string(filament_count()) +
                            " slots");
        if (filament > int(EnforcerBlockerType::ExtruderMax))
            throw ToolError("Painting supports filaments up to " + std::to_string(int(EnforcerBlockerType::ExtruderMax)));
        return EnforcerBlockerType(filament);
    }
    if (layer == "fuzzy_skin")
        return EnforcerBlockerType::FUZZY_SKIN;
    const std::string mode = arg_string(args, "mode", std::string("enforce"));
    if (mode == "enforce")
        return EnforcerBlockerType::ENFORCER;
    if (mode == "block")
        return EnforcerBlockerType::BLOCKER;
    throw ToolError("'mode' must be enforce or block");
}

ToolResult paint(const json& args, ToolContext&)
{
    editable_plater();
    const std::string         layer = arg_string(args, "layer");
    const EnforcerBlockerType state = paint_state(args, layer);
    const PaintRule           rule  = paint_rule(args);
    const bool                reset = arg_bool(args, "reset_first", false);
    if (!has_arg(args, "parts") && !has_arg(args, "objects"))
        throw ToolError("Give 'objects' (all their parts) or 'parts'");
    std::vector<PartRef> parts =
        has_arg(args, "parts") ? select_parts(args["parts"]) : select_parts(json{{"objects", args["objects"]}});

    take_snapshot("Paint " + layer);
    Model&           m        = model();
    size_t           painted  = 0;
    std::set<size_t> objects;
    for (const PartRef& ref : parts) {
        ModelObject& object = *m.objects[ref.object_index];
        ModelVolume& volume = *object.volumes[ref.volume_index];
        if (object.instances.empty())
            continue;
        const Transform3d world  = object.instances.front()->get_matrix() * volume.get_matrix();
        FacetsAnnotation& facets = paint_layer(volume, layer);
        TriangleSelector  selector(volume.mesh());
        if (!reset)
            selector.deserialize(facets.get_data());
        const indexed_triangle_set& its = volume.mesh().its;
        for (size_t i = 0; i < its.indices.size(); ++i) {
            const Vec3d a = world * its.vertices[its.indices[i][0]].cast<double>();
            const Vec3d b = world * its.vertices[its.indices[i][1]].cast<double>();
            const Vec3d c = world * its.vertices[its.indices[i][2]].cast<double>();
            Vec3d       n = (b - a).cross(c - a);
            if (n.norm() < 1e-12)
                continue;
            n.normalize();
            if (!rule.matches((a + b + c) / 3., n))
                continue;
            selector.set_facet(int(i), state);
            ++painted;
        }
        facets.set(selector);
        objects.insert(ref.object_index);
    }
    for (size_t idx : objects)
        GUI::wxGetApp().obj_list()->update_info_items(idx);
    refresh_after_model_change();
    ToolResult r;
    r.data = json{{"layer", layer}, {"triangles_painted", painted}, {"parts", parts.size()},
                  {"note", "Whole triangles are painted; a coarse mesh gives a coarse border."}};
    return r;
}

// --- cut / split ----------------------------------------------------------------------------

ToolResult cut(const json& args, ToolContext&)
{
    GUI::Plater& p       = editable_plater();
    const size_t obj_idx = select_object(args.value("object", json()));
    ModelObject* object  = p.model().objects[obj_idx];
    if (object->instances.empty())
        throw ToolError("The object has no instance");
    const std::string keep = arg_string(args, "keep", std::string("both"));
    if (keep != "both" && keep != "upper" && keep != "lower")
        throw ToolError("'keep' must be both, upper or lower");

    const BoundingBoxf3 box = object->instance_bounding_box(0);
    Vec3d               point(box.center().x(), box.center().y(), arg_double(args, "z", box.center().z()));
    if (has_arg(args, "point"))
        point = vec3_arg(args, "point");
    Transform3d rotation = Transform3d::Identity();
    if (has_arg(args, "rotate"))
        rotation = rotation_xyz_deg(vec3_arg(args, "rotate"));
    if (point.z() <= box.min.z() && !has_arg(args, "rotate"))
        throw ToolError("The cut height lies below the object (it spans z " + std::to_string(box.min.z()) + " .. " +
                        std::to_string(box.max.z()) + ")");

    ModelObjectCutAttributes attributes;
    if (keep != "lower")
        attributes = attributes | ModelObjectCutAttribute::KeepUpper;
    if (keep != "upper")
        attributes = attributes | ModelObjectCutAttribute::KeepLower;
    if (arg_bool(args, "as_parts", false))
        attributes = attributes | ModelObjectCutAttribute::KeepAsParts;
    if (arg_bool(args, "flip_upper", true))
        attributes = attributes | ModelObjectCutAttribute::PlaceOnCutUpper;
    if (keep_painting())
        attributes = attributes | ModelObjectCutAttribute::KeepPaint;

    take_snapshot("Cut");
    const Vec3d offset = object->instances.front()->get_offset();
    Cut         cutter(object, 0, Geometry::translation_transform(point - offset) * rotation, attributes);
    const ModelObjectPtrs& result = cutter.perform_with_plane();
    if (result.empty())
        throw ToolError("The cut produced nothing; check the cut position");
    const size_t before = p.model().objects.size();
    p.apply_cut_object_to_model(obj_idx, result);
    refresh_after_model_change();
    json created = json::array();
    for (size_t i = before - 1; i < p.model().objects.size(); ++i)
        created.push_back(object_summary(i, false));
    ToolResult r;
    r.data = json{{"objects", created}};
    return r;
}

ToolResult split(const json& args, ToolContext&)
{
    GUI::Plater&      p       = editable_plater();
    const size_t      obj_idx = select_object(args.value("object", json()));
    const std::string to      = arg_string(args, "to", std::string("objects"));
    ModelObject&      object  = *p.model().objects[obj_idx];
    ToolResult        r;
    if (to == "parts") {
        std::vector<PartRef> parts = has_arg(args, "parts") ? select_parts(args["parts"]) :
                                                              select_parts(json{{"objects", json{{"indices", json::array({obj_idx})}}}});
        take_snapshot("Split to parts");
        size_t created = 0;
        std::sort(parts.begin(), parts.end(), [](const PartRef& l, const PartRef& r) { return l.volume_index > r.volume_index; });
        for (const PartRef& ref : parts) {
            ModelVolume* volume = object.volumes[ref.volume_index];
            if (volume->is_splittable())
                created += volume->split(unsigned(filament_count()), keep_painting());
        }
        if (created == 0)
            throw ToolError("Nothing to split: every selected part is one connected body");
        object.input_file.clear();
        refresh_after_model_change();
        r.data = object_summary(obj_idx, true);
        return r;
    }
    if (to != "objects")
        throw ToolError("'to' must be objects or parts");
    Model           copy = p.model();
    ModelObjectPtrs pieces;
    copy.objects[obj_idx]->split(&pieces, keep_painting());
    if (pieces.size() <= 1)
        throw ToolError("The object is one connected body and cannot be split");
    take_snapshot("Split to objects");
    const size_t before = p.model().objects.size();
    p.apply_cut_object_to_model(obj_idx, pieces);
    refresh_after_model_change();
    r.data = json{{"objects_created", p.model().objects.size() - before + 1}};
    return r;
}

// --- boolean / repair / simplify ------------------------------------------------------------

size_t part_index_arg(const ModelObject& object, const json& args, const char* key)
{
    const int index = arg_int(args, key);
    if (index < 0 || index >= int(object.volumes.size()))
        throw ToolError(std::string("'") + key + "' must be a part index of the object (0.." + std::to_string(object.volumes.size() - 1) + ")");
    return size_t(index);
}

ToolResult boolean_op(const json& args, ToolContext&)
{
    editable_plater();
    const size_t obj_idx = select_object(args.value("object", json()));
    ModelObject& object  = *model().objects[obj_idx];
    const size_t target  = part_index_arg(object, args, "target_part");
    const size_t tool    = part_index_arg(object, args, "tool_part");
    if (target == tool)
        throw ToolError("target_part and tool_part must differ");
    const std::string op = arg_string(args, "operation");
    const char* mcut_op = op == "union" ? "UNION" : op == "difference" ? "A_NOT_B" : op == "intersection" ? "INTERSECTION" : nullptr;
    if (mcut_op == nullptr)
        throw ToolError("'operation' must be union, difference or intersection");

    ModelVolume* a = object.volumes[target];
    ModelVolume* b = object.volumes[tool];
    TriangleMesh mesh_a = a->mesh();
    mesh_a.transform(a->get_matrix());
    TriangleMesh mesh_b = b->mesh();
    mesh_b.transform(b->get_matrix());
    std::vector<TriangleMesh> results;
    MeshBoolean::mcut::make_boolean(mesh_a, mesh_b, results, mcut_op);
    if (results.empty() || results.front().empty())
        throw ToolError("The boolean operation failed (the meshes may not be closed or may not touch); try repair first");

    take_snapshot("Mesh boolean");
    std::vector<std::optional<TriangleSelector::SavedPainting>> paintings{a->save_painting()};
    if (op != "difference")
        paintings.push_back(b->save_painting());
    ModelVolume* result = object.add_volume(std::move(results.front()), a->type(), true);
    for (const auto& painting : paintings)
        result->restore_painting(painting, true);
    result->name = a->name + " - " + op;
    result->config.apply(a->config);
    result->set_material_id(a->material_id());
    const bool keep_tool = arg_bool(args, "keep_tool", false);
    // Delete the higher index first so the other stays valid.
    std::vector<size_t> remove{target};
    if (!keep_tool)
        remove.push_back(tool);
    std::sort(remove.rbegin(), remove.rend());
    for (size_t idx : remove)
        object.delete_volume(idx);
    object.invalidate_bounding_box();
    object.ensure_on_bed();
    refresh_after_model_change();
    ToolResult r;
    r.data = object_summary(object_index_of(&object), true);
    return r;
}

ToolResult repair(const json& args, ToolContext&)
{
    editable_plater();
    std::vector<int> obj_idxs, vol_idxs;
    for (size_t idx : select_objects(args.value("objects", json()))) {
        obj_idxs.push_back(int(idx));
        vol_idxs.push_back(-1);
    }
    take_snapshot("Repair");
    GUI::wxGetApp().obj_list()->fix_through_cgal(obj_idxs, vol_idxs);
    refresh_after_model_change();
    json list = json::array();
    for (int idx : obj_idxs) {
        const ModelObject& o      = *model().objects[size_t(idx)];
        int                errors = 0;
        for (const ModelVolume* v : o.volumes)
            errors += v->mesh().stats().open_edges > 0 ? 1 : 0;
        list.push_back(json{{"id", o.id().id}, {"name", o.name}, {"parts_with_open_edges", errors}});
    }
    ToolResult r;
    r.data = json{{"objects", list}};
    return r;
}

ToolResult simplify(const json& args, ToolContext&)
{
    GUI::Plater& p = editable_plater();
    if (!has_arg(args, "parts") && !has_arg(args, "objects"))
        throw ToolError("Give 'objects' (all their parts) or 'parts'");
    const std::vector<PartRef> parts =
        has_arg(args, "parts") ? select_parts(args["parts"]) : select_parts(json{{"objects", args["objects"]}});
    const double ratio = arg_double(args, "ratio", 0.5);
    if (!(ratio > 0. && ratio < 1.))
        throw ToolError("'ratio' (share of triangles to keep) must lie between 0 and 1");
    const bool keep = keep_painting();

    take_snapshot("Simplify");
    std::set<size_t> objects;
    size_t           before_total = 0, after_total = 0;
    for (const PartRef& ref : parts)
        if (!keep && objects.insert(ref.object_index).second)
            p.clear_before_change_mesh(int(ref.object_index));
    objects.clear();
    for (const PartRef& ref : parts) {
        ModelVolume&         volume = *p.model().objects[ref.object_index]->volumes[ref.volume_index];
        indexed_triangle_set its    = volume.mesh().its;
        before_total += its.indices.size();
        const uint32_t target = uint32_t(std::max<double>(4., std::round(double(its.indices.size()) * ratio)));
        float          max_error = std::numeric_limits<float>::max();
        its_quadric_edge_collapse(its, target, &max_error);
        after_total += its.indices.size();
        std::optional<TriangleSelector::SavedPainting> painting = keep ? volume.save_painting() : std::nullopt;
        volume.set_mesh(TriangleMesh(std::move(its)));
        volume.restore_painting(painting);
        volume.calculate_convex_hull();
        volume.invalidate_convex_hull_2d();
        volume.set_new_unique_id();
        objects.insert(ref.object_index);
    }
    for (size_t idx : objects) {
        p.model().objects[idx]->invalidate_bounding_box();
        p.model().objects[idx]->ensure_on_bed();
        GUI::wxGetApp().obj_list()->update_item_error_icon(int(idx), -1);
    }
    refresh_after_model_change();
    ToolResult r;
    r.data = json{{"triangles_before", before_total}, {"triangles_after", after_total}};
    return r;
}

// --- text -----------------------------------------------------------------------------------

ToolResult add_text(const json& args, ToolContext&)
{
    GUI::Plater&      p    = editable_plater();
    const std::string text = arg_string(args, "text");
    if (text.empty())
        throw ToolError("'text' must not be empty");
    const double height = arg_double(args, "height", 10.);
    const double depth  = arg_double(args, "depth", 2.);
    if (height <= 0. || depth <= 0.)
        throw ToolError("'height' and 'depth' must be positive (mm)");
    std::string font_path = arg_string(args, "font", std::string());
    if (font_path.empty())
        font_path = (boost::filesystem::path(resources_dir()) / "fonts" / "HarmonyOS_Sans_SC_Bold.ttf").string();
    std::unique_ptr<Emboss::FontFile> font_file = Emboss::create_font_file(font_path.c_str());
    if (!font_file)
        throw ToolError("Cannot load the font " + font_path);
    Emboss::FontFileWithCache font(std::move(font_file));
    FontProp                  prop;
    prop.size_in_mm = float(height);
    ExPolygons shapes = Emboss::text2shapes(font, text.c_str(), prop).expolygons;
    if (shapes.empty())
        throw ToolError("The font has no glyphs for this text");
    const double scale = Emboss::get_text_shape_scale(prop, *font.font_file);
    Emboss::ProjectTransform project(std::make_unique<Emboss::ProjectZ>(depth / scale), Transform3d(Eigen::Scaling(scale)));
    TriangleMesh mesh(Emboss::polygons2model(shapes, project));
    if (mesh.empty())
        throw ToolError("No mesh could be made from the text");
    // The text lies in XY and extrudes along -Z; make it stand on the bed, reading from the front.
    mesh.translate(-mesh.bounding_box().center().cast<float>());
    Transform3d orient = Transform3d::Identity();
    if (has_arg(args, "rotate"))
        orient = rotation_xyz_deg(vec3_arg(args, "rotate"));
    mesh.transform(orient);
    const std::string name = arg_string(args, "name", "Text - " + text.substr(0, 20));

    if (!has_arg(args, "object")) {
        take_snapshot("Add text");
        GUI::wxGetApp().obj_list()->load_mesh_object(mesh, GUI::from_u8(name), true);
        const size_t idx    = p.model().objects.size() - 1;
        ModelObject& object = *p.model().objects[idx];
        if (has_arg(args, "position")) {
            const Vec3d pos = vec3_arg(args, "position");
            object.instances.front()->set_offset(object.instances.front()->get_offset() +
                                                 (pos - object.instance_bounding_box(0).center()));
            object.invalidate_bounding_box();
        }
        object.ensure_on_bed();
        if (has_arg(args, "filament"))
            object.config.set("extruder", std::clamp(arg_int(args, "filament"), 1, filament_count()));
        refresh_after_model_change();
        ToolResult r;
        r.data = object_summary(idx, true);
        return r;
    }

    const size_t          obj_idx = select_object(args["object"]);
    ModelObject&          object  = *p.model().objects[obj_idx];
    const ModelVolumeType type    = volume_type_from_name(arg_string(args, "type", std::string("part")));
    const Vec3d center = has_arg(args, "position") ? vec3_arg(args, "position") : object.instance_bounding_box(0).center();
    take_snapshot("Add text");
    ModelVolume* volume = object.add_volume(std::move(mesh), type, true);
    const Geometry::Transformation& inst = object.instances.front()->get_transformation();
    const Transform3d               inv  = inst.get_matrix_no_offset().inverse();
    volume->set_transformation(Geometry::translation_transform(inv * (center - inst.get_offset())) * inv);
    volume->name = name;
    if (type == ModelVolumeType::MODEL_PART || type == ModelVolumeType::PARAMETER_MODIFIER)
        volume->config.set("extruder", std::clamp(arg_int(args, "filament", 0), 0, filament_count()));
    object.sort_volumes(true);
    object.invalidate_bounding_box();
    if (type == ModelVolumeType::MODEL_PART)
        object.ensure_on_bed();
    refresh_after_model_change();
    ToolResult r;
    r.data = json{{"part_id", volume->id().id}, {"object", object_summary(obj_idx, true)}};
    return r;
}

} // namespace

void register_mesh_tools(ToolRegistry& reg)
{
    const json objects = object_selector_schema("Which objects");
    const json one     = object_selector_schema("Selector that names exactly one object");
    const json vec3    = json{{"type", "array"}, {"items", {{"type", "number"}}}, {"minItems", 3}, {"maxItems", 3}};

    reg.add(make_tool("paint",
                      "Paints mesh triangles by rule, like the painting tools: layer color (filament), support (enforce/block), seam "
                      "(enforce/block) or fuzzy_skin. A triangle is painted when its center lies within z_min..z_max and the box, and its "
                      "outward normal is within max_angle (default 30) of `facing` (world direction, e.g. [0,0,-1] for down-facing "
                      "faces). clear: true erases instead; reset_first erases the layer before painting. Whole triangles are "
                      "painted, so use cut or height ranges when a border must be exact.",
                      {{"objects", objects},
                       {"parts", part_selector_schema("Parts to paint instead of whole objects")},
                       {"layer", {{"type", "string"}, {"enum", {"color", "support", "seam", "fuzzy_skin"}}}},
                       {"filament", {{"type", "integer"}, {"minimum", 1}}},
                       {"mode", {{"type", "string"}, {"enum", {"enforce", "block"}}}},
                       {"z_min", {{"type", "number"}}},
                       {"z_max", {{"type", "number"}}},
                       {"box_min", vec3},
                       {"box_max", vec3},
                       {"facing", vec3},
                       {"max_angle", {{"type", "number"}}},
                       {"clear", {{"type", "boolean"}}},
                       {"reset_first", {{"type", "boolean"}}}},
                      {"layer"}),
            RunOn::Gui, paint);
    reg.add(make_tool("cut",
                      "Cuts one object with a plane through `point` (default: its center at height z), horizontal unless `rotate` "
                      "tilts it. keep: both, upper or lower; as_parts keeps both halves as parts of one object; flip_upper (default "
                      "true) places the upper half on its cut face.",
                      {{"object", one},
                       {"z", {{"type", "number"}}},
                       {"point", vec3},
                       {"rotate", vec3},
                       {"keep", {{"type", "string"}, {"enum", {"both", "upper", "lower"}}}},
                       {"as_parts", {{"type", "boolean"}}},
                       {"flip_upper", {{"type", "boolean"}}}},
                      {"object"}, false, true),
            RunOn::Gui, cut);
    reg.add(make_tool("split",
                      "Splits one object into its separate bodies, as new objects (to: objects) or as parts of the object (to: parts).",
                      {{"object", one}, {"to", {{"type", "string"}, {"enum", {"objects", "parts"}}}}, {"parts", part_selector_schema("Parts to split (to: parts)")}},
                      {"object"}),
            RunOn::Gui, split);
    reg.add(make_tool("boolean",
                      "Combines two parts of one object (indices from get_object_details): union, difference (target minus tool) or "
                      "intersection. The result replaces the target part; the tool part is removed unless keep_tool.",
                      {{"object", one},
                       {"target_part", {{"type", "integer"}, {"minimum", 0}}},
                       {"tool_part", {{"type", "integer"}, {"minimum", 0}}},
                       {"operation", {{"type", "string"}, {"enum", {"union", "difference", "intersection"}}}},
                       {"keep_tool", {{"type", "boolean"}}}},
                      {"object", "target_part", "tool_part", "operation"}),
            RunOn::Gui, boolean_op);
    reg.add(make_tool("repair", "Repairs the meshes of objects (closes holes, fixes flipped triangles) as Fix model does.",
                      {{"objects", objects}}, {"objects"}),
            RunOn::Gui, repair);
    reg.add(make_tool("simplify",
                      "Reduces the triangle count of objects or parts to `ratio` (0..1, default 0.5) of the current count.",
                      {{"objects", objects}, {"parts", part_selector_schema("Parts instead of whole objects")}, {"ratio", {{"type", "number"}}}}),
            RunOn::Gui, simplify);
    reg.add(make_tool("add_text",
                      "Creates 3D text: a new object (without `object`) or a part, negative volume (engraving) or modifier of an "
                      "object. height = letter size in mm, depth = extrusion in mm. The text lies flat (readable from above) unless "
                      "rotated, e.g. rotate [90,0,0] to stand it up facing the front. position = world center.",
                      {{"text", {{"type", "string"}}},
                       {"object", one},
                       {"type", {{"type", "string"}, {"enum", {"part", "negative", "modifier"}}}},
                       {"height", {{"type", "number"}}},
                       {"depth", {{"type", "number"}}},
                       {"font", {{"type", "string"}, {"description", "Path to a .ttf/.otf font; default is a bold sans font"}}},
                       {"position", vec3},
                       {"rotate", vec3},
                       {"name", {{"type", "string"}}},
                       {"filament", {{"type", "integer"}, {"minimum", 0}}}},
                      {"text"}),
            RunOn::Gui, add_text);
}

}} // namespace Slic3r::Control
