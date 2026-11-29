import { defineConfig } from 'vite';
import react from '@vitejs/plugin-react';

// `npm run dev` serves on 5173 and forwards /api to kraftwerk-server.
export default defineConfig({
  plugins: [react()],
  server: {
    port: 5173,
    proxy: { '/api': { target: 'http://127.0.0.1:8765', changeOrigin: false } },
  },
  build: { outDir: 'dist', chunkSizeWarningLimit: 2000 },
});
