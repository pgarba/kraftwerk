// IDA-style linear disassembly around the cursor: function headers, names,
// loc_ labels for jump targets, clickable branch targets and references,
// comments, and a marker for instructions present in the current lift.

import { Fragment, useEffect, useMemo, useRef, useState, type ReactNode } from 'react';
import { api, big, hex, type Insn } from '../api';
import { followAddress, getState, knownName, navigate, segmentOf, setCursorLen, setState, useStore, displayName } from '../store';
import { VirtualList, type VirtualListHandle } from './VirtualList';

type Row =
  | { t: 'insn'; insn: Insn; idx: number }
  | { t: 'head'; addr: string; name: string }
  | { t: 'label'; addr: string; name: string; func?: boolean }
  | { t: 'blank' };

const TOKEN = /(\[|\]|\+|-|\*|,|:|\s+|0x[0-9a-fA-F]+|\b(?:byte|word|dword|qword|tbyte|xmmword|ymmword|zmmword|ptr|far|near)\b|\b[a-z][a-z0-9]*\b|[^\s[\]+\-*,:]+)/gi;
const REGS = /^(?:[re]?(?:ax|bx|cx|dx|si|di|sp|bp|ip)|[abcd][lh]|(?:si|di|sp|bp)l|r(?:[89]|1[0-5])[dwb]?|[xyz]mm\d+|k[0-7]|[c-gs]s|cr\d|dr\d|st\d?|mm\d)$/i;

/** A number operand: a link if it points into a mapped section (code opens
 *  in the IDA view, data in the hex view), else a plain number. */
function NumberOperand({ tok }: { tok: string }) {
  let a: bigint;
  try { a = big(tok); } catch { return <span className="d-num">{tok}</span>; }
  const sg = a >= 0x1000n ? segmentOf(a) : undefined;
  if (!sg) return <span className="d-num">{tok}</span>;
  const name = knownName(a);
  return (
    <a className="d-link" onClick={(e) => { e.stopPropagation(); followAddress(a); }}
       title={`${tok}${name ? ' ' + name : ''} in ${sg.name || 'segment'} (${sg.exec ? 'code: IDA view' : 'data: hex view'})`}>
      {name ?? tok}
    </a>
  );
}

function DataOperands({ insn, onFollow }: { insn: Insn; onFollow: (a: bigint) => void }) {
  const ops = insn.text.slice(insn.text.indexOf(' ') + 1);
  if (insn.ref) {
    const a = big(insn.ref);
    const name = insn.refName ?? getState().names.get(a);
    return <a className="d-link" onClick={(e) => { e.stopPropagation(); onFollow(a); }} title={insn.ref}>{name ?? insn.ref}</a>;
  }
  const parts: ReactNode[] = [];
  let k = 0;
  // Strings, then numbers and the rest; a trailing "; 'c'" is a comment.
  for (const m of ops.matchAll(/("(?:[^"\\]|\\.)*")|(;.*$)|(0x[0-9a-f]+|\b\d+\b)|([^"0-9;]+|.)/gi)) {
    if (m[1]) parts.push(<span key={k++} className="d-str">{m[1]}</span>);
    else if (m[2]) parts.push(<span key={k++} className="d-cmt">{m[2]}</span>);
    else if (m[3]) parts.push(m[3].startsWith('0x') ? <NumberOperand key={k++} tok={m[3]} /> : <span key={k++} className="d-num">{m[3]}</span>);
    else parts.push(<span key={k++} className="d-punct">{m[0]}</span>);
  }
  return <>{parts}</>;
}

