# Item 329 owned MSL render samples

These files are project-owned Metal Shading Language sources used only as
external fixture generation inputs for the strict native AIR render path.
They are never compiled or executed by the production driver, the strict
verifier harnesses, or any GPU submission path.

| Sample | Files | Shape |
| --- | --- | --- |
| `constant` | `item329_vs_const.metal`, `item329_ps_const.metal` | Constant clip-space `air.position` VS (no arguments) and constant RT0 PS (no arguments); Item 325 2K guarded shape. |
| `vertex_buffer` | `item329_vs_vbo.metal`, `item329_ps_vbo.metal` | VS reads `verts[vertex_id]` as `float4` from `device float4 *` at Metal buffer binding 1; PS returns constant RT0 color; Item 326 2L guarded shape. |
| `color_interp` | `item329_vs_color.metal`, `item329_ps_interp.metal` | VS exports a `float4` color varying alongside `[[position]]`; PS consumes `[[stage_in]]` and returns the interpolated color. Not supported by the current 2K/2L guarded subset; it exists to record the first incompatibility for later work. |

`samples.json` is the authoritative descriptor checked by
`tools/item329_air_render_fixtures.py` and `tests/test_item329_air_render_fixtures.py`:
source SHA-256 provenance, stage/entry identity, expected outputs/bindings and
the expected support status are all validated against these exact bytes.
Generated or imported AIR artifacts stay under ignored `build/` output and are
never committed.
