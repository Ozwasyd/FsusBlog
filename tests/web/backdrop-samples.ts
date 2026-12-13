import type { BackdropSource } from '../../web/src/authoring/backdrop/types.ts'

export interface BackdropSampleArticle {
  readonly slug: 'jump-fault' | 'sharp-fold' | 'smooth-harmonic'
  readonly title: string
  readonly body: string
  readonly source: BackdropSource
}

const SHARED_BODY_INTRO = `The visual grammar of long-form technical writing rests on restraint: a single centered reading column, generous peripheral quiet, and structural hierarchy carried by typography rather than decoration.

## Spatial Partitioning and Continuity

When piecewise functions govern peripheral linework across the normalized vertical axis $t \\in [0, 1]$, each interval $[t_k, t_{k+1}]$ captures a distinct structural regime of the essay—whether abrupt fault shear ($C^{-1}$), crystalline polygonal reflection ($C^0$), or quintic curvature-continuous phase convergence ($C^2$).

> Precision lives at the boundaries: a discontinuity must sever cleanly without synthetic spline bridging, while a sharp corner must weld exact left and right coordinates without rounding away the vertex.

### Reading Column Purity

On desktop viewports wider than \`1100px\`, a two-dimensional composite CSS mask excises the central \`760px\` reading column along with \`160px\` horizontal feather bands and vertical header clearance, guaranteeing zero stroke intersections behind body prose.

On mobile and narrow viewports (\`<= 1100px\`), the same baked binary vector pack crops to a per-article \`mobileViewBox\` within a \`320px\` non-fixed hero band that naturally scrolls away as reading begins, preventing dynamic viewport-bar jitter and preserving \`position: sticky\` navigation.

### Verification Notes

1. All geometry is quantized to \`Uint16\` fixed-point cubic Bézier coordinates inside a strict \`5 KiB\` binary envelope (\`FBP1\` v1).
2. Readers never execute an expression parser or procedural noise generator; decoding completes in well under half a millisecond.
3. Light and dark surfaces bind directly to canonical theme variables with hard-coded opacity ceilings.

The closing paragraphs extend the vertical height of the article so mobile scroll verification can confirm that the \`320px\` title-band texture scrolls naturally out of the viewport while the sticky site header remains anchored at the top edge.

Additional architectural observation: decoupling authoring source JSON from the immutable baked binary vector pack guarantees that historical publications render with permanent geometric fidelity even as authoring studio tools evolve over time.`

