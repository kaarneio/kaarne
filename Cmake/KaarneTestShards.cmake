# SPDX-License-Identifier: AGPL-3.0-or-later
# KaarneTestShards.cmake -- the ctest shard registration of kaarne_tests, moved out of the
# root CMakeLists.txt unchanged. include()d from inside the root file's `if(...)` that defines the
# kaarne_tests target (so it runs in that scope: CMAKE_CURRENT_SOURCE_DIR, the kaarne_tests target
# and add_test() are the root file's own; no argument, no function wrapper, no new variable).

# Sharded ctest registration instead:
# reads tests/shard-map.json (measured per-file seconds/cases/tier —
# scripts/measure-tests.sh) at configure time and greedily bin-packs
# the files into KAARNE_TEST_SHARDS shards (largest file first, always
# into the currently-lightest shard — same algorithm as
# scripts/run-tests.sh/.ps1, so a `ctest -jN` shard and a
# `run-tests.sh --shards N` shard land on the same partition for the
# same N), registering one add_test() per shard so `ctest -j N` gets
# real parallelism; doctest's own report still gives full per-case
# detail on any shard's failure.
#
# Not file(READ)+string(JSON ...): that needs CMake >= 3.19 and this
# project's cmake_minimum_required (at the top of the root CMakeLists.txt) is 3.12..4.0.
# shard-map.json's per-file objects are simple and flat enough that a
# plain regex extraction works back to 3.12 with no extra
# configure-time dependency (no python/execute_process) and no second
# generated artifact that would need to be kept in sync with the JSON
# by hand.
set(KAARNE_TEST_SHARDS "16" CACHE STRING
    "Number of ctest shards to bin-pack tests/shard-map.json into (default: max(2, cores/2), so 16 on a machine with 32 logical cores)")
set(KAARNE_SHARD_MAP_JSON "${CMAKE_CURRENT_SOURCE_DIR}/tests/shard-map.json")

if(KAARNE_TEST_SHARDS LESS 1)
    message(FATAL_ERROR "KAARNE_TEST_SHARDS must be >= 1, got ${KAARNE_TEST_SHARDS}")
endif()

file(READ "${KAARNE_SHARD_MAP_JSON}" _kaarne_shard_json_raw)
string(REGEX REPLACE "[\r\n]+" " " _kaarne_shard_json_flat "${_kaarne_shard_json_raw}")
string(REGEX MATCHALL "\"file\": \"[^\"]+\", *\"seconds\": [0-9.]+, *\"cases\": [0-9]+, *\"tier\": \"[a-z]+\""
       _kaarne_shard_entries "${_kaarne_shard_json_flat}")
list(LENGTH _kaarne_shard_entries _kaarne_shard_entry_count)
if(_kaarne_shard_entry_count EQUAL 0)
    message(FATAL_ERROR "kaarne_tests sharding: parsed 0 file entries from ${KAARNE_SHARD_MAP_JSON} — format changed?")
endif()

# Parse each entry -> parallel name/ms lists, ms as an integer (CMake's
# math() is integer-only) so the bin-pack comparisons below are exact.
set(_kaarne_shard_names "")
set(_kaarne_shard_ms "")
foreach(_kaarne_entry ${_kaarne_shard_entries})
    string(REGEX REPLACE ".*\"file\": \"([^\"]+)\".*" "\\1" _kaarne_name "${_kaarne_entry}")
    string(REGEX REPLACE ".*\"seconds\": ([0-9.]+).*" "\\1" _kaarne_secs "${_kaarne_entry}")
    string(REGEX MATCH "^([0-9]+)(\\.([0-9]+))?$" _kaarne_secs_match "${_kaarne_secs}")
    set(_kaarne_int "${CMAKE_MATCH_1}")
    set(_kaarne_frac "${CMAKE_MATCH_3}")
    string(SUBSTRING "${_kaarne_frac}000" 0 3 _kaarne_frac3)
    math(EXPR _kaarne_ms "${_kaarne_int} * 1000 + ${_kaarne_frac3}")
    list(APPEND _kaarne_shard_names "${_kaarne_name}")
    list(APPEND _kaarne_shard_ms "${_kaarne_ms}")
endforeach()

# Membership from the filesystem, CMake-side: a tests/*_test.cpp file added after
# shard-map.json was last regenerated is otherwise never registered in
# ANY add_test() shard, silently excluded from `ctest -j N` forever. This
# is the lighter, WARNING-only treatment (not scheduling): folding an
# unmapped file into the bin-pack above would mean re-running the
# selection-sort/greedy-pack loop with a synthetic zero-duration entry,
# which would push this block well past a reasonable size
# for the scheduling version — a configure-time message(WARNING) naming
# the file(s) is the accepted fallback, matching what run-tests.sh's own
# --strict-map does (loud, never silent) without the extra complexity.
file(GLOB _kaarne_disk_test_files RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}/tests"
     "${CMAKE_CURRENT_SOURCE_DIR}/tests/*_test.cpp")
set(_kaarne_unmapped_files "")
foreach(_kaarne_disk_f ${_kaarne_disk_test_files})
    list(FIND _kaarne_shard_names "${_kaarne_disk_f}" _kaarne_found_idx)
    if(_kaarne_found_idx EQUAL -1)
        list(APPEND _kaarne_unmapped_files "${_kaarne_disk_f}")
    endif()