export function Operands({ insn, onFollow }: { insn: Insn; onFollow: (a: bigint) => void }) {
  if (insn.kind === 'data') return <DataOperands insn={insn} onFollow={onFollow} />;
  const sp = insn.text.indexOf(' ');
  if (sp < 0) return null;
  const ops = insn.text.slice(sp + 1);
  const parts: ReactNode[] = [];
  let k = 0;
  for (const m of ops.matchAll(TOKEN)) {
    const tok = m[0];
    if (/^0x[0-9a-f]+$/i.test(tok)) {
      const isTarget = insn.target && big(tok) === big(insn.target);
      const isRef = insn.ref && big(tok) === big(insn.ref);
      if (isTarget || isRef) {
        const a = big(tok);
        const name = (isTarget ? insn.targetName : insn.refName) ?? getState().names.get(a);
        const shown = name ?? (insn.kind === 'call' ? 'sub_' : 'loc_') + a.toString(16);
        parts.push(<a key={k++} className="d-link" onClick={(e) => { e.stopPropagation(); onFollow(a); }} title={tok}>{shown}</a>);
      } else {
        parts.push(<NumberOperand key={k++} tok={tok} />);
      }
    } else if (REGS.test(tok)) {
      parts.push(<span key={k++} className="d-reg">{tok}</span>);
    } else if (/^(?:byte|word|dword|qword|tbyte|xmmword|ymmword|zmmword|ptr|far|near)$/i.test(tok)) {
      parts.push(<span key={k++} className="d-kw">{tok}</span>);
    } else if (/^[[\]+\-*,:]$/.test(tok)) {
      parts.push(<span key={k++} className="d-punct">{tok}</span>);
    } else if (/^\d+$/.test(tok)) {
      parts.push(<span key={k++} className="d-num">{tok}</span>);
    } else {
      parts.push(<Fragment key={k++}>{tok}</Fragment>);
    }
  }
  return <>{parts}</>;
}

