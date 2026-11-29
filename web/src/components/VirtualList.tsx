// Fixed-row-height virtual list (functions, disassembly, hex, strings).

import { forwardRef, useEffect, useImperativeHandle, useLayoutEffect, useRef, useState, type ReactNode } from 'react';

export interface VirtualListHandle {
  /** Scrolls so that row `i` is visible (centered if it was far away). */
  reveal(i: number): void;
  element(): HTMLDivElement | null;
}

interface Props {
  count: number;
  rowHeight?: number;
  render: (i: number, style: React.CSSProperties) => ReactNode;
  onNearEnd?: () => void;
  className?: string;
  onKeyDown?: (e: React.KeyboardEvent) => void;
}

export const VirtualList = forwardRef<VirtualListHandle, Props>(function VirtualList(
  { count, rowHeight = 20, render, onNearEnd, className, onKeyDown }, ref) {
  const el = useRef<HTMLDivElement>(null);
  const [scroll, setScroll] = useState(0);
  const [height, setHeight] = useState(400);

  useImperativeHandle(ref, () => ({
    reveal(i: number) {
      const e = el.current;
      if (!e) return;
      const top = i * rowHeight;
      if (top < e.scrollTop || top + rowHeight > e.scrollTop + e.clientHeight) {
        const far = top < e.scrollTop - e.clientHeight || top > e.scrollTop + 2 * e.clientHeight;
        e.scrollTop = far ? top - e.clientHeight / 3 : top < e.scrollTop ? top : top + rowHeight - e.clientHeight;
      }
      // The browser may clamp scrollTop without a scroll event; render from
      // the real position.
      setScroll(e.scrollTop);
    },
    element: () => el.current,
  }), [rowHeight]);

  // The content shrank or grew (new listing): the browser clamps
  // scrollTop silently, so re-read it.
  useLayoutEffect(() => {
    const e = el.current;
    if (e && e.scrollTop !== scroll) setScroll(e.scrollTop);
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [count]);

  useEffect(() => {
    const e = el.current;
    if (!e) return;
    const ro = new ResizeObserver(() => setHeight(e.clientHeight));
    ro.observe(e);
    setHeight(e.clientHeight);
    return () => ro.disconnect();
  }, []);

  const first = Math.max(0, Math.floor(scroll / rowHeight) - 10);
  const last = Math.min(count, Math.ceil((scroll + height) / rowHeight) + 10);
  const rows: ReactNode[] = [];
  for (let i = first; i < last; ++i)
    rows.push(render(i, { top: i * rowHeight, height: rowHeight, lineHeight: rowHeight + 'px' }));

  return (
    <div
      className={'vlist ' + (className ?? '')}
      ref={el}
      tabIndex={0}
      onKeyDown={onKeyDown}
      onScroll={(e) => {
        const t = e.currentTarget;
        setScroll(t.scrollTop);
        if (onNearEnd && t.scrollTop + t.clientHeight > t.scrollHeight - 30 * rowHeight) onNearEnd();
      }}
    >
      <div style={{ height: count * rowHeight, position: 'relative' }}>{rows}</div>
    </div>
  );
});
