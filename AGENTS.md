# Verify changes

Run `./scripts/verify.sh` for one-off verification. It cleans up the build
directory it creates. Follow the README build steps when you need an
incremental build or a binary to run after verification.

# Lint

`./scripts/verify.sh` ends with `scripts/lint.py`, which checks only the lines
your branch changes; run it alone with `scripts/lint.py --build build/dev`
after a dev build. It needs clang-tidy 18+ and Node.js 20+ (ESLint and
TypeScript are fetched with npx when not installed). A new function must meet
the size and complexity limits. A function that already breaks them may be
changed only if it gets no bigger or more complex than at the base, so split
it rather than adding a branch to it.

- Decode outside input (model tool calls, HTTP bodies, T3 and database rows)
  once into a typed struct or a `std::variant`, then `std::visit` it with one
  lambda per alternative and no default. Keep `Json` at those boundaries.
- Do not compare `kind`/`type`/`name` strings outside the decoder.
- Web scripts you write or rewrite start with `// @ts-check`; declare state as
  JSDoc tagged unions (`{ kind: 'a', ... } | { kind: 'b', ... }`) and end each
  `switch (x.kind)` with a default that calls `assertNever(x)`.
- Files over 400 lines may only shrink.
