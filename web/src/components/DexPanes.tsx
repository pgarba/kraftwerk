// Kraftwerk Studio for DEX/APK: classes tree, per-method views (Java-like
// pseudocode, smali, jir, JNI C, dex dialect) with a deobfuscation switch,
// cross references and string literals. Its own docking layout.

import { useEffect, useMemo, useRef, useState, useSyncExternalStore } from 'react';
import { DockviewReact, type DockviewApi, type DockviewReadyEvent, type IDockviewPanelProps } from 'dockview';
import { CodeView } from './CodeView';
import { VirtualList } from './VirtualList';
import { asmLanguage, cLanguage, mlirLanguage } from '../lang/languages';

//===--- API ----------------------------------------------------------------===//

export interface DexMethod { name: string; proto: string; access: number; hasCode: boolean }
export interface DexClass { d: string; a: number; s: string; src: string; methods: DexMethod[]; fields: [string, string][] }
export interface DexView { text: string; error: string; stats: string; seconds: number }
export interface DexRef { method: string; pc: number; kind: string }

async function get<T>(url: string): Promise<T> {
  const r = await fetch(url);
  const data = await r.json();
  if (!r.ok) throw new Error(data?.error ?? r.statusText);
  return data as T;
}

export const dexApi = {
  classes: async () => {
    const rows = await get<{ d: string; a: number; s: string; src: string; m: [string, string, number, boolean][]; f: [string, string][] }[]>('/api/dex/classes');
    return rows.map((c) => ({ d: c.d, a: c.a, s: c.s, src: c.src, fields: c.f,
      methods: c.m.map(([name, proto, access, hasCode]) => ({ name, proto, access, hasCode })) }) as DexClass);
  },
  view: (sym: string, view: string, deobf: boolean) =>
    get<DexView>(`/api/dex/view?sym=${encodeURIComponent(sym)}&view=${view}&deobf=${deobf ? 1 : 0}`),
  xrefs: (ref: string) => get<{ refs: DexRef[]; callees: string[] }>(`/api/dex/xrefs?ref=${encodeURIComponent(ref)}`),
  strings: () => get<[string, string, number][]>('/api/dex/strings'),
};

//===--- State --------------------------------------------------------------===//

type Tab = 'java' | 'smali' | 'jir' | 'jni' | 'dex';
interface DexState {
  classes: DexClass[];
  sym: string | null;
  tab: Tab;
  deobf: boolean;
  history: string[];
  status: string;
}

let ds: DexState = {
  classes: [], sym: null, tab: 'java',
  deobf: (() => { try { return localStorage.getItem('kw.dex.deobf') === '1'; } catch { return false; } })(),
  history: [], status: '',
};
const listeners = new Set<() => void>();
function setDex(p: Partial<DexState>) { ds = { ...ds, ...p }; listeners.forEach((l) => l()); }
function useDex<T>(sel: (s: DexState) => T): T {
  return useSyncExternalStore((cb) => { listeners.add(cb); return () => listeners.delete(cb); }, () => sel(ds));
}

export async function loadDexSession(name: string) {
  setDex({ classes: [], sym: null, history: [], status: `Loading ${name}…` });
  const classes = await dexApi.classes();
  const methods = classes.reduce((n, c) => n + c.methods.length, 0);
  setDex({ classes, status: `${name}: ${classes.length} classes, ${methods} methods` });
}

export function openMethod(sym: string, push = true) {
  if (push && ds.sym && ds.sym !== sym) setDex({ history: [...ds.history, ds.sym].slice(-100) });
  setDex({ sym });
}

