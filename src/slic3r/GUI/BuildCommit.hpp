#pragma once

// Read these rather than including git_commit_hash.h, which changes with every
// commit and rebuilds everything that includes it.

namespace Slic3r { namespace GUI {

// The commit alone, safe to use in a commit URL.
extern const char *const build_commit_hash;

// The same, with "-dirty" when the build had uncommitted changes. Use this
// wherever the build is shown to a person.
extern const char *const build_commit_label;

// Orca: the GitHub release this build was published as (v<version>[-bambu.<n>]),
// empty for a local build or a manual CI run. See GitCommitHash.cmake.
extern const char *const build_release_tag;

}} // namespace Slic3r::GUI
