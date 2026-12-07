#include "ProjectLoadGuard.hpp"

#include "McpConfigGuard.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Tab.hpp"

#include "libslic3r/Config.hpp"
#include "libslic3r/CustomGCode.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp { namespace LoadGuard {

using nlohmann::json;

namespace {

PresetCollection& collection(Preset::Type type)
{
    PresetBundle& bundle = *wxGetApp().preset_bundle;
    return type == Preset::TYPE_PRINT ? bundle.prints : type == Preset::TYPE_FILAMENT ? bundle.filaments : bundle.printers;
}

const char* type_name(Preset::Type type)
{
    return type == Preset::TYPE_PRINT ? "process" : type == Preset::TYPE_FILAMENT ? "filament" : "printer";
}

const std::set<std::string>& names_of(const Library& library, Preset::Type type)
{
    return type == Preset::TYPE_PRINT ? library.print : type == Preset::TYPE_FILAMENT ? library.filament : library.printer;
}

// A preset of the user's library before the load, not one a project file brought.
bool from_library(const Preset& preset, const std::set<std::string>& names)
{
    return !preset.is_project_embedded && !preset.is_external && names.count(preset.name) != 0;
}

// The config a preset's values must match: the preset itself when it is the user's, else its nearest ancestor that
// is; null (the defaults) when none is.
const DynamicPrintConfig* reference(const PresetCollection& presets, const Preset& preset, const std::set<std::string>& names)
{
    const Preset* current = &preset;
    for (int depth = 0; current != nullptr && depth < 32; ++depth) {
        if (from_library(*current, names))
            return &current->config;
        current = presets.get_preset_parent(*current);
    }
    return nullptr;
}

// `key` of `config` serialized; the default value where `config` is null or lacks the key.
std::string value_text(const DynamicPrintConfig* config, const std::string& key)
{
    const ConfigOption* option = config != nullptr ? config->option(key) : nullptr;
    if (option == nullptr) {
        const ConfigOptionDef* def = print_config_def.get(key);
        if (def != nullptr && def->default_value)
            option = def->default_value.get();
    }
    return option != nullptr ? option->serialize() : std::string();
}

bool resettable(GuardedKind kind) { return kind == GuardedKind::Script || kind == GuardedKind::Plugin || kind == GuardedKind::Network; }

// A preset in use: the saved preset, as the collection holds it, and the values in effect (the edited copy for the
// selected preset).
struct InUse
{
    Preset::Type type;
    int          slot; // the filament slot, 1-based; 0 otherwise
    Preset*      saved;
    Preset*      effective;
};

std::vector<InUse> presets_in_use()
{
    std::vector<InUse> out;
    for (Preset::Type type : {Preset::TYPE_PRINT, Preset::TYPE_PRINTER}) {
        PresetCollection& presets = collection(type);
        out.push_back({type, 0, &presets.get_selected_preset(), &presets.get_edited_preset()});
    }
    PresetBundle&     bundle    = *wxGetApp().preset_bundle;
    PresetCollection& filaments = bundle.filaments;
    for (std::size_t i = 0; i < bundle.filament_presets.size(); ++i) {
        Preset* saved     = filaments.find_preset(bundle.filament_presets[i], false, true);
        Preset* effective = filaments.find_preset(bundle.filament_presets[i], false, false);
        if (saved != nullptr && effective != nullptr)
            out.push_back({Preset::TYPE_FILAMENT, int(i) + 1, saved, effective});
    }
    return out;
}

} // namespace

Library snapshot()
{
    Library library;
    for (Preset::Type type : {Preset::TYPE_PRINT, Preset::TYPE_FILAMENT, Preset::TYPE_PRINTER}) {
        std::set<std::string>& names = type == Preset::TYPE_PRINT ? library.print : type == Preset::TYPE_FILAMENT ? library.filament : library.printer;
        for (const Preset& preset : collection(type).get_presets())
            if (!preset.is_project_embedded && !preset.is_external)
                names.insert(preset.name);
    }
    const DynamicPrintConfig& project = wxGetApp().preset_bundle->project_config;
    for (const std::string& key : project.keys())
        if (guarded_kind(key) == GuardedKind::Code)
            library.project_code[key] = value_text(&project, key);
    return library;
}

json to_json(const std::vector<Finding>& findings)
{
    json out = json::array();
    for (const Finding& f : findings) {
        json item{{"scope", f.scope}, {"key", f.key}, {"kind", guarded_kind_name(f.kind)}};
        if (!f.owner.empty())
            item["name"] = f.owner;
        if (f.slot > 0)
            item[f.scope == "plate" ? "plate" : "filament_slot"] = f.slot;
        out.push_back(std::move(item));
    }
    return out;
}

