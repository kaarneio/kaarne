# Browser job summary: the `scenarios` keys

`build action=webtest scope=browser` records a per-scenario view of the run next to the node reporter's totals
(`webSummary`). Source: `detail::parse_browser_scenarios` / `detail::browser_scenarios_summary`
(`src/kaarne/Mcp/Tools/ToolsBuild.cpp`, declared in `ToolsBuild.hpp`).

| key | meaning |
|---|---|
| `scenarios[]` | `{name, pass, fail, skipped}` per DISTINCT top-level scenario, in first-seen order. Top-level = the spec reporter's column-0 result lines (U+2714 pass, U+2716 fail, U+FE63 skip); indented subtests, the `failing tests:` block and parent headers are not rows. The same name in several files or runs aggregates into one row. |
| `scenariosTotal` | Distinct scenario names seen, whether or not they got a row. |
| `scenariosTruncated` | `true` when the row cap (`detail::kBrowserScenariosMax`, 1000) was hit and rows were left out. |
| `scenariosOmitted` | Only when truncated: distinct names without a row. |
| `scenariosOmittedFailing` | Only when truncated: how many of those had a failure (the `failingTests` / verdict still cover them). |

Invariant: `len(scenarios) + scenariosOmitted == scenariosTotal`.

History: the cap was 200 and it dropped rows silently. An all-scenarios run had 441
distinct scenarios, so the legacy `rolePoliciesCard` row (the 312th) was missing from `scenarios[]` although the raw log
showed it passing. The cap is now 1000 and an overflow is reported, not hidden.
