# Prototype loop

Start a fresh **Copilot** chat in VS Code, select **prototype-loop**, leave
context at Default and describe the experiment. Only the lead appears in the
picker; the reviewer and optional worker are subagents. Model and effort
settings live in each [agent profile](../agents/), not in handoff prompts.

```text
Compare the two camera timestamps in offline replay. Report skew in microseconds.
```

```text
max-turns=6
Add a CSV export for that comparison. Verify it against a known stereo pair.
```

The default budget is four individual reviews, not four round trips. For
example: lead implements, reviewer fixes (1), lead fixes (2), reviewer finds
no blockers (3) and the loop stops. With `max-turns=1`, the reviewer may fix
issues but the result stays blocked if those fixes still need review. The
budget is an agent instruction, not a Copilot billing or tool-call limit.

## Shared prototype contract

Optimize for time to **trustworthy experimental data**. Follow the repository's
[binding instructions](../../AGENTS.md), including required reading and checks.
Work offline. No hardware contact, flashing, power operations, commits or pushes
in this loop. One writer at a time. Preserve unrelated work. Never relax a
safety limit, acceptance criterion or required test to get a pass.

Classify by impact on the requested experiment:

- **Block:** Give a concrete trigger, evidence and consequence. Block on a
  credible safety hazard, broken invariant, failed required check, unusable
  workflow, relevant regression, lost data or misleading measurement. A
  plausible safety issue does not require a physical reproduction.
- **Defer:** Useful production work that does not block this experiment.
  Record the affected path, evidence and condition that would make it matter.
  A prior deferral is neither an automatic blocker nor a permanent exemption.
- **Ignore:** Style preferences and speculation without actionable impact.

## One review turn (both developers)

Inspect the actual diff and affected interfaces. Exercise the smallest checks
that prove the requested behavior, including relevant boundaries, units and
failure paths. Reuse valid unchanged evidence; rerun affected checks after
edits. Preserve all mandatory repository checks. Report commands, observed
results and any unverified assumptions concisely, plus one outcome:

| Outcome | Required action |
| --- | --- |
| `CLEAN` | No blockers, applicable checks passed, **zero edits**. Return deferred notes separately. |
| `FIXED` | Fix only concrete blockers, add focused regression coverage, verify and hand off changed paths and evidence. Never approve these edits yourself. |
| `BLOCKED` | Cannot safely resolve or verify a blocker, or need owner input. State what is missing. |

`PROTOTYPE_READY` is offline convergence only. It **never** means bench approval,
hardware acceptance or production readiness. Keep mandatory independent safety
review, host tests and mutation evidence under [HANDOFF.md](../../Hardware/firmware/HANDOFF.md)
section 5 rule 8 before firmware handover. Use a fresh independent reviewer for
that gate, not a participant approving their own work. Release packaging and
sign-off remain separate in [review-loop](../agents/review-loop.agent.md).
