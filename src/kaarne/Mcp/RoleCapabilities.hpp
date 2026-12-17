// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

// The ONE grant
// table for "who may close a task / write or merge the primary checkout /
// interrupt", replacing three drifting copies. It is keyed by the role
// POLICY key plus the harness FAMILY the session runs under (not by the
// roster profile NAME), and lives in Orchestrator/PolicyGates.hpp so the
// storage layer can reserve its keys. It stays CODE-ONLY and deny-by-default:
// a (policy, family) pair not listed there has no gate capability, and policy
// data can never add one.
//
// Nothing here is looked up by name any more. Every gate resolves the calling
// session's own immutable binding through session_authority()
// (Mcp/RoleBinding.hpp) and asks it has_gate(...). The guard hooks receive
// the daemon-computed bits as KAARNE_AGENT_CAPS (tests/guard_git_script_test
// pins the bit values the hooks test against these constants).
//
// Header-only and DB-free.

#include "kaarne/Orchestrator/PolicyGates.hpp"

#include <string>

namespace kaarne::Mcp
{
    using Orchestrator::RoleCapability;
    using Orchestrator::kRoleCapCloseTask;
    using Orchestrator::kRoleCapCloseTaskAfterGate;
    using Orchestrator::kRoleCapPrimaryWriteAny;
    using Orchestrator::kRoleCapPrimaryMergeFfGated;
    using Orchestrator::kRoleCapInterruptChildren;
    using Orchestrator::kRoleCapMessageUsers;
    using Orchestrator::kRoleCapInterruptLineage;
    using Orchestrator::kRoleCapLaneOwner;
    using Orchestrator::kPolicyGateGrants;
    using Orchestrator::policy_gate_capabilities;

    // "chief (all variants), overseer (all variants), verifier (all variants, after a passing
    // report gate)" — derived from the table for refusal messages.
    [[nodiscard]] inline std::string describe_task_closers()
    {
        std::string out;
        for (const auto& grant : kPolicyGateGrants)
        {
            const bool unconditional = (grant.capabilities & kRoleCapCloseTask) != 0;
            const bool gated = (grant.capabilities & kRoleCapCloseTaskAfterGate) != 0;
            if (!unconditional && !gated)
            {
                continue;
            }
            if (!out.empty())
            {
                out += ", ";
            }
            out += std::string(grant.policy_key) + " (all variants";
            out += unconditional ? std::string(")") : std::string(", after a passing REPORT-GATE report)");
        }
        return out;
    }
} // namespace kaarne::Mcp
