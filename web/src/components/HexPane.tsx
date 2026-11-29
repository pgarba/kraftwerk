// Hex view of the segment containing the cursor; the cursor instruction's
// bytes are highlighted, clicking a byte moves the cursor.

import { useEffect, useMemo, useRef, useState } from 'react';
import { api, big, hex } from '../api';
import { navigate, useStore } from '../store';
import { VirtualList, type VirtualListHandle } from './VirtualList';

const CHUNK = 4096;

export function HexPane() {
  const session = useStore((s) => s.session);
  const cursor = useStore((s) => s.cursor);
  const cursorLen = useStore((s) => s.cursorLen);
  const [, setTick] = useState(0);
  const chunks = useRef(new Map<string, Uint8Array | 'loading'>());
  const list = useRef<VirtualListHandle>(null);

  useEffect(() => { chunks.current.clear(); setTick((t) => t + 1); }, [session]);

  const seg = useMemo(() => {
    if (!session || cursor === null) return null;
    for (const s of session.segments) {
      const a = big(s.addr);
      if (cursor >= a && cursor < a + BigInt(s.size)) return { addr: a, size: s.size, exec: s.exec, write: s.write };
    }
    return null;
  }, [session, cursor]);

  const base = seg ? seg.addr & ~15n : 0n;
  const rows = seg ? Math.ceil(Number(seg.addr + BigInt(seg.size) - base) / 16) : 0;

  useEffect(() => {
    if (!seg || cursor === null) return;
    list.current?.reveal(Number((cursor - base) / 16n));
  }, [cursor, seg, base]);

  const byteAt = (a: bigint): number | undefined => {
    const c = (a - base) / BigInt(CHUNK);
    const key = hex(base) + ':' + c;
    const ch = chunks.current.get(key);
    if (ch === undefined) {
      chunks.current.set(key, 'loading');
      const start = base + c * BigInt(CHUNK);
      api.bytes(start, CHUNK).then((r) => {
        const b = new Uint8Array(r.hex.length / 2);
        for (let i = 0; i < b.length; ++i) b[i] = parseInt(r.hex.substr(2 * i, 2), 16);
        chunks.current.set(key, b);
        setTick((t) => t + 1);
      }).catch(() => chunks.current.delete(key));
      return undefined;
    }
    if (ch === 'loading') return undefined;
    return ch[Number((a - base) % BigInt(CHUNK))];
  };

  if (!session) return <div className="pane"><div className="empty">No binary</div></div>;
  if (!seg) return <div className="pane"><div className="empty">Cursor is not in a mapped segment.</div></div>;

  const selLo = cursor ?? -1n;
  const selHi = cursor !== null ? cursor + BigInt(cursorLen) : -1n;

  return (
    <div className="pane">
      <div className="pane-header" style={{ color: 'var(--fg-dim)' }}>
        segment {hex(seg.addr)} +{seg.size.toString(16)} r{seg.write ? 'w' : '-'}{seg.exec ? 'x' : '-'}
        {cursor !== null && <span> · cursor {hex(cursor)}</span>}
      </div>
      <div className="pane-body mono">
        <VirtualList
          ref={list}
          count={rows}
          render={(i, style) => {
            const rowAddr = base + BigInt(i * 16);
            const cells = [];
            let ascii = [];
            for (let j = 0; j < 16; ++j) {
              const a = rowAddr + BigInt(j);
              const inSeg = a >= seg.addr && a < seg.addr + BigInt(seg.size);
              const b = inSeg ? byteAt(a) : undefined;
              const sel = a >= selLo && a < selHi;
              const text = b === undefined ? (inSeg ? '··' : '  ') : b.toString(16).padStart(2, '0');
              cells.push(
                <span key={j} className={'h-byte' + (b === 0 ? ' zero' : '') + (sel ? ' sel' : '')}
                      onClick={() => inSeg && navigate(a)}>{text}</span>,
                ' ',
              );
              if (j === 7) cells.push(<span key="g"> </span>);
              const ch = b !== undefined && b >= 0x20 && b < 0x7f ? String.fromCharCode(b) : b === undefined ? ' ' : '.';
              ascii.push(<span key={j} className={sel ? 'sel' : ''}>{ch}</span>);
            }
            return (
              <div key={i} style={style} className="vrow">
                <span className="h-addr">{rowAddr.toString(16).padStart(16, '0')}</span>{'  '}
                {cells}{'  '}<span className="h-ascii">{ascii}</span>
              </div>
            );
          }}
        />
      </div>
    </div>
  );
}
