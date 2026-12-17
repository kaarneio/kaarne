# SPDX-License-Identifier: AGPL-3.0-or-later
# The one way a CMake file of this repo reads a build input from the environment under
# its brand name -- KAARNE_<NAME> only. An old-prefix variable is not read and is ignored without a notice (a
# build input chooses no data location or instance, so it is not refused).
# The C++ twin of this rule is kaarne::brand_env (src/kaarne/Brand.hpp): a defined but empty new name counts as defined.
# tests/cmake_env_spelling_test.cpp runs this file and checks that every reader goes through it.
include_guard(GLOBAL)

# kaarne_env(<suffix> <out_value> [<out_defined>])
#   <out_value>    the value of KAARNE_<suffix>, "" when it is not defined
#   <out_defined>  ON when KAARNE_<suffix> is defined, else OFF
function(kaarne_env suffix out_value)
    set(_new "KAARNE_${suffix}")
    set(_value "")
    set(_defined OFF)
    if (DEFINED ENV{${_new}})
        set(_value "$ENV{${_new}}")
        set(_defined ON)
    endif ()
    set(${out_value} "${_value}" PARENT_SCOPE)
    if (ARGC GREATER 2)
        set(${ARGV2} ${_defined} PARENT_SCOPE)
    endif ()
endfunction()
