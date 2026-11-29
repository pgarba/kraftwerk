// IDA-style graph view of the current function: basic blocks laid out by
// dagre, branch edges colored (taken green, fall-through red, jumps blue),
// pan and zoom, cursor and lift overlay shared with the listing. After a
// resolved lift of the function the graph shows what resolution found:
// jump-table and computed-jump edges (with the code only they reach),
// decided branches with their dead side, and unresolved jumps.

import { useEffect, useMemo, useRef, useState } from 'react';
import dagre from 'dagre';
import { api, big, hex, type Insn, type Resolution } from '../api';
import { displayName, navigate, useStore } from '../store';
import { Operands } from './DisasmPane';

interface Edge { to: string; kind: 'true' | 'false' | 'jump' | 'next' | 'tail' | 'table' | 'computed'; inside: boolean; name: string; dead?: boolean }
interface Block {
  addr: string; insns: Insn[]; succs: Edge[]; term: string;
  decided?: 'proven' | 'constant'; unreached?: boolean; unresolved?: boolean;
}
interface Cfg { addr: string; name: string; truncated: boolean; resolved?: boolean; blocks: Block[] }

const LINE = 16;
const CHAR = 7.3;
const PAD = 8;

interface Laid {
  nodes: { id: string; x: number; y: number; w: number; h: number; block?: Block; stub?: string }[];
  edges: { from: string; to: string; kind: Edge['kind']; dead: boolean; points: { x: number; y: number }[]; back: boolean }[];
  width: number;
  height: number;
}

function layout(cfg: Cfg): Laid {
  const g = new dagre.graphlib.Graph({ multigraph: true });
  g.setGraph({ rankdir: 'TB', nodesep: 40, ranksep: 50, marginx: 20, marginy: 20 });
  g.setDefaultEdgeLabel(() => ({}));
  const order = new Map(cfg.blocks.map((b, i) => [b.addr, i]));
  for (const b of cfg.blocks) {
    const longest = Math.max(18, ...b.insns.map((i) => 13 + i.text.length + (i.comment ? i.comment.length + 4 : 0)));
    g.setNode(b.addr, { width: Math.min(900, longest * CHAR + 2 * PAD), height: (b.insns.length + 1) * LINE + 2 * PAD, block: b });
  }
  let stubs = 0;
  for (const b of cfg.blocks)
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
    return { id, x: n.x - n.width / 2, y: n.y - n.height / 2, w: n.width, h: n.height, block: n.block, stub: n.stub ? n.stub + '\u0000' + n.target : undefined };
  });
  const edges = g.edges().map((e) => {
    const d = g.edge(e) as any;
    const back = (order.get(e.w) ?? 1e9) <= (order.get(e.v) ?? 0);
    return { from: e.v, to: e.w, kind: d.kind, dead: d.dead, points: d.points, back };
  });
  const gr = g.graph() as any;
  const finite = (v: unknown) => (typeof v === 'number' && isFinite(v) ? v : 0);
  return { nodes, edges, width: finite(gr.width), height: finite(gr.height) };
}

function path(points: { x: number; y: number }[]) {
  if (!points.length) return '';
  let d = `M ${points[0].x} ${points[0].y}`;
  for (let i = 1; i < points.length - 1; ++i) {
    const p = points[i], q = points[i + 1];
    d += ` Q ${p.x} ${p.y} ${(p.x + q.x) / 2} ${(p.y + q.y) / 2}`;
  }
  const last = points[points.length - 1];
  return d + ` L ${last.x} ${last.y}`;
}

const EDGE_COLOR: Record<string, string> = {
  true: 'var(--ok)', false: 'var(--danger)', jump: 'var(--mnemonic)', next: 'var(--mnemonic)', tail: 'var(--call)',
  table: 'var(--func)', computed: 'var(--func)', dead: 'var(--fg-dim)',
};

