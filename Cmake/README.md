# Cmake/

## CPM.cmake local patch

`CPM.cmake` is vendored upstream v0.43.1, byte-identical except for one hunk
between the `# --- kaarne local patch` and `# --- end kaarne local patch ---` markers around the
`cpm_check_git_working_dir_is_clean` call. It adds a cache variable
`KAARNE_CPM_TRUST_SOURCE_CACHE` (BOOL, default OFF) that, when ON, skips the
two git subprocess spawns per cached package (~77% of a warm configure on
Windows) and trusts `CPM_SOURCE_CACHE` as clean. Default OFF keeps this file
upstream-identical; only Kaarne's generated presets/launchers set it ON, never
`CMakeLists.txt`/`CMakePresets.json`.

**Re-applying on the next CPM.cmake bump:** diff the new upstream file against
the pre-patch v0.43.1 copy to get the real delta, then re-locate the
`if(DEFINED CPM_ARGS_GIT_TAG AND NOT (PATCH_COMMAND IN_LIST
CPM_ARGS_UNPARSED_ARGUMENTS))` block guarding
`cpm_check_git_working_dir_is_clean` and re-wrap it the same way.
