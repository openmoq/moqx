# Gemini Code Review Guidelines for `moqx`

The project rules, layout and paths not to read are in `AGENTS.md`, imported at
the end of this file.

## Review Format & Output Rules

- **Skip high-level PR summary poems and walkthroughs**: CodeRabbit already generates high-level PR summaries. Keep your top-level review comment brief and focus strictly on **actionable inline findings**.
- **Prioritize high-severity defects**: Focus on correctness, memory/lifetime safety, executor/threading violations, and protocol compliance. Do not post style or formatting nitpicks already enforced by `.clang-format`, `.clang-tidy`, or `ruff.toml`.

## What to Flag

- Violations of the **Code rules** in `AGENTS.md`: lifetimes across coroutine suspension points and executor hops, delivery-path work on `relayExec_` in LocalForwarder mode, cross-executor access outside the `CrossExec*` wrappers, and any new lock, atomic, `shared_ptr` or `weak_ptr` without a stated reason.
- Wire changes that break any negotiated MOQT draft or the cluster draft.
- Code changes missing the doc, schema, metrics or changelog updates listed under **Docs that change with the code**.

Do not review `docs/ref/**` for prose or style.

@./AGENTS.md
