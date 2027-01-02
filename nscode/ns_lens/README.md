# ns_lens

A standalone perspective code atlas.

Open a project directory or [profile a large repository](PROFILE.md).
Both commands default to the current directory.

```sh
ns lens [path]
ns lens --profile [path]
```

`make` builds the app to `bin/ns_lens.app` beside `ns`, and `make install`
installs it with the source in `share/nscode/ns_lens`. `ns lens` is no command
of its own: `ns` opens the installed app named `ns_lens`, and without a
compiled app it runs this project. From the repository root it also runs
directly with `bin/ns run nscode/ns_lens /absolute/path/to/project`.

Opened from Finder, the Dock, or directly from the executable's own directory
(for example `~/.ns/bin` on Windows), the app starts in an app-default
directory (`Contents/Resources`, a directory a Linux package marks with
`.ns-resources`, or the executable directory itself). That directory is never
mapped or added to Open Recent; instead the most recent project from Open
Recent opens again. With nothing remembered (or when that folder no longer
exists, which also drops it from the list) the window stays empty except for an
**Open Folder...** button in the centre, which (like Cmd+O) picks the project
folder to map.

Every window is its own process with its own project, panels and terminal.
**File > New Window** (Cmd+Shift+N) and **New Window** in the Dock icon's
right-click menu start another Lens the way this one was started (the compiled
app relaunches itself, `ns run` reruns the interpreter); the new window opens
empty. Each window shows its own Dock icon.

The scan follows the project's root `.gitignore`, excludes Git metadata, and
recognizes Nanoscript, common native/web/shader languages, scripts, manifests,
and text documentation. Directories only group a weighted binary treemap and
are not drawn. The first map estimates file area from byte size. Background
measurements fit content into those rectangles without moving the map. The
map is laid out flat, so leaves tile edge to edge. Flat, the camera is
orthographic; middle drag tilts the map plane vertically (up to 60 degrees)
and rotates it horizontally, turning the camera into a perspective view. A tilt
or rotation released under 5 degrees snaps back to level or upright.

- The interface is monochrome. Syntax highlighting and Git change backgrounds
  use color; leaf outlines are rounded rectangles with a 3-point radius.
- The map covers the whole window and is drawn first. The menu bar and
  the status bar float over it on translucent
  panels; pointer input over them never reaches the map. Menu dropdowns, the
  search box, and the commit and ignore dialogs use the same 80% background as
  the View panels, so the map stays visible behind them.
- Each minimap mark covers a contiguous piece of a real token. Its colour,
  indentation, display row and wrap position come from the same source as the
  text preview. Blank lines and spaces stay empty, including spaces in comments
  and strings. Git additions have green backgrounds and deleted lines appear
  as red ghost rows. A worker diffs changed files against HEAD after file
  changes, after a commit and every 30 seconds.
- Wheel or trackpad pinch: zoom toward the pointer with camera smoothing.
- Two-finger turn (trackpad or touch screen): spin the map about the fingers.
  On a touch screen the map starts turning once the fingers have turned about
  ten degrees, so a pinch does not twist it. A map let go within five degrees
  of upright settles there. A tilt recedes up the screen whatever the spin.
  View > Render Settings also sets the spin with its Rotation slider.
- On macOS, double-click an image or binary file on the map or in Outline to
  open it with the default application. Right-click a non-code file on the map
  or any Outline entry for Open, Show in Finder, Rename, Copy, and Move to
  Trash. Copy puts the file on the clipboard for pasting in Finder. Unsaved
  edits block moving the file or a containing folder to the Trash.
- On iOS, hold a file on the map or a row in Outline for half a second.
  A system haptic signals that the menu is open. Lift and tap Share, Rename,
  Copy, or Move to Trash. Dragging or adding a second finger cancels the hold.
- The Full and Change maps preview PNG and JPEG files, including mixed-case
  `.jpg` and `.jpeg` extensions.
- Left drag pans the map. Right-click a filename on a minimap or the path
  above the code to open the file menu without moving the camera. Right-click
  the code area to focus the file. Right drag selects text in its editor.
  Middle drag tilts the map vertically into perspective and rotates it
  horizontally about its centre (three-finger drag on a trackpad or touch screen
  tilts). Within five degrees of level or upright it settles flat. On a Mac
  the trackpad's three-finger swipes must not be taken by Mission Control or
  Accessibility's three-finger drag (System Settings > Trackpad > More
  Gestures).
