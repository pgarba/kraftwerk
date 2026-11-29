// Imports and exports of the open binary, with prototypes from the platform
// headers (or the C++ mangling, or the analysis for exports).

import { useEffect, useMemo, useState } from 'react';
import { api, big, type ImportInfo, type ExportInfo } from '../api';
import { navigate, setState, useStore } from '../store';
import { showPane } from '../App';
import { VirtualList } from './VirtualList';

function useFiltered<T>(rows: T[], filter: string, text: (r: T) => string) {
  return useMemo(() => {
    const f = filter.trim().toLowerCase();
    return f ? rows.filter((r) => text(r).toLowerCase().includes(f)) : rows;
  }, [rows, filter, text]);
}

function Footer({ children }: { children: React.ReactNode }) {
  return (
    <div className="pane-header" style={{ borderTop: '1px solid var(--border)', borderBottom: 'none', color: 'var(--fg-dim)', fontSize: 12 }}>
      {children}
    </div>
  );
}

/** The prototype without the name the row already shows: "BOOL (HANDLE)". */
function protoTail(proto: string, name: string) {
  const short = name.includes('(') ? name.slice(0, name.indexOf('(')).split(' ').pop()! : name;
  const at = proto.indexOf(short + '(');
  return at >= 0 ? (proto.slice(0, at).trim() + ' (' + proto.slice(at + short.length + 1)).replace(/^\s*\(/, '(') : proto;
}

const importText = (r: ImportInfo) => `${r.dll} ${r.name} ${r.demangled ?? ''} ${r.prototype ?? ''}`;
const exportText = (r: ExportInfo) => `${r.name} ${r.demangled ?? ''} ${r.prototype ?? ''} ${r.forwarder ?? ''}`;

export function ImportsPane() {
  const session = useStore((s) => s.session);
  const [rows, setRows] = useState<ImportInfo[]>([]);
  const [filter, setFilter] = useState('');
  const [error, setError] = useState('');

  useEffect(() => {
    if (!session) { setRows([]); return; }
    setError('');
    api.imports().then((r) => {
      setRows([...r].sort((a, b) => a.dll.localeCompare(b.dll) || a.name.localeCompare(b.name)));
      setState({ importNames: new Map(r.map((x) => [big(x.slot), `${x.dll}!${x.name}`])) });
    })
      .catch((e: any) => { setRows([]); setError(String(e.message ?? e)); });
  }, [session]);

  const shown = useFiltered(rows, filter, importText);
  const typed = rows.filter((r) => r.prototype).length;
  // DLL header rows between the groups.
  const items = useMemo(() => {
    const out: ({ dll: string; count: number } | ImportInfo)[] = [];
    for (let i = 0; i < shown.length; ++i) {
      if (i === 0 || shown[i - 1].dll !== shown[i].dll)
        out.push({ dll: shown[i].dll, count: shown.filter((r) => r.dll === shown[i].dll).length });
      out.push(shown[i]);
    }
    return out;
  }, [shown]);

  if (!session) return <div className="pane"><div className="empty">No binary</div></div>;
  return (
    <div className="pane">
      <div className="pane-header">
        <input type="text" placeholder="Filter imports (name, DLL, prototype)…" value={filter} onChange={(e) => setFilter(e.target.value)} />
      </div>
      {error && <div className="error-box">{error}{/404|not found/i.test(error) ? '\nRestart kraftwerk-server: it is older than this page.' : ''}</div>}
      <div className="pane-body mono">
        <VirtualList count={items.length} render={(i, style) => {
          const it = items[i];
          if (!('slot' in it))
            return <div key={'dll' + it.dll} style={style} className="vrow imp-dll">{it.dll} <span className="imp-count">{it.count}</span></div>;
          const r = it;
          return (
            <div key={r.slot} style={style} className="vrow frow imp-row"
                 title={(r.demangled ?? r.name) + (r.prototype ? '\n' + r.prototype + '  (' + r.source + ')' : '\nno prototype') + '\nclick: references · double-click: go to the slot'}
                 onClick={() => { setState({ xrefsFor: big(r.slot) }); showPane('xrefs'); }}
                 onDoubleClick={() => navigate(big(r.slot))}>
              <span className="imp-refs" title="references">{r.refs || ''}</span>
              {r.demangled && r.prototype
                ? <span className="imp-name imp-cxx">{r.prototype}</span>
                : <>
                    <span className="imp-name">{r.demangled ?? r.name}</span>
                    <span className="imp-proto">{r.prototype ? protoTail(r.prototype, r.name) : 'no prototype'}</span>
                  </>}
            </div>
          );
        }} />
      </div>
      <Footer>{shown.length} of {rows.length} imports · {typed} with prototypes · {new Set(rows.map((r) => r.dll)).size} DLLs</Footer>
    </div>
  );
}

export function ExportsPane() {
  const session = useStore((s) => s.session);
  const analysis = useStore((s) => s.analysis);
  const [rows, setRows] = useState<ExportInfo[]>([]);
  const [filter, setFilter] = useState('');
  const [error, setError] = useState('');

  // Reload when an analysis finishes: exports get prototypes from it.
  const analysisDone = analysis && !analysis.running ? analysis.seconds ?? 0 : 0;
  useEffect(() => {
    if (!session) { setRows([]); return; }
    setError('');
    api.exports().then(setRows).catch((e: any) => { setRows([]); setError(String(e.message ?? e)); });
  }, [session, analysisDone]);

  const shown = useFiltered(rows, filter, exportText);

  if (!session) return <div className="pane"><div className="empty">No binary</div></div>;
  return (
    <div className="pane">
      <div className="pane-header">
        <input type="text" placeholder="Filter exports…" value={filter} onChange={(e) => setFilter(e.target.value)} />
      </div>
      {error && <div className="error-box">{error}{/404|not found/i.test(error) ? '\nRestart kraftwerk-server: it is older than this page.' : ''}</div>}
      <div className="pane-body mono">
        <VirtualList count={shown.length} render={(i, style) => {
          const r = shown[i];
          return (
            <div key={(r.addr || r.forwarder || '') + r.name + r.ordinal} style={style} className="vrow frow imp-row"
                 title={(r.demangled ?? r.name) + (r.prototype ? '\n' + r.prototype + '  (' + r.source + ')' : '')}
                 onClick={() => r.addr && navigate(big(r.addr))}>
              <span className="faddr">{r.addr ? r.addr.replace(/^0x/, '') : ''}</span>
              <span className="imp-refs">{r.ordinal || ''}</span>
              {r.demangled && r.prototype && !r.forwarder
                ? <span className="imp-name imp-cxx">{r.prototype}</span>
                : <>
                    <span className="imp-name">{r.demangled ?? (r.name || `#${r.ordinal}`)}</span>
                    <span className="imp-proto">{r.forwarder ? '→ ' + r.forwarder : r.prototype ? protoTail(r.prototype, r.name) : ''}</span>
                  </>}
            </div>
          );
        }} />
      </div>
      <Footer>{shown.length} of {rows.length} exports{rows.some((r) => r.source === 'analysis') ? '' : ' · run Analyze all for prototypes of the rest'}</Footer>
    </div>
  );
}
