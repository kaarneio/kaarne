# Auto-resume after a model API error

Auto-resume after an API error. This page says what the daemon does when a session's turn dies on a
model API error: the mechanism, the settings, the states, and what the user sees. It describes what is built. What is not built or not decided is listed in "Open points" and is not
described as working.

Code: [ApiErrorResume.hpp](../src/kaarne/Mcp/Tools/ApiErrorResume.hpp) / `.cpp` (the pass),
[AutoResumeSettings.hpp](../src/kaarne/Storage/AutoResumeSettings.hpp) (the settings),
[TranscriptEvents.hpp](../src/kaarne/Storage/TranscriptEvents.hpp) (`api_error_of` and `codex_api_error_of`, the classifiers),
[AgentSessionJson.cpp](../src/kaarne/Mcp/AgentSessionJson.cpp) (the `apiResume`, `harnessRetrying` and `leadDown` fields),
[apiResume.js](../web/views/apiResume.js) (the board wording).

## 1. The mechanism: the harness retries first, then the daemon's window starts

Two layers run one after the other, never at the same time.

1. **The harness's own retries (not ours).** Claude Code retries a 529 up to 7 times and other errors up to 10, with
   growing waits; in the measured case that took about 4 minutes. The daemon does nothing during this. The
   `system/api_retry` lines of the turn are only read for the text "N/M harness retries".
2. **The daemon window starts at T, the moment the harness gives up.** T is the stamp of the turn's `result` line with
   `is_error:true` (or a result text starting "API Error"). Only then does the daemon schedule resume turns. With the
   default delays `5,10,15` the attempts are due at T+5, T+15 and T+30 min (the gaps are 5, 10 and 15 min; the owner's
   30-minute window). Each resume turn gets the harness's full inner retry budget again, so the worst case is about
   34 minutes after T.

After the last attempt also ends with the harness giving up, the session is **given up on** (`gave_up`): the daemon
marks it, tells the user and stops. The process is kept alive; nothing is stopped or killed.

Details that matter:

- **Jitter and rate.** Each scheduled time carries a random +-30 s per session, and at most 4 resumes are sent per minute
  across the instance (a burst of 6 or 7 sessions is staggered, a due row over the cap waits for the next pass).
- **Prompt cache.** Every attempt lands inside the 1-hour cache TTL these sessions use, so a resume is a cache read.
- **Which errors.** The classifier returns `overloaded | server | network | rate_limit | usage_cap | auth | bad_request |
  unknown`. The usage-cap text is checked before 429.

  | Class | What the daemon does |
  |---|---|
  | `overloaded`, `server`, `network`, `rate_limit` | the delay list (`5,10,15`) |
  | `unknown` | heals at most once: one attempt, then given up |
  | `usage_cap` | `resume_at_reset` (default): one resume at the reset time the text names ("It resets at 5pm", local clock), or 60 minutes after T when it names none; a notice at once. `notify_only`: no resume, state `needs_owner` |
  | `auth` (OAuth expired, not logged in), `bad_request` | never retried: `needs_owner` and one notice at T |

- **Who is resumed.** Every role (`auto_resume_roles=all`), or only the Chief and Overseers (`leads`). Never resumed, in
  any setting: the Ask AI card (role "Ask AI", the right-rail quick chat, policy `ask-ai`). Claude and Codex rows run the
  same machine (see "Codex" below).
- **Guards at the due time.** A due row is resumed only when the session is idle between turns (or its process has
  exited and the row is resumable), is the rotation head and not sleeping, has no queued follow-up, has no build job of
  its own queued or running, and does not hold the gate lock or a merge. A guard that holds it back defers it by
  60 seconds (same attempt number; the transcript notes the reason when it changes). Not an episode-ending event. The
  gate probe releases the dispatch lock, so after it the live / idle / queued-follow-up guards are read again on the
  fresh row: a message that started a turn in that window defers the resume, and the next pass reads it on the
  transcript and cancels the episode.
- **No deferral for queued or unacknowledged inbound messages.** A due resume is not held back for a message
  that is waiting for the session; the message is listed in the resume text instead (see below). A message delivered
  after T cancels the episode (section 3).
