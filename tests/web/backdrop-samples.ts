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

On desktop viewports wider than \`960px\`, a two-dimensional composite CSS mask excises the central \`760px\` reading column along with adaptive horizontal feather bands and vertical header clearance, guaranteeing zero stroke intersections behind body prose.

On mobile and narrow viewports (\`<= 960px\`), the same baked binary vector pack crops to a per-article \`mobileViewBox\` within a right-anchored \`<= 420px × 320px\` non-fixed hero band that matches desktop stroke density, naturally scrolls away as reading begins, prevents dynamic viewport-bar jitter, and preserves \`position: sticky\` navigation.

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
      mobileViewBox: [1050, 150, 520, 420],
      tolerance: 0.55,
      groups: [
        {
          id: 'g-left',
          label: 'Left Shear Wing',
          beamCount: 7,
          frame: 'screen',
          opacityExpr: '0.45 + 0.55 * (1 - abs(v))',
          anchors: [
            { x: 165, y: 40 },
            { x: 180, y: 500 },
            { x: 160, y: 960 },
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
          opacityExpr: '0.45 + 0.55 * (1 - abs(v))',
          anchors: [
            { x: 1435, y: 40 },
            { x: 1415, y: 500 },
            { x: 1445, y: 960 },
          ],
          boundaries: [
            { t: 0.36, join: 'jump', smoothDelta: 0.04 },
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
      intensity: 0.92,
      mobileViewBox: [1050, 125, 520, 420],
      tolerance: 0.5,
      groups: [
        {
          id: 'g-left',
          label: 'Left Facet',
          beamCount: 7,
          frame: 'screen',
          opacityExpr: '0.42 + 0.58 * (1 - abs(v) * 0.85)',
          anchors: [
            { x: 170, y: 40 },
            { x: 150, y: 500 },
            { x: 180, y: 960 },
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
          opacityExpr: '0.42 + 0.58 * (1 - abs(v) * 0.85)',
          anchors: [
            { x: 1430, y: 40 },
            { x: 1450, y: 500 },
            { x: 1420, y: 960 },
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
      mobileViewBox: [1040, 180, 540, 430],
      tolerance: 0.55,
      groups: [
        {
          id: 'g-left',
          label: 'Left Harmonic Flow',
          beamCount: 8,
          frame: 'spine',
          opacityExpr: '0.42 + 0.58 * pow(1 - abs(v), 1.25)',
          anchors: [
            { x: 200, y: 30 },
            { x: 130, y: 280 },
            { x: 210, y: 560 },
            { x: 145, y: 820 },
            { x: 185, y: 970 },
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
          opacityExpr: '0.42 + 0.58 * pow(1 - abs(v), 1.25)',
          anchors: [
            { x: 1400, y: 30 },
            { x: 1475, y: 290 },
            { x: 1385, y: 560 },
            { x: 1460, y: 815 },
            { x: 1415, y: 970 },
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
