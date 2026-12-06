#include "AppRelease.hpp"
#include "Semver.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <boost/optional/optional.hpp>

namespace Slic3r {

std::optional<AppRelease> AppRelease::parse_tag(std::string_view tag)
{
    if (!tag.empty() && (tag.front() == 'v' || tag.front() == 'V'))
        tag.remove_prefix(1);

    AppRelease release;
    static constexpr std::string_view build_marker = "-bambu.";
    const size_t marker = tag.rfind(build_marker);
    if (marker != std::string_view::npos) {
        const std::string_view number = tag.substr(marker + build_marker.size());
        if (!number.empty() && number.size() <= 9 &&
            std::all_of(number.begin(), number.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
            release.build = std::stoi(std::string(number));
            tag = tag.substr(0, marker);
        }
    }

    const boost::optional<Semver> version = Semver::parse(std::string(tag));
    if (!version)
        return std::nullopt;
    release.version = *version;
    return release;
}

bool AppRelease::is_newer_than(const AppRelease& current) const
{
    if (current.version < version)
        return true;
    if (version < current.version || current.build == unknown_build)
        return false;
    return build > current.build;
}

std::string find_release_asset(const std::vector<ReleaseAsset>& assets, std::string_view token, std::string_view suffix)
{
    for (const ReleaseAsset& asset : assets) {
        const std::string_view name = asset.name;
        if (name.find(token) != std::string_view::npos && name.size() >= suffix.size() &&
            name.substr(name.size() - suffix.size()) == suffix)
            return asset.url;
    }
    return {};
}

} // namespace Slic3r
