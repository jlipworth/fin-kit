import { loadConfig } from "./config";
import { initRedis, startConsumer } from "./redis";
import { websocketHandler, fanOut, type WsData } from "./ws";
import { fetchRequestHandler } from "@trpc/server/adapters/fetch";
import { appRouter } from "./trpc";
import { initPersistence, persistMessage } from "./persist";

const config = loadConfig(process.env);

initRedis(config.redis.host, config.redis.port);
// Not awaited: the live dashboard must start even if the database hangs.
void initPersistence(config.database);

const server = Bun.serve<WsData>({
  ...config.web,
  // Longer than a history query may take to fail (the default is 10 s)
  idleTimeout: 60,

  fetch(req, server) {
    const url = new URL(req.url);

    // WebSocket upgrade
    if (url.pathname === "/ws") {
      const upgraded = server.upgrade(req, {
        data: { patterns: [], lastId: "0" },
      });
      if (upgraded) return undefined;
      return new Response("WebSocket upgrade failed", { status: 500 });
    }

    // Health check
    if (url.pathname === "/health") {
      return Response.json({ status: "ok" });
    }

    // tRPC API
    if (url.pathname.startsWith("/api/trpc")) {
      return fetchRequestHandler({
        endpoint: "/api/trpc",
        req,
        router: appRouter,
        createContext: () => ({}),
      });
    }

    return new Response("Not found", { status: 404 });
  },

  websocket: websocketHandler,
});

// Start Redis consumer → fan out to WebSocket clients and persist.
//
// Shutdown needs no handling: the process can be killed at any time. Messages
// not yet saved are still pending in Redis and are saved by the next run.
startConsumer({ deliver: fanOut, persist: persistMessage }).catch((err) => {
  // The loops handle their own errors, so this is a bug: exit rather than keep
  // serving a dashboard that will never update.
  console.error("[server] consumer stopped:", err);
  process.exit(1);
});

console.log(`[server] listening on ${server.url}`);
console.log(`[server] WebSocket at ws://${server.url.host}/ws`);