export const BACKDROP_SAMPLE_ARTICLES: readonly BackdropSampleArticle[] = [
  {
    slug: 'jump-fault',
    title: 'Sample 1 · C⁻¹ Tectonic Fault Discontinuities',
    body: `# Tectonic Fault Regimes ($C^{-1}$)\n\n${SHARED_BODY_INTRO}`,
    source: {
      schema_version: 1,
      tone: 'neutral',
      intensity: 0.95,
      mobileViewBox: [1020, 40, 560, 420],
      tolerance: 0.55,
      groups: [
        {
          id: 'g-left',
          label: 'Left Shear Wing',
          beamCount: 7,
          frame: 'screen',
          opacityExpr: '0.35 + 0.65 * (1 - abs(v))',
          anchors: [
            { x: 200, y: 40 },
            { x: 215, y: 500 },
            { x: 195, y: 960 },
          ],
          boundaries: [
            { t: 0.34, join: 'jump', smoothDelta: 0.04 },
            { t: 0.43, join: 'jump', smoothDelta: 0.04 },
            { t: 0.72, join: 'jump', smoothDelta: 0.04 },
          ],
          segments: [
            { empty: false, dx: 'v * 95 + 22 * sin(s * pi * 2 + v)', dy: '0' },
            { empty: true, dx: '0', dy: '0' },
            { empty: false, dx: '-48 + v * 110 + 16 * cos(s * pi * 1.5)', dy: '0' },
            { empty: false, dx: '34 + v * 78 + 18 * noise2d(s * 2.5, v * 1.8)', dy: '0' },
          ],
        },
        {
          id: 'g-right',
          label: 'Right Shear Wing',
          beamCount: 7,
          frame: 'screen',
          opacityExpr: '0.35 + 0.65 * (1 - abs(v))',
          anchors: [
            { x: 1390, y: 40 },
            { x: 1370, y: 500 },
            { x: 1405, y: 960 },
          ],
          boundaries: [
            { t: 0.38, join: 'jump', smoothDelta: 0.04 },
            { t: 0.68, join: 'jump', smoothDelta: 0.04 },
          ],
          segments: [
            { empty: false, dx: 'v * 90 - 28 * sin(s * pi * 1.5 - v * 0.8)', dy: '0' },
            { empty: false, dx: '52 + v * 105 + 14 * sin(s * pi * 2.5)', dy: '0' },
            { empty: false, dx: '-30 + v * 80 * (1 - 0.25 * s)', dy: '0' },
          ],
        },
      ],
    },
  },
  {
    slug: 'sharp-fold',
    title: 'Sample 2 · C⁰ Crystalline Origami Folds',
    body: `# Crystalline Sharp Folds ($C^{0}$)\n\n${SHARED_BODY_INTRO}`,
    source: {
      schema_version: 1,
      tone: 'neutral',
      intensity: 0.9,
      mobileViewBox: [20, 60, 560, 420],
      tolerance: 0.5,
      groups: [
        {
          id: 'g-left',
          label: 'Left Facet',
          beamCount: 7,
          frame: 'screen',
          opacityExpr: '0.3 + 0.7 * (1 - abs(v) * 0.85)',
          anchors: [
            { x: 210, y: 40 },
            { x: 190, y: 500 },
            { x: 220, y: 960 },
          ],
          boundaries: [
            { t: 0.32, join: 'sharp', smoothDelta: 0.04 },
            { t: 0.66, join: 'sharp', smoothDelta: 0.04 },
          ],
          segments: [
            { empty: false, dx: 'v * 70 + s * (55 + v * 35)', dy: '0' },
            { empty: false, dx: 'v * 70 - s * (95 + v * 28)', dy: '0' },
            { empty: false, dx: 'v * 70 + s * (70 - v * 20)', dy: '0' },
          ],
        },
        {
          id: 'g-right',
          label: 'Right Facet',
          beamCount: 7,
          frame: 'screen',
          opacityExpr: '0.3 + 0.7 * (1 - abs(v) * 0.85)',
          anchors: [
            { x: 1390, y: 40 },
            { x: 1410, y: 500 },
            { x: 1380, y: 960 },
          ],
          boundaries: [
            { t: 0.32, join: 'sharp', smoothDelta: 0.04 },
            { t: 0.66, join: 'sharp', smoothDelta: 0.04 },
          ],
          segments: [
            { empty: false, dx: 'v * 70 - s * (55 - v * 35)', dy: '0' },
            { empty: false, dx: 'v * 70 + s * (95 - v * 28)', dy: '0' },
            { empty: false, dx: 'v * 70 - s * (70 + v * 20)', dy: '0' },
          ],
        },
      ],
    },
  },
  {
    slug: 'smooth-harmonic',
    title: 'Sample 3 · C² Laminar Harmonic Phase Transition',
    body: `# Laminar Harmonic Transitions ($C^{2}$)\n\n${SHARED_BODY_INTRO}`,
    source: {
      schema_version: 1,
      tone: 'academic-blue',
      intensity: 1.0,
      mobileViewBox: [960, 100, 620, 440],
      tolerance: 0.55,
      groups: [
        {
          id: 'g-left',
          label: 'Left Harmonic Flow',
          beamCount: 8,
          frame: 'spine',
          opacityExpr: '0.28 + 0.72 * pow(1 - abs(v), 1.3)',
          anchors: [
            { x: 240, y: 30 },
            { x: 170, y: 280 },
            { x: 250, y: 560 },
            { x: 185, y: 820 },
            { x: 225, y: 970 },
          ],
          boundaries: [
            { t: 0.42, join: 'smooth', smoothDelta: 0.09 },
            { t: 0.76, join: 'smooth', smoothDelta: 0.08 },
          ],
          segments: [
            { empty: false, dx: 'v * (65 + 42 * s) + 24 * sin(s * pi * 3 + v * 1.4)', dy: '0' },
            { empty: false, dx: 'v * (105 - 35 * s) + 14 * fbm2d(t * 2.4, v * 1.2, 2)', dy: '0' },
            { empty: false, dx: 'v * (70 - 38 * s)', dy: '0' },
          ],
        },
        {
          id: 'g-right',
          label: 'Right Harmonic Flow',
          beamCount: 8,
          frame: 'spine',
          opacityExpr: '0.28 + 0.72 * pow(1 - abs(v), 1.3)',
          anchors: [
            { x: 1360, y: 30 },
            { x: 1435, y: 290 },
            { x: 1345, y: 560 },
            { x: 1420, y: 815 },
            { x: 1375, y: 970 },
          ],
          boundaries: [
            { t: 0.42, join: 'smooth', smoothDelta: 0.09 },
            { t: 0.76, join: 'smooth', smoothDelta: 0.08 },
          ],
          segments: [
            { empty: false, dx: 'v * (68 + 40 * s) - 24 * sin(s * pi * 3 - v * 1.4)', dy: '0' },
            { empty: false, dx: 'v * (108 - 36 * s) + 14 * fbm2d(t * 2.4 + 3.1, v * 1.2, 2)', dy: '0' },
            { empty: false, dx: 'v * (72 - 40 * s)', dy: '0' },
          ],
        },
      ],
    },
  },
]
