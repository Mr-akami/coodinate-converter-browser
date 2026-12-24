# 4. Follow cs2cs's rules in the wrapper rather than compiling cs2cs.cpp in

Date: 2026-12-24

## Status

Accepted

## Context

cs2cs is what the answers are judged against, and PROJ ships its source as
`src/apps/cs2cs.cpp`. Compiling that file into the module would seem to
guarantee agreement.

It is a command line program: `main`, static globals for one CRS pair, text in,
printed text out, `exit()` on error. The transformation itself is the public
`proj_create_crs_to_crs_from_pj` and `proj_trans`, which the wrapper already
called. It has no notion of a grid that could be fetched, and it approximates
when one is missing.

Comparing the two over random CRS pairs showed where they really parted. Every
difference was in what cs2cs does around those two calls: reading a PROJ string
as a CRS, promoting a CRS given by name to 3D, and judging failure by `HUGE_VAL`
instead of errno. The others were the wrapper's own additions, which guessed
axis order and invented a height for a 2D source.

## Decision

The wrapper applies cs2cs's rules around the same two calls. `cs2cs.cpp` is
built only as the reference that `npm run test:parity` compares with.

## Consequences

Agreement is measured, not assumed, so the comparison has to be run after any
change to CRS handling or a move of the PROJ pin.

Two differences are intended. Strict mode refuses, or answers accurately, where
cs2cs approximates. And a vertical-only side is completed from the other side
when that gives an accurate operation, where cs2cs refuses the pair.

One is not ours to fix. Some IGNF operations to NGF-IGN 1969 heights share a
name and accuracy and differ only in the grid (RAF09, RAF18). PROJ's ranking
leaves them tied, so the order depends on the C++ library's `std::sort` and on
which other operations are listed. The wasm build, and strict mode in any build,
can differ from cs2cs there, by up to 0.7 m in the runs so far.
