// The analysis commands of the place Plates, which register_plate_tools() adds after its own: plate_analyze, the
// printability checks of libslic3r/SliceAnalysis.hpp on a sliced plate's G-code moves and sliced geometry;
// plate_validate, what keeps a plate from slicing, from the checks the Slice button runs; plate_slice_section, one
// layer's cross-section; and plate_move, which reorders the plates as the plate's "move to the front" icon does. Also
// what plate_list and plate_slice_stats add on request (McpTools.hpp): a plate's slice state and prime tower, and the
// slice statistics' details, warnings, silent-mode times and layer sampling.
//
// A plate's analysis is kept per plate and time mode until its result changes, so the checks of one call, and of the
// calls after it, read the moves once; the summary it replaces is what plate_analyze's diff compares with. Positions
// are in the bed coordinates object_list and plate_list give, layers and filament slots are 1-based, and objects are
// named by object_list's index and id.

#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/3DScene.hpp"
#include "slic3r/GUI/BackgroundSlicingProcess.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ObjectID.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/Polygon.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintBase.hpp"
#include "libslic3r/SliceAnalysis.hpp"
#include "libslic3r/SliceAnalysisJson.hpp"

#include <wx/string.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;
namespace SA = SliceAnalysis;

namespace {

const std::vector<std::string> kChecks = {"flow",  "speeds", "cooling",       "supports",       "overhangs", "unsupported", "first_layer",
                                          "seams", "thin_features", "multi_material", "summary", "region",      "diff"};

// ---- the slice a command reads -----------------------------------------------------------------

std::string plate_name(int index) { return "Plate " + std::to_string(index); }
std::string slice_it(int index) { return "plate_slice {\"plates\": " + std::to_string(index) + "}"; }

// The plate a call names, else the current one.
int named_plate(PartPlateList& plates, const json& args)
{
    const int index = arg_int(args, "plate", plates.get_curr_plate_index());
    if (index < 0 || index >= plates.get_plate_count())
        throw ToolFailure(no_such_plate(index, plates.get_plate_count()));
    return index;
}

// The plate's up-to-date slice, with its moves, refused as plate_slice_stats refuses one it cannot read. UI thread.
const GCodeProcessorResult& sliced_result(Plater& plater, int index)
{
    if (plater.printer_technology() != ptFFF)
        throw ToolFailure("Slice analysis needs an FFF printer");
    // The background process may be rewriting a result whatever its valid flag says.
    if (plater.is_slicing_any())
        throw ToolFailure("Slicing is in progress; app_wait {\"for\": \"idle\"} first");
    PartPlate&                  plate  = *plater.get_partplate_list().get_plate(index);
    const GCodeProcessorResult* result = plate.get_slice_result();
    // A G-code file opened for viewing fills the current plate's result without marking the plate sliced.
    if (result == nullptr || !(plate.is_slice_result_valid() || plater.only_gcode_mode()))
        throw ToolFailure(plate_name(index) + " has no up-to-date slice; " + slice_it(index) + " first");
    if (result->moves.empty())
        throw ToolFailure(plate_name(index) + " has no toolpaths, only the totals of a sliced 3MF; " + slice_it(index) + " again");
    return *result;
}

// The plate's print while it holds the sliced geometry of its result; null for a G-code file and for a project opened
// sliced, whose print was never processed.
const Print* sliced_print(PartPlate& plate)
{
    const Print* print = plate.fff_print();
    return print != nullptr && print->finished() ? print : nullptr;
}

// ---- the analyses kept -----------------------------------------------------------------------------

struct Analysed
{
    // Compared with the plate's result, never read, until `key` says the result is still the one analysed.
    const GCodeProcessorResult*       result = nullptr;
    std::string                       key;
    std::unique_ptr<SA::MoveAnalysis> analysis;
    // The summary of the result analysed before this one.
    std::optional<SA::Summary> previous;
};

// Per plate index and time mode. UI thread.
std::map<std::pair<int, int>, Analysed>& analyses()
{
    static std::map<std::pair<int, int>, Analysed> kept;
    return kept;
}

std::string result_key(const GCodeProcessorResult& result, const Print* print)
{
    const auto normal = static_cast<std::size_t>(PrintEstimatedStatistics::ETimeMode::Normal);
    return std::to_string(result.id) + ":" + std::to_string(result.moves.size()) + ":" +
           std::to_string(result.print_statistics.modes[normal].time) + (print != nullptr ? ":print" : "");
}

// The analysis of the plate's slice in time mode `mode` (0 normal, 1 silent), made once per result. `previous`, when
// given, gets the summary of the result analysed before, or null. UI thread.
const SA::MoveAnalysis& analysis_of(Plater& plater, int index, int mode, const SA::Summary** previous = nullptr)
{
    PartPlateList& plates = plater.get_partplate_list();
    auto&          kept   = analyses();
    // A plate deleted or moved, or a result gone, takes its analysis along.
    for (auto it = kept.begin(); it != kept.end();)
        it = it->first.first >= plates.get_plate_count() || plates.get_plate(it->first.first)->get_slice_result() != it->second.result ?
                 kept.erase(it) :
                 std::next(it);
    const GCodeProcessorResult& result = sliced_result(plater, index);
    const Print*                print  = sliced_print(*plates.get_plate(index));
    const std::string           key    = result_key(result, print);
    Analysed&                   entry  = kept[{index, mode}];
    if (entry.analysis == nullptr || entry.key != key) {
        if (entry.analysis != nullptr)
            entry.previous = entry.analysis->summary();
        SA::Options options;
        options.time_mode = mode;
        entry.analysis    = std::make_unique<SA::MoveAnalysis>(result, print, options);
        entry.result      = &result;
        entry.key         = key;
    }
    if (previous != nullptr)
        *previous = entry.previous ? &*entry.previous : nullptr;
    return *entry.analysis;
}

// ---- reports as replies ---------------------------------------------------------------------------

// What object_list calls an object: its index and id.
using ObjectRef = std::pair<int, std::size_t>;

struct ObjectRefs
{
    std::map<int, ObjectRef> labels;        // G-code object label -> object
    std::vector<ObjectRef>   print_objects; // Print::objects() index -> object
};

// The model's object whose id is `object`'s: a print holds copies of the model's objects, with their ids.
std::optional<ObjectRef> model_object_ref(const Model& model, const ModelObject* object)
{
    if (object != nullptr)
        for (std::size_t o = 0; o < model.objects.size(); ++o)
            if (model.objects[o]->id() == object->id())
                return ObjectRef{int(o), model.objects[o]->id().id};
    return std::nullopt;
}

ObjectRefs object_refs(const Model& model, const Print* print)
{
    ObjectRefs refs;
    for (std::size_t o = 0; o < model.objects.size(); ++o)
        for (const ModelInstance* instance : model.objects[o]->instances)
            refs.labels[int(instance->get_labeled_id())] = {int(o), model.objects[o]->id().id};
    if (print != nullptr)
        for (const PrintObject* object : print->objects())
            refs.print_objects.push_back(model_object_ref(model, object->model_object()).value_or(ObjectRef{-1, 0}));
    return refs;
}

bool is_layer_key(const std::string& key)
{
    static const std::set<std::string> keys = {"layer",          "first_layer",         "last_layer",
                                               "first_layer_at_limit", "last_layer_at_limit", "min_layer_time_layer",
                                               "first_contact_layer",  "last_contact_layer"};
    return keys.count(key) > 0;
}

json one_based(const json& value) { return value.is_number_integer() && value.get<long long>() >= 0 ? json(value.get<long long>() + 1) : value; }

// A report as the commands reply: floats to 0.001, layers and filament slots from 1, and the objects a G-code label
// or a Print::objects() index names as `object` (object_list's index, null for none) and `object_id`.
void tidy(json& doc, const ObjectRefs& refs, const std::string& parent = {})
{
    if (doc.is_array()) {
        for (json& item : doc)
            tidy(item, refs, parent);
        return;
    }
    if (doc.is_number_float()) {
        doc = rounded(doc.get<double>(), 1000.);
        return;
    }
    if (!doc.is_object())
        return;
    std::optional<ObjectRef> object;
    bool                     names_object = false;
    for (auto it = doc.begin(); it != doc.end(); ++it) {
        const std::string& key   = it.key();
        json&              value = it.value();
        if (is_layer_key(key) || key == "filament" || ((key == "from" || key == "to") && parent == "transitions")) {
            value = one_based(value);
        } else if ((key == "object" || key == "label_id") && value.is_number_integer()) {
            names_object = true;
            if (const auto found = refs.labels.find(value.get<int>()); found != refs.labels.end())
                object = found->second;
        } else if (key == "object_index" && value.is_number_integer()) {
            names_object  = true;
            const int i   = value.get<int>();
            if (i >= 0 && i < int(refs.print_objects.size()) && refs.print_objects[std::size_t(i)].first >= 0)
                object = refs.print_objects[std::size_t(i)];
        } else if ((key == "filaments" || key == "length_by_filament" || key == "flush_per_filament" || key == "changes_per_layer") &&
                   value.is_array() && !value.empty() && value.front().is_array()) {
            // (filament or layer, value) pairs.
            for (json& pair : value) {
                pair[0] = one_based(pair[0]);
                tidy(pair, refs, key);
            }
        } else if (key == "ranges" && value.is_array()) {
            for (json& range : value)
                for (json& layer : range)
                    layer = one_based(layer);
        } else if (key == "transition_counts" && value.is_array()) {
            // ((from, to), count)
            for (json& entry : value)
                for (json& slot : entry.front())
                    slot = one_based(slot);
        } else {
            tidy(value, refs, key);
        }
    }
    if (names_object) {
        doc.erase("label_id");
        doc.erase("object_index");
        doc["object"] = object ? json(object->first) : json();
        if (object)
            doc["object_id"] = object->second;
    }
}

// Caps every list of `doc` at `max_items` entries, with the length it had as <name>_total. Only lists of objects or
// of tuples: a box corner or a (filament, length) pair is one value.
void cap_lists(json& doc, std::size_t max_items)
{
    if (doc.is_array()) {
        for (json& item : doc)
            cap_lists(item, max_items);
        return;
    }
    if (!doc.is_object())
        return;
    std::vector<std::pair<std::string, std::size_t>> totals;
    for (auto it = doc.begin(); it != doc.end(); ++it) {
        json&      value = it.value();
        const bool list  = value.is_array() &&
                          std::all_of(value.begin(), value.end(), [](const json& item) { return item.is_object() || item.is_array(); });
        if (list && value.size() > max_items) {
            totals.emplace_back(it.key(), value.size());
            value.erase(value.begin() + std::ptrdiff_t(max_items), value.end());
        }
        cap_lists(value, max_items);
    }
    for (const auto& [key, total] : totals)
        doc[key + "_total"] = total;
}

// [min_x, min_y, max_x, max_y] in mm.
SA::Box2 box_arg(const json& box, const std::string& what)
{
    if (!box.is_array() || box.size() != 4 || !std::all_of(box.begin(), box.end(), [](const json& v) { return v.is_number(); }))
        throw ToolFailure(what + " must be [min_x, min_y, max_x, max_y] in mm");
    const SA::Box2 out(box[0].get<double>(), box[1].get<double>(), box[2].get<double>(), box[3].get<double>());
    if (!out.defined())
        throw ToolFailure(what + ": min_x must not exceed max_x, nor min_y max_y");
    return out;
}

// ---- plate_analyze --------------------------------------------------------------------------------

// What a check's params give, else `fallback`.
double param(const json& params, const std::string& check, const char* key, double fallback)
{
    const auto it = params.find(key);
    if (it == params.end())
        return fallback;
    if (!it->is_number())
        throw ToolFailure("params." + check + "." + key + " must be a number");
    return it->get<double>();
}

// The extrusions in params.region's box: {box: [min_x, min_y, max_x, max_y], min_z, max_z, features, support_only}.
json region_report(const SA::MoveAnalysis& analysis, const json& params)
{
    if (!params.contains("box"))
        throw ToolFailure("The check region needs params.region.box: [min_x, min_y, max_x, max_y] in mm, with min_z and max_z "
                          "to bound the height");
    SA::Box3 box(box_arg(params["box"], "params.region.box"));
    box.min_z = param(params, "region", "min_z", box.min_z);
    box.max_z = param(params, "region", "max_z", box.max_z);
    if (box.min_z > box.max_z)
        throw ToolFailure("params.region: min_z must not exceed max_z");
    std::vector<std::string> features;
    for (const json& feature : params.value("features", json::array())) {
        const std::string key = feature.is_string() ? feature.get<std::string>() : std::string();
        if (key.empty() || (SA::role_from_key(key) == ExtrusionRole::erNone && key != "none"))
            throw ToolFailure("params.region.features: " + feature.dump() + " is no feature; give keys such as outer_wall, "
                              "inner_wall, sparse_infill, top_surface, bridge, support or prime_tower");
        features.push_back(key);
    }
    const bool support_only = params.contains("support_only") && params["support_only"].is_boolean() && params["support_only"].get<bool>();
    json       out          = support_only ? json(SA::support_in_box(analysis, box)) : json(SA::extrusions_in_box(analysis, box, features));
    out["support_only"]     = support_only;
    return out;
}

// What changed since the plate's previous analysed result, largest relative change first.
json diff_report(const SA::MoveAnalysis& analysis, const SA::Summary* previous, const json& params, std::size_t max_items)
{
    if (previous == nullptr)
        return {{"available", false},
                {"message", "No earlier result of this plate was analysed: diff compares with the result plate_analyze, or "
                            "plate_slice_stats with details, last read before the plate was sliced again"}};
    const SA::Summary&                after   = analysis.summary();
    const std::vector<SA::DiffEntry>  entries = SA::diff(*previous, after, param(params, "diff", "rel_tolerance", 0.001));
    json                              changes = json::array();
    for (std::size_t i = 0; i < entries.size() && i < std::max<std::size_t>(max_items, 10); ++i)
        changes.push_back(json(entries[i]));
    const auto totals = [](const SA::Summary& s) {
        return json{{"time_s", s.time_s}, {"g", s.total_weight_g}, {"layers", s.layer_count}};
    };
    return {{"available", true}, {"changes", std::move(changes)}, {"changes_total", entries.size()},
            {"before", totals(*previous)}, {"after", totals(after)}};
}

int verdict_rank(const std::string& verdict)
{
    return verdict == "problem" ? 3 : verdict == "warning" ? 2 : verdict == "ok" ? 1 : 0;
}

json analyze_plate(const json& args)
{
    Plater&            plater    = ui_plater();
    PartPlateList&     plates    = plater.get_partplate_list();
    const int          index     = named_plate(plates, args);
    const std::size_t  max_items = std::size_t(std::max(1, arg_int(args, "max_items", 5)));
    const json         params    = args.value("params", json::object());
    const SA::Summary* previous  = nullptr;
    const SA::MoveAnalysis& analysis = analysis_of(plater, index, 0, &previous);
    const Print*            print    = sliced_print(*plates.get_plate(index));
    const ObjectRefs        refs     = object_refs(plater.model(), print);

    std::optional<SA::Limits> limits;
    const auto                configured = [&]() -> const SA::Limits& {
        if (!limits)
            limits = print != nullptr ? SA::limits_from_print(*print) : SA::limits_from_config(wxGetApp().preset_bundle->full_config());
        return *limits;
    };
    const auto geometry = [&](const std::string& check) -> const Print& {
        if (print == nullptr)
            throw ToolFailure("The check " + check + " reads the sliced geometry, which " + plate_name(index) +
                              "'s print does not hold (a G-code file, or a project opened sliced); " + slice_it(index) + " again");
        return *print;
    };

    json        out{{"plate", index}};
    json        verdicts = json::object();
    std::string worst;
    for (const json& item : args.at("checks")) {
        const std::string check = item.get<std::string>();
        const json        p     = params.value(check, json::object());
        if (!p.is_object())
            throw ToolFailure("params." + check + " must be an object");
        const auto num = [&p, &check](const char* key, double fallback) { return param(p, check, key, fallback); };
        json       report;
        if (check == "flow")
            report = SA::check_flow(analysis, configured(), num("tolerance", 0.02), max_items);
        else if (check == "speeds")
            report = SA::check_speeds(analysis, configured(), num("tolerance", 0.02));
        else if (check == "cooling")
            report = SA::check_cooling(analysis, configured());
        else if (check == "supports")
            report = SA::check_supports(analysis, print, max_items);
        else if (check == "overhangs")
            report = SA::check_overhangs(analysis, print, max_items);
        else if (check == "unsupported") {
            SA::UnsupportedOptions options;
            options.tolerance_mm       = num("tolerance_mm", options.tolerance_mm);
            options.min_area_mm2       = num("min_area_mm2", options.min_area_mm2);
            options.support_gap_mm     = num("support_gap_mm", options.support_gap_mm);
            options.report_distance_mm = num("report_distance_mm", options.report_distance_mm);
            options.max_regions        = max_items;
            report                     = SA::check_unsupported(geometry(check), options);
        } else if (check == "first_layer")
            report = SA::check_first_layer(geometry(check), &analysis, num("aspect_warning", 3.));
        else if (check == "seams")
            report = SA::check_seams(analysis, num("align_distance_mm", 1.), max_items);
        else if (check == "thin_features")
            report = SA::check_thin_features(analysis, print, num("narrow_width_mm", -1.), num("min_area_mm2", 0.1), max_items);
        else if (check == "multi_material")
            report = SA::check_multi_material(analysis, print);
        else if (check == "summary") {
            report = analysis.summary();
            // The result's id, which plate already names.
            report.erase("plate_id");
        } else if (check == "region")
            report = region_report(analysis, p);
        else if (check == "diff")
            report = diff_report(analysis, previous, p, max_items);
        else
            throw ToolFailure("Unknown check " + check);
        tidy(report, refs);
        if (check != "diff")
            cap_lists(report, max_items);
        if (report.is_object() && report.contains("verdict") && report["verdict"].is_object()) {
            const std::string verdict = report["verdict"].value("verdict", std::string());
            verdicts[check]           = verdict;
            if (worst.empty() || verdict_rank(verdict) > verdict_rank(worst))
                worst = verdict;
        }
        out[check] = std::move(report);
    }
    if (!verdicts.empty()) {
        out["verdicts"] = std::move(verdicts);
        out["verdict"]  = worst;
    }
    return out;
}

// ---- plate_validate -------------------------------------------------------------------------------

json box_json(const BoundingBoxf3& box)
{
    return {{"min", {rounded(box.min.x(), 1000.), rounded(box.min.y(), 1000.), rounded(box.min.z(), 1000.)}},
            {"max", {rounded(box.max.x(), 1000.), rounded(box.max.y(), 1000.), rounded(box.max.z(), 1000.)}}};
}

std::string exception_kind(const StringObjectException& e)
{
    switch (e.type) {
    case STRING_EXCEPT_FILAMENT_NOT_MATCH_BED_TYPE: return "filament_bed_type";
    case STRING_EXCEPT_FILAMENTS_DIFFERENT_TEMP: return "filament_temperatures";
    case STRING_EXCEPT_OBJECT_COLLISION_IN_SEQ_PRINT: return "object_collision_sequential";
    case STRING_EXCEPT_OBJECT_COLLISION_IN_LAYER_PRINT: return "object_collision";
    case STRING_EXCEPT_LAYER_HEIGHT_EXCEEDS_LIMIT: return "layer_height_limit";
    default: break;
    }
    if (!e.opt_key.empty())
        return "setting";
    return e.object != nullptr ? "object" : "print";
}

// What to do about an error or warning of each kind.
std::string exception_fix(const std::string& kind, const std::string& key)
{
    if (kind == "setting")
        return "Change " + key + " (settings_get shows where it is set, settings_set changes it)";
    if (kind == "object_collision" || kind == "object_collision_sequential")
        return "Move the objects apart (object_transform, object_arrange), or print them by layer";
    if (kind == "filament_bed_type")
        return "Pick a plate type the filament supports (plate_set_settings curr_bed_type), or another filament";
    if (kind == "filament_temperatures")
        return "Use filaments of compatible temperatures on the plate, or allow mixed temperatures in the preferences";
    if (kind == "layer_height_limit")
        return "Lower layer_height, or the object's own, below the nozzle's maximum";
    if (kind == "object")
        return "Change the named object: its size, its place or its own settings";
    return {};
}

// The slicer's error or warning, with the object it names as object_list names it.
json exception_json(const StringObjectException& e, const Model& model)
{
    const std::string kind = exception_kind(e);
    json              out{{"kind", kind}, {"message", e.string}};
    const auto*       print_object = dynamic_cast<const PrintObjectBase*>(e.object);
    const auto*       instance     = dynamic_cast<const ModelInstance*>(e.object);
    const ModelObject* object      = print_object != nullptr ? print_object->model_object() :
                                     instance != nullptr     ? instance->get_object() :
                                                               dynamic_cast<const ModelObject*>(e.object);
    if (const std::optional<ObjectRef> ref = model_object_ref(model, object)) {
        out["object"]    = ref->first;
        out["object_id"] = ref->second;
        if (instance != nullptr) {
            const auto& instances = model.objects[std::size_t(ref->first)]->instances;
            for (std::size_t i = 0; i < instances.size(); ++i)
                if (instances[i]->id() == instance->id()) {
                    out["instance"]    = i;
                    out["instance_id"] = instance->id().id;
                }
        }
    }
    if (!e.opt_key.empty())
        out["key"] = e.opt_key;
    if (!e.params.empty())
        out["params"] = e.params;
    if (const std::string fix = exception_fix(kind, e.opt_key); !fix.empty())
        out["fix"] = fix;
    return out;
}

json validate_plate(const json& args)
{
    Plater& plater = ui_plater();
    if (plater.printer_technology() != ptFFF || plater.only_gcode_mode())
        throw ToolFailure("plate_validate checks the plates of an FFF project");
    if (plater.is_slicing_any())
        throw ToolFailure("Slicing is in progress; app_wait {\"for\": \"idle\"} first");
    PartPlateList& plates  = plater.get_partplate_list();
    const int      index   = named_plate(plates, args);
    PartPlate&     plate   = *plates.get_plate(index);
    const Model&   model   = plater.model();
    const bool     current = index == plates.get_curr_plate_index();
    json           errors  = json::array();
    json           warnings = json::array();

    int printable = 0;
    for (std::size_t o = 0; o < model.objects.size(); ++o) {
        const ModelObject& object = *model.objects[o];
        for (std::size_t i = 0; i < object.instances.size(); ++i) {
            if (!plate.contain_instance(int(o), int(i)))
                continue;
            printable += object.instances[i]->printable ? 1 : 0;
            if (!plate.contain_instance_totally(int(o), int(i)))
                errors.push_back({{"kind", "outside_plate"},
                                  {"message", "Object \"" + object.name + "\" is partly outside the plate"},
                                  {"object", o},
                                  {"object_id", object.id().id},
                                  {"instance", i},
                                  {"instance_id", object.instances[i]->id().id},
                                  {"box", box_json(object.instance_bounding_box(i))},
                                  {"fix", "Move it fully onto the plate or fully off it (object_transform), or scale it down"}});
        }
    }
    if (printable == 0)
        errors.push_back({{"kind", "empty_plate"},
                          {"message", "Nothing to slice: no printable object on " + plate_name(index)},
                          {"fix", "Move an object onto the plate, or make its objects printable (object_set_printable)"}});

    // The filament check the Slice button runs.
    wxString unprintable;
    if (!plate.check_filament_printable(wxGetApp().preset_bundle->full_config(), unprintable))
        errors.push_back({{"kind", "filament_not_printable"},
                          {"message", into_u8(unprintable)},
                          {"fix", "Give the objects filaments this printer's nozzles can print, or change the plate type"}});

    // The slicer's own checks, of the print the background process holds: the current plate's.
    if (current && printable > 0) {
        BackgroundSlicingProcess& process = plater.background_process();
        process.fff_print()->set_check_multi_filaments_compatibility(wxGetApp().app_config->get("enable_high_low_temp_mixed_printing") ==
                                                                     "false");
        std::vector<StringObjectException>     found;
        Polygons                               polygons;
        std::vector<std::pair<Polygon, float>> heights;
        StringObjectException                  error = process.validate(&found, &polygons, &heights);
        plater.post_process_string_object_exception(error);
        if (!error.string.empty())
            errors.push_back(exception_json(error, model));
        for (StringObjectException& warning : found) {
            plater.post_process_string_object_exception(warning);
            if (!warning.string.empty())
                warnings.push_back(exception_json(warning, model));
        }
    }
    // Why the plate's last slice was refused, unless a check above says it already.
    if (const std::string refused = plater.plate_validation_error(index); !refused.empty() &&
        std::none_of(errors.begin(), errors.end(), [&refused](const json& e) { return e.value("message", std::string()) == refused; }))
        errors.push_back({{"kind", "slice_refused"}, {"message", refused}, {"fix", "Fix what the message names, then slice again"}});

    json out{{"plate", index},       {"ok", errors.empty()},        {"errors", std::move(errors)},
             {"warnings", std::move(warnings)}, {"printable_instances", printable}, {"print_checked", current}};
    if (!current)
        out["note"] = "The slicer checks only the current plate's print; plate_select {\"plate\": " + std::to_string(index) +
                      "}, then plate_validate again, adds its checks";
    return out;
}

// ---- plate_slice_section --------------------------------------------------------------------------

json slice_section(const json& args)
{
    Plater&                 plater   = ui_plater();
    PartPlateList&          plates   = plater.get_partplate_list();
    const int               index    = named_plate(plates, args);
    const SA::MoveAnalysis& analysis = analysis_of(plater, index, 0);
    const int               count    = int(analysis.layers().size());
    const bool              by_z     = args.contains("z");
    if (by_z == args.contains("layer"))
        throw ToolFailure("Give layer or z, one of them");
    int layer = 0;
    if (by_z) {
        layer = analysis.layer_at_z(arg_double(args, "z", 0.));
        if (layer < 0)
            throw ToolFailure(plate_name(index) + " prints no layer");
    } else {
        layer = arg_int(args, "layer", 1) - 1;
        if (layer < 0 || layer >= count)
            throw ToolFailure(plate_name(index) + " has layers 1.." + std::to_string(count));
    }
    const SA::Box2 box = args.contains("box") ? box_arg(args["box"], "box") : SA::Box2();
    const double   z   = analysis.layers()[std::size_t(layer)].z;
    const Print*   print = sliced_print(*plates.get_plate(index));
    json           out{{"plate", index}, {"layer", layer + 1}, {"z", rounded(z, 1000.)}};
    out["moves"] = SA::section_from_moves(analysis, layer, box);
    if (print != nullptr)
        out["geometry"] = SA::section_from_print(*print, by_z ? arg_double(args, "z", z) : z, box);
    else {
        out["geometry"] = json();
        out["note"]     = plate_name(index) + "'s print holds no sliced geometry (a G-code file, or a project opened sliced); " +
                      slice_it(index) + " again for it";
    }
    tidy(out, object_refs(plater.model(), print));
    cap_lists(out, 20);
    // tidy() numbers the geometry's layer, an object's own, from 1 too; the reply's layer is the plate's.
    out["layer"] = layer + 1;
    return out;
}

// ---- plate_move -----------------------------------------------------------------------------------

json move_plate(const json& args)
{
    Plater& plater = ui_plater();
    if (plater.printer_technology() != ptFFF || plater.only_gcode_mode())
        throw ToolFailure("Plates are a filament (FFF) feature");
    PartPlateList& plates = plater.get_partplate_list();
    const int      count  = plates.get_plate_count();
    const int      from   = arg_int(args, "plate", -1);
    const int      to     = arg_int(args, "to", -1);
    for (const int index : {from, to})
        if (index < 0 || index >= count)
            throw ToolFailure(no_such_plate(index, count));
    if (from == to)
        throw ToolFailure("Plate " + std::to_string(from) + " is at index " + std::to_string(to) + " already");
    if (plater.is_slicing_any())
        throw ToolFailure("Slicing is in progress; app_wait {\"for\": \"idle\"} first");
    // As the plate's "move to the front" icon does, to any place.
    plater.take_snapshot("Move plate");
    if (plates.move_plate_to_index(from, to) != 0)
        throw ToolFailure("Plate " + std::to_string(from) + " was not moved");
    wxGetApp().obj_list()->reload_all_plates();
    plates.update_plates();
    plater.update();
    {
        // Selecting the moved plate loads its slice into the Preview; the move is the undo step.
        Plater::SuppressSnapshots suppress(&plater);
        plater.select_plate(to);
    }
    json items = json::array();
    for (int i = 0; i < plates.get_plate_count(); ++i)
        items.push_back({{"index", i}, {"name", plates.get_plate(i)->get_plate_name()}});
    return {{"plate", to}, {"from", from}, {"current", plates.get_curr_plate_index()}, {"plates", std::move(items)}};
}

// ---- plate_slice_stats's parts --------------------------------------------------------------------

// The slicer's warnings on the plate's print and result, as the notifications show them.
json slice_warnings(Plater& plater, PartPlate& plate, const GCodeProcessorResult& result)
{
    json         out   = json::array();
    const Model& model = plater.model();
    if (const Print* print = plate.fff_print()) {
        const auto add = [&](const PrintStateBase::StateWithWarnings& state, const ObjectBase* object) {
            for (const PrintStateBase::Warning& warning : state.warnings) {
                if (!warning.current)
                    continue;
                json entry{{"level", warning.level == PrintStateBase::WarningLevel::CRITICAL ? "critical" : "warning"},
                           {"message", warning.message}};
                if (const auto* print_object = dynamic_cast<const PrintObjectBase*>(object))
                    if (const std::optional<ObjectRef> ref = model_object_ref(model, print_object->model_object())) {
                        entry["object"]    = ref->first;
                        entry["object_id"] = ref->second;
                    }
                out.push_back(std::move(entry));
            }
        };
        for (int step = 0; step < int(psCount); ++step)
            add(print->step_state_with_warnings(PrintStep(step)), nullptr);
        for (const PrintObject* object : print->objects())
            for (int step = 0; step < int(posCount); ++step)
                add(object->step_state_with_warnings(PrintObjectStep(step)), object);
    }
    for (const GCodeProcessorResult::SliceWarning& warning : result.warnings) {
        // The processor keeps some warnings as codes, which the notifications word.
        GCodeProcessorResult::SliceWarning copy = warning;
        const std::string                  text = into_u8(Plater::get_slice_warning_string(copy));
        if (text.empty())
            continue;
        json entry{{"level", warning.level >= 2 ? "error" : warning.level == 1 ? "warning" : "tip"}, {"message", text}};
        if (!warning.error_code.empty())
            entry["code"] = warning.error_code;
        else if (text != warning.msg)
            entry["code"] = warning.msg;
        if (!warning.params.empty())
            entry["params"] = warning.params;
        out.push_back(std::move(entry));
    }
    if (result.toolpath_outside)
        out.push_back({{"level", "error"},
                       {"kind", "toolpath_outside"},
                       {"message", "A toolpath goes outside the printable area"},
                       {"fix", "Move the objects or the prime tower inward, or narrow the brim and skirt"}});
    if (result.conflict_result) {
        const auto& conflict = *result.conflict_result;
        json        entry{{"level", "warning"},
                          {"kind", "toolpath_conflict"},
                          {"message", "The toolpaths of \"" + conflict._objName1 + "\" and \"" + conflict._objName2 + "\" conflict at z " +
                                          mm(conflict._height) + " mm"},
                          {"z", rounded(conflict._height, 1000.)},
                          {"objects", json::array({conflict._objName1, conflict._objName2})},
                          {"fix", "Move the objects, or the prime tower, apart"}};
        if (conflict.layer >= 0)
            entry["layer"] = conflict.layer + 1;
        out.push_back(std::move(entry));
    }
    if (const int code = result.gcode_check_result.error_code; code != 0) {
        std::vector<std::string> what;
        if (code & 0b00001)
            what.emplace_back("an object is outside the area a nozzle can reach");
        if (code & 0b00010)
            what.emplace_back("an object is higher than a nozzle can reach");
        if (code & 0b00100)
            what.emplace_back("toolpaths leave the plate's printable area");
        if (code & 0b01000)
            what.emplace_back("toolpaths exceed the printable height");
        if (code & 0b10000)
            what.emplace_back("toolpaths enter the wrapping detection area");
        std::string message = "The G-code check failed";
        for (std::size_t i = 0; i < what.size(); ++i)
            message += (i == 0 ? ": " : "; ") + what[i];
        out.push_back({{"level", "error"},
                       {"kind", "printable_area"},
                       {"code", code},
                       {"message", message},
                       {"fix", "Move or scale the objects, or give them filaments of the nozzle that reaches them"}});
    }
    if (!result.filament_printable_reuslt.conflict_filament.empty()) {
        json slots = json::array();
        for (const int filament : result.filament_printable_reuslt.conflict_filament)
            slots.push_back(filament + 1);
        out.push_back({{"level", "error"},
                       {"kind", "filament_not_printable"},
                       {"filaments", std::move(slots)},
                       {"message", "Filaments the plate type or the nozzles cannot print"},
                       {"fix", "Change the plate type or the filaments"}});
    }
    return out;
}

// The statistics' name of an analysis' feature key: the Line Type legend's.
std::string feature_name(const std::string& key) { return ExtrusionEntity::role_to_string(SA::role_from_key(key)); }

// The extent of the plate's extrusions.
json toolpath_box(const GCodeProcessorResult& result)
{
    BoundingBoxf3 box;
    for (const GCodeProcessorResult::MoveVertex& move : result.moves)
        if (move.type == EMoveType::Extrude && !move.internal_only)
            box.merge(Vec3d(move.position.cast<double>()));
    return box.defined ? box_json(box) : json();
}

// Replaces the normal-mode times of `out` with the silent mode's.
void silent_times(json& out, const SA::MoveAnalysis& silent, double total)
{
    const auto share = [total](double seconds) { return total > 0. ? rounded(100. * seconds / total, 10.) : 0.; };
    if (out.contains("features")) {
        json& features = out["features"];
        for (auto it = features.begin(); it != features.end(); ++it)
            if (it.key() != "Travel") {
                it.value()["time_s"]  = 0.;
                it.value()["percent"] = 0.;
            }
        for (const SA::RoleStats& role : silent.summary().roles)
            if (features.contains(feature_name(role.role))) {
                json& row      = features[feature_name(role.role)];
                row["time_s"]  = rounded(role.time_s, 100.);
                row["percent"] = share(role.time_s);
            }
        if (features.contains("Travel")) {
            features["Travel"]["time_s"]  = rounded(silent.summary().travel_time_s, 100.);
            features["Travel"]["percent"] = share(silent.summary().travel_time_s);
        }
    }
    if (out.contains("layers"))
        for (json& item : out["layers"]["items"]) {
            const std::size_t layer = item.at("layer").get<std::size_t>() - 1;
            if (layer >= silent.layers().size())
                continue;
            const SA::LayerRow& row = silent.layers()[layer];
            item["time_s"]          = rounded(row.time_s, 100.);
            if (item.contains("features"))
                for (const SA::LayerRoleStats& role : row.roles)
                    if (item["features"].contains(feature_name(role.role)))
                        item["features"][feature_name(role.role)] = rounded(role.time_s, 100.);
        }
    out["time_mode"] = "silent";
}

// Lengths, volumes and boxes beside what the statistics give.
void add_details(json& out, const SA::MoveAnalysis& analysis, const GCodeProcessorResult& result)
{
    const SA::Summary& summary = analysis.summary();
    json&              totals  = out["summary"];
    totals["layer_heights"]    = {{"first", rounded(summary.first_layer_height, 1000.)},
                                  {"common", rounded(summary.layer_height, 1000.)},
                                  {"min", rounded(summary.min_layer_height, 1000.)},
                                  {"max", rounded(summary.max_layer_height, 1000.)}};
    totals["extruder_changes"] = summary.extruder_changes;
    totals["tower_mm3"]        = rounded(summary.wipe_tower_mm3, 10.);
    totals["flush_mm3"]        = rounded(summary.flush_mm3, 10.);
    totals["toolpath_box"]     = toolpath_box(result);
    if (out.contains("features"))
        for (const SA::RoleStats& role : summary.roles)
            if (out["features"].contains(feature_name(role.role))) {
                json& row  = out["features"][feature_name(role.role)];
                row["mm"]  = rounded(role.length_mm, 10.);
                row["mm3"] = rounded(role.volume_mm3, 10.);
            }
    if (out.contains("objects"))
        for (json& item : out["objects"])
            for (const SA::ObjectStats& object : summary.objects)
                if (object.name == item.value("name", std::string()) && object.instance == item.value("instance", -1)) {
                    item["mm3"]         = rounded(object.volume_mm3, 10.);
                    item["support_mm3"] = rounded(object.support_mm3, 10.);
                    item["box"]         = object.box.defined() ?
                                              json{{"min", {rounded(object.box.min_x, 1000.), rounded(object.box.min_y, 1000.)}},
                                                   {"max", {rounded(object.box.max_x, 1000.), rounded(object.box.max_y, 1000.)}}} :
                                              json();
                    item["min_z"] = rounded(object.min_z, 1000.);
                    item["max_z"] = rounded(object.max_z, 1000.);
                    break;
                }
    if (out.contains("layers"))
        for (json& item : out["layers"]["items"]) {
            const std::size_t layer = item.at("layer").get<std::size_t>() - 1;
            if (layer >= analysis.layers().size())
                continue;
            const SA::LayerRow& row = analysis.layers()[layer];
            item["mm3"]             = rounded(row.volume_mm3, 1000.);
            item["max_flow"]        = rounded(row.max_flow, 100.);
            item["max_speed"]       = rounded(row.max_speed, 10.);
            item["fan"]             = {rounded(row.fan_min, 1.), rounded(row.fan_max, 1.)};
            item["temp"]            = {rounded(row.temp_min, 1.), rounded(row.temp_max, 1.)};
            item["tool_changes"]    = row.tool_changes;
            const std::pair<bool, const char*> flags[] = {{row.has_support, "support"},
                                                          {row.has_bridge, "bridge"},
                                                          {row.has_overhang_wall, "overhang_wall"},
                                                          {row.has_ironing, "ironing"},
                                                          {row.has_gap_fill, "gap_fill"}};
            json has = json::array();
            for (const auto& [flag, name] : flags)
                if (flag)
                    has.push_back(name);
            item["has"] = std::move(has);
        }
}

// Each filament slot the plate uses, by volume.
json filament_volumes(const SA::MoveAnalysis& analysis)
{
    json out = json::array();
    for (const SA::FilamentStats& filament : analysis.summary().filaments)
        out.push_back({{"slot", filament.filament + 1},
                       {"mm3", rounded(filament.total_mm3, 10.)},
                       {"model_mm3", rounded(filament.model_mm3, 10.)},
                       {"support_mm3", rounded(filament.support_mm3, 10.)},
                       {"tower_mm3", rounded(filament.wipe_tower_mm3, 10.)},
                       {"flush_mm3", rounded(filament.flush_mm3, 10.)},
                       {"m", rounded(filament.length_mm / 1000., 100.)},
                       {"g", rounded(filament.weight_g, 100.)},
                       {"cost", rounded(filament.cost, 100.)},
                       {"diameter_mm", filament.diameter_mm},
                       {"density", filament.density}});
    return out;
}

} // namespace

json plate_slice_state(int index)
{
    Plater&    plater = ui_plater();
    PartPlate& plate  = *plater.get_partplate_list().get_plate(index);
    // The plate's last run: the plater numbers them and keeps the recent ones.
    std::optional<Plater::SliceRun> last;
    const std::uint64_t             newest = plater.slice_run_seq();
    for (std::uint64_t seq = newest; seq > 0 && newest - seq < 1024 && !last; --seq)
        if (std::optional<Plater::SliceRun> run = plater.slice_run(seq); run && run->plate == index)
            last = run;
    json        out = json::object();
    std::string state, reason;
    if (plater.is_slicing_any() && last && !last->finished) {
        state          = "slicing";
        out["percent"] = rounded(std::max(0.f, plate.get_slicing_percent()), 1.);
    } else if (!plate.has_printable_instances())
        state = "empty";
    else if (plate.is_slice_result_valid())
        state = "sliced";
    else if (last && last->finished && !last->ok && !last->cancelled) {
        state  = "failed";
        reason = last->error;
    } else if (const std::string refused = plater.plate_validation_error(index); !refused.empty() || plate.is_apply_result_invalid()) {
        state  = "invalid";
        reason = refused.empty() ? "The plate does not pass validation; plate_validate lists why" : refused;
    } else if (last && last->ok) {
        state  = "invalidated";
        reason = "The project changed after the last slice; slice again";
    } else if (last && last->cancelled)
        state = "cancelled";
    else
        state = "not_sliced";
    out["state"] = state;
    if (!reason.empty())
        out["reason"] = reason;
    return out;
}

