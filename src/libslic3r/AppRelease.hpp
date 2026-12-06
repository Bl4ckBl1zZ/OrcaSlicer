#pragma once

#include "Semver.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Slic3r {

// A release of the application on GitHub, named by its git tag: v<application version>[-bambu.<n>].
// CI tags every build of a version with the next <n> (v2.6.0-dev-bambu.1, v2.6.0-dev-bambu.2, ...),
// so the application version alone cannot tell two builds apart; <n> orders the builds of a version.
struct AppRelease
{
    // The <n> of a build that does not know which release it is: a local build or a manual CI run.
    static constexpr int unknown_build = -1;

    Semver version;    // the application version (SoftFever_VERSION) the release was built from
    int    build = 0;  // <n> of -bambu.<n>; 0 for a tag without it

    // The release a tag names, with or without the leading "v". Empty for a tag that names no version.
    static std::optional<AppRelease> parse_tag(std::string_view tag);

    // True when this release is newer than `current`: a newer application version, or a later build
    // of the same one. A build of unknown_build is newer only than an older application version, so a
    // local build is not offered the releases of its own version.
    bool is_newer_than(const AppRelease& current) const;
};

struct ReleaseAsset
{
    std::string name;
    std::string url;
};

// The URL of the first asset whose name contains `token` and ends with `suffix`; empty if there is none.
std::string find_release_asset(const std::vector<ReleaseAsset>& assets, std::string_view token, std::string_view suffix);

} // namespace Slic3r