- Cmd+\ (Ctrl+\ on Linux and Windows), or a four-finger tap on a Mac trackpad
  or a touch screen: hide every control but the map, and bring them back. It
  works while code is being edited.
- Zoom close to a leaf: its code becomes a syntax-highlighted, editable surface
  inside that leaf. The map keeps the entire canvas; no separate editor opens.
- Shift+wheel: scroll code inside the leaf.
- **File** (top left) opens a project and holds search, Git commands and ignore settings:
  - **New Window** (Cmd+Shift+N) opens another, empty Lens window.
  - **Open** (Cmd+O) selects a project folder to map.
  - **Open Recent** opens a submenu of the 10 projects opened most recently,
    newest first; each row names the folder and the folder that holds it, and
    the open project is marked **open**. Pointing at the row (or clicking it) shows the
    submenu, and clicking a project maps it. The list is shared by every
    project in `ns_lens/recent` under the per-user application-support
    directory (`~/Library/Application Support` on macOS), one absolute path
    per line. A project that no longer exists keeps the open project mapped
    and leaves the list. **Clear Recent**, below a separator at the end of the
    submenu, empties the list, the open project included; it is dimmed while
    the list is empty.
  - **Repositories...** opens the repository manager dialog listing the open
    project, Open Recent entries, and (on iOS) every folder under Documents.
    Click or tap a row to open the project. **Delete** opens a confirmation
    dialog. **Remove** hides the entry and keeps the folder on disk. Opening
    the project again restores the entry. To permanently delete the local
    folder, check **Also delete local files** and choose **Delete files**.
    This bypasses the Trash and leaves the remote repository untouched.
    Lens blocks deletion while the project has unsaved edits and closes
    the open project before deleting its folder.
    On mobile, the dialog uses larger touch rows/buttons and drag scrolling.
  - **Search** (Cmd+P) matches file names at once and scans file contents on
    a worker. File names appear first, followed by content matches. Each group
    lists shorter relative paths first. A query without capitals ignores case.
    Matching leaves are
    outlined, and Enter or a click flies to the file or the matching line.
  - **Commit** (Cmd+Enter) asks for a one-line message and lists every
    changed file under the opened folder, untracked files included, below the
    message field. Each row has a tick box, a path colored by its Git state
    (modified amber, added green, deleted red) and that state's letter, `M`,
    `A` or `D`, at its end; a rename lists its new path as added and its old
    path as deleted. Clicking a row ticks or unticks it, the box in the title
    ticks or unticks them all, and the wheel scrolls a list longer than twelve
    rows. Lens skips files under `.bin/` even when every file is ticked.
    With some unticked it stages the ticked new files and commits only the
    ticked paths, leaving every other change as it was. The change view and the open
    file's diff refresh when it finishes.
  - **Push** (no shortcut) pushes the branch, publishing it to `origin` when it has
    no upstream. Git runs without a terminal, so a missing credential fails
    with Git's message instead of waiting on a prompt.
  - **Ignore** opens a multiline editor for the opened project's
    `.bin/ns_lens/ignore`. Lens always ignores directories named `.bin` at
    every depth in the workspace, searches, Git changes and history maps.
    This built-in rule works without a `.gitignore` and stays active when
    you clear the editor. Files like `model.bin` remain visible.
    **Save** or Cmd/Ctrl+S writes the file and refreshes the map immediately.
    Escape closes the editor. Save other edited files
    before applying rules. Each nonempty line is an extended regular
    expression matched against the project-relative path with `/` separators.
    Matching a directory excludes all its children. macOS and Linux use
    POSIX ERE. Windows supports anchors, grouping, alternatives, repetitions,
    ranges and ASCII named classes without requiring a separate runtime.
    For example, `(^|/)node_modules(/|$)` excludes dependency folders and
    `_test[.]ns$` excludes test sources. Lines starting with `#` are comments;
    invalid expressions are logged and skipped. These rules add to `.gitignore`
    and apply in every map mode and search.
  - **Quit** (Alt+Q or Ctrl+Q) closes the current desktop window, including
    when the terminal has focus. Save files with unsaved edits first.
- The controls are listed at the bottom left, above an activity row that shows
  the running search, commit, push, pull or branch command with its progress,
  and the latest message.
- The menu bar contains dropdown menus only; other controls belong in floating
  panels, dialogs, the canvas or the status area.