json plate_prime_tower(int index)
{
    Plater&     plater = ui_plater();
    GLCanvas3D* canvas = plater.get_view3D_canvas3D();
    if (canvas == nullptr)
        return json();
    // The Prepare view's tower of plate i is the volume of object 1000 + i.
    for (const GLVolume* volume : canvas->get_volumes().volumes) {
        if (!volume->is_wipe_tower || volume->object_idx() != 1000 + index)
            continue;
        const BoundingBoxf3& box   = volume->transformed_convex_hull_bounding_box();
        const Print*         print = plater.get_partplate_list().get_plate(index)->fff_print();
        const bool sliced = print != nullptr && print->is_step_done(psWipeTower) && print->wipe_tower_data().wipe_tower_mesh_data.has_value();
        return {{"min", {rounded(box.min.x(), 1000.), rounded(box.min.y(), 1000.)}},
                {"max", {rounded(box.max.x(), 1000.), rounded(box.max.y(), 1000.)}},
                {"size", {rounded(box.size().x(), 1000.), rounded(box.size().y(), 1000.)}},
                {"height", rounded(box.size().z(), 1000.)},
                {"source", sliced ? "sliced" : "estimate"}};
    }
    return json();
}

json every_layer(const json& layers, const json& args)
{
    const int every = arg_int(args, "every", 1);
    if (every <= 1)
        return layers;
    json out = json::array();
    for (std::size_t i = 0; i < layers.size(); i += std::size_t(every))
        out.push_back(layers[i]);
    return out;
}

