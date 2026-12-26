// Support for the integration tests, which need a real Redis and TimescaleDB:
//
//   FINKIT_TEST_REDIS_URL=redis://127.0.0.1:6379
//   FINKIT_TEST_TSDB_URL=postgres://postgres:password@127.0.0.1:5432/postgres
//
// They are skipped if these are not set. Use throwaway servers: the tests create
// their own database, but the server under test reads every stream in Redis.
// The variables differ from the application's so that credentials for a real
// server in the environment are never used by accident.
import { createConnection, createServer, type AddressInfo, type Socket } from "node:net";
import postgres from "postgres";
import type { PersistenceConfig } from "./persist";

export const redisUrl = process.env.FINKIT_TEST_REDIS_URL;
export const databaseUrl = process.env.FINKIT_TEST_TSDB_URL;

/** Address of a service URL, for a client or a StallableProxy. */
export function address(url: string): { host: string; port: number } {
  const { hostname, port } = new URL(url);
  return { host: hostname, port: Number(port) };
}

/** Create an empty database, with a connection to it. */
export async function createDatabase() {
  const url = new URL(databaseUrl!);
  const name = `finkit_test_${process.pid}_${Date.now()}_${Math.floor(Math.random() * 1e6)}`;
  // TimescaleDB may still be starting up in CI.
  const admin = postgres(databaseUrl!, { max: 1, onnotice: () => {} });
  for (let attempt = 1; ; attempt++) {
    try {
      await admin.unsafe(`CREATE DATABASE ${name}`);
      break;
    } catch (err) {
      if (attempt === 30) throw err;
      await Bun.sleep(1_000);
    }
  }
  const config: PersistenceConfig = {
    ...address(databaseUrl!),
    database: name,
    username: decodeURIComponent(url.username),
    password: decodeURIComponent(url.password),
  };
  const sql = postgres({ ...config, max: 2, onnotice: () => {} });
  return {
    config,
    sql,
    async drop() {
      await sql.end({ timeout: 1 });
      await admin.unsafe(`DROP DATABASE ${name} WITH (FORCE)`);
      await admin.end();
    },
  };
}

/** A TCP proxy that can go silent without closing connections, like a dead network link. */
export class StallableProxy {
  private readonly server = createServer((client) => this.accept(client));
  private readonly sockets = new Set<Socket>();
  /** Whether new connections are forwarded; if not they are accepted but silent. */
  private forwarding = true;

  constructor(private readonly target: { host: string; port: number }) {}

  async listen(): Promise<number> {
    await new Promise<void>((resolve) => this.server.listen(0, "127.0.0.1", resolve));
    return (this.server.address() as AddressInfo).port;
  }

  private accept(client: Socket) {
    const upstream = createConnection(this.target);
    const ends = [client, upstream];
    for (const socket of ends) {
      this.sockets.add(socket);
      socket.on("error", () => {});
      socket.on("close", () => {
        this.sockets.delete(socket);
        ends.forEach((s) => s.destroy());
      });
    }
    client.on("data", (chunk) => upstream.write(chunk));
    upstream.on("data", (chunk) => client.write(chunk));
    if (!this.forwarding) ends.forEach((s) => s.pause());
  }

  /** Stop forwarding on the current connections only: new ones work. */
  stallExisting() {
    this.sockets.forEach((s) => s.pause());
  }

  /** Stop forwarding on all connections, including new ones. */
  stall() {
    this.forwarding = false;
    this.stallExisting();
  }

  resume() {
    this.forwarding = true;
    this.sockets.forEach((s) => s.resume());
  }

  /** Refuse connections, like a stopped server. */
  async close() {
    this.sockets.forEach((s) => s.destroy());
    await new Promise<void>((resolve) => this.server.close(() => resolve()));
  }
}

/** Wait until `condition` is true, failing after `ms`. */
export async function waitFor(what: string, ms: number, condition: () => unknown) {
  const deadline = Date.now() + ms;
  while (!(await condition())) {
    if (Date.now() > deadline) throw new Error(`timed out after ${ms} ms waiting for ${what}`);
    await Bun.sleep(50);
  }
}