- Click the round knob near the bottom right to open the mode wheel. Drag
  the knob to reposition it. Lens remembers its position for each project.
  Hover over a sector to expand it and click to switch modes. Click the
  centre or outside the wheel, or press Escape, to dismiss it.
  With the map focused, hold **Z** and flick the pointer towards a mode.
  Release **Z** to switch, even beyond the rim. The highlight follows the
  direction through the gaps. Near a window edge, the wheel shifts inward
  but the gesture stays centred where you pressed **Z**. Return to that
  point before releasing to cancel.
  **code** shows source files
  and plain text, including `.gitignore` and files without extensions. Lens
  checks the first 4 KiB of unfamiliar files for text after the first map.
  **change** shows staged, unstaged and untracked files in the opened folder.
  **full** shows every scanned file. A file
  that is not text is a name tile; a deleted file has no leaf. **history**
  shows the folder's commits (below). Cmd+1, Cmd+2, Cmd+3, Cmd+4 and Cmd+5
  select **code**, **change**, **full**, **history** and **debug** directly.
  Each sector shows its shortcut.
- **View** (right of **File**) opens two floating panels, each of which can
  be dragged by its title bar, resized from every edge and corner (the grip in
  the lower-right corner marks it), and closed with its **x**. **Outline** and
  **Terminal** are independent toggles. Both float over the map on the shared
  80% background, as every popup does, so the code behind them stays faintly
  visible. Their open state, position and size are written to the project's
  `.bin/ns_lens/layout` and restored when that project opens again; deleting
  that file returns both panels to their built-in defaults.
