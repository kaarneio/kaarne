# SPDX-License-Identifier: AGPL-3.0-or-later
# Threadix (a small threading library, vendored locally and kept in
# Dependencies/Threadix, not fetched via CPM) provides Threadix::Threadpool for
# concurrent embedding requests (indexing with embeddings on is dominated by
# blocking, serial, external network I/O — the textbook case for a thread
# pool).
#
# Only the plain-OS-thread subset is vendored — Threadpool/Thread/Fence/
# Future/Error/Specs/Core — NOT FiberPool/Worker/ThreadingModule/PhaseChain
# or their minicoro dependency. Verified by reading Threadix's own source:
# those are the *only* files that need fibers, and only fiber code needs
# MSVC's /GT (fiber-safe TLS) — a PUBLIC flag on every consumer in Threadix's
# own upstream CMakeLists.txt, applied unconditionally because ThreadingModule
# always creates fiber-capable workers. A bare Threadpool never does. See
# Dependencies/Threadix/README.md for the full accounting.
#
# The KAARNE_ENABLE_THREADING gate lives HERE, same
# reasoning as Doctest.cmake's ENABLE_TESTING gate.
if (KAARNE_ENABLE_THREADING)
    add_library(threadix_core STATIC
        "${CMAKE_CURRENT_SOURCE_DIR}/Dependencies/Threadix/src/Threadix/Core/Fence.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/Dependencies/Threadix/src/Threadix/Core/Thread.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/Dependencies/Threadix/src/Threadix/Core/Threadpool.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/Dependencies/Threadix/src/Threadix/Core/Future.cpp"
    )
    target_include_directories(threadix_core PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/Dependencies/Threadix/src"
    )
    target_compile_features(threadix_core PUBLIC cxx_std_23)
    # Deliberately NO /GT here — see the comment above; this target never
    # touches fiber code, so MSVC's default (non-fiber-safe, faster) TLS
    # caching is correct and safe.
endif()