void extend_slice_stats(json& out, const json& args, int plate)
{
    const json  include = args.value("include", json::array());
    const auto  wants   = [&include](const std::string& part) { return std::find(include.begin(), include.end(), part) != include.end(); };
    const bool  silent  = arg_string(args, "time_mode", "normal") == "silent";
    if (!silent && !wants("details") && !wants("filaments") && !wants("warnings"))
        return;
    Plater&                     plater = ui_plater();
    const GCodeProcessorResult& result = sliced_result(plater, plate);
    if (silent) {
        const auto   stealth = static_cast<std::size_t>(PrintEstimatedStatistics::ETimeMode::Stealth);
        const double total   = result.print_statistics.modes[stealth].time;
        if (total <= 0.)
            throw ToolFailure("The printer gives no silent-mode estimate; time_mode \"normal\" reads the times");
        silent_times(out, analysis_of(plater, plate, 1), total);
    }
    if (wants("details"))
        add_details(out, analysis_of(plater, plate, 0), result);
    if (wants("filaments"))
        out["filaments"] = filament_volumes(analysis_of(plater, plate, 0));
    if (wants("warnings"))
        out["warnings"] = slice_warnings(plater, *plater.get_partplate_list().get_plate(plate), result);
}

void register_plate_analysis_tools(CommandCatalog& catalog)
{
    const json plate_prop = {{"type", "integer"}, {"minimum", 0}, {"description", "Plate index; default: the current plate."}};

    json checks = array_prop({{"type", "string"}, {"enum", kChecks}}, "The checks to run, in this order.");
    checks["minItems"] = 1;
    catalog.add(inspect_tool(
        "plate_analyze", L("Analyze a sliced plate"),
        "Printability checks of a sliced plate, from its G-code moves and its sliced geometry, each with a verdict (ok, warning, "
        "problem or not_applicable) and the worst places (layer, z, x, y, object): flow (volumetric flow against "
        "filament_max_volumetric_speed), speeds (commanded against configured), cooling (layer times against the slow-down and "
        "fan thresholds), supports (amount, layers, clusters, contact area per object), overhangs (bridges, overhang walls, "
        "longest bridge, overhang bands), unsupported (islands with nothing below), first_layer (contact area, footprint, aspect "
        "ratio, brim and raft), seams (count, direction and alignment per object), thin_features (gap fill, narrow walls, "
        "features lost), multi_material (tool changes, flush, prime tower), summary (totals per feature, filament and object), "
        "region (what is printed in params.region.box `[min_x, min_y, max_x, max_y]`, with min_z, max_z, features and "
        "support_only), diff (what changed since the plate's result analysed before, largest relative change first). params "
        "per check, e.g. `{\"flow\": {\"tolerance\": 0.05}}`. Unsupported and first_layer need the plate's sliced geometry, "
        "which a G-code file or a project opened sliced lacks. Positions are bed coordinates, layers and filament slots "
        "1-based. Reply: plate, one entry per check, verdicts and verdict (the worst); lists are capped at max_items, with "
        "<name>_total.",
        object_schema({{"plate", plate_prop},
                       {"checks", std::move(checks)},
                       {"params", {{"type", "object"}, {"description", "Each check's parameters, keyed by the check's name."}}},
                       {"max_items",
                        {{"type", "integer"}, {"minimum", 1}, {"maximum", 50}, {"description", "Entries per list (default 5)."}}}},
                      {"checks"}),
        [](const json& args, ToolContext& ctx) { return ToolResult::ok(ctx.run_ui([&] { return analyze_plate(args); })); }));

    catalog.add(inspect_tool(
        "plate_validate", L("Validate a plate"),
        "What keeps a plate from slicing, from the checks the Slice button runs, without slicing: objects partly outside the "
        "plate, a plate with nothing printable, filaments the plate cannot print, the slicer's own checks of the current plate's "
        "print (settings, collisions, filament and plate type, temperatures, layer height), and why its last slice was refused. "
        "Each error and warning has kind, message, the object (object_list's index and id) or setting key it names, and fix. "
        "Waits for a pending change to reach the slicer. Reply: plate, ok, errors, warnings, printable_instances and "
        "print_checked (false for a plate other than the current one, whose print the slicer does not hold).",
        object_schema({{"plate", plate_prop}}),
        [](const json& args, ToolContext& ctx) {
            // A change reaches the slicer when the background process's timer fires.
            poll_ui(
                ctx, [] { return ui_plater().is_background_process_update_scheduled() ? json() : json(true); }, std::chrono::seconds(5),
                "the last change to reach the slicer");
            return ToolResult::ok(ctx.run_ui([&] { return validate_plate(args); }));
        }));

    catalog.add(inspect_tool(
        "plate_slice_section", L("Read a layer's cross-section"),
        "One layer of a sliced plate, by layer (1-based, as the Preview's layer slider) or by z (the nearest printed layer), "
        "within an XY box `[min_x, min_y, max_x, max_y]` in bed coordinates, else the whole plate. moves, from the G-code: "
        "length, volume and mean width per feature, length per filament slot, and the area extruded. geometry, from the "
        "sliced layer: island area and count, wall count, width and thickness, infill area and its measured density, and the "
        "regions there with their infill pattern, density and wall loops; null for a print without sliced geometry. Lists "
        "are capped at 20. Reply: plate, layer, z, moves, geometry.",
        object_schema({{"plate", plate_prop},
                       {"layer", {{"type", "integer"}, {"minimum", 1}, {"description", "1-based, as the Preview's layer slider."}}},
                       {"z", {{"type", "number"}, {"description", "mm: the printed layer nearest to it."}}},
                       {"box",
                        {{"type", "array"},
                         {"items", {{"type", "number"}}},
                         {"minItems", 4},
                         {"maxItems", 4},
                         {"description", "`[min_x, min_y, max_x, max_y]` in mm; default the whole plate."}}}}),
        [](const json& args, ToolContext& ctx) { return ToolResult::ok(ctx.run_ui([&] { return slice_section(args); })); }));

    catalog.add(mutate_tool(
        "plate_move", L("Move a plate"),
        "Move a plate to another place in the plate order, as the plate's \"move to the front\" icon does for the first place: "
        "the plates between move up or down one, each keeping its objects, settings, prime tower position and layer G-codes, "
        "and the moved plate becomes current. Refused while slicing. One undo step. Reply: plate (its new index), from, "
        "current and plates (each plate afterwards: index and name).",
        object_schema({{"plate", {{"type", "integer"}, {"minimum", 0}, {"description", "The plate to move."}}},
                       {"to", {{"type", "integer"}, {"minimum", 0}, {"description", "Its new index."}}}},
                      {"plate", "to"}),
        [](const json& args, ToolContext& ctx) {
            json out = ctx.run_ui([&] { return move_plate(args); });
            settle(ctx);
            return ToolResult::ok(std::move(out));
        }));
}

}}} // namespace Slic3r::GUI::Mcp