- **One scan per pass.** The pass reads `agent_session` once (the rows with an episode, in `nextAt` order, plus the rows
  it scheduled in that pass) and reads every row again before it acts on it. What a scan batch holds after the real turn
  or the message that ended or cancelled an episode is read as for a row with no episode: an error there starts the
  next episode, it is never dropped.
- **An exited process** is resumed through the normal resume route first, then the message is queued.
- **Daily cap.** After `auto_resume_max_per_session_per_day` (default 6) sends on one calendar day (UTC), a due row is
  given up with that reason instead of sent.
- **An old error is history.** A session found with an error older than 1 hour and no record (after a daemon restart, or
  the first daemon with this pass) is not resumed.
- **Restart.** The state is in `agent_session` columns, so a daemon restart reads it again: an overdue `scheduled` row is
  delivered on the first pass; a `resuming` row is judged by its transcript (the error again, a real turn, or past the
  deadline).

### The resume message

A daemon-authored user message, author `kaarne-daemon`, queued into the session:

```
[kaarne-daemon] Auto-resume 2/3: your last turn ended at 11:33Z after the harness gave up on a model API error
(529 overloaded, 7/7 harness retries). Continue where you stopped.
```

followed, when anything arrived, by an ordered list of at most 2 KB: "What arrived meanwhile:", then the children who
reported, then the messages not yet acknowledged. A line that would cross the cap is not cut: the list ends with the
exact count of the lines left out ("... N more").
The shipped role profiles carry one line telling the model what this message means: "A message from kaarne-daemon
starting 'Auto-resume n/3' means your last turn died on a model API error: re-check what arrived meanwhile (it is
listed), then continue." (`n/3` is the default; the real count follows `auto_resume_delays_minutes`.)
Shipped profiles (`packaging/profiles/*.json`) carry no revision. The role-policy documents
(`packaging/policies/*.role-policy.json`) carry a `revision` that is the revision of the shipped text (1 for this
release; it is informational, and the pin is `expectRevision`): a human applies them through the import route, which
writes the next revision. So "profile revisions bumped" is done by that apply, not by editing the number here.

### Codex

A Codex row runs the same states, delays, guards, notices and resume message. What differs is how the pass reads it:

- **Turn ends.** A Codex row's turn ends are transcript event lines. A `turn_end` with outcome `error`, or an `error` line
  of subtype `transport_failed` that names a turn (class `network`), is the harness giving up and starts the episode
  (`codex_api_error_of`). A `turn_end` with outcome success or interrupted, or an assistant `text` line, is a real turn.
  A Codex error outcome that is no API error (the process exited mid-turn) still counts as an error, class `unknown`; it
  is never taken for a real turn. The classifier reads three Codex texts first ("quota" -> `usage_cap`, "not supported"
  (the model) -> `bad_request`, "at capacity" -> `overloaded`), then the shared rules, and the `codexErrorInfo` label
  only when the text says nothing; for a usage cap the reset time is also read from "... or try again at 10:36 PM.".
- **A stopped process.** A transport failure ends the Codex process and the reap pass erases it. The pass remembers
  which sessions pump a protocol and, for 120 seconds after one stops running (the last transcript chunk may be written
  a pass or two later), still reads it for the error that ended it.
- **Unresolved delivery attempts.** At the due time a Codex row with a delivery attempt the restart gate would still
  refuse (every `dispatch_begun` row and every other rejected or uncertain one, after the resume's own discard of
  rejected/uncertain `tr_` tool-result attempts) is not resumed: `needs_owner`, and the notification names the way out:
  retry or discard each attempt with `orchestrator(action="delivery_attempts", sessionId, attemptId,
  resolution=retry|discard)` or the session page's Delivery attempts panel, then resume. A *live* session whose
  `dispatch_begun` attempt is still settling is deferred instead, not given to the owner.
- `harnessRetrying` (section 3) is served for Claude rows only.

## 2. The settings

Instance settings (Settings, Instance; six `kaarne_meta` rows, no schema change; an absent row reads as the default;
re-read on every pass, so a save applies to the next pass with no restart). Read and written through
`GET`/`PUT /api/instance/auto-resume` (`enabled`, `delaysMinutes`, `roles`, `maxPerSessionPerDay`, `usageCap`,
`childrenNotice`; the GET also carries the setting limits). A PUT is validated whole; a refusal writes
nothing and names the setting. A stored value that no longer validates reads as the default.

