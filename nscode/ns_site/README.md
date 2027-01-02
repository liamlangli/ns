# nanoscript

A 5.78-second typing sequence introduces three programs on a single WebGPU
canvas. The **compile** button starts a 40-second illustration of compilation.
Nanoscript drives the camera, meshes, materials, input, typography,
translations and playback. The [boot shell](index.html)
provides the canvas and connects browser gestures to navigation, fullscreen,
Web Audio and the clipboard. The site loads no video, external font or UI library.

## Run

Use the NS SDK from this checkout. From the repository root run

```sh
nsc run --port 9001 nscode/ns_site
```

Open [localhost:9001](http://localhost:9001) in a WebGPU browser. WebGPU
requires localhost or HTTPS. A development build with `nsc build nscode/ns_site`
uses the checked-in assets.

The site opens in English. Choose **中文** to switch languages. Click the
scene during typing to skip ahead. The site also skips typing when the
browser requests reduced motion. Select **compile** to start, or click a
program to read and copy the complete source. Scroll or drag the code on
short screens. Click the moving scene to pause or resume, drag the timeline
to seek, or choose **Install** to jump to the commands and links.

The speaker in the upper right toggles music and effects together. The site
remembers the choice in local storage when available. Sound starts on the
first interaction if the browser blocks autoplay. Pausing, scrubbing or
hiding the tab silences both tracks. The music plays more quietly while
reading code or installation instructions.

| Key | Action |
| --- | --- |
| Space or Enter | Activate the focused control, or play and pause |
| M | Mute or restore all sound |
| 1, 2, 3 | Read Fibonacci, Halton or GELU |
| Left and right | Switch files while reading, otherwise seek by 1.5 seconds |
| Up and down | Scroll the open file |
| Tab and Shift+Tab | Focus the next or previous control |
| Home or Escape | Return to the opening shot |
| End | Show the installation commands |

## Scene

- [Three cursors](src/typing.ns) follow the exact source bytes of the
  [examples](examples) as the lens pulls out from the first line of
  Fibonacci. Each word flies into the tokenizer as a unit.
  The [nsc lexer](../../nsc/lexer.ns) supplies the actual token spans and
  categories. The SDK accepts `halton` as a fragment entry and `gelu` as a
  compute entry by specifying the stage explicitly. The latter reads with
  `shader_buffer_f32` and writes with `kernel_buffer_store_f32`.
- The [typewriter](src/machines.ns) strikes the opening line of Fibonacci.
  Twenty [coupons](src/stock.ns) land in a repeatable pile. Each stub
  gives the lexical category and its other half carries the source text.
  They fan out after clearing the typewriter slot, then gather again at
  the entrance to the three-cylinder press.
- The [baker](scripts/receipts.ns) runs the [nsc parser](../../nsc/parser.ns)
  on the examples. The press prints an AST receipt for the declaration of
  `next` in Fibonacci, `u` in Halton and `i` in GELU. Each node count covers
  the printed subtree. The three sheets spread across two rows on phones.
- Two broad [conveyors](src/conveyor.ns) carry the pile and the receipts.
  The line splits into two lanes for reels and cartons. Each
  [path](src/conveyor_path.ns) has a gentle bend and meets the machines
  at a right angle. The rails, driven slats and product poses all use the
  same centerline and tangent.
- A twin-spool winder threads a perforated web around two guides. Four
  rolls of [punched tape](src/tape.ns) emerge. Their eight data rows repeat
  a sixteen-byte excerpt from each target’s Fibonacci instructions. The
  smaller central holes represent sprocket feed.
- Each sticker wraps around its reel. The [inspection camera](src/shots.ns)
  sets each resting angle from the spindle direction and the lens position.
  Reels turn according to arc length traveled relative to the moving belt,
  pause with labels facing the lens, then roll into the linker. Cartons
  ride out on slats that start inside the packing chamber. The
  camera pulls back to show the entire line inside `ns_gpu`. The scene
  illustrates compilation without producing executables in the browser.
- [routes.ns](src/routes.ns), [paper_path.ns](src/paper_path.ns),
  [stream.ns](src/stream.ns) and [links.ns](src/links.ns) hold the
  time-dependent geometry. The [playback clock](src/shots.ns) runs the line
  at three quarters speed and eases into real time from seconds 31 to 33.
  The shutter, chapter ticks and timeline scrubbing use this same clock.
- The [camera path](src/tour.ns) blends moving shots. It slows down while
  the paper comes into focus and keeps moving through every close-up.
  The lens begins to widen before the pan reverses and pulls back to show
  the GPU. A slow orbit continues through the comparison.
- [shell.ns](src/shell.ns) lights the machinery and drives the rotating
  surfaces. [optics.ns](src/optics.ns) integrates motion and tilt-shift
  defocus. Film grain and chromatic separation fade in together as the
  defocus radius grows from 1.15 to 3.9 logical pixels. The focal plane
  keeps a faint dither and the source reader removes it completely.
  The source is flat and shadowless. The [captions](src/captions.ns),
  controls and bilingual site credit are drawn after the lens pass.
- All GPU programs are typed NS functions compiled through `ns_shader`.
  Seven small batches prepare the later pipelines and the shared print texture
  while the first line is typed. The moving image uses up to 2.85 million
  pixels, with resolution adjusted from queue completion times.
  The final grain and controls pass uses the full canvas resolution.

## Build for the web

Run from `nscode/ns_site` with the SDK built from this checkout. NS generates
gzip files with `compress`. For Brotli, set `BROTLI` to a local executable or
install `brotli` on PATH. If neither is available, the first release build uses
`curl`, `tar` and `cc` to build the SHA-256-checked Brotli 1.2.0 CLI under
the repository's `bin/` directory. Vision uses the same release module.

```sh
nsc build
nsc run scripts/package.ns
nsc run scripts/preview.ns
```

Visit [127.0.0.1:9017](http://127.0.0.1:9017/) or set `PORT`. The release
pass fingerprints the unmodified Wasm and SDK loader and reports transfer
sizes. The browser suite checks the exports and the `ns.shaders` section.

Publish only `.bin/release/`. Serve Wasm as `application/wasm` and the plate as
`application/octet-stream`. Serve the two M4A files as `audio/mp4` without
additional compression. Negotiate the supplied `.br` and `.gz` variants
of HTML, JS, Wasm and the plate with `Accept-Encoding`, `Content-Encoding`
and `Vary: Accept-Encoding`. Uncompressed originals work as well. Revalidate
`index.html` and cache the fingerprinted files as immutable.

### Official site

To publish [liamlangli.com/ns/](https://liamlangli.com/ns/), run

```sh
nsc build && nsc run scripts/package.ns && nsc run test/browser.ns && nsc run scripts/deploy.ns
```

Set `NS_STAGE_ONLY=1` on the final command to verify local staging without
contacting the server. The [deployment script](scripts/deploy.ns) uses the same SSH host as the SDK
release script (`NS_RELEASE_HOST`, default `lang`). The server needs the Linux
NS SDK on its SSH path, or an absolute executable path in `NS_REMOTE_NS`.
The [remote publisher](scripts/publish_remote.ns) runs under `flock`, verifies checksums,
tests the fingerprinted assets over HTTPS and atomically switches
`/var/www/ns-site/current`. A failed homepage check restores the previous
target. Previous assets stay available for browsers with an older page.

The HTTPS server includes [ns-location.conf](scripts/ns-location.conf).
Update its asset routes for the fingerprinted M4A files before publishing.
Only the site entry points and fingerprinted assets use the new storage.
The SDK publisher still owns `/var/www/ns`, including installers, versioned
archives and the [text installation guide](https://liamlangli.com/ns/install.html).
The guide also serves as the homepage when there is no active site release.

## Assets

The browser decodes two original Sound recordings independently of startup.
[score.m4a](assets/score.m4a) loops for 40 seconds with the tail blended into
the opening. [sound.ns](src/sound.ns) places individual sounds from
[machines.m4a](assets/machines.m4a) at cursor steps, hammer strikes, outlet
crossings and other motion cues. Two air sweeps follow the camera pullbacks.
The release, slide and latch share the timing of the `ns_gpu` cover in
[mechanics.ns](src/mechanics.ns). Web Audio renders the cues once after
layout. The effects share the film clock, with an offset for the browser's
reported output latency. Seeking or unlocking audio picks up the current cue.
The browser tests measure attacks in the rendered waveform against the
corresponding animation times.

After editing source examples, labels or fonts, run `nsc run scripts/bake.ns` followed
by a rebuild. The [baker](scripts/pack.ns) emits the favicon and a single
file with glyphs, ASCII examples, lexer spans, receipt rows and a 64×64 ranked
blue-noise tile. It packs two predicted distance residuals into each byte.
The development loader inflates the gzip asset. Production uses HTTP
compression for the same data.

The optional [ITC Avant Garde Gothic LT Bold atlas](../../lib/assets/avant_garde_bold.nsfont)
contains printable ASCII in a single `FONT_MAIN` face. Other NS applications
can opt in with `ui_load_font`. The site includes a subset. The original TTF
stays outside the project. Confirm font distribution rights before publishing.
To recreate the SDK atlas from a local copy, run

```sh
ns font -f nsfont -s 64 -r 5 -m 512,512 --pot -p 2 -b 2 \
  -o ../../lib/assets/avant_garde_bold --face FONT_MAIN="$BOLD_TTF"
```

## Verification

After building the release, run `nsc run test/browser.ns` with Chrome available
or set `CHROME` to its executable. The suite checks the example math in the interpreter
and a native program. It runs the generated Halton and GELU shaders on
WebGPU against CPU references and exercises mouse, keyboard, touch,
language switching, clipboard and navigation. The last two are intercepted.
[clearance.ns](test/clearance.ns) checks every printed lexeme, category
and AST row, then samples the motion curves 240 times per scene second.
It samples 32 points per product outline against both guide rails and
checks separation between turning products, belt contact and slot clearances.
It also checks the two paper layouts, sheet curl, reel orientation at eight
aspect ratios, rolling distance, token intake, external data paths and the
inverse playback clock. [motion.ns](test/motion.ns) projects three points
at 90 Hz across eight aspect ratios. It checks for stationary frames between
stages, excessive speed and sudden changes in velocity.

- `SITE_PROFILE=profile nsc run test/browser.ns` steps through typing and the full film at 90
  timeline steps per second on a 3840×2160 canvas. It waits for GPU queue completion
  after each frame and reports submission and completion times in ms.
- `SITE_PROFILE=realtime nsc run test/browser.ns` schedules the same sequence against wall-clock
  deadlines during the opening and the 40-second film. The 90 Hz target
  allows 11.11 ms per frame.
  Actual presentation remains subject to browser and display refresh rates.

The comparison quotes the historical
[nsc Metal benchmark](../../nsc/README.md#iteration-4-gpu-vs-cpu-benchmark-apple-silicon-metal)
for end-to-end `.nsc` code generation over 16,384 function blocks. The
recorded CPU and GPU times were 544.76 ms and 3.29 ms with 165.68× reported
speedup and matching output. The hardware and stream counts illustrate
the two paths. Browser rendering performance is measured separately.
