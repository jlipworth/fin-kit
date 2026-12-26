// The whole server as a process: Redis → live WebSocket, and Redis →
// persistence → history.byStream. See test-services.ts for how to run these.
import { afterEach, beforeEach, describe, expect, test } from "bun:test";
import Redis from "ioredis";
import {
  address, createDatabase, databaseUrl, redisUrl, StallableProxy, waitFor,
} from "./test-services";

const SERVER = process.env.FINKIT_TEST_SERVER ?? `${import.meta.dir}/index.ts`;
const TIMEOUT_MS = 60_000;
/** Longer than a poll of Redis takes, shorter than any database timeout. */
const LIVE_MS = 4_000;

describe.skipIf(!redisUrl || !databaseUrl)("server", () => {
  let redis: Redis;
  let db: Awaited<ReturnType<typeof createDatabase>>;
  let redisProxy: StallableProxy;
  let dbProxy: StallableProxy;
  let dbProxyPort: number;
  let env: Record<string, string>;
  let stream: string;
  const cleanup: (() => unknown)[] = [];

  beforeEach(async () => {
    redis = new Redis(redisUrl!);
    db = await createDatabase();
    redisProxy = new StallableProxy(address(redisUrl!));
    dbProxy = new StallableProxy(address(databaseUrl!));
    dbProxyPort = await dbProxy.listen();
    stream = `market:futures:TEST${Date.now()}`;
    env = {
      PATH: process.env.PATH!,
      WEB_PORT: "0",
      REDIS_HOST: "127.0.0.1",
      REDIS_PORT: String(await redisProxy.listen()),
      TSDB_HOST: "127.0.0.1",
      TSDB_PORT: String(dbProxyPort),
      TSDB_DATABASE: db.config.database,
      TSDB_USER: db.config.username,
      TSDB_PASSWORD: db.config.password,
    };
  }, TIMEOUT_MS);

  afterEach(async () => {
    for (const undo of cleanup.splice(0).reverse()) await undo();
    await redis.del(stream);
    redis.disconnect();
    await redisProxy.close();
    await dbProxy.close();
    await db.drop();
  }, TIMEOUT_MS);

  async function startServer(overrides: Record<string, string> = {}) {
    const child = Bun.spawn(["bun", SERVER], {
      env: { ...env, ...overrides },
      stdout: "pipe",
      stderr: "pipe",
    });
    const server = {
      log: "",
      url: "",
      /** Values received over the WebSocket, in order. */
      live: [] as string[],
      async kill() {
        child.kill("SIGKILL");
        await child.exited;
      },
      exited: child.exited,
      terminate: () => child.kill("SIGTERM"),
      async history(input: object = {}) {
        const query = encodeURIComponent(JSON.stringify({ stream, ...input }));
        const res = await fetch(`${server.url}/api/trpc/history.byStream?input=${query}`, {
          // fetch() silently retries if the server closes a reused connection
          headers: { Connection: "close" },
        });
        return { status: res.status, body: (await res.json()) as any };
      },
    };
    cleanup.push(() => server.kill());
    for (const output of [child.stdout, child.stderr]) {
      (async () => {
        for await (const chunk of output) server.log += new TextDecoder().decode(chunk);
      })();
    }
    await waitFor("the server to start", 15_000, () => {
      server.url = server.log.match(/listening on (http:\/\/[^\s/]+)/)?.[1] ?? "";
      return server.url;
    });
    const ws = new WebSocket(`${server.url.replace("http", "ws")}/ws`);
    ws.onmessage = (event) => server.live.push(JSON.parse(event.data).data.price);
    await new Promise((resolve, reject) => {
      ws.onopen = resolve;
      ws.onerror = reject;
    });
    ws.send(JSON.stringify({ subscribe: [stream] }));
    return server;
  }

  const publish = (price: string) => redis.xadd(stream, "*", "price", price, "timestamp", "1700000000000");
  const saved = async () => {
    const rows = await db.sql`
      SELECT data->>'price' AS price FROM stream_log WHERE stream = ${stream} ORDER BY id
    `.catch((err) => {
      if (err.code === "42P01") return []; // not created yet
      throw err;
    });
    return rows.map((r) => r.price);
  };
  const pending = async () => ((await redis.xpending(stream, "dashboard")) as [number])[0];

  test("a message reaches live clients, the database and history", async () => {
    const server = await startServer();
    await publish("110.5");
    await waitFor("live delivery", 10_000, () => server.live.length > 0);
    await waitFor("persistence", 10_000, async () => (await saved()).length > 0);
    expect(server.live).toEqual(["110.5"]);
    const [row] = await db.sql`SELECT jsonb_typeof(data) AS type, data->>'price' AS price FROM stream_log`;
    expect(row).toMatchObject({ type: "object", price: "110.5" });
    expect(await server.history()).toEqual({
      status: 200,
      body: {
        result: {
          data: [{
            stream,
            data: { price: "110.5", timestamp: "1700000000000" },
            timestamp: 1700000000000,
          }],
        },
      },
    });
    await waitFor("the ACK", 5_000, async () => (await pending()) === 0);
  }, TIMEOUT_MS);

  /** Publish while persistence is stuck, then check that nothing was lost or repeated. */
  async function surviveStuckDatabase(stick: () => unknown, unstick: () => unknown) {
    const server = await startServer();
    await publish("0");
    await waitFor("persistence", 10_000, async () => (await saved()).length === 1);
    await stick();
    const prices = ["0"];
    for (let i = 1; i <= 5; i++) {
      prices.push(`${i}`);
      await publish(`${i}`);
      await waitFor(`live delivery of message ${i}`, LIVE_MS, () => server.live.length === i + 1);
      await Bun.sleep(500);
    }
    expect(await pending()).toBe(5);
    await Bun.sleep(8_000); // long enough for the server to give up and retry
    await unstick();
    await waitFor("persistence", 30_000, async () => (await saved()).length >= prices.length);
    await waitFor("the ACKs", 5_000, async () => (await pending()) === 0);
    expect(await saved()).toEqual(prices);
    expect(server.live).toEqual(prices);
  }

  test("live delivery continues while the database hangs", async () => {
    await surviveStuckDatabase(() => dbProxy.stall(), () => dbProxy.resume());
  }, TIMEOUT_MS);

  test("live delivery continues while the table is locked", async () => {
    const lock = await db.sql.reserve();
    await surviveStuckDatabase(
      async () => {
        await lock`BEGIN`;
        await lock`LOCK TABLE stream_log IN ACCESS EXCLUSIVE MODE`;
      },
      async () => {
        // saved() needs the table too, so release the lock before it is called.
        await lock`COMMIT`;
        lock.release();
      },
    );
  }, TIMEOUT_MS);

  test("starts and delivers while the database hangs", async () => {
    dbProxy.stall();
    const server = await startServer();
    await publish("1");
    await waitFor("live delivery", 10_000, () => server.live.length === 1);
    const { status, body } = await server.history();
    expect(status).toBe(503);
    expect(body.error.message).toBe("TimescaleDB unavailable");
  }, TIMEOUT_MS);

  test("history reports an outage after startup without details", async () => {
    const server = await startServer();
    expect((await server.history()).status).toBe(200);
    await dbProxy.close();
    const { status, body } = await server.history();
    expect(status).toBe(503);
    expect(body.error).toEqual({
      message: "TimescaleDB unavailable",
      code: expect.any(Number),
      data: { code: "SERVICE_UNAVAILABLE", httpStatus: 503, path: "history.byStream" },
    });
    expect((await server.history({ limit: 1.5 })).status).toBe(400);
    dbProxy = new StallableProxy(address(databaseUrl!)); // closed again by afterEach
    await dbProxy.listen();
  }, TIMEOUT_MS);

  test("history answers when an established connection goes silent", async () => {
    const server = await startServer();
    expect((await server.history()).status).toBe(200);
    dbProxy.stall();
    expect((await server.history()).status).toBe(503);
  }, TIMEOUT_MS);

  test("messages unsaved at a shutdown or crash are saved by the next run", async () => {
    const first = await startServer();
    await publish("0");
    await waitFor("persistence", 10_000, async () => (await saved()).length === 1);
    dbProxy.stall();
    for (const price of ["1", "2"]) await publish(price);
    await waitFor("live delivery", LIVE_MS, () => first.live.length === 3);
    const start = Date.now();
    first.terminate();
    await first.exited;
    expect(Date.now() - start).toBeLessThan(1_000); // does not wait for the database
    await publish("3");

    dbProxy.resume();
    await startServer();
    await waitFor("persistence", 20_000, async () => (await saved()).length >= 4);
    await waitFor("the ACKs", 5_000, async () => (await pending()) === 0);
    expect(await saved()).toEqual(["0", "1", "2", "3"]);
  }, TIMEOUT_MS);

  test("reports messages trimmed from Redis before they could be saved", async () => {
    const server = await startServer();
    await publish("0");
    await waitFor("persistence", 10_000, async () => (await saved()).length === 1);
    dbProxy.stall();
    await publish("1"); // the server gets stuck writing this one
    await waitFor("live delivery", LIVE_MS, () => server.live.length === 2);
    await Bun.sleep(200);
    for (const price of ["2", "3"]) await publish(price);
    await waitFor("live delivery", LIVE_MS, () => server.live.length === 4);
    await redis.xtrim(stream, "MAXLEN", 1);
    dbProxy.resume();
    await waitFor("the ACKs", 30_000, async () => (await pending()) === 0);
    expect(await saved()).toEqual(["0", "1", "3"]);
    expect(server.log).toContain(`1 unsaved messages of ${stream} were trimmed`);
  }, TIMEOUT_MS);

  test("replaces a Redis link that has gone silent", async () => {
    const server = await startServer();
    await publish("0");
    await waitFor("live delivery", 10_000, () => server.live.length === 1);
    redisProxy.stallExisting();
    for (const price of ["1", "2"]) await publish(price);
    await waitFor("live delivery", 15_000, () => server.live.length === 3);
    expect(server.live).toEqual(["0", "1", "2"]);
    expect(server.log).toContain("[redis] connection error");
    await waitFor("persistence", 15_000, async () => (await saved()).length === 3);
  }, TIMEOUT_MS);

  test("without a database, messages are delivered and settled", async () => {
    const server = await startServer({ TSDB_HOST: "" });
    await publish("1");
    await waitFor("live delivery", 10_000, () => server.live.length === 1);
    await waitFor("the ACK", 5_000, async () => (await pending()) === 0);
    expect((await server.history()).status).toBe(412);
  }, TIMEOUT_MS);
});