- The same file keeps the map's view: the camera's offset, zoom and tilt, the
  map mode, the scoped folder, the selected file and the outline's scroll and
  selection. It is written a second after the camera comes to rest, when another
  project is opened and on quit, so launching Lens restores the last view.
  Switching projects or folders fits the map to the window with 16 points
  of padding inside the visible bars, preserving rotation and tilt. Lens
  drops saved folders and files that no longer exist.
  - **Outline** is a tree of every scanned folder and file. Every folder starts
    folded; the button left of a folder unfolds and folds it. The open folders
    are remembered in the project's `.bin/ns_lens/outline` (one
    project-relative folder path per line), so reopening the project restores
    the tree; deleting that file returns to all folders folded. Clicking a
    folder's name scopes the map to that folder's contents, and clicking it
    again (or **all**) returns to the whole project. The scoped folder is
    marked in the panel and named in its title bar. **+ file** and **+ folder**
    create an entry in the selected folder (or the selected file's folder), and
    **rename** renames the selected entry. On other desktop platforms,
    right-clicking a row starts a rename. Names cannot contain a path separator, and a rename never replaces
    an existing entry or discards unsaved editor text. A changed file takes
    the commit dialog's color for its Git state and ends its row with the
    state's letter; a folder holding changes does too, with the one kind its
    changes share or `M` when they differ.
  - **Terminal** runs the user's `$SHELL` as a login shell in the opened
    project root through a pseudo-terminal. It renders the shell's VT output
    (colours, cursor addressing, erase, scroll regions, alternate screens,
    wide characters) and sends keys back, so prompts, `vim`, `less` and build
    commands work. Click the panel to give it the keyboard; Cmd+V pastes,
    Cmd+K clears, and the wheel scrolls the retained scrollback. Drag across
    the text to select it (past the top or bottom edge scrolls the history),
    double-click to pick a word, triple-click for the whole line, and Cmd+C
    copies the selection. **restart**
    starts a new shell, and closing the panel keeps the running shell alive so
    a build continues while the panel is hidden. Reopen it from **View**. The
    panel's size is sent to the shell, so terminal-aware programs reflow.
    On Windows, Lens runs `%COMSPEC%` through ConPTY. The panel reports when
    the host lacks pseudoconsole support.
- **history** is a read-only view of the commits that touched the opened
  folder (`git log -- .`), newest first, in a floating list at the left: each
  commit is one line with its short hash, message, author and commit time; a
  narrow list cuts the message first. Drag the list's right edge to change its
  width, which is saved in `.bin/ns_lens/layout`. The
  list loads 150 commits at a time and reads the next page as it scrolls near
  the end. A click or Up/Down (Page Up/Down a page) selects a commit, and the
  map becomes a treemap of the files that commit changed, paths relative to
  the opened folder, each leaf's area following its changed lines. A merge is
  compared with its first parent; a rename shows its old path deleted and its
  new path added. A floating panel at the right holds the commit's message,
  author, date, parents and line counts, with **copy hash**, **copy message**
  and **copy commit** buttons. Details are lazy: the list only reads one line
  per commit, a commit's message and file list are read when it is selected,
  and a file's diff is read on a worker only once its leaf is on screen large
  enough for its rows to show, or when it is selected. The body stays empty
  until the diff arrives. Its hunks, changes and context then flow in columns
  as marks from afar and as text up close. Right click selects a file and
  flies to it. Left click selects it. Clicking its path row copies the path.
  The selected file adds **copy path** and **copy diff** to the panel;
  Cmd+C copies the selected file's diff, or the whole commit when no file is
  selected, and Escape clears the file selection. Nothing in this mode can be
  edited. A commit, pull or branch switch made in Lens reloads the list. A
  diff past 64 KiB keeps its last part. Leaving history returns to the map
  and camera it came from; history mode itself is not restored when the
  project opens again.
- The map chooses detail by screen size. Minimap generation for sources
  under 1 MiB keeps all rows at every zoom. Very small leaves can still
  show only a border. Glyphs appear at
  0.18 scale and editing starts at 0.5.
- Code has no fixed size. Each cached page retains syntax-highlighted glyphs,
  token-coloured vector marks or a small image of the same marks. The camera
  scales each page with its leaf. One code-pixel-to-world ratio is shared
  by every leaf. Lines flow
  down newspaper columns across the leaf, preview and editor alike.
  Each file takes the largest font its leaf holds, with line
  height in fixed proportion to the glyphs; spare width spreads the columns,
  and editing keeps the scale until the text outgrows the leaf. A column is as
  wide as 90% of the file's non-empty lines; longer lines wrap onto the
  following rows, like Vim's `wrap`, numbered only on their first row. Glyphs,
  minimap bars and editing overlays share that row grid. At editing zoom a
  hovered file smaller than 1 MiB
  becomes an editor at the same scale, with selection, undo/redo and
  Cmd/Ctrl+S. Each file's path relative to the opened folder is the leaf's top
  row, in bold at the code font size, scaling with the code and showing
  alongside its glyphs. The path underlines under the pointer, and a left
  click copies it to the clipboard. When space permits, the file name appears
  in small bright text at the top left of a minimap. Hovering over the name
  underlines each visible line of the label.
- Right-clicking the code area focuses it at a readable code size, framing its top. Zoom
  stops once code reaches 50 times its editor size.
- The progress bar tracks the visible minimaps or, at close range, the
  visible files whose text is ready. Skipped leaves do not count as loading.
- The status bar starts with a down arrow counting upstream commits not pulled
  yet and an up arrow counting local commits not pushed. Lens fetches in the
  background every five minutes, and after opening a project. Both are
  buttons: the down arrow runs `git fetch` then `git pull --rebase` (Git
  refuses while the work tree has uncommitted changes, and Lens shows why),
  and the up arrow pushes. A branch without an upstream counts as ahead the
  commits no remote has yet and nothing behind; its up arrow publishes it to
  `origin`, and its down arrow says there is nothing to pull from.
- Right of the arrows, the branch button names the checked-out branch (or the
  commit of a detached HEAD), shortening a long name in the middle so its
  start and end stay readable; Lens reads it again every five seconds and after
  every Git command, so a switch made in a terminal shows up. Clicking it opens
  a menu above it:
  - **Create Branch...** asks for a name and creates the branch at HEAD,
    switching to it. Blanks in the name become dashes; a name that is taken or
    starts with `-` keeps the dialog open, and Git reports any other name it
    refuses.
  - **Pull Remote Branch...** runs `git fetch --all --prune` and opens a search
    over the remote-tracking branches, laid out like Cmd+P: typing filters by
    name (a query without capitals ignores case), Up/Down select, and Enter or a
    click checks the branch out. A remote branch without a local branch of its
    name gets one that tracks it; one with a local branch switches to it and
    fast-forwards it to the remote, which Git refuses if the two have diverged.
  - The local branches, the current one marked `current`. Clicking another
    switches to it; the wheel scrolls a list longer than twelve rows.
  - **Delete Current Branch** switches to the default branch (the one
    `origin/HEAD` names, else `main` or `master`), then deletes the branch it
    left with `git branch -d`, so Git keeps a branch whose commits are on
    neither its upstream nor the default branch, and says so. It is dimmed on
    the default branch and while HEAD is detached.

  Switching, pulling a remote branch in and deleting refuse while an editor
  tab has unsaved edits, which a later save would write over the other
  branch's files. Escape or a click outside closes the menu.
- The status bar also shows actual FPS and process resident RAM in MiB, sampled
  once per second. The RAM bar and percentage use total physical memory as the
  scale. A quiet window can show `1 FPS (idle)` while holding its last image.
  Input immediately requests another frame. Narrow windows hide the loading
  indicator first.
- Without a path argument the map opens the shell's working directory.
- At 1 MiB (1,048,576 bytes) or larger, the file initially shows its size
  in the center. Click or tap it once to build its minimap in the background.
  Hovering, panning and zooming alone leave it unloaded. After requesting
  the minimap, zooming in previews up to the first 64 KiB of text. Click
  the text at editing zoom or choose **Edit > Edit selected file** to load
  the full source. Only a complete read can enter the editor. Save edits
  before switching the Lens editor to another file.

## Large repositories

Lens requests a snapshot of up to **16,384 files and directories** combined.
It skips `.bin/` directories at every depth, even without a `.gitignore`.
Other native callers of `os_dir_scan` keep the 4,096-entry default. The scanner
reserves space for the current directory before descending into subdirectories.
A notice identifies a full snapshot. Use **File > Ignore...** to exclude
generated trees, or open a smaller folder. The limit affects which files reach
the map.

The native app opens its window before scanning. The `open` worker builds
the first Code map from names and file sizes collected during enumeration.
After the first frame, `details` measures smaller sources in the background,
starting with visible leaves. Code mode reserves space for unclassified
names so newly identified text can appear without moving existing files.
With known sources present, these slots take at most 10% of the map.
The camera and file rectangles stay fixed across measurements and saves
that preserve the file list and types. Files of 1 MiB or more or with unknown size skip
automatic full reads and minimap generation. A project switch cancels the
old scan between entries. A filesystem call already in progress can still
take time to return. Lens discards superseded results and keeps unsaved edits.

Live editing grows the file's area on the next frame after its wrapped
source grows by at least 10% and two rows. Shrinking by at least 25% and
three rows triggers a smaller area after 1.5 seconds without another edit.
Git deletion rows do not count toward either threshold. The map redistributes
space within a fixed rectangle of up to 16 neighboring files in the same
directory. Directory boundaries and subdirectories stay fixed. An isolated
file refits its text inside its existing rectangle. At editing zoom, the
camera tracks the editing row and compensates for the new text scale.

For a stalled scan, set `NS_LENS_SCAN_LOG=1` before starting Lens. The
Windows diagnostic package enables this with `ns_lens.exe.scan` next to
the executable. Each launch creates a local `scan-*.log` in the Lens app
data directory (`%LOCALAPPDATA%\ns_lens` on Windows, with `%TEMP%` as a
fallback). During a scan, the window samples the worker once a second.
`stage_s` measures time spent in the current step, `entry` is one-based,
and `processed` is the last progress checkpoint. A queued project switch
shows `pending=open`. Logs include paths and filenames. Redact sensitive
names before sharing. Logging is off by default in regular builds.

For measured files the GUI hashes and measures the same bytes in 64 KiB blocks. If long
lines require a second pass, the scanner verifies that both reads match.
A refresh can reuse the previous measurements after verifying the file hash.
Noninteractive builds can also use the validated records in
`.bin/ns_lens/files/*.metrics4.cache` and `.bin/ns_lens/index.cache`. Lens
coalesces panel, outline and window state saves on a worker. `ns clean`
preserves project state in `.bin/ns_lens/`.
When that directory is missing, Lens copies any existing layout, outline and
ignore settings from `bin/ns_lens/` and leaves the originals intact.

The overview draws outlines and filenames independently of source loading.
Detailed files get their names first. The remaining labels share a budget
of up to 2,048 names in descending order of file area. Labels stay inside
each border. A second line can fit a full name, and an ellipsis marks a
shortened name. Very small files can show only an outline or stay empty.
Panning keeps the same panel fills, outline thresholds and label budget
at a given zoom. Cached minimaps remain visible while new previews wait
for the camera to settle. Above 256 mapped files, slow frames can delay
new previews for the smallest files. Up to eight workers prepare pages
of up to 16 files each.

Distant code uses small images computed from the actual syntax runs. Each
pixel blends the colors of real marks in proportion to the area they cover.
Indentation, wrapping and empty space follow the source. Lens checks the
source hash, layout and colors before displaying a result. The image cache
has five cell sizes from 16 to 256 pixels. It allocates up to four 1024×1024
RGBA pages per size on demand, with a CPU copy of each page. The smallest
size alone can hold 16,384 files. Lens uploads at most one 4 MiB page per
frame and waits for the upload before drawing a reused cell. When only the
resolution changes, the current image stays visible until the sharper image
is uploaded. Changes to the source, diff, theme or layout invalidate both.

Closer views, edits and Git changes use vector marks. A worker page holds
32,768 marks shared between its files. A source under 1 MiB that exceeds
its reservation gets extra space for all its marks. Only requested sources
of 1 MiB or more can skip rows to stay within the vector budget. For files
over 8 MiB the worker reads successive chunks ending at line boundaries.
Lens pauses background uploads during camera motion. At rest it checks a
2 ms budget between slices of up to 2,048 vector marks. It retires up to 32
batches per frame, defers new background batches at 4,096 batches or
3 million vertices and keeps visible content available.

In the nearest LOD, changes compare HEAD against the current edit buffer,
including staged, unstaged and unsaved changes. Added lines have green
backgrounds; removed lines appear as read-only red ghost rows immediately
before their replacement or following context. Source line numbers and mouse
navigation retain their actual document positions. Edits refresh the diff after
200 ms of quiet; HEAD is checked every two seconds. Git baseline and patches
are cached against HEAD and buffer hashes. Git must be on PATH (macOS/Linux);
untracked files are entirely added. Entirely deleted files do not yet receive
their own treemap leaf.

A separate foreground worker loads source previews and measures
wrapped rows. The preview cache holds 48 files. Glyph batches cover the
visible rows and columns plus a small margin. A close view limits background
minimap loading to two workers. Lens keeps one edit buffer with 64 undo snapshots. Process
memory also includes the renderer, source text and pending work.

Git operations, search and diffs run on workers. An empty or unavailable
source contributes no code marks.

Full rows use retained glyph batches, including the active editor. The immediate
UI stream draws selection, Git backgrounds and the caret. Cached glyphs share
a two-million-vertex budget; current-frame draws survive until submission.
There is no 100-column truncation.

Lens keeps the previous frame while idle. Foreground file/terminal polling runs
at 100 ms, with a maintenance redraw at most once a second; input, resizing and
ongoing work redraw sooner. Animations - progress bars, the indeterminate activity sweep and a focused terminal's caret fade - draw at the display rate, and a progress bar eases between the coarse values Git reports. Inactive, minimized or occluded windows skip UI
updates and rendering and poll file/terminal changes once a second. Returning
to the foreground refreshes the view, including changes received in background.

## Validation

```sh
bin/nsc check nscode/ns_lens
bin/ns lint nscode/ns_lens
bin/nsc test nscode/ns_lens
bin/nsc test --cpu nscode/ns_lens
bin/nsc test --cpu nscode/ns_lens/test/batch_native.ns
make check-nsc-functions
```

See [Profiling Lens](PROFILE.md) for the automatic report and interactive
frame logging.

## iOS editor

The manifest remains `target = "exec"`. Generate the Apple project with
`bin/ns project nscode/ns_lens`, select **ns-lens iOS**, and set your signing
team in Xcode. The first iOS build requires CMake, curl and network access;
it builds checksum-pinned libgit2 1.9.1, libssh2 1.11.1 and OpenSSL 3.5.4
under the generated project's `Dependencies/Git`. Subsequent builds reuse them.
Device and simulator builds are arm64. Git licenses are bundled with the app.
Other applications only acquire these dependencies when their linked source
explicitly calls `os_git_embedded()`.

Repository and SSH identity actions are in the **Repo** menu next to Edit.
Repo > Generate SSH Key creates an unencrypted ed25519 key in OpenSSH format,
stores it in Keychain and copies its public key for your Git host or a
machine's `authorized_keys`; it refuses to replace an existing key. Repo >
Copy Public Key copies it again (OpenSSH-format keys only). Repo > Import SSH
Key selects an OpenSSH/PEM private key from Files, then asks for its
passphrase. The file is read into memory without a copied key file; the
identity is saved as a single device-only, when-unlocked Keychain record. An
encrypted OpenSSH passphrase is checked when connecting. Repo > Remove SSH Key
removes the stored identity. One identity is active at a time, and the private
key never leaves Keychain.
First connections show the SSH host's SHA-256 fingerprint in OpenSSH Base64 notation; verify it
with the server before trusting it. A changed fingerprint is refused rather
than replacing the trusted key. HTTPS certificate validation remains enabled;
HTTPS cloning currently supports public repositories, not token entry.

Repo > Clone Repository accepts an SSH/HTTPS URL and a local folder name.
Repo > Manage Repositories... opens the same repository manager as
File > Repositories... and the empty screen's **Repositories...** button.
Cloned repositories and imported folders live in the app's Documents folder,
so the Files app shows every file under On My iPhone > ns-lens; they reopen
through Open Recent, which the empty screen lists under Open Folder. Clones and
imports an older build kept in Application Support move there on launch.
File > Open imports a folder as a copy; changes do not automatically write
back to the original Files location. Repo > Commit Identity sets the author name and email once for every
repository, in the app's global Git config (`Library/Application Support/Git`);
it also clears an identity an older clone stored in the open repository.

The existing editor, syntax highlighting, outline, project search, Git diffs,
history and commit/push panels are shared with desktop. The Edit dropdown
exposes save, undo/redo, selection, clipboard, tab insertion and keyboard
visibility to touch users. System input methods commit UTF-8 text; cursor
movement and deletion preserve UTF-8 scalar boundaries. Dialogs adapt to the
phone's content width and keyboard. This does not yet implement grapheme-cluster
selection for multi-scalar emoji or a native text-selection handle overlay.

The mobile Git adapter covers the commands these panels issue. Pull currently
fetches and fast-forwards; divergent histories are refused without discarding
local commits. Resolve a divergent rebase on a desktop. Git hooks, submodule
recursion, Git LFS and arbitrary Git command execution are not provided.

iOS has no local shell, so the View menu lists only the outline there; the
terminal panel is desktop-only. The embedded SSH transport stays in use for Git.

Validation:

```sh
bin/nsc test nscode/ns_lens
bin/nsc run --cpu scripts/test_embedded_git.ns
```

The latter builds the same embedded backend on an arm64 Mac and runs it with
AddressSanitizer and UndefinedBehaviorSanitizer against temporary repositories
and a throwaway loopback sshd.
A real-device acceptance pass should import a throwaway encrypted key, verify
and trust a test host, clone/edit/save/commit/push a test repository, restart the
app, and check Chinese input and keyboard/rotation behavior on iPhone and iPad.

## Debug mode

Choose **debug** from the mode wheel, or press **Cmd+5**. For a local
project with an `ns.mod`, **Run** launches the default target; enter a target
name in the field to select another `[[targets]]` entry. Lens saves the active
editor document before launching. The program initially pauses at its first
executable source location. **Continue**, **Step** (into the next distinct
source line), **Pause** and **Stop** control the session. Pause takes effect
at a source safepoint; a blocking native call must return first.

The source panel marks the paused source line with an opaque amber band,
border and execution arrow. The Instructions panel uses the same treatment
for its current PC row. Breakpoints have a separate left gutter: a small filled
yellow rounded rectangle means enabled, and a hollow rectangle means absent.
Both markers stay visible when execution pauses on a breakpoint. **Use selected**
loads the map's selected file; click a line number to toggle a source
breakpoint, including before Run. Breakpoints apply to executable locations;
blank lines and declarations without runtime work do not stop. The source
pane scrolls independently of the map. Breakpoints stay for this window's
current project and are cleared when another project opens.

The instruction pane follows the actual runtime selected by `ns run`:

- `eval`: source execution in the AST interpreter.
- `emu`: decoded ns_cpu operations, register operands and runtime/function names.
- `exec`: addresses and encoded hardware instructions read from the running
  executable (AArch64 words or x86-64 bytes). This initial view does not decode
  native mnemonics or offer instruction stepping.

A foreign-machine exec target falls back to eval, just as an ordinary run
does. Browser targets report that breakpoints are unsupported. Local debugging
uses a direct child-process launcher on macOS, Linux and Windows. It is
unavailable on iOS and visionOS. This is a cooperative source debugger.
Restart the session after changing source.

Debug mode has three independent floating panels: source and run controls,
**Instructions**, and **Registers & Stack**. Drag each panel by its title bar
to place it freely, and resize it from any edge or corner. Clicking a panel
brings it above the other debug panels; input is captured throughout a drag
or resize, so it does not pan or select the map underneath. Each project's
`.bin/ns_lens/layout` remembers all three panels' positions and sizes.

Source, instructions, registers and stack scroll independently within their
panels. Continuing keeps the last stopped snapshot visible with a `last stop`
label until the next pause. The runtime publishes instructions, registers and
stack together in a single atomic state file.

- `emu` shows every register in the active ns_cpu frame, including constants,
  as hexadecimal bits and signed decimal. Stack lists the current function,
  saved caller frames with their registers, and the active register-stack
  window at its real word offsets.
- `exec` saves the target state before setting up the debug call. AArch64
  captures x0-x30, SP, NZCV and q0-q31; x86-64 captures the general registers,
  RSP, RFLAGS and xmm0-xmm15 (128-bit SIMD lanes). PC points to the program
  operation after the safepoint restore. Stack shows the allocated current
  native frame as address/word pairs (up to 4096 words, explicitly marked
  when truncated) and a bounded native backtrace including debugger helper
  frames. Registers are restored before execution resumes.
- `eval` explicitly reports that the AST interpreter has no register file.
  Stack shows interpreter call frames, named local bindings as raw bits, and
  the VM byte stack. Aggregate binding previews show the first eight bytes;
  the full backing bytes remain in the raw stack view.

Registers are shown as individual rounded outlines without a background fill.
After **Step**, only registers whose raw values changed since the last pause
in the same register frame/thread get a yellow outline. Unchanged registers
keep their normal outline; the next pause replaces the change set, and a
restart clears the baseline.
Comparison uses register names, including both halves of SIMD values. A new
virtual frame or another native thread establishes a fresh baseline, so reused
register numbers in a callee do not look like changes to the caller's values.
The last 32 frame/thread baselines are retained, so stepping back to a caller
can still highlight its changed return register. First snapshots, newly
appearing registers, evicted frame baselines and stops after Continue stay neutral.

Each instruction has a small cycle estimate at its lower-right corner. These are deliberately coarse,
heuristic latency/host-work classes, not measurements and not a throughput or
wall-time prediction. They are not additive: pipelining and overlapping work
can make a run shorter than the sum. Debug safepoints and debugger I/O are
excluded.

Native rows use broad classes such as ALU `~1-3 cyc`, divide `~5-40 cyc`, and
memory `~4-300+ cyc` to allow for cache behavior. Calls show entry/branch cost
plus `body`; the callee's execution is not assigned a made-up fixed cost.
AArch64 classification uses instruction encoding masks. The emitted x86-64
subset is split at decoded instruction boundaries before assigning a class;
unsupported/truncated encodings remain an unknown byte row (`~? cyc`).

For ns_cpu, the estimates include the VM dispatch and helper entry: simple
operations are tens of host cycles, allocation/formatting hundreds to
thousands, and I/O/calls explicitly carry variable work or waiting. These VM
ranges are engineering heuristics, not calibrated benchmark results. A `+`
means data size, cache misses, callee work or waiting can increase the cost
without a fixed upper bound. AST interpretation and unknown instructions show
`n/a` or `?` rather than fabricated numbers.

The native class scale is informed by the latency/throughput distinction and
instruction groups in the [Arm Cortex-A77 Software Optimization Guide](https://documentation-service.arm.com/static/5f05e6b9cafe527e86f61ac3).
It is not a claim that the host is an A77 or that these are its exact timings.

Snapshots show raw machine values, not typed watch expressions. The native
SIMD view does not include AVX upper lanes or architecture-specific control
registers beyond the flags listed above.

Each run uses its own `.bin/ns_lens/debug/<session>/` directory for protocol
files and its instrumented native executable. Ordinary build artifacts are
kept separately. Build errors and program output appear at the panel's bottom;
complete output is saved in the session's `output.log`. Stop,
project switching and window termination close that child session. A paused
child exits if the owner's heartbeat expires.

For a standalone Lens binary, `ns` must be on PATH; `NS_LENS_NS` can name an
explicit toolchain executable. Launching Lens through `ns` supplies this path.
The underlying CLI is `ns run --debug-session <directory> [target]`; the
controller owns `alive` (epoch seconds), optional `root`, `breakpoints`
(one `file:line` per line), and atomic `command` (`sequence action`) files.
The runtime atomically publishes `state` with mode, file, line, instructions,
`#frame`, `#registers` and `#stack` sections, and a changing stop marker. Sequence numbers
prevent commands being replayed.
