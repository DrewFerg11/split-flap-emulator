# hardware

A wall YAML file has `schema: 1`, optional `seed` (default 1), optional
module `defaults`, and an ordered list of `rows`. Each row has a list
of `modules`. A row or module may specify an integer `repeat` count.
The runner expands these lists in order and hands versioned JSON to the
C core. Use `sfemu run --hardware PATH` to run a scenario with a wall.

Supply `counts_per_revolution`, `hall_offset_degrees`, and
`backlash_degrees` in `defaults` or per module. Optional values are
`size` (`33mm` or `200mm`), `flaps`, and `direction` (`-1` or `1`).
One module may set a 24-character hex `uid`; repeated modules use generated
identities. Set `--seed` on the command line to override the wall seed.
The current core applies its built-in seeded mechanics variation.

See [three modules](three-modules.yaml), the [21-row table](table-21x3.yaml),
and the [mixed-size wall](mixed-sizes.yaml). The three-module sample runs
under QEMU with native modules. The native controller launch path is tracked
in [P5.4](https://github.com/DrewFerg11/split-flap-emulator/issues/28).
