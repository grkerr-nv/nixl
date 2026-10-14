# NIXL resiliency development

This checkout is the working repository for the NIXL resiliency feature.
The design document is currently at `~/nixl-resiliency-design.txt`; read the
relevant sections before implementing a feature. If that file is unavailable,
ask for its location rather than guessing the design.

## Branch workflow

- `nixl-resiliency` is the resiliency integration branch in this repository. Accumulate
  completed resiliency work here until the overall feature is ready.
- Develop each feature or independently reviewable change on a separate branch
  created from the integration branch. Use descriptive names such as
  `resiliency/fault-injection-adapter` or `resiliency/backend-error-tests`.
- Keep each feature branch focused on one coherent change. Use a separate Git
  worktree when working on multiple branches concurrently.
- Merge completed feature branches back into this repository's `nixl-resiliency` branch.
  Target this integration branch when opening feature pull requests.
- Before merging, review the diff, run checks appropriate to the change, and
  document the resulting behavior and any remaining limitations. Add regression
  coverage for failure handling and recovery changes.
- Treat eventual integration into upstream NIXL as a separate step from merging
  component features into this working branch.

## Communication style

- Use Caveman for concise progress updates, code and review comments, commit
  messages, and pull request descriptions. Follow its skill instructions when
  available; otherwise use the concise style described here.
- Lead with the change or result. Use short, direct sentences. Cut filler,
  repeated context, and unnecessary narration.
- Keep the details needed to understand behavior, rationale, validation, and
  blockers. Brevity must preserve technical accuracy and clarity.
- Write short, imperative commit subjects. Add a body only when the reason,
  tradeoffs, or validation need explanation. Preserve required sign-offs.
- Add code comments when they explain intent or a non-obvious constraint.
  Avoid comments that merely repeat the code.

Follow [CONTRIBUTING.md](CONTRIBUTING.md) for repository coding, testing, and
contribution conventions. Keep these instructions current if the integration
branch or design-document location changes.

# Repository instructions for AI agents

## Register documentation in CI path filters

Whenever you create, move, or rename a Markdown file (`.md` or `.mdx`) or a
README file, check its classification in `.ci/path-filters.yaml` and update
that file in the same change when needed.

- Classify documentation-only files under `components.docs` so they do not
  launch Jenkins build/test jobs. Reuse an existing matching rule when it
  already selects `docs`; do not add redundant entries.
- Check the winning component, not merely whether a pattern matches. The
  most specific matching entry wins, so `*.md` does not override `src/**`,
  `benchmark/**`, or other code subtrees. Add a more specific path or a narrow
  glob that covers documentation without excluding code from CI.
- Use the existing glob syntax: `*` matches within one path segment, and `**`
  is supported only as the entire final segment. Do not use `**/*.md` or
  `**.md`, and do not change matching semantics just to register a file.
- Inspect consumers before treating a file as documentation-only. Markdown
  used by packaging, builds, generated code, or tests must retain the
  appropriate build/test component. Existing packaging inputs include
  `/README.md`, `benchmark/kvbench/README.md`, `examples/rust/README.md`,
  `src/bindings/python/nixl-meta/README.md`,
  `runtime/store/bench/README.md`, and
  `runtime/store/crates/python-bindings/README.md`.
- Trace packaging inputs through manifest templates (for example,
  `pyproject.toml.in`), inherited workspace metadata, generated manifests, and
  build-system copies or targets. Check implicit conventions too: Cargo uses
  a package's README by default even without a `readme` field. Searching only
  final `pyproject.toml` files misses inputs such as the nixl-meta README copied
  by Meson. Protect a build input with a more specific component entry when
  a docs glob would claim it.
- On moves and renames, update obsolete exact-path entries when appropriate
  and check both paths: the dispatcher considers the old and new names.
- Verify the resulting component with `load_components` and `components_for`
  in `.ci/scripts/check_path_filters.py`. Its command-line registration check
  alone does not prove a documentation file selects `docs`. Confirm that
  accompanying code changes still select their existing build components.
- When changing filter rules, compare the winning components for every
  tracked file against the base branch and inspect each newly skipped path's
  consumers. Exercise the Jenkins Groovy matcher and job selection as well
  as the Python matcher, including mixed changes, renames, `ci:full`, manual
  runs, and fallback-to-full behavior. Distinguish local simulations from
  actual Jenkins execution when reporting validation.

These filters control Jenkins jobs. GitHub Actions workflows have separate
triggers; registering documentation here does not disable those workflows.