export function GraphPane() {
  const session = useStore((s) => s.session);
  const func = useStore((s) => s.func);
  const cursor = useStore((s) => s.cursor);
  const annotationsVersion = useStore((s) => s.annotationsVersion);
  const comments = useStore((s) => s.comments);
  const lift = useStore((s) => s.lift);
  const [cfg, setCfg] = useState<Cfg | null>(null);
  const [error, setError] = useState('');
  const [view, setView] = useState({ x: 0, y: 0, k: 1 });
  const host = useRef<HTMLDivElement>(null);
  const drag = useRef<{ x: number; y: number; vx: number; vy: number } | null>(null);
  const fitted = useRef('');

  const target = func ? func.addr : cursor !== null ? hex(cursor) : null;
  // A resolved lift of this function adds what resolution found.
  const resolution: Resolution | undefined =
    lift?.result?.ok && lift.result.resolution && target && hex(lift.addr) === target ? lift.result.resolution : undefined;
  const resolutionKey = resolution ? JSON.stringify(resolution) : '';
  useEffect(() => {
    if (!target || !session) { setCfg(null); return; }
    setError('');
    api.cfg(target, resolution).then((c) => setCfg(c as Cfg)).catch((e: any) => {
      setCfg(null);
      setError(String(e.message ?? e));
    });
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [target, session, annotationsVersion, resolutionKey]);

  const summary = useMemo(() => {
    if (!cfg?.resolved || !resolution) return '';
    const proven = resolution.branches.filter((b) => b.proven).length;
    const unresolved = cfg.blocks.filter((b) => b.unresolved).length;
    const dead = cfg.blocks.filter((b) => b.unreached).length;
    const parts = [];
    if (resolution.branches.length)
      parts.push(`${resolution.branches.length} decided branches` + (proven ? ` (${proven} opaque predicates)` : ''));
    if (resolution.indirect.length) parts.push(`${resolution.indirect.length} indirect jumps resolved`);
    if (dead) parts.push(`${dead} dead blocks`);
    if (unresolved) parts.push(`${unresolved} unresolved`);
    return parts.length ? parts.join(' · ') : 'nothing to resolve';
  }, [cfg, resolution]);

  const laid = useMemo(() => (cfg ? layout(cfg) : null), [cfg]);

  const lifted = useMemo(() => {
    const s = new Set<string>();
    lift?.result?.mach.addrs.forEach((a) => a && s.add(a));
    return s;
  }, [lift?.result]);
  const liftCovers = !!cfg && lift?.result && hex(lift.addr) === cfg.addr;

  const cursorHex = cursor !== null ? hex(cursor) : '';
  const cursorNode = useMemo(() => laid?.nodes.find((n) => n.block?.insns.some((i) => i.addr === cursorHex)), [laid, cursorHex]);

  const fit = () => {
    const el = host.current;
    if (!el || !laid || !el.clientWidth || !el.clientHeight || !laid.width) return;
    const k = Math.min(1.2, Math.max(0.1, Math.min(el.clientWidth / (laid.width + 40), el.clientHeight / (laid.height + 40))));
    setView({ k, x: (el.clientWidth - laid.width * k) / 2, y: 20 });
  };
  const center = (n: { x: number; y: number; w: number; h: number }, k = view.k) => {
    const el = host.current;
    if (!el || !el.clientWidth) return;
    setView({ k, x: el.clientWidth / 2 - (n.x + n.w / 2) * k, y: el.clientHeight / 3 - (n.y + n.h / 2) * k });
  };

  // New function: fit (small graphs) or show the entry at 100%; a hidden
  // pane (zero size) does it when it becomes visible.
  const [size, setSize] = useState(0);
  useEffect(() => {
    const el = host.current;
    if (!el) return;
    const ro = new ResizeObserver(() => setSize(el.clientWidth * el.clientHeight));
    ro.observe(el);
    return () => ro.disconnect();
  }, [cfg]);
  useEffect(() => {
    if (!laid || !cfg || fitted.current === cfg.addr) return;
    const el = host.current;
    if (!el || !el.clientWidth || !el.clientHeight) return;
    fitted.current = cfg.addr;
    if (laid.width * 0.9 < el.clientWidth && laid.height * 0.9 < el.clientHeight) { fit(); return; }
    const entry = laid.nodes.find((n) => n.id === cfg.addr);
    if (entry) center(entry, 1);
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [laid, size]);

  // Follow the cursor when its block is off screen.
  useEffect(() => {
    const el = host.current;
    if (!cursorNode || !el) return;
    const x0 = cursorNode.x * view.k + view.x, y0 = cursorNode.y * view.k + view.y;
    const x1 = x0 + cursorNode.w * view.k, y1 = y0 + cursorNode.h * view.k;
    if (x1 < 0 || y1 < 0 || x0 > el.clientWidth || y0 > el.clientHeight) center(cursorNode);
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [cursorNode]);

  const onWheel = (e: React.WheelEvent) => {
    const el = host.current!;
    const r = el.getBoundingClientRect();
    const mx = e.clientX - r.left, my = e.clientY - r.top;
    const k = Math.min(3, Math.max(0.08, view.k * Math.exp(-e.deltaY * 0.0015)));
    setView({ k, x: mx - ((mx - view.x) * k) / view.k, y: my - ((my - view.y) * k) / view.k });
  };

  if (!session) return <div className="pane"><div className="empty">No binary</div></div>;
  if (error)
    return (
      <div className="pane">
        <div className="error-box">
          The graph could not be loaded: {error}
          {/not found|404/i.test(error) && '\nThe server is older than this page: restart kraftwerk-server.'}
        </div>
      </div>
    );
  if (!cfg || !laid || !laid.nodes.length)
    return <div className="pane"><div className="empty">No code at the cursor</div></div>;

  return (
    <div className="pane">
      <div className="pane-header">
        <span style={{ color: 'var(--func)', fontWeight: 600 }}>{displayName(big(cfg.addr))}</span>
        <span style={{ color: 'var(--fg-dim)' }}>{cfg.blocks.length} blocks{cfg.truncated ? ' (truncated)' : ''}{liftCovers && !cfg.resolved ? ' · dimmed: not in the lift' : ''}</span>
        {summary && <span className="graph-summary" title="From the last resolved lift of this function">{summary}</span>}
        <span style={{ flex: 1 }} />
        <button className="btn small" onClick={fit}>Fit</button>
        <button className="btn small" onClick={() => cursorNode && center(cursorNode, 1)}>100%</button>
        <span style={{ color: 'var(--fg-dim)', fontSize: 11 }}>{Math.round(view.k * 100)}%</span>
      </div>
      <div className="pane-body graph-host" ref={host} onWheel={onWheel}
           onMouseDown={(e) => { if (e.button === 0 && (e.target as HTMLElement).closest('.gnode') === null) drag.current = { x: e.clientX, y: e.clientY, vx: view.x, vy: view.y }; }}
           onMouseMove={(e) => { const d = drag.current; if (d) setView({ ...view, x: d.vx + e.clientX - d.x, y: d.vy + e.clientY - d.y }); }}
           onMouseUp={() => { drag.current = null; }} onMouseLeave={() => { drag.current = null; }}>
        <svg width="100%" height="100%">
          <defs>
            {Object.entries(EDGE_COLOR).map(([k, c]) => (
              <marker key={k} id={'arrow-' + k} viewBox="0 0 10 10" refX="9" refY="5" markerWidth="7" markerHeight="7" orient="auto-start-reverse">
                <path d="M 0 0 L 10 5 L 0 10 z" fill={c} />
              </marker>
            ))}
          </defs>
          <g transform={`translate(${view.x},${view.y}) scale(${view.k})`}>
            {laid.edges.map((e, i) => (
              <path key={i} d={path(e.points)} fill="none" stroke={EDGE_COLOR[e.dead ? 'dead' : e.kind]}
                    strokeWidth={(e.dead ? 1 : 1.4) / Math.max(view.k, 0.5)} opacity={e.dead ? 0.6 : 1}
                    strokeDasharray={e.dead ? '2 3' : e.back ? '5 3' : undefined} markerEnd={`url(#arrow-${e.dead ? 'dead' : e.kind})`} />
            ))}
            {laid.nodes.map((n) => {
              if (n.stub) {
                const [label, to] = n.stub.split('\u0000');
                return (
                  <foreignObject key={n.id} x={n.x} y={n.y} width={n.w} height={n.h}>
                    <div className="gnode gstub mono" onDoubleClick={() => navigate(big(to))} title={to}>{label}</div>
                  </foreignObject>
                );
              }
              const b = n.block!;
              const dim = !cfg.resolved && liftCovers && !b.insns.some((i) => lifted.has(i.addr));
              const isCur = n === cursorNode;
              const badge = b.unreached ? 'dead code' : b.unresolved ? 'unresolved jump'
                : b.decided === 'proven' ? 'opaque predicate' : b.decided === 'constant' ? 'constant branch'
                : b.term === 'ijump' && b.succs.length ? (b.succs.length > 1 ? `jump table · ${b.succs.length}` : 'computed jump') : '';
              return (
                <foreignObject key={n.id} x={n.x} y={n.y} width={n.w} height={n.h}>
                  <div className={'gnode mono' + (isCur ? ' current' : '') + (dim ? ' dim' : '') + (b.unreached ? ' unreached' : '') + (b.unresolved ? ' unresolved' : '')}>
                    <div className="ghead">
                      {b.insns[0]?.label ?? 'loc_' + big(b.addr).toString(16)}
                      {badge && <span className={'gbadge' + (b.unresolved ? ' bad' : b.unreached ? ' dead' : '')}>{badge}</span>}
                    </div>
                    {b.insns.map((x) => {
                      const c = comments.get(big(x.addr)) ?? x.comment;
                      return (
                        <div key={x.addr} className={'gline' + (x.addr === cursorHex ? ' cursor' : '')}
                             onMouseDown={() => navigate(big(x.addr), false)}
                             onDoubleClick={() => { const t = x.target ?? x.ref; if (t) navigate(big(t)); }}>
                          <span className={lifted.has(x.addr) ? 'd-lifted' : 'd-sep'}>{lifted.size ? (lifted.has(x.addr) ? '▌' : ' ') : ''}</span>
                          <span className="d-seg">{x.addr.replace(/^0x/, '').slice(-8)}</span>{' '}
                          <span className={'d-mn ' + x.kind}>{x.text.split(' ')[0].padEnd(7)}</span>{' '}
                          <Operands insn={x} onFollow={(a) => navigate(a)} />
                          {c && <span className="d-cmt">{'  ; '}{c}</span>}
                        </div>
                      );
                    })}
                  </div>
                </foreignObject>
              );
            })}
          </g>
        </svg>
      </div>
    </div>
  );
}
