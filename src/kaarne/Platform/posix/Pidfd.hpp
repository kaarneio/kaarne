// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// Platform posix backend, INTERNAL: the one pidfd_open(2) call site the
// backend uses, so the pre-5.3 fallbacks (kernels without pidfd answer ENOSYS) can be driven by a test on a
// modern kernel. The public switch is Platform::set_pidfd_unavailable_for_test (ChildProcess.hpp).
//
// Users: ChildProcess.cpp (exit observation: pidfd poll, else a short sleep-poll on waitid WNOWAIT) and
// ProcessTable.cpp (signal_process / ProcessHandle: pidfd_send_signal, else token re-check + kill()).

#include <sys/types.h>

namespace kaarne::Platform::detail
{
    // pidfd_open(pid, 0), or -1 with errno = ENOSYS while the pre-5.3 test seam is on.
    [[nodiscard]] int pidfd_open_or_unavailable(pid_t pid);
} // namespace kaarne::Platform::detail
