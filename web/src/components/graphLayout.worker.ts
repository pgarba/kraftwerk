import { layoutBlocks, type LayoutBlock } from './graphLayout';

self.onmessage = (e: MessageEvent<{ id: number; blocks: LayoutBlock[] }>) => {
  const { id, blocks } = e.data;
  try {
    (self as unknown as Worker).postMessage({ id, laid: layoutBlocks(blocks) });
  } catch (err: any) {
    (self as unknown as Worker).postMessage({ id, error: String(err?.message ?? err) });
  }
};
