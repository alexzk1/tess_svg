# TessSVG: Surrounding Polygons from SVG

TessSVG is a CLI tool that turns an SVG file into the surrounding polygon(s) of its shapes:
closed vertex loops in world coordinates. Overlapping shapes are merged into one exterior
contour and interior geometry (details, noise) is absorbed, so the result is ready for
collision checks, hitboxes, navmesh data or any other geometry query.

# 🛠 What it does

It parses an SVG, applies all nested transformations, resolves clip paths and masks, unions
shapes into exterior contours and exports the coordinates as JSON (packed or pretty) or Lua.

# 🚀 Key Features

- Surrounding polygons: shapes are unioned into exterior contours; interior geometry never
  leaks into the output. Each entity is one closed polyline.

- Holes: voids inside a shape (e.g. a donut) are stitched into the outer contour with
  zero-width bridges — one continuous loop, and because the bridge cancels out in every
  Green's-theorem integral, the loop's area, centroid and moment stay exact, so downstream
  mass / center-of-mass computation keeps honoring the hole instead of treating it as solid.

- Clip paths: `clip-path` / `<clipPath>` masks are resolved in the user space of the
  referencing element (ancestor transforms included), so clipped noise stays inside its
  shape. Any number of `<defs>` and `<clipPath>` siblings is supported; a `<clipPath>` with
  several shapes clips by their union.

- Masks: `mask="url(#id)"` references are resolved geometrically. Hard black/white paints are
  exact — white keeps, black cuts, including holes punched by the mask (which then get the same
  zero-width-bridge stitching as any other void, so mass/CoM stay correct). Soft paints (grays,
  partial opacity) cannot be polygonized exactly and are thresholded at 50% effective luminance
  with a warning; unresolvable fills (gradients, patterns, other named colors) are skipped with a
  warning; strokes inside masks are ignored (fill geometry only). Mask contents never render as
  scene geometry, whether the `<mask>` sits in `<defs>` or at top level.

- ViewBox: content is clipped by the `viewBox` by default; `-V/--ignore-viewbox` disables it.

- Curve rasterization: bezier curves are flattened with `--bflatness` (default 0.5),
  circles and ellipses are sampled with `--epoints` (default 1024).

- Formats: JSON packed (`-J`) or pretty (`-P`), Lua (`-l` with locals, `-L` without),
  written to a file (`-o`) or stdout; input is read from stdin when `-i` is omitted.

# 📥 Build & Usage

```
cmake -B build && cmake --build build
./build/tess_svg -i sprite.svg -o sprite.json -J
```

Each exported entity carries `vertexes: [x, y, ...]`; a group with several entities nests
them under `contains`.

## ⚠️ Critical Note: Orientation

Warning! Source SVG files must be designed assuming that the initial zero rotation (0°) of
the Actor points to the right (--->).

# How it works

1. Parsing: pugixml traverses the SVG DOM; shapes become vertex loops.

2. Transforming: matrix, scale, rotate and translate are composed with Boost.uBLAS and
   baked into world coordinates at parse time. Clip masks are transformed by the user space
   of the element referencing them when applied.

3. Clipping, masking & union: Clipper2 intersects subjects with their clip masks and with the
   polygonal regions reduced from `<mask>` contents (hard paints exact, soft ones thresholded),
   then unions all shapes into exterior contours.

4. Finalizing: GLU Tesselator extracts the boundary contours; holes are stitched into their
   solid rings with zero-width bridges (out-and-back slits), keeping one continuous loop per
   entity with exact area/centroid integrals.

5. Exporting: vertex arrays are formatted as JSON or Lua.