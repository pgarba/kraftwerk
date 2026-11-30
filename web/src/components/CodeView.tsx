// Read-only CodeMirror view for lifted code: an address gutter from the
// server's line map, highlighting of the lines that belong to the cursor's
// instruction, and click-to-navigate.

import { useEffect, useRef } from 'react';
import { EditorState, RangeSetBuilder, StateEffect, StateField, type Extension } from '@codemirror/state';
import {
  Decoration, type DecorationSet, EditorView, GutterMarker, gutter, keymap,
  lineNumbers, drawSelection, highlightActiveLine,
} from '@codemirror/view';
import { syntaxHighlighting, foldGutter } from '@codemirror/language';
import { search, searchKeymap, highlightSelectionMatches } from '@codemirror/search';
import { defaultKeymap } from '@codemirror/commands';
import { highlightStyle } from '../lang/languages';

class AddrMarker extends GutterMarker {
  constructor(readonly text: string) { super(); }
  eq(o: AddrMarker) { return o.text === this.text; }
  toDOM() { const s = document.createElement('span'); s.textContent = this.text; return s; }
}

const setHighlight = StateEffect.define<string | null>();

function highlightField(addrs: string[]) {
  return StateField.define<DecorationSet>({
    create: () => Decoration.none,
    update(deco, tr) {
      for (const e of tr.effects)
        if (e.is(setHighlight)) {
          const b = new RangeSetBuilder<Decoration>();
          if (e.value) {
            for (let i = 0; i < addrs.length && i < tr.state.doc.lines; ++i)
              if (addrs[i] === e.value) {
                const line = tr.state.doc.line(i + 1);
                b.add(line.from, line.from, Decoration.line({ class: 'cm-addr-line' }));
              }
          }
          return b.finish();
        }
      return deco.map(tr.changes);
    },
    provide: (f) => EditorView.decorations.from(f),
  });
}

export interface CodeViewProps {
  text: string;
  addrs?: string[];
  language: Extension;
  highlight?: string | null;     // hex address
  onAddrClick?: (hex: string) => void;
  showLineNumbers?: boolean;
}

export function CodeView({ text, addrs, language, highlight, onAddrClick, showLineNumbers = true }: CodeViewProps) {
  const host = useRef<HTMLDivElement>(null);
  const view = useRef<EditorView | null>(null);
  const clickRef = useRef(onAddrClick);
  clickRef.current = onAddrClick;
  const addrRef = useRef<string[]>(addrs ?? []);

  useEffect(() => {
    if (!host.current) return;
    const lineAddrs = addrs ?? [];
    addrRef.current = lineAddrs;
    const exts: Extension[] = [
      EditorState.readOnly.of(true),
      EditorView.editable.of(false),
      drawSelection(),
      highlightActiveLine(),
      language,
      syntaxHighlighting(highlightStyle),
      search({ top: true }),
      highlightSelectionMatches(),
      keymap.of([...searchKeymap, ...defaultKeymap]),
      highlightField(lineAddrs),
      EditorView.domEventHandlers({
        mousedown(e, v) {
          if (e.button !== 0 || e.detail < 1) return false;
          const pos = v.posAtCoords({ x: e.clientX, y: e.clientY });
          if (pos == null) return false;
          const line = v.state.doc.lineAt(pos).number;
          const a = addrRef.current[line - 1];
          if (a && clickRef.current && (e.detail >= 2 || e.altKey)) clickRef.current(a);
          return false;
        },
      }),
    ];
    // Line numbers first (leftmost), then the instruction addresses.
    if (showLineNumbers) exts.push(lineNumbers());
    if (lineAddrs.some((a) => a)) {
      exts.push(gutter({
        class: 'cm-addr-gutter',
        lineMarker(v, line) {
          const n = v.state.doc.lineAt(line.from).number;
          const a = lineAddrs[n - 1];
          return a ? new AddrMarker(a.replace(/^0x/, '')) : null;
        },
        initialSpacer: () => new AddrMarker('000000000'),
        domEventHandlers: {
          mousedown(v, line) {
            const n = v.state.doc.lineAt(line.from).number;
            const a = lineAddrs[n - 1];
            if (a && clickRef.current) clickRef.current(a);
            return true;
          },
        },
      }));
    }
    exts.push(foldGutter());
    const v = new EditorView({ state: EditorState.create({ doc: text, extensions: exts }), parent: host.current });
    view.current = v;
    if (highlight) v.dispatch({ effects: setHighlight.of(highlight) });
    return () => { v.destroy(); view.current = null; };
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [text, addrs, language, showLineNumbers]);

  useEffect(() => {
    const v = view.current;
    if (!v) return;
    v.dispatch({ effects: setHighlight.of(highlight ?? null) });
    if (!highlight) return;
    const idx = addrRef.current.indexOf(highlight);
    if (idx < 0 || idx >= v.state.doc.lines) return;
    const line = v.state.doc.line(idx + 1);
    // Scroll only if the line is not visible.
    const rect = v.scrollDOM.getBoundingClientRect();
    const c = v.coordsAtPos(line.from);
    const inView = !!c && c.top >= rect.top && c.bottom <= rect.bottom;
    if (!inView) v.dispatch({ effects: EditorView.scrollIntoView(line.from, { y: 'center' }) });
  }, [highlight, text]);

  return <div className="cm-host" ref={host} />;
}