/** "La/b/C$D;" -> "a.b.C$D" */
export function className(d: string) {
  return d.startsWith('L') && d.endsWith(';') ? d.slice(1, -1).replace(/\//g, '.') : d;
}

function modifiers(a: number) {
  const m: string[] = [];
  if (a & 0x1) m.push('public');
  if (a & 0x2) m.push('private');
  if (a & 0x4) m.push('protected');
  if (a & 0x8) m.push('static');
  if (a & 0x10) m.push('final');
  if (a & 0x100) m.push('native');
  if (a & 0x400) m.push('abstract');
  if (a & 0x1000) m.push('synthetic');
  return m.join(' ');
}

//===--- Panes --------------------------------------------------------------===//

/** Packages, classes and their methods; filter matches classes or methods. */
function ClassesPane() {
  const classes = useDex((s) => s.classes);
  const sym = useDex((s) => s.sym);
  const [filter, setFilter] = useState('');
  const [open, setOpen] = useState<Set<string>>(new Set());

  const rows = useMemo(() => {
    const f = filter.toLowerCase();
    const out: { kind: 'class' | 'method'; cls: DexClass; m?: DexMethod; sym?: string }[] = [];
    for (const c of classes) {
      const cn = className(c.d).toLowerCase();
      const ms = f && !cn.includes(f) ? c.methods.filter((m) => m.name.toLowerCase().includes(f)) : c.methods;
      if (f && !cn.includes(f) && ms.length === 0) continue;
      out.push({ kind: 'class', cls: c });
      if (open.has(c.d) || (f && !cn.includes(f)))
        for (const m of ms) out.push({ kind: 'method', cls: c, m, sym: `${c.d}->${m.name}${m.proto}` });
    }
    return out;
  }, [classes, filter, open]);

  const toggle = (d: string) => setOpen((o) => { const n = new Set(o); n.has(d) ? n.delete(d) : n.add(d); return n; });

  return (
    <div className="pane">
      <div className="pane-header">
        <input type="text" placeholder="Filter classes and methods…" value={filter} onChange={(e) => setFilter(e.target.value)} />
      </div>
      <div className="pane-body mono">
        {classes.length === 0 ? <div className="empty">No classes</div> : (
          <VirtualList count={rows.length} render={(i, style) => {
            const r = rows[i];
            if (r.kind === 'class') {
              const isOpen = open.has(r.cls.d);
              return (
                <div key={r.cls.d} style={style} className="vrow frow" onClick={() => toggle(r.cls.d)}
                     title={`${modifiers(r.cls.a)} ${className(r.cls.d)}\nextends ${className(r.cls.s)}\n${r.cls.methods.length} methods, ${r.cls.fields.length} fields${r.cls.src ? '\nsource: ' + r.cls.src : ''}`}>
                  <span style={{ width: 14, display: 'inline-block' }}>{isOpen ? '▾' : '▸'}</span>
                  <span className="fname">{className(r.cls.d)}</span>
                </div>
              );
            }
            const current = r.sym === sym;
            return (
              <div key={r.sym} style={style} className={'vrow frow' + (current ? ' cursor current' : '')}
                   onClick={() => openMethod(r.sym!)}
                   title={`${modifiers(r.m!.access)} ${r.m!.name}${r.m!.proto}${r.m!.hasCode ? '' : '\n(no code)'}`}>
                <span style={{ width: 28, display: 'inline-block' }} />
                <span className="fname" style={{ opacity: r.m!.hasCode ? 1 : 0.55 }}>{r.m!.name}<span style={{ color: 'var(--fg-dim)' }}>{r.m!.proto}</span></span>
              </div>
            );
          }} />
        )}
      </div>
    </div>
  );
}

const TABS: { id: Tab; label: string }[] = [
  { id: 'java', label: 'Java' }, { id: 'smali', label: 'Smali' }, { id: 'jir', label: 'jir' },
  { id: 'jni', label: 'JNI C' }, { id: 'dex', label: 'dex' },
];

function CodePane() {
  const sym = useDex((s) => s.sym);
  const tab = useDex((s) => s.tab);
  const deobf = useDex((s) => s.deobf);
  const [view, setView] = useState<DexView | null>(null);
  const [busy, setBusy] = useState(false);
  const req = useRef(0);

  useEffect(() => {
    if (!sym) { setView(null); return; }
    const id = ++req.current;
    setBusy(true);
    dexApi.view(sym, tab, deobf && tab !== 'smali' && tab !== 'dex')
      .then((v) => { if (id === req.current) setView(v); })
      .catch((e) => { if (id === req.current) setView({ text: '', error: String(e.message ?? e), stats: '', seconds: 0 }); })
      .finally(() => { if (id === req.current) setBusy(false); });
  }, [sym, tab, deobf]);

  const lang = tab === 'java' || tab === 'jni' ? cLanguage : tab === 'smali' ? asmLanguage : mlirLanguage;
  return (
    <div className="pane">
      <div className="pane-header tabs">
        {TABS.map((t) => (
          <button key={t.id} className={'tab' + (tab === t.id ? ' active' : '')} onClick={() => setDex({ tab: t.id })}>{t.label}</button>
        ))}
        <label style={{ marginLeft: 'auto', display: 'flex', alignItems: 'center', gap: 4 }}
               title="String decryption, control-flow unflattening, opaque predicates, MBA and reflection (Java, jir, JNI C)">
          <input type="checkbox" checked={deobf}
                 onChange={(e) => { try { localStorage.setItem('kw.dex.deobf', e.target.checked ? '1' : '0'); } catch { /* */ } setDex({ deobf: e.target.checked }); }} />
          deobfuscate
        </label>
      </div>
      <div className="pane-body">
        {!sym ? <div className="empty">Select a method</div>
          : view?.error ? <div className="empty">{view.error}</div>
          : view ? <CodeView text={view.text} language={lang} /> : <div className="empty">…</div>}
      </div>
      <div className="pane-header" style={{ borderTop: '1px solid var(--border)', borderBottom: 'none', color: 'var(--fg-dim)', fontSize: 12 }}>
        {sym ?? ''}{busy ? ' · working…' : view ? ` · ${view.seconds.toFixed(2)}s` : ''}{view?.stats ? ' · ' + view.stats : ''}
      </div>
    </div>
  );
}

function XrefsPane() {
  const sym = useDex((s) => s.sym);
  const [data, setData] = useState<{ refs: DexRef[]; callees: string[] } | null>(null);
  useEffect(() => {
    if (!sym) { setData(null); return; }
    dexApi.xrefs(sym).then(setData).catch(() => setData(null));
  }, [sym]);
  const known = (s: string) => ds.classes.some((c) => s.startsWith(c.d + '->'));
  return (
    <div className="pane">
      <div className="pane-body mono">
        {!data ? <div className="empty">Select a method</div> : (<>
          <div className="xhead">Called from ({data.refs.length})</div>
          {data.refs.length === 0 && <div className="xrow dim"><span className="fname">no callers in this program</span></div>}
          {data.refs.map((r, i) => (
            <div key={i} className="xrow link" onClick={() => openMethod(r.method)} title={`${r.method}\npc ${r.pc.toString(16)}`}>
              <span className="faddr">{r.pc.toString(16).padStart(4, '0')}</span><span className="fname">{r.method}</span>
            </div>
          ))}
          <div className="xhead">Calls ({data.callees.length})</div>
          {data.callees.length === 0 && <div className="xrow dim"><span className="fname">no calls</span></div>}
          {data.callees.map((c) => (
            <div key={c} className={'xrow' + (known(c) ? ' link' : ' dim')} title={known(c) ? c : `${c}\n(not in this program)`}
                 onClick={() => known(c) && openMethod(c)}>
              <span className="fname">{c}</span>
            </div>
          ))}
        </>)}
      </div>
    </div>
  );
}

function StringsPane() {
  const [rows, setRows] = useState<[string, string, number][]>([]);
  const [filter, setFilter] = useState('');
  const classes = useDex((s) => s.classes);
  useEffect(() => { if (classes.length) dexApi.strings().then(setRows).catch(() => setRows([])); }, [classes]);
  const shown = useMemo(() => {
    const f = filter.toLowerCase();
    return f ? rows.filter((r) => r[0].toLowerCase().includes(f) || r[1].toLowerCase().includes(f)) : rows;
  }, [rows, filter]);
  return (
    <div className="pane">
      <div className="pane-header">
        <input type="text" placeholder="Filter strings…" value={filter} onChange={(e) => setFilter(e.target.value)} />
      </div>
      <div className="pane-body mono">
        <VirtualList count={shown.length} render={(i, style) => {
          const [text, method] = shown[i];
          return (
            <div key={i} style={style} className="vrow frow" onClick={() => openMethod(method)} title={method}>
              <span className="fname">{JSON.stringify(text)}</span>
            </div>
          );
        }} />
      </div>
      <div className="pane-header" style={{ borderTop: '1px solid var(--border)', borderBottom: 'none', color: 'var(--fg-dim)', fontSize: 12 }}>
        {shown.length} of {rows.length} literals (encrypted strings appear after deobfuscation in the views)
      </div>
    </div>
  );
}

//===--- Layout -------------------------------------------------------------===//

const components: Record<string, React.FunctionComponent<IDockviewPanelProps>> = {
  classes: () => <ClassesPane />,
  dexstrings: () => <StringsPane />,
  code: () => <CodePane />,
  dexxrefs: () => <XrefsPane />,
};
const LAYOUT_KEY = 'kw.layout.dex.v1';

function defaultLayout(a: DockviewApi) {
  a.clear();
  a.addPanel({ id: 'code', component: 'code', title: 'Method' });
  a.addPanel({ id: 'classes', component: 'classes', title: 'Classes', position: { referencePanel: 'code', direction: 'left' } });
  a.addPanel({ id: 'dexstrings', component: 'dexstrings', title: 'Strings', position: { referencePanel: 'classes', direction: 'within' } });
  a.addPanel({ id: 'dexxrefs', component: 'dexxrefs', title: 'Xrefs', position: { referencePanel: 'code', direction: 'right' } });
  const w = a.width || window.innerWidth;
  a.getPanel('classes')?.group.api.setSize({ width: Math.round(w * 0.25) });
  a.getPanel('dexxrefs')?.group.api.setSize({ width: Math.round(w * 0.22) });
  a.getPanel('classes')?.api.setActive();
}

export function DexDock() {
  useEffect(() => {
    const onKey = (e: KeyboardEvent) => {
      const t = e.target as HTMLElement;
      if (t && (t.tagName === 'INPUT' || t.tagName === 'TEXTAREA')) return;
      if (e.key === 'Escape' || (e.altKey && e.key === 'ArrowLeft')) {
        const h = ds.history;
        if (h.length) { setDex({ history: h.slice(0, -1) }); openMethod(h[h.length - 1], false); }
      }
    };
    window.addEventListener('keydown', onKey);
    return () => window.removeEventListener('keydown', onKey);
  }, []);
  const onReady = (e: DockviewReadyEvent) => {
    let restored = false;
    try {
      const saved = localStorage.getItem(LAYOUT_KEY);
      if (saved) { e.api.fromJSON(JSON.parse(saved)); restored = e.api.panels.length > 0; }
    } catch { restored = false; }
    if (!restored) defaultLayout(e.api);
    e.api.onDidLayoutChange(() => {
      try { localStorage.setItem(LAYOUT_KEY, JSON.stringify(e.api.toJSON())); } catch { /* ignore */ }
    });
  };
  return <DockviewReact components={components} onReady={onReady} theme={{ name: 'kw', className: 'dockview-theme-kw' }} />;
}

export function useDexStatus() { return useDex((s) => s.status); }