| Key | Default | Meaning |
|---|---|---|
| `auto_resume_enabled` | `true` | master switch. Saving `false` cancels every `scheduled` / `resuming` row with the reason "auto-resume turned off in Settings" (transcript note `auto_resume_cancelled`, one line in the lifecycle log) |
| `auto_resume_delays_minutes` | `5,10,15` | the gaps between attempts, 1 to 1440 min each; **the number of items is the cap** (at most 10) |
| `auto_resume_roles` | `all` | `all`, or `leads` (Chief and Overseer) |
| `auto_resume_max_per_session_per_day` | `6` | flap guard, 1 to 100 |
| `auto_resume_usage_cap` | `resume_at_reset` | `notify_only` or `resume_at_reset` (usage-cap errors only) |
| `auto_resume_children_notice` | `on_gave_up` | `never`, `on_gave_up` or `on_first_error`; see the children paragraph in section 4 and "Open points" (a) |

## 3. The states

Durable columns on `agent_session` (`api_resume_state`, `_attempts`, `_class`, `_next_at`, `_last_error`, `_first_error_at`,
day counter; schema 143). The session JSON carries them as `apiResume` {state, attempts, class, nextAt, lastError};
no column set means `apiResume` is null. `apiResume.maxAttempts` is the episode's ceiling, from the instance settings
through the function the pass schedules with (the class's attempt count: the delay count for a healable class, 1 for
`unknown`, 1 for a usage cap with `resume_at_reset`, 0 for the classes that are never retried, a usage cap with `notify_only` included); it is null when the settings could not be read
or no class is recorded. `harnessRetrying` {attempt, max} is served on a Claude row while its turn is running and
`api_retry` lines are arriving for it; null otherwise.

| State | Meaning | Leaves by |
|---|---|---|
| none | no episode | |
| `scheduled` | attempt n is due at `nextAt` | the due time (guards hold) -> `resuming`; a deferral keeps it `scheduled` |
| `resuming` | the resume message is sent, the session has not produced a real line yet | a real turn -> none (episode over, the counters reset, an open notice is dismissed); the error again -> `scheduled` for attempt n+1, or `gave_up` after the last; no turn within 5 minutes, or the process ended -> counted as the error again |
| `gave_up` | every attempt used (or the daily cap); the process is kept | a human message, or any real turn -> none |
| `needs_owner` | an error that waiting does not heal (auth, bad request, usage cap with `notify_only`); never retried | the same |
| `cancelled` | the episode was cancelled: a human, lead or operator message was delivered to the session, it was stopped or killed, rotated, put to sleep, its role is no longer eligible, or the feature was turned off | a real turn -> none |

Anything a person or a lead sends to the session cancels a pending episode: the session then simply has an ordinary
turn.

Facts about the last error are also served on a Claude row as `lastHarnessError` {message, class, status, harnessRetries,
harnessMaxRetries, timestamp} (until a later normal result retires it) and are logged.

## 4. What the user sees

Built:

- **Notifications (right rail).** One notification of kind `api_resume_gave_up` per endpoint, class and kind (`gave_up`,
  `needs_owner`, `at_reset`), listing every affected session, deduplicated while one is still up for that session. A
  notification is dismissed when the session recovers. Nothing is raised while an attempt is merely pending (no spam).
  When three or more sessions on one endpoint and class fail within 5 minutes there is one combined notice of kind
  `api_resume_burst`, and if a resumed session of the burst fails again the others are pushed back one step.