std::vector<Finding> foreign_code(const Library& library, const Model& model)
{
    std::vector<Finding> out;
    for (const InUse& use : presets_in_use()) {
        const DynamicPrintConfig* ref = reference(collection(use.type), *use.saved, names_of(library, use.type));
        for (const std::string& key : use.effective->config.keys())
            if (guarded_kind(key) == GuardedKind::Code && value_text(&use.effective->config, key) != value_text(ref, key))
                out.push_back({type_name(use.type), use.saved->name, key, GuardedKind::Code, use.slot});
    }
    const DynamicPrintConfig& project = wxGetApp().preset_bundle->project_config;
    for (const std::string& key : project.keys())
        if (guarded_kind(key) == GuardedKind::Code) {
            const auto        before = library.project_code.find(key);
            const std::string now    = value_text(&project, key);
            if (before == library.project_code.end() ? now != value_text(nullptr, key) : now != before->second)
                out.push_back({"project", std::string(), key, GuardedKind::Code, 0});
        }
    // Custom G-code inserted at a layer (the preview's Add Custom G-code): text the file brought.
    for (const auto& [plate, info] : model.plates_custom_gcodes)
        for (const CustomGCode::Item& item : info.gcodes)
            if (item.type == CustomGCode::Custom && !item.extra.empty()) {
                out.push_back({"plate", std::string(), "custom_gcode", GuardedKind::Code, plate + 1});
                break;
            }
    return out;
}

std::vector<Finding> reset_unsafe(const Library& library)
{
    std::vector<Finding> out;
    for (const InUse& use : presets_in_use()) {
        PresetCollection&            presets = collection(use.type);
        const std::set<std::string>& names   = names_of(library, use.type);
        const DynamicPrintConfig*    ref     = reference(presets, *use.saved, names);
        // A copy: the reference may be the saved preset itself, which step 1 does not change then.
        const DynamicPrintConfig  ref_copy  = ref != nullptr ? *ref : DynamicPrintConfig();
        const DynamicPrintConfig* want_from = ref != nullptr ? &ref_copy : nullptr;
        std::set<std::string>     reported;
        const auto                report = [&](const std::string& key, GuardedKind kind) {
            if (reported.insert(key).second)
                out.push_back({type_name(use.type), use.saved->name, key, kind, use.slot});
        };
        // 1. The preset that came with the file: its saved values, so that discarding the edits keeps them out.
        if (!from_library(*use.saved, names))
            for (const std::string& key : use.saved->config.keys()) {
                const GuardedKind kind = guarded_kind(key);
                if (!resettable(kind))
                    continue;
                const std::string want = value_text(want_from, key);
                if (value_text(&use.saved->config, key) != want) {
                    use.saved->config.set_deserialize_strict(key, want);
                    report(key, kind);
                }
            }
        // 2. The values in effect: the unsaved edits the load made.
        std::vector<std::pair<std::string, std::string>> edits;
        for (const std::string& key : use.effective->config.keys()) {
            const GuardedKind kind = guarded_kind(key);
            if (!resettable(kind))
                continue;
            const std::string want = value_text(want_from, key);
            if (value_text(&use.effective->config, key) != want) {
                edits.emplace_back(key, want);
                report(key, kind);
            }
        }
        // A preset that is not the edited copy (a filament slot the tab is not on) was changed by step 1.
        if (edits.empty() || use.effective == use.saved)
            continue;
        Tab* tab = wxGetApp().get_tab(use.type);
        if (use.type == Preset::TYPE_FILAMENT) {
            // The filament tab edits one slot's preset: the values go in directly, and the tab shows them.
            for (const auto& [key, value] : edits)
                use.effective->config.set_deserialize_strict(key, value);
            if (tab != nullptr) {
                tab->reload_config();
                tab->update_dirty();
            }
        } else if (tab != nullptr)
            tab->apply_preset_config_values(edits);
        else
            for (const auto& [key, value] : edits)
                use.effective->config.set_deserialize_strict(key, value);
    }
    return out;
}

std::vector<Finding> strip_model(Model& model, std::size_t first_object, bool keep_code)
{
    std::vector<Finding> out;
    const auto           strip = [&](ModelConfig& config, const char* scope, const std::string& owner) {
        for (const std::string& key : config.keys()) {
            const GuardedKind kind = guarded_kind(key);
            if (kind == GuardedKind::None || (keep_code && kind == GuardedKind::Code))
                continue;
            config.erase(key);
            out.push_back({scope, owner, key, kind, 0});
        }
    };
    for (std::size_t o = first_object; o < model.objects.size(); ++o) {
        ModelObject* object = model.objects[o];
        strip(object->config, "object", object->name);
        for (ModelVolume* volume : object->volumes)
            strip(volume->config, "part", volume->name);
        for (auto& range : object->layer_config_ranges)
            strip(range.second, "layer range", object->name);
    }
    return out;
}

}}}} // namespace Slic3r::GUI::Mcp::LoadGuard
