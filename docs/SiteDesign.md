# The design of the website

This page records the visual decisions behind the [Neura website](https://libneura.github.io/neura/), so that a change to the site continues the design instead of replacing it by accident. [Website maintenance](Site.md) covers how the site is changed, checked, and published. Read both before editing a file in [`site/`](../site/).

## The idea

The site looks like an illustrated research journal crossed with an early computer archive, seen after dark. Its palette is a glazed statue's: a deep navy ground, white reading text, and a cream ink, with a brighter blue as the second hue. Every plate counts its marks out in two blues, side by side, in an ordered dither, with cream for its light.

Three decisions follow from that, and every page keeps them:

- **A dark ground, a pale reading color, and a cream ink.** Cream is the ink of links, controls, and the art around the title; blue appears inside plates, in the dither, and as a marker, never as text.
- **Three voices of type.** Tall narrow headlines, wide reading text, and condensed capitals for labels.
- **Plates made of counted marks.** Every illustration is built from dots, lines, or square pixels, with one way of counting per plate, and finished with a visible ordered dither.

The site has two registers. The front page is the printed sheet laid on a table: a centred canvas on a field of slowly moving dither, a band at its top, the title drawn into a circuit, plates across the canvas, and a closing poster. The documentation is the reference room: the same colors and typefaces, without the field or the band, set for reading and for finding things quickly. Both hold large areas of near black and spend the ink in a few decisive places: the primary action, the current place in the navigation, the plates, and the poster.

## Colors

The colors are custom properties at the top of [`site/assets/site.css`](../site/assets/site.css). [`artwork/site/plates.py`](../artwork/site/plates.py) holds the same values for the plates (`GROUND`, `PALE`, `INK`, `BLUE`). Change both together, and draw the plates again.

| Property | Value | Role | Contrast |
| --- | --- | --- | --- |
| `--ground` | `#060b4f` | The page and the canvas. | |
| `--pale` | `#f2f3f8` | Reading text, headlines, the logo, and the blips of the opening's circuit. | 16.2 to 1 on the ground |
| `--ink` | `#f4d884` | The primary action, links, the band, and the wires and nodes around the title. | 12.8 to 1 on the ground |
| `--blue` | `#3250d6` | The dots of the band and of the halo behind the title; the current section of a page, and the edge of a quotation. Never text. | 2.8 to 1 on the ground |
| `--raised` | `#0c1466` | The search box and its results. | |
| `--rule` | `#212f8c` | Fine dividing lines. Never text. | |
| `--quiet` | `#c3c8e6` | Labels, captions, and secondary text. | 10.9 to 1 on the ground |

The field around the front page's canvas is `#0a1580`, set as `--field` on `body.front`. The plates are drawn in `#0a1580` (`GROUND`), `#2846d6` (`INK`), `#4c65cc` (`BLUE`), and cream `#f4d884` (`PALE`). The wordmark behind the closing poster's links is the poster's ground with 8 % of its text color mixed in.

A button on the front page's opening is ground on pale; the masthead's one filled action is ground on ink. Dark is the default: a page declares `color-scheme: dark`, and a reader who asks for a light theme gets [the light theme](#the-light-theme). Code has its own colors, described [below](#code).

Add no other hue. A new tone is a mixture of these, and text in it reaches 4.5 to 1 against what is behind it.

### The light theme

A reader whose system or browser asks for a light theme gets a blueprint instead of the stain: paper `#f2f1ee`, dark blue text `#0f1460` (14.4 to 1), a blue ink `#1f29c9` for links and controls (8.4 to 1), the logo's own slate `#768092` as the second hue and the logo's color, and quiet text `#4a5170` (6.9 to 1). The plates have light versions in `site/assets/plates/light/`, drawn by the same script with a dark gritty blue `#161bb4` as their darkest tone and the ink dithered between slate and a bright blue `#4f63ff`; each page offers them with `<picture>` and `prefers-color-scheme`. On the front page the field around the canvas is that blue, under the same moving dither in `#4f63ff`, the canvas is paper, and the closing poster is the blue panel. The art around the title is drawn in the blue ink, and the dots of the band and the halo are the ink at 30 to 35 % on paper, because the light theme's second hue is a grey. The custom properties are redefined in one `@media (prefers-color-scheme: light)` block at the top of the stylesheet, and the front page's light rules sit at its end. There is no switch on the page: the site follows the reader's setting.

## Type

The fonts are files in [`site/assets/fonts/`](../site/assets/fonts/), each under the SIL Open Font License 1.1, with its license text beside it. No font is loaded from another host.

| Voice | Face | File | Used for |
| --- | --- | --- | --- |
| Display | Big Shoulders Regular | `BigShoulders-Regular.ttf` (92 KB) | Headlines, in mixed case, set tight and tall. |
| Label | Big Shoulders Bold | `BigShoulders-Bold.ttf` (92 KB) | Navigation, categories, captions, and controls: 13 px capitals, spaced by 0.09 em. |
| Reading | Work Sans Regular | `WorkSans-Regular.ttf` (184 KB) | Paragraphs, at 17.5 px on a 28 px line. |
| Code | Red Hat Mono Regular | `RedHatMono-Regular.ttf` (34 KB) | Code, commands, and the truth table. Never labels. |

Big Shoulders is by The Big Shoulders Project Authors, Work Sans by The Work Sans Project Authors, and Red Hat Mono by The Red Hat Project Authors. The files are the upstream TrueType files, unchanged. They are not subset or compressed, which costs about 400 KB on a first visit; converting them to WOFF2 subsets is an improvement that waits for a tool to do it reproducibly.

Work Sans ships in one weight. Reading text has no bold: emphasis comes from the label voice or from the ink color.

Scale changes in jumps. A label is 13 px beside a headline of 46 px or more. The front page names the project, "Neura", at up to 19 rem, centred, and has no slogan: its words are the README's. The wordmark of the closing poster is set as wide as the reading grid: "NEURA" is 2.083 em wide in Big Shoulders Regular, and the rule `font-size: calc(var(--grid) / 2.083)` sets it across the grid. The divisor is a property of the word and the face.

In the documentation, the page title and its sections are set in the display face, and smaller headings in the reading face, so that a long reference keeps a calm hierarchy.

## Grids

The front page nests two widths, both custom properties: `--canvas`, 1440 px, which plates and the poster fill, and `--grid`, 1080 px, which holds everything a reader reads. At a 1920 px viewport that leaves broad dark margins outside the canvas.

| Part | Composition |
| --- | --- |
| Masthead | Four quiet links, the logo on the centre axis, and four more links, the last of them the one filled action. Both groups keep the same gap and lean on the logo, so the row balances around the middle of the page. A fine rule closes it. Below 72 rem the links fold into a `<details>` menu beside the logo. The masthead is the partial `site/partials/masthead.html`, shared by every page. |
| Opening | Described [below](#the-opening): the name at the centre of the canvas with its art, a measuring rule across the grid, then the README's opening paragraph and the actions, centred under it in up to 46 rem. |
| Spreads | Twelve columns: a plate in six, and a section of the README in the other six, alternating sides. Below 54 rem they become one column, because twelve columns and their gaps are wider than a phone. |
| Closing poster | Described [below](#the-closing-poster). |

## The documentation

Every page of the documentation, generated by [`scripts/site_docs.py`](../scripts/site_docs.py), has three parts, so that a reader always sees where they are and how to move on:

| Part | Composition |
| --- | --- |
| Masthead | The shared masthead, compact, and fixed to the top while the page scrolls. |
| Directory | 17.5 rem on the left: the search box, then every section of the documentation as a disclosure, with the current section open and the current page marked in ink. The standard library's modules are grouped by package. It scrolls on its own. |
| Page | Up to 47 rem of reading: the path to the page, the document, where it came from with a link to edit it, and links to the previous and next document. |
| Contents | 15 rem on the right: the page's sections and subsections. The one being read is marked in ink while the page scrolls. |

Below 80 rem the contents column is left out; a heading's own link still gives its address. Below 54 rem the page is one column: the search box, a link to the list of documents, the page, and then the directory.

The search box opens on `/` or Ctrl+K and reads `assets/search.json` the first time it is used. Results are ranked by how closely they match: a whole name, then a name's start, then a word's start, then any part, and pages before sections before library members. The arrow keys choose a result and Enter opens it.

The Reading Room, `docs/index.html`, is the documentation's home: its name, a large search box, and a shelf for each section in two columns, each headed by its plate and listing its overview documents with their first sentences. Standard library modules are grouped by package; individual diagnostic codes are reached through the index of codes, the directory, or search.

## Plates

A plate is an illustration. The plates are PNG files in [`site/assets/plates/`](../site/assets/plates/), drawn by [`artwork/site/plates.py`](../artwork/site/plates.py) and committed.

### Rules

- **One subject and one second layer.** The subject is recognizable at the width of a phone. The second layer is thinner and more regular: a circuit, a reticle, a row of ticks, a dimension line. The subject says something about the text beside it.
- **A deliberate crop.** Enlarge the subject until part of it leaves the frame, or bring it in from a corner.
- **One treatment, then the dither.** Tone is counted out in marks of ink and pale on the ground, or of ground and pale on ink. A plate uses one of `halftone`, `lines`, `stipple`, and `bitmap`. When it is saved, `finish` replaces its ink, cell by cell of an 8 by 8 Bayer matrix, with one of the plate's two blues, the brighter growing toward the upper right with a slow wander, and lets the ink sink into the ground in the same ordered pattern away from the plate's light. The cells are three or four pixels, so the dither stays visible at the size a page shows the plate. Shapes that must stay sharp, such as letters and graduations, are laid over the marks.
- **Two kinds of edge.** A plate either ends at a clean rectangle, like a page tipped into a book, or has no ground of its own and is printed on the page.
- **Original or owned sources.** Subjects are drawn in code, or come from the project's own artwork in [`artwork/`](../artwork/). A photograph or drawing from elsewhere needs a license that permits it, and a note of its origin here.
- **A family of motifs.** The eye, the stained neuron, and the lattice of a circuit return at different sizes. Add a new motif only when none of these can carry the subject.

### The plates

| File | Subject and second layer | Treatment | Used |
| --- | --- | --- | --- |
| `neuron-slide.png` | A stained neuron in a lit field, its branches running on as pale wires into a layered circuit that glows out of the dark. | Dot screen on ink | Front page, beside compilation and execution; Reading Room, compiler and circuits |
| `type-tree.png` | Three lines of metal type, with the syntax tree of the statement. | Dot screen | Front page, beside the documentation; Reading Room, language |
| `caliper.png` | A vernier caliper closed on one node, with a dimension line. | Engraved lines | Reading Room, toolchain |
| `tape.png` | Two tape reels, with a tick for each record. | Bitmap | Reading Room, runtime |
| `balance.png` | A level balance: weights in one pan, a circuit in the other. | Stipple | Reading Room, contributing and governance |
| `eye-scan.png` | The eye, with a measuring reticle on the iris. | Scanlines | Decompiler page |
| `eye-poster.png` | The eye at the scale of a poster, thinning out into the dark. | Dot screen | Closing poster |
| `eye-iris.png` | The iris under its lid. | Coarse dot screen | Reading Room, start here |
| `catalogue.png` | Drawers of a card catalogue, one drawn out. | Engraved lines | Reading Room, standard library; standard library reference |
| `cores.png` | A core memory plane, with a few cores lit. | Bitmap | Reading Room, project records; missing page |
| `neuron-engraving.png` | A pale neuron in an aura of engraved lines, with no ground. | Engraved lines | Neurons and circuits page |

The eye plates are made from [`artwork/logo-source.png`](../artwork/logo-source.png), the project's own drawing. The type in `type-tree.png` is the first line of [`examples/hello-world/hello-world.nra`](../examples/hello-world/hello-world.nra), set mirrored as metal type is.

### Draw a plate

The script needs Python 3 with Pillow and pycairo. They are tools for drawing, and the site's build does not use them.

```sh
python3 artwork/site/plates.py                  # every plate, the logo, and the grit
python3 artwork/site/plates.py caliper tape     # the named ones
```

A plate is two steps in the script: a subject function draws a tone image from 0 (dark) to 1 (light), and one treatment turns the tone into marks. To add a plate, write a subject function, add it to `PLATES`, draw it, look at the result at the size the page shows it, and add a row to the table above. The drawing is seeded, so the same script draws the same plate. Commit the script and the PNG together.

Give each plate in a page its `width` and `height`, a `loading="lazy"` attribute when it is below the opening, and an `alt` text that says what the plate shows. A plate that only repeats a motif, as the poster's eye does, takes an empty `alt`.

A plate reaches the documentation through `site/contents.toml`: `plate` on a section heads its shelf in the Reading Room, and `plate` on a page shows a strip of the plate above the document. Give a page a plate only when the plate shows the page's subject.

## The logo

The logo is the project's own drawing, [`artwork/logo.png`](../artwork/logo.png): a detailed eye in slate lines on a transparent ground, with white light in the iris. It is drawn for a light page, and its slate nearly vanishes on the site's ground, so the site shows the same drawing reversed, as a printer reverses a mark out of a dark field: every line keeps its shape, and its darkness becomes its opacity.

`plates.py logo` writes that opacity as `site/assets/logo-mask.png`, three times the largest size a page shows it, and the tab icon `icon.png`. The stylesheet paints the mask with `mask-image` in a color of the palette, so the logo follows any change of palette without being drawn again: the reading color in the masthead and the documentation's footer, ink when pointed at, and the reading color again on the closing poster. Its size is the custom property `--logo`: 5.75 rem in the masthead, which is the same height on every page, 5 rem on a phone, and 11 rem on the poster.

## The closing poster

The front page ends in a poster across the full canvas, opened by [the band](#the-band). It takes one motif, the eye, and shows it far larger than anywhere else, in blue dots with cream light on the lashes. The upper part keeps its detail, and the dots thin out toward the bottom of the image, where the dark of the panel takes over. Behind the links, the wordmark is set in `--wordmark` across the grid, barely lighter than the ground. The links stay sharp and pale in front of it. The first column holds the logo; four narrow groups of links follow, and a last row holds the license and the link to this documentation.

On a phone the image is cropped to the iris and the sweep of the lashes.

## Controls and states

- A button is a compact filled rectangle with 2 px corners and a label of one to three words. Pointing at it changes its color and nothing else, so nothing moves.
- A link in text is underlined in ink, and turns ink when pointed at.
- Keyboard focus is a 2 px outline, in ink on the ground and in the ground color on the poster.
- Selected text is ground on ink.
- Motion belongs to the front page and is slow: the field's dither drifts, signals run through the opening's circuit, and the wheel scrolls the page with an eased glide. A reader who asks for reduced motion gets none of it: the field is still, the circuit is still, and the wheel scrolls natively. Smooth scrolling to a section follows the same preference. The documentation has no animation.

## Labels and numbers

A label names a category that the reader uses: a section of the navigation, or the path to the current page. Number a group only when it is a sequence.

## Words

The site writes no slogans. Its words about Neura are the repository's documents, included or rendered when the site is built; the site's own words are names: of links, sections, and controls. The [rules for content](Site.md#rules-for-content) decide what the site may say.

## The front page's field

Outside the canvas, the front page shows a field of slow clouds of tone, counted out in small squares by a 4 by 4 Bayer matrix: the same ordered dither as the plates, moving. It is the "Dither field" design from designs.here, kept as published: its stylesheet [`site/assets/dither-field.css`](../site/assets/dither-field.css) unchanged, and its script [`site/assets/dither-field.js`](../site/assets/dither-field.js) changed only in its shader, which draws squares a fifth of the design's size and clouds five times as many. Its colors are the `--dh-*` custom properties, set on `body.front` from the palette. A WebGL canvas fixed behind the page draws it, on a layer of its own so that scrolling does not paint it again. Without WebGL the field is plain `--field`, over the grit of `grit.png` and `grit-light.png`.

## The opening

The name is the opening's picture. It is set at up to 19 rem in the display face, centred on the canvas, and the art is drawn into it from both sides, inline in [`site/index.html`](../site/index.html) so that it takes the theme's colors:

- **In from the left**, eight square-cornered wires, each starting at a square pin, converge on the N.
- **Out of the last letter**, a small circuit: three layers of five, four, and two nodes, joined in full, ending in two output wires.
- **Behind the name**, a halo of two-pixel squares in three rings, densest at the centre. Each ring is its own element, because a mask would also clip the pseudo-elements of the element it is on.
- **Under it**, a measuring rule across the grid, a tick every half rem and a longer one every 2.5 rem.

Each drawing meets the word at its inner edge and is cropped at its outer one, so on a phone the art is cut by the screen and never covers the name.

[`site/assets/hero-circuit.js`](../site/assets/hero-circuit.js) sends signals through the art. Each blip lives for one journey: it starts at the pin of a wire chosen at random, runs along it into the N, passes behind the name for as long as crossing it would take, comes out of the last letter, chooses a node at random in each layer of the circuit, and leaves along an output wire. Each wire it runs along and each node it reaches lights in the reading color and fades back. Up to twelve are alive at once, launched at random intervals. The circuit's wires carry `data-from` and `data-to`, and its nodes `data-node`, which the script follows; change the drawing and those together. The script runs only while the opening is on screen.

## Code

Listings, code blocks, and the cards that hold a prompt are always dark, in the colors of the [Dracula theme](https://draculatheme.com/spec), in both of the site's themes: background `#282a36`, a bar of `#21222c` for a listing's name, and text `#f8f8f2` (13.4 to 1). Inside a card the stylesheet redefines the site's custom properties from the `--dracula-*` ones, so the card's rules and selection follow.

[`scripts/site_docs.py`](../scripts/site_docs.py) highlights Neura code with one class for each kind of token, and the stylesheet colors them as Dracula does:

| Class | Tokens | Color |
| --- | --- | --- |
| `k`, `kc`, `o` | Declaration keywords such as `let`, `func`, `override`; control keywords; operators | Pink `#ff79c6` |
| `ty` | Primitive types and capitalized names | Cyan `#8be9fd` |
| `f` | A name that is called, or bound to a `func` | Green `#50fa7b` |
| `t` | Tags | Green, italic |
| `s` | Strings | Yellow `#f1fa8c` |
| `n`, `b` | Numbers, and `true`, `false`, `nil` | Purple `#bd93f9` |
| `c` | Comments | `#6272a4`, italic |

Other names stay in the text color. Comments keep Dracula's color at 3.0 to 1, below the 4.5 to 1 the rest of the site keeps, for fidelity to the theme.

## The band

The front page's canvas opens with a band below the masthead, and the same band tops the closing poster on every page: a signal bus, drawn by the stylesheet. A 2 px wire in ink runs across, with a square pin every 6 rem, under three rows of two-pixel squares in `--blue` that thin toward it, and one sparse row beneath. Each element that shows the band sets its two colors, `--band-wire` and `--band-dot`; the poster's wire is `--poster-accent`, and in the light theme the dots are a tint of the wire. The documentation keeps plain rules.