endforeach()
if(_kaarne_unmapped_files)
    message(WARNING "kaarne_tests sharding: tests/*_test.cpp file(s) on disk but absent from "
            "${KAARNE_SHARD_MAP_JSON} -- excluded from every ctest shard until the map is "
            "regenerated (scripts/measure-tests.sh): ${_kaarne_unmapped_files}")
endif()

list(LENGTH _kaarne_shard_names _kaarne_file_count)
math(EXPR _kaarne_last_idx "${_kaarne_file_count} - 1")

# Selection sort by ms descending, tracked as a permutation of indices
# (CMake lists have no "sort by external key" primitive, and swapping
# list elements in place is awkward — tracking a `used` flag per index
# and re-scanning for the current max is simpler). File count is <=~90
# so the O(n^2) scan is configure-time noise (a few ms).
set(_kaarne_used "")
foreach(_i RANGE 0 ${_kaarne_last_idx})
    list(APPEND _kaarne_used 0)
endforeach()
set(_kaarne_sorted_idx "")
foreach(_pick RANGE 0 ${_kaarne_last_idx})
    set(_kaarne_best_i -1)
    set(_kaarne_best_ms -1)
    foreach(_i RANGE 0 ${_kaarne_last_idx})
        list(GET _kaarne_used ${_i} _kaarne_is_used)
        if(_kaarne_is_used EQUAL 0)
            list(GET _kaarne_shard_ms ${_i} _kaarne_cur_ms)
            if(_kaarne_cur_ms GREATER _kaarne_best_ms)
                set(_kaarne_best_ms ${_kaarne_cur_ms})
                set(_kaarne_best_i ${_i})
            endif()
        endif()
    endforeach()
    list(APPEND _kaarne_sorted_idx ${_kaarne_best_i})
    list(REMOVE_AT _kaarne_used ${_kaarne_best_i})
    list(INSERT _kaarne_used ${_kaarne_best_i} 1)
endforeach()

# Greedy bin-pack: largest file first, always into the currently
# lightest of the KAARNE_TEST_SHARDS bins.
foreach(_s RANGE 1 ${KAARNE_TEST_SHARDS})
    set(_kaarne_bin_total_${_s} 0)
    set(_kaarne_bin_files_${_s} "")
endforeach()
foreach(_idx ${_kaarne_sorted_idx})
    list(GET _kaarne_shard_names ${_idx} _kaarne_f_name)
    list(GET _kaarne_shard_ms ${_idx} _kaarne_f_ms)
    set(_kaarne_min_bin 1)
    set(_kaarne_min_total ${_kaarne_bin_total_1})
    foreach(_s RANGE 2 ${KAARNE_TEST_SHARDS})
        if(_kaarne_bin_total_${_s} LESS _kaarne_min_total)
            set(_kaarne_min_total ${_kaarne_bin_total_${_s}})
            set(_kaarne_min_bin ${_s})
        endif()
    endforeach()
    list(APPEND _kaarne_bin_files_${_kaarne_min_bin} ${_kaarne_f_name})
    math(EXPR _kaarne_new_total "${_kaarne_bin_total_${_kaarne_min_bin}} + ${_kaarne_f_ms}")
    set(_kaarne_bin_total_${_kaarne_min_bin} ${_kaarne_new_total})
endforeach()

set(_kaarne_predicted_max_ms 0)
foreach(_s RANGE 1 ${KAARNE_TEST_SHARDS})
    if(_kaarne_bin_total_${_s} GREATER _kaarne_predicted_max_ms)
        set(_kaarne_predicted_max_ms ${_kaarne_bin_total_${_s}})
    endif()
endforeach()
message(STATUS "kaarne_tests: ${KAARNE_TEST_SHARDS} ctest shards, predicted max shard ~${_kaarne_predicted_max_ms} ms (splitting by test file does not get faster than this, whatever the shard count)")

foreach(_s RANGE 1 ${KAARNE_TEST_SHARDS})
    list(LENGTH _kaarne_bin_files_${_s} _kaarne_bin_count)
    if(_kaarne_bin_count EQUAL 0)
        message(STATUS "kaarne_tests_shard${_s}: 0 files assigned (KAARNE_TEST_SHARDS > file count?) — not registered")
        continue()
    endif()
    # Anchor on a path separator, not bare "*<filename>" -- doctest's -sf
    # match is a plain suffix glob and this suite has real
    # filename-is-a-suffix-of-another collisions ("search_test.cpp" is a
    # suffix of "file_search_test.cpp"; "json_test.cpp" is a suffix of
    # "kaarne_init_mcp_json_test.cpp"). Listing both separators (comma =
    # OR in doctest's filter syntax) is correct regardless of whether
    # __FILE__ came out backslash- or forward-slash-style. See
    # scripts/run-tests.sh's build_sf_arg().
    set(_kaarne_sf_arg "")
    foreach(_f ${_kaarne_bin_files_${_s}})
        if(_kaarne_sf_arg STREQUAL "")
            set(_kaarne_sf_arg "*/${_f},*\\${_f}")
        else()
            set(_kaarne_sf_arg "${_kaarne_sf_arg},*/${_f},*\\${_f}")
        endif()
    endforeach()
    add_test(NAME "kaarne_tests_shard${_s}" COMMAND kaarne_tests "-sf=${_kaarne_sf_arg}")
endforeach()
