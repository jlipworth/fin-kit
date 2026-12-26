import { defineConfig, loadEnv } from "vite";
import react from "@vitejs/plugin-react";

export default defineConfig(({ mode }) => {
  // The web server's own port, from the shell or web/server/.env.
  const port = loadEnv(mode, "../server", "WEB_PORT").WEB_PORT || "3000";
  return {
    plugins: [react()],
    server: {
      port: 5173,
      proxy: {
        "/ws": {
          target: `ws://127.0.0.1:${port}`,
          ws: true,
        },
        "/api/trpc": {
          target: `http://127.0.0.1:${port}`,
        },
      },
    },
  };
});
