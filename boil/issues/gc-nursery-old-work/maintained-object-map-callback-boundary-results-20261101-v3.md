# Page callback boundary hypothesis

2026-11-01 06:42 UTC. This source attempt removes only the precision marker
from `live_walk_page`. The callback body, its classifier target, all other
annotations and the strict failed-prefix witness stay unchanged. The new page
callback now follows the ordinary opaque allocator-callback convention of
the maintained `live_walk_block` boundary. No checker, effect table, compiler
directive or indirect-call workaround changes.

The independent callback-boundary design review is
`maintained-object-map-callback-boundary-design-20261101-v3.md`, SHA256
`671ab5297fdad03c1803bd71cd5c98d9669f193f58123325f9638a7c3e3d76c0`.
It establishes the collecting/head-lock/domain-pin entry and separately
accounts for listing and cold diagnostic callers. It does not label the
classifier noncollecting or claim to repair inherited diagnostic reentry.

The preceding `3a9f70e065bf4112ef3a070746011df7b08892f3` attempt remains
rejected: debug sixteen-case feedback passed, but the fresh O3 linked audit
exposed a precise page-callback call to the opaque classifier. No release
tests or elapsed samples ran. Those products and receipts remain unchanged.

Host checks require exact source bytes outside this one removed marker,
unchanged classifier projections and all seven assembled children, existing
root regressions and source audits, and strict failure-guard negatives.
These checks establish source properties only. Fresh debug/O3 linked audits
and the fixed sixteen-case selection require separate review and activation.
Any further linked precision edge stops this hypothesis; there will be no
annotation chase, exemption or closure expansion. No performance or broad
qualification claim follows from this source attempt.