- **Inbox.** For a Chief only, one high-priority Inbox message per episode at `gave_up` or `needs_owner` ("The Chief needs
  you ...").
- **Transcript.** Context-note lines `api_error` (class, status, harness retries), `auto_resume_scheduled`,
  `auto_resume_sent`, `auto_resume_recovered`, `auto_resume_gave_up`, `auto_resume_cancelled`, plus the daemon's resume
  message shown as authored by `kaarne-daemon`. The notes are toned: `api_error` and `auto_resume_scheduled` warning,
  `auto_resume_sent` info, `auto_resume_gave_up` critical, `auto_resume_recovered` good, `auto_resume_cancelled`
  neutral.
- **Board badges (`web/views/apiResume.js`, on the session badges).** While a row has an episode, one badge says where
  it stands and replaces the plain "API error" badge. Scheduled (amber): "API error 529 (harness gave up 7/7) -
  auto-resume 2/3 at 11:48Z"; once the message is sent: "... auto-resume 2/3 sent". `gave_up` (red): "gave up - needs
  you", with a **Resume now** button. `needs_owner` (red): its class in words ("auth: OAuth expired", "usage cap", "bad
  request"). A cancelled episode reads as the ordinary "API error" badge. The "/3" comes from `apiResume.maxAttempts`;
  without it the badge says "auto-resume 2". While `harnessRetrying` is set a grey "harness retrying n/m" shows
  (nothing has failed yet), and a child of a down lead carries a grey "lead down since HH:MMZ" chip.
- **Resume now.** On a `gave_up` board badge and on the Needs-you card of an `api_resume_gave_up` notification (the card
  shows the server's own answer, a refusal included). One press sends the session "continue" by the composer's route
  (`POST /api/agent-sessions/:id/messages`); a session with nothing live behind it answers `not_live` and is resumed
  (`POST .../resume`, which may start a fresh successor when its context is over the threshold) and then told to
  continue.
- **server.log.** `api-error session=... class=... status=... harnessRetries=... attempt=...` and
  `auto-resume scheduled|sent|recovered|gave-up|needs-owner|cancelled|burst ... why=...` lines. Before this work an API
  error left no log line.
- **Children of a lead that was given up on** (when `auto_resume_children_notice` is not `never`): each live direct child
  gets one daemon message per down period: "Your lead ... is down since HH:MMZ (model API error: class); the daemon gave
  up resuming it. Finish your current step and report, then sleep (orchestrator action="sleep"): it costs nothing and
  keeps your cache warm, and the daemon wakes you with a line when your lead is back; do not merge without your lead."
  Only a lead that is **given up on** tells its children (not `needs_owner`). Rules:
  - **Once per down period.** A second give-up before the lead is back tells nobody again.
  - **Held mid-gate.** A child that holds the gate lock, has a merge in progress, or has its own build job queued or
    running does not get the message now (it would end its build/orchestrator wait mid-gate); it is delivered on a
    later pass. It is queued for the child's next turn boundary or into its open wait, never an interrupt.
  - **"Lead is back".** When the lead runs a real turn again, exactly the children that were told it was down get
    "Your lead ... is back ... Carry on as before; the hold from the lead-down notice is over." A child that never
    got the down notice (still held) gets neither. A child that went to sleep as asked has no process: its line is
    recorded for it (`record_message_for_sleeper`: the mailbox row and a message wake event, the path `orchestrator send`
    takes to a sleeper) and the wake pass wakes it. A held "back" line is delivered like a held notice; a held down
    notice whose lead came back meanwhile is dropped.
  - **In memory only.** Which children were told, and the held lines, are not stored: a daemon restart forgets them.
  - **Passive `leadDown`.** Every session row of a child (the `orchestrator` `sessions` rows, default, compact and
    full; `get`; `fields=["leadDown"]`) carries `leadDown` {leadSessionId, since, class, state, nextAt} while its
    `spawned_by` parent is `scheduled`, `resuming`, `gave_up` or `needs_owner`, and it is absent or null otherwise. It is
    derived, no column; for a list it costs one batched read, not one per row. Every `orchestrator wait` result of a
    child carries the same `structuredContent.leadDown` and one text line ("lead down: your lead ... is gave_up after a
    model API error (class) since ...; finish your step and hold at a clean point before anything that needs your
    lead"). This is independent of `auto_resume_children_notice`.
- **The session JSON and the board API** carry `apiResume` and `lastHarnessError` (above).

## 5. Open points (not built, or not decided; do not rely on them)

- **(a) `on_first_error`.** The setting value is accepted and saved, but behaves like `on_gave_up` today: the pass only
  tells the children when a lead is **given up on** (not at its first error, not for `needs_owner`). Only `never` changes
  anything. The passive `leadDown` field (section 4) is built and does not depend on the setting.
- **(b) Resume all affected.** There is no **Resume all affected** action in the web UI. One **Resume now** per session
  exists (section 4).
- **(c) The supervised live run (owner's call).** A run against a stub endpoint that answers 529 three times and then
  200, watched by the owner, is what proves the default can stay on. It has not been done; until then the behaviour
  above is tested, not observed live.
