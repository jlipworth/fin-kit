import type { PersistenceConfig } from "./persist";

type Env = Record<string, string | undefined>;

function envInt(value: string | undefined, fallback: number): number {
  const n = parseInt(value ?? "", 10);
  return Number.isFinite(n) ? n : fallback;
}

export interface ServerConfig {
  web: { hostname: string; port: number };
  redis: { host: string; port: number };
  /** Undefined if persistence is disabled. */
  database: PersistenceConfig | undefined;
}

/** Read the configuration from environment variables; an empty one counts as unset. */
export function loadConfig(env: Env): ServerConfig {
  const databaseHost = env.TSDB_HOST || env.POSTGRES_HOST;
  return {
    web: {
      // The server has no authentication, so other machines need to be let in
      // explicitly, e.g. with WEB_HOST=0.0.0.0.
      hostname: env.WEB_HOST || "127.0.0.1",
      port: envInt(env.WEB_PORT, 3000),
    },
    redis: {
      host: env.REDIS_HOST || "localhost",
      port: envInt(env.REDIS_PORT, 6379),
    },
    database: databaseHost
      ? {
          host: databaseHost,
          port: envInt(env.TSDB_PORT || env.POSTGRES_PORT, 5432),
          database: env.TSDB_DATABASE || env.POSTGRES_DB || "finkit", // as in src/data
          username: env.TSDB_USER || env.POSTGRES_USER || "postgres",
          password: env.TSDB_PASSWORD || env.POSTGRES_PASSWORD || "",
        }
      : undefined,
  };
}
