# Changelog

## Unreleased

- Recognize `lit` as a Nanoscript declaration keyword.

## 0.1.2

- Add editor-title buttons and command-palette entries to run or build the
  current Nanoscript project in VS Code's integrated task terminal.
- Add the `nslang.executablePath` setting for selecting the `ns` executable.
- Associate every file named `ns.mod` with the TOML language mode.
- Export the `Nanoscript` dark color theme, matching the native NSCode editor's
  syntax palette and core editor colors.

## 0.1.0

- Initial release: TextMate grammar and language configuration for
  Nanoscript (`.ns`) — keywords, primitive types, numbers with type suffixes,
  strings, backtick format-string interpolation, comments, and bracket /
  indentation support. `ns.mod` manifests are associated with TOML.
