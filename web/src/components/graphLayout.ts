// Graph layout with dagre, run in a Web Worker (graphLayout.worker.ts):
// resolved CFGs of obfuscated functions have a thousand blocks and more, and
// laying them out takes seconds, which must not block the page.

import dagre from '@dagrejs/dagre';

export const LINE = 16;
export const CHAR = 7.3;
export const PAD = 8;

export type EdgeKind = 'true' | 'false' | 'jump' | 'next' | 'tail' | 'table' | 'computed';

/** What the layout needs of a block (no instructions cross the worker boundary). */
export interface LayoutBlock {
  addr: string;
  /** Longest line in characters. */
  chars: number;
  lines: number;
  succs: { to: string; kind: EdgeKind; inside: boolean; name: string; dead?: boolean }[];
}

export interface LaidNode { id: string; x: number; y: number; w: number; h: number; stub?: string; target?: string }
export interface LaidEdge { from: string; to: string; kind: EdgeKind; dead: boolean; points: { x: number; y: number }[]; back: boolean }
export interface Laid { nodes: LaidNode[]; edges: LaidEdge[]; width: number; height: number }

export function layoutBlocks(blocks: LayoutBlock[]): Laid {
  const g = new dagre.graphlib.Graph({ multigraph: true });
  g.setGraph({ rankdir: 'TB', nodesep: 40, ranksep: 50, marginx: 20, marginy: 20 });
  g.setDefaultEdgeLabel(() => ({}));
  const order = new Map(blocks.map((b, i) => [b.addr, i]));
  for (const b of blocks)
    g.setNode(b.addr, { width: Math.min(900, Math.max(18, b.chars) * CHAR + 2 * PAD), height: (b.lines + 1) * LINE + 2 * PAD });
  let stubs = 0;
  for (const b of blocks)
    for (const e of b.succs) {
      let to = e.to;
      if (!e.inside) {
        to = `stub${stubs++}`;
        const label = '→ ' + (e.name || e.to);
        g.setNode(to, { width: label.length * CHAR + 2 * PAD, height: LINE + 2 * PAD, stub: label, target: e.to });
      }
      g.setEdge(b.addr, to, { kind: e.kind, dead: !!e.dead }, `${b.addr}-${to}-${e.kind}`);
    }
  dagre.layout(g);
  const nodes = g.nodes().map((id) => {
    const n = g.node(id) as any;
    return { id, x: n.x - n.width / 2, y: n.y - n.height / 2, w: n.width, h: n.height, stub: n.stub, target: n.target };
  });
  const edges = g.edges().map((e) => {
    const d = g.edge(e) as any;
    const back = (order.get(e.w) ?? 1e9) <= (order.get(e.v) ?? 0);
    return { from: e.v, to: e.w, kind: d.kind, dead: d.dead, points: d.points ?? [], back };
  });
  const gr = g.graph() as any;
  const finite = (v: unknown) => (typeof v === 'number' && isFinite(v) ? v : 0);
  return { nodes, edges, width: finite(gr.width), height: finite(gr.height) };
}
