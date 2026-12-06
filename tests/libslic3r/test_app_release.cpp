#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "libslic3r/AppRelease.hpp"
#include "libslic3r/Semver.hpp"

#include <optional>
#include <string>
#include <tuple>
#include <vector>

using namespace Slic3r;

TEST_CASE("A release tag splits into the application version and the build number", "[AppRelease]") {
    const std::optional<AppRelease> release = AppRelease::parse_tag("v2.6.0-dev-bambu.12");
    REQUIRE(release);
    CHECK(release->version == Semver("2.6.0-dev"));
    CHECK(release->build == 12);

    const std::optional<AppRelease> plain = AppRelease::parse_tag("2.5.1");
    REQUIRE(plain);
    CHECK(plain->version == Semver("2.5.1"));
    CHECK(plain->build == 0);
}

TEST_CASE("A tag that names no version is not a release", "[AppRelease]") {
    const std::string tag = GENERATE("", "master", "v", "build-45691818035", "vnext-bambu.3");
    INFO(tag);
    CHECK_FALSE(AppRelease::parse_tag(tag));
}

TEST_CASE("Releases order by application version, then by build number", "[AppRelease]") {
    const auto [older, newer] = GENERATE(table<std::string, std::string>({
        { "v2.6.0-dev-bambu.1", "v2.6.0-dev-bambu.2" },
        { "v2.6.0-dev-bambu.9", "v2.6.0-dev-bambu.10" },
        { "v2.5.1-bambu.7",     "v2.6.0-dev-bambu.1" },
        { "v2.6.0-dev-bambu.5", "v2.6.0-bambu.1" },
        { "v2.6.0-dev",         "v2.6.0-dev-bambu.1" },
    }));
    INFO(older << " < " << newer);
    const std::optional<AppRelease> lo = AppRelease::parse_tag(older);
    const std::optional<AppRelease> hi = AppRelease::parse_tag(newer);
    REQUIRE(lo);
    REQUIRE(hi);
    CHECK(hi->is_newer_than(*lo));
    CHECK_FALSE(lo->is_newer_than(*hi));
}

TEST_CASE("A release is not newer than itself", "[AppRelease]") {
    const std::optional<AppRelease> release = AppRelease::parse_tag("v2.6.0-dev-bambu.3");
    REQUIRE(release);
    CHECK_FALSE(release->is_newer_than(*release));
}

TEST_CASE("A build that does not know its release is offered only a newer application version", "[AppRelease]") {
    AppRelease local;
    local.version = Semver("2.6.0-dev");
    local.build   = AppRelease::unknown_build;

    const std::optional<AppRelease> same_version = AppRelease::parse_tag("v2.6.0-dev-bambu.4");
    const std::optional<AppRelease> next_version = AppRelease::parse_tag("v2.6.0-bambu.1");
    REQUIRE(same_version);
    REQUIRE(next_version);
    CHECK_FALSE(same_version->is_newer_than(local));
    CHECK(next_version->is_newer_than(local));
}

TEST_CASE("The update asset is the one whose name has the platform and the package kind", "[AppRelease]") {
    const std::vector<ReleaseAsset> assets = {
        { "OrcaSlicer_BambuBridge_macOS_arm64_v2.6.0-dev-bambu.1.dmg.sha256", "dmg-sha" },
        { "OrcaSlicer_BambuBridge_macOS_arm64_v2.6.0-dev-bambu.1.dmg", "dmg" },
        { "OrcaSlicer_BambuBridge_Windows_x64_v2.6.0-dev-bambu.1_portable.zip", "zip" },
        { "OrcaSlicer_BambuBridge_Windows_x64_v2.6.0-dev-bambu.1_setup.exe.sha256", "setup-sha" },
        { "OrcaSlicer_BambuBridge_Windows_x64_v2.6.0-dev-bambu.1_setup.exe", "setup" },
    };
    CHECK(find_release_asset(assets, "_Windows_x64_", "_setup.exe") == "setup");
    CHECK(find_release_asset(assets, "_Windows_x64_", "_portable.zip") == "zip");
    CHECK(find_release_asset(assets, "_macOS_arm64_", ".dmg") == "dmg");
    CHECK(find_release_asset(assets, "_macOS_x86_64_", ".dmg").empty());
}
