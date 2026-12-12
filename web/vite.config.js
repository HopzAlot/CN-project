import { defineConfig } from 'vite';
import react from '@vitejs/plugin-react';

export default defineConfig({
  plugins: [react()],
  // during "npm run dev" the bridge (npm start) answers /api
  server: { proxy: { '/api': { target: `http://127.0.0.1:${process.env.WEB_PORT || 8080}`, changeOrigin: true } } },
});