export function DisasmPane() {
  const cursor = useStore((s) => s.cursor);
  const func = useStore((s) => s.func);
  const functions = useStore((s) => s.functions);
  const annotationsVersion = useStore((s) => s.annotationsVersion);
  const comments = useStore((s) => s.comments);
  const names = useStore((s) => s.names);
  const lift = useStore((s) => s.lift);
  const session = useStore((s) => s.session);
  const [insns, setInsns] = useState<Insn[]>([]);
  const [showBytes, setShowBytes] = useState(true);
  const loading = useRef(false);
  const loadToken = useRef(0);
  const list = useRef<VirtualListHandle>(null);

  const segName = useMemo(() => {
    const segs = (session?.segments ?? []).map((x) => ({ lo: big(x.addr), hi: big(x.addr) + BigInt(x.size), name: x.name || 'seg' }));
    return (h: string) => {
      const a = big(h);
      for (const x of segs) if (a >= x.lo && a < x.hi) return x.name;
      return '';
    };
  }, [session]);
  const addrCell = (h: string) => (
    <span className="d-seg">{segName(h)}:{h.replace(/^0x/, '').padStart(16, '0')}</span>
  );

  const funcStarts = useMemo(() => new Set(functions.map((f) => f.addr)), [functions]);
  const lifted = useMemo(() => {
    const s = new Set<string>();
    lift?.result?.mach.addrs.forEach((a) => a && s.add(a));
    return s;
  }, [lift?.result]);

  const index = useMemo(() => {
    const m = new Map<string, number>();
    insns.forEach((x, i) => m.set(x.addr, i));
    return m;
  }, [insns]);

  // Load a window that contains the cursor.
  useEffect(() => {
    if (cursor === null || !session) return;
    const c = hex(cursor);
    if (index.has(c)) return;
    let start = cursor;
    const seg = session.segments.find((x) => cursor >= big(x.addr) && cursor < big(x.addr) + BigInt(x.size));
    if (seg && !seg.exec) {
      // Data: show some context above (the listing realigns on strings).
      const lo = big(seg.addr);
      const want = (cursor - 0x100n) & ~0xfn;
      start = want > lo ? want : lo;
    } else if (func) {
      const fs = big(func.addr);
      if (cursor >= fs && cursor - fs < 0x40000n) start = fs;
    }
    const count = Math.min(5000, Math.max(600, Math.floor(Number(cursor - start) / 2) + 300));
    const token = ++loadToken.current;
    loading.current = true;
    (async () => {
      let r = await api.disasm(start, count);
      if (!r.some((x) => x.addr === c)) r = await api.disasm(cursor, 600); // misaligned: start at the cursor
      if (token === loadToken.current) setInsns(r);
    })().catch(() => { if (token === loadToken.current) setInsns([]); })
      .finally(() => { if (token === loadToken.current) loading.current = false; });
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [cursor, func?.addr, session]);

  // Annotations changed: reload the same window for new names/comments.
  useEffect(() => {
    if (!insns.length) return;
    api.disasm(big(insns[0].addr), insns.length).then(setInsns).catch(() => {});
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [annotationsVersion]);

  const loadMore = () => {
    if (loading.current || !insns.length || insns.length > 50000) return;
    const lastI = insns[insns.length - 1];
    loading.current = true;
    api.disasm(big(lastI.addr) + BigInt(lastI.len), 500)
      .then((r) => { if (r.length) setInsns((old) => [...old, ...r]); })
      .finally(() => { loading.current = false; });
  };

  const rows = useMemo(() => {
    const out: Row[] = [];
    const jumpTargets = new Set<string>();
    for (const x of insns) if (x.target && (x.kind === 'jump' || x.kind === 'cjump')) jumpTargets.add(x.target);
    insns.forEach((x, idx) => {
      const userName = names.get(big(x.addr));
      const label = userName ?? x.label;
      if (funcStarts.has(x.addr) || (userName && idx > 0)) {
        if (out.length) out.push({ t: 'blank' });
        out.push({ t: 'head', addr: x.addr, name: label ?? 'sub_' + big(x.addr).toString(16) });
        out.push({ t: 'label', addr: x.addr, name: label ?? 'sub_' + big(x.addr).toString(16), func: true });
      } else if (label) {
        out.push({ t: 'label', addr: x.addr, name: label });
      } else if (jumpTargets.has(x.addr)) {
        out.push({ t: 'label', addr: x.addr, name: 'loc_' + big(x.addr).toString(16) });
      }
      out.push({ t: 'insn', insn: x, idx });
      if (x.kind === 'ret' || x.kind === 'jump' || x.kind === 'ijump') out.push({ t: 'blank' });
    });
    return out;
  }, [insns, funcStarts, names]);

  const rowOf = useMemo(() => {
    const m = new Map<string, number>();
    rows.forEach((r, i) => { if (r.t === 'insn') m.set(r.insn.addr, i); });
    return m;
  }, [rows]);

  const cursorHex = cursor !== null ? hex(cursor) : '';
  useEffect(() => {
    const r = rowOf.get(cursorHex);
    if (r !== undefined) {
      list.current?.reveal(r);
      const i = index.get(cursorHex);
      if (i !== undefined) setCursorLen(insns[i].len);
    }
  }, [cursorHex, rowOf, index, insns]);

  const follow = (a: bigint) => followAddress(a);

  const onKeyDown = (e: React.KeyboardEvent) => {
    if (cursor === null) return;
    const i = index.get(cursorHex);
    if (i === undefined) return;
    if (e.key === 'ArrowDown' && i + 1 < insns.length) { navigate(big(insns[i + 1].addr), false); e.preventDefault(); }
    else if (e.key === 'ArrowUp' && i > 0) { navigate(big(insns[i - 1].addr), false); e.preventDefault(); }
    else if (e.key === 'PageDown') { navigate(big(insns[Math.min(insns.length - 1, i + 30)].addr), false); e.preventDefault(); }
    else if (e.key === 'PageUp') { navigate(big(insns[Math.max(0, i - 30)].addr), false); e.preventDefault(); }
    else if ((e.key === 'd' || e.key === 'u') && insns[i].kind === 'data' && !e.ctrlKey && !e.metaKey && !e.altKey) {
      // As in IDA: d cycles the item db -> dw -> dd -> dq -> db, u undefines
      // it (back to the automatic view). Saved in the project database.
      const x = insns[i];
      const cur = ({ db: 1, dw: 2, dd: 4, dq: 8 } as Record<string, number>)[x.mnemonic] ?? 1;
      const size = e.key === 'u' ? 0 : ({ 1: 2, 2: 4, 4: 8, 8: 1 } as Record<number, number>)[cur];
      api.setDataType(x.addr, size)
        .then(() => api.disasm(big(insns[0].addr), insns.length))
        .then(setInsns)
        .catch(() => {});
      e.preventDefault();
    }
    else if (e.key === 'Enter') {
      const x = insns[i];
      const t = x.target ?? x.ref;
      if (t) navigate(big(t));
      e.preventDefault();
    }
    if (e.key === 'ArrowDown' && i + 40 > insns.length) loadMore();
  };

  if (!session) return <div className="pane"><div className="empty">Open a binary to start.</div></div>;

  return (
    <div className="pane">
      <div className="pane-header">
        <span style={{ color: 'var(--func)', fontWeight: 600 }}>{func ? displayName(big(func.addr)) : cursor !== null ? hex(cursor) : ''}</span>
        {func && <span style={{ color: 'var(--fg-dim)' }}>{func.addr} – {func.end} · {func.instructions.length} insns</span>}
        <span style={{ flex: 1 }} />
        <label style={{ color: 'var(--fg-dim)' }}><input type="checkbox" checked={showBytes} onChange={(e) => setShowBytes(e.target.checked)} /> bytes</label>
      </div>
      <div className="pane-body mono">
        <VirtualList
          ref={list}
          count={rows.length}
          onNearEnd={loadMore}
          onKeyDown={onKeyDown}
          render={(i, style) => {
            const r = rows[i];
            if (r.t === 'blank') return <div key={'b' + i} style={style} className="vrow" />;
            if (r.t === 'head')
              return (
                <div key={'h' + r.addr} style={style} className="vrow d-func-head">
                  {addrCell(r.addr)}{'  '}
                  ; ═════════════ S U B R O U T I N E ═════════════  {r.name}
                </div>
              );
            if (r.t === 'label')
              return (
                <div key={'l' + r.addr} style={style} className="vrow" onClick={() => navigate(big(r.addr), false)}>
                  {addrCell(r.addr)}{'  '}
                  <span className="d-label">{r.name}:</span>
                  {r.func && <span className="d-cmt">{'   '}; xrefs: press x</span>}
                </div>
              );
            const x = r.insn;
            const isCur = x.addr === cursorHex;
            const mn = x.text.split(' ')[0];
            const c = comments.get(big(x.addr)) ?? x.comment;
            let auto = '';
            if (!c && x.ref && x.refName) auto = x.refName;
            return (
              <div key={x.addr} style={style} className={'vrow' + (isCur ? ' cursor' : '')}
                   onMouseDown={() => navigate(big(x.addr), false)}
                   onDoubleClick={() => { const t = x.target ?? x.ref; if (t) navigate(big(t)); }}>
                <span className={lifted.has(x.addr) ? 'd-lifted' : 'd-sep'} title={lifted.has(x.addr) ? 'in the current lift' : ''}>
                  {lifted.size ? (lifted.has(x.addr) ? '▌' : ' ') : ''}
                </span>
                {addrCell(x.addr)}{'  '}
                {showBytes && <span className="d-bytes">{(x.bytes.match(/../g) ?? []).slice(0, 8).join(' ').padEnd(24)}{x.len > 8 ? '+' : ' '} </span>}
                <span className={x.kind === 'data' ? 'd-data' : 'd-mn ' + x.kind}>{mn.padEnd(8)}</span>{' '}
                <Operands insn={x} onFollow={follow} />
                {c && <span className="d-cmt">{'    ; '}{c}</span>}
                {!c && auto && <span className="d-cmt">{'    ; '}{auto}</span>}
              </div>
            );
          }}
        />
      </div>
    </div>
  );
}

export function openXrefs() {
  const c = getState().cursor;
  if (c !== null) setState({ xrefsFor: getState().func ? big(getState().func!.addr) : c });
}
