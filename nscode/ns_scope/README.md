# ns_scope

`ns_scope` is a browser-like application runner written in Nanoscript, backed by
an embedded `ns_cpu` bytecode interpreter (`lib/scope.ns`). Instead of HTML/JS,
it loads remote Git repositories, direct `.nsc` / `.ns` URLs, or local projects
and runs them directly inside the browser viewport below the top navigation bar.

## Entry Resolution Priority

When given a repository or directory, `ns_scope` resolves its entry in order:

1. **Packaged `ns_cpu` image (`.nsc`)** — `ns.mod` `bundle` / `image` / `scope_entry`, then `app.nsc`, `index.nsc`, `main.nsc`, `scope.nsc`, `bundle.nsc`, `dist/*.nsc`, `bin/*.nsc`, `<name>.nsc`.
2. **Packaged single-file script (`.ns`)** — `ns.mod` `bundle` / `scope_entry`, then `bundle.ns`, `app.ns`, `index.ns`, `scope.ns`.
3. **Fallback to `ns.mod`** — parses the manifest, merges all non-excluded `.ns` files under `source` (skipping `test/`, `*_test.ns`, and other targets' entries), and compiles in-process to a cached `.nsc` image.
4. **Final fallback** — `main.ns`, then `src/main.ns`.

## Usage

```sh
ns scope
ns scope nscode/ns_scope/demo/index.ns
ns scope nscode/ns_scope/demo
ns scope https://github.com/owner/repo
ns scope https://example.com/app.nsc
ns scope sample/ns/shader.ns
```

## Multi-Tab Architecture

Each browser tab runs in its own isolated OS-backed linear memory block
(`ns_rt_heap`, 256 MiB virtual reservation committed on demand) with dedicated
`ns_cpu_module`, console buffer, virtualized `view`, and GPU/UI resource
trackers. Closing or reloading a tab immediately unmaps its memory block and
reclaims its tracked resources without affecting other tabs.

## Shortcuts

- `Cmd/Ctrl+T` — open a new tab
- `Cmd/Ctrl+W` — close the active tab
- `Cmd/Ctrl+1..9` — switch to tab 1..9 (`9` jumps to the last tab)
- `Ctrl+Tab` / `Ctrl+Shift+Tab` — cycle next / previous tab
- `Cmd/Ctrl+L` — focus and select the address bar
- `Cmd/Ctrl+R` — reload (force refresh) active tab
- `Cmd+[` / `Alt+Left` — back
- `Cmd+]` / `Alt+Right` — forward
- `F12` — toggle console drawer for the active tab
