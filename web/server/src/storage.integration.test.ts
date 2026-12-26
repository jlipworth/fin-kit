// The stream_log schema and queries on a real TimescaleDB. See test-services.ts
// for how to run these.
import { afterAll, afterEach, beforeAll, beforeEach, describe, expect, spyOn, test } from "bun:test";
import postgres from "postgres";
import { initPersistence, persistMessage, queryHistory, StreamLog } from "./persist";
import { appRouter } from "./trpc";
import { createDatabase, databaseUrl } from "./test-services";

const TIMEOUT_MS = 60_000;
const STREAM = "market:futures:TY";
const SAVED = { persisted: true, retryable: false };
const RETRY = { persisted: false, retryable: true };

/** The table as created before entry_id existed. */
const ORIGINAL_TABLE = `
  CREATE TABLE stream_log (
    id BIGINT GENERATED ALWAYS AS IDENTITY,
    stream TEXT NOT NULL,
    table_name TEXT NOT NULL,
    data JSONB NOT NULL,
    ts TIMESTAMPTZ NOT NULL DEFAULT NOW()
  );
  CREATE INDEX idx_stream_log_stream_ts ON stream_log (stream, ts DESC);
`;
/** The schema change made by the version at 2ee8095, which such a server runs when it starts. */
const NOT_NULL_MIGRATION = `
  DO $$
  BEGIN
    IF NOT EXISTS (
      SELECT 1 FROM pg_attribute
      WHERE attrelid = 'stream_log'::regclass AND attname = 'entry_id' AND attnotnull
    ) THEN
      ALTER TABLE stream_log ADD COLUMN IF NOT EXISTS entry_id TEXT;
      UPDATE stream_log SET entry_id = 'legacy-' || id WHERE entry_id IS NULL;
      ALTER TABLE stream_log ALTER COLUMN entry_id SET NOT NULL;
    END IF;
  END
  $$;
  CREATE UNIQUE INDEX IF NOT EXISTS idx_stream_log_entry ON stream_log (stream, entry_id, ts);
`;
const ORIGINAL_INSERT = `
  INSERT INTO stream_log (stream, table_name, data, ts)
  VALUES ('${STREAM}', 'futures_treasury', '{"price":"old"}', '2025-01-02T00:00:00Z')
`;
const NOT_NULL_INSERT = `
  INSERT INTO stream_log (stream, entry_id, table_name, data, ts)
  VALUES ('${STREAM}', '1735776000000-0', 'futures_treasury', '{"price":"1"}', '2025-01-02T00:00:00Z')
  ON CONFLICT (stream, entry_id, ts) DO NOTHING
`;
/** Turn the table into a hypertable with compression, holding a few days of old rows. */
const compress = (rows: number) => `
  CREATE EXTENSION IF NOT EXISTS timescaledb;
  SELECT create_hypertable('stream_log', 'ts', chunk_time_interval => interval '1 day', migrate_data => true);
  ALTER TABLE stream_log SET (timescaledb.compress, timescaledb.compress_orderby = 'ts DESC',
                              timescaledb.compress_segmentby = 'stream');
  INSERT INTO stream_log (stream, table_name, data, ts)
  SELECT '${STREAM}', 'futures_treasury', '{"price":"old"}',
         '2025-01-01T00:00:00Z'::timestamptz + i * interval '172800 seconds' / ${rows}
  FROM generate_series(0, ${rows} - 1) i;
  SELECT count(compress_chunk(c)) FROM show_chunks('stream_log') c;
`;

describe.skipIf(!databaseUrl)("stream_log", () => {
  let db: Awaited<ReturnType<typeof createDatabase>>;
  const logs: ReturnType<typeof spyOn>[] = [];
  beforeAll(() => {
    for (const method of ["log", "warn", "error"] as const) {
      logs.push(spyOn(console, method).mockImplementation(() => {}));
    }
  });
  afterAll(() => logs.forEach((l) => l.mockRestore()));
  beforeEach(async () => {
    db = await createDatabase();
  }, TIMEOUT_MS);
  afterEach(async () => {
    await initPersistence(undefined);
    await db.drop();
  }, TIMEOUT_MS);

  const history = (stream = STREAM) =>
    appRouter.createCaller({}).history.byStream({ stream, limit: 10 });
  const count = async () => Number((await db.sql`SELECT count(*) FROM stream_log`)[0].count);
  const notNull = async () =>
    (await db.sql`
      SELECT attnotnull FROM pg_attribute
      WHERE attrelid = 'stream_log'::regclass AND attname = 'entry_id'
    `)[0].attnotnull;

  /** Messages are saved exactly once, before and after a restart. */
  async function expectWorking() {
    const before = await count();
    const persist = (id: string, stream = STREAM) => persistMessage(stream, { price: "1.5" }, id);
    expect(await persist("1735776000000-0")).toEqual(SAVED); // falls in an old chunk
    expect(await persist("1735776000000-0")).toEqual(SAVED);
    expect(await count()).toBe(before + 1);
    await persist("1735776000000-1"); // same millisecond, different message
    await persist("1735776000000-0", "market:futures:US"); // different stream
    expect(await count()).toBe(before + 3);
    await initPersistence(db.config);
    expect(await persist("1735776000000-1")).toEqual(SAVED);
    expect(await count()).toBe(before + 3);
    expect((await history("market:futures:US"))[0].data).toEqual({ price: "1.5" });
  }

  test("new table", async () => {
    await initPersistence(db.config);
    await expectWorking();
    const types = await db.sql`SELECT DISTINCT jsonb_typeof(data) AS type FROM stream_log`;
    expect(types.map((r) => r.type)).toEqual(["object"]);
  }, TIMEOUT_MS);

  test("table without entry_id, while an older server keeps writing", async () => {
    await db.sql.unsafe(ORIGINAL_TABLE + ORIGINAL_INSERT);
    await initPersistence(db.config);
    await db.sql.unsafe(ORIGINAL_INSERT);
    await expectWorking();
  }, TIMEOUT_MS);

  test("table with entry_id NOT NULL, while such a server keeps writing and restarts", async () => {
    await db.sql.unsafe(`${ORIGINAL_TABLE}${ORIGINAL_INSERT};${NOT_NULL_MIGRATION}`);
    await initPersistence(db.config);
    expect(await notNull()).toBe(false);
    await db.sql.unsafe(ORIGINAL_INSERT); // a server older still
    await db.sql.unsafe(NOT_NULL_INSERT);
    const before = await count();
    expect(await persistMessage(STREAM, { price: "1" }, "1735776000000-0")).toEqual(SAVED);
    expect(await count()).toBe(before); // recognized across versions
    await db.sql.unsafe(NOT_NULL_MIGRATION);
    expect(await persistMessage(STREAM, { price: "1" }, "1735776000001-0")).toEqual(SAVED);
    await initPersistence(db.config);
    expect(await notNull()).toBe(false);
  }, TIMEOUT_MS);

  test("compressed hypertable without entry_id", async () => {
    await db.sql.unsafe(ORIGINAL_TABLE);
    await db.sql.unsafe(compress(300_000)); // more than TimescaleDB would decompress for an UPDATE
    await initPersistence(db.config);
    await expectWorking();
  }, TIMEOUT_MS);

  test("compressed hypertable with entry_id NOT NULL", async () => {
    await db.sql.unsafe(`${ORIGINAL_TABLE}${ORIGINAL_INSERT};${NOT_NULL_MIGRATION}`);
    await db.sql.unsafe(compress(1_000).replace(/\(stream, table_name, data, ts\)\s+SELECT/,
      "(stream, entry_id, table_name, data, ts) SELECT").replace(
      `'${STREAM}', 'futures_treasury', '{"price":"old"}',\n`,
      `'${STREAM}', 'legacy-x' || i, 'futures_treasury', '{"price":"old"}',\n`));
    await initPersistence(db.config);
    await expectWorking();
  }, TIMEOUT_MS);

  test("a table with duplicates is used without the unique index", async () => {
    await db.sql.unsafe(ORIGINAL_TABLE + "ALTER TABLE stream_log ADD COLUMN entry_id TEXT");
    const insert = NOT_NULL_INSERT.replace(/ON CONFLICT.*/, "").replace("-0'", "-9'");
    await db.sql.unsafe(`${insert};${insert}`);
    await initPersistence(db.config);
    await expectWorking();
  }, TIMEOUT_MS);

  test("a table dropped while running is recreated", async () => {
    await initPersistence(db.config);
    await db.sql`DROP TABLE stream_log`;
    expect(await persistMessage(STREAM, {}, "1-0")).toEqual(RETRY);
    expect(await persistMessage(STREAM, {}, "1-0")).toEqual(SAVED);
    await db.sql`DROP TABLE stream_log`;
    expect(await history()).toEqual([]);
    expect(await persistMessage(STREAM, {}, "1-0")).toEqual(SAVED);
  }, TIMEOUT_MS);

  test("two servers can set up the table at once", async () => {
    const open = () => new StreamLog(() => postgres({ ...db.config, max: 1, onnotice: () => {} }));
    const servers = Array.from({ length: 4 }, open);
    // Losing the race is reported as retryable, never as bad data.
    for (let i = 0; i < 3; i++) {
      await Promise.all(servers.map((s) => s.persist(STREAM, { price: "1" }, "1735776000000-0")));
    }
    expect(await Promise.all(servers.map((s) => s.persist(STREAM, {}, "1735776000000-0")))).toEqual(
      servers.map(() => SAVED),
    );
    expect(await count()).toBe(1);
  }, TIMEOUT_MS);

  test("history reads rows that older versions double-encoded", async () => {
    await initPersistence(db.config);
    await db.sql.unsafe(`
      INSERT INTO stream_log (stream, table_name, data, ts)
      VALUES ('${STREAM}', 't', to_jsonb('{"price":"110.5","timestamp":"1700000000000"}'::text), now())
    `);
    expect(await history()).toEqual([
      { stream: STREAM, data: { price: "110.5", timestamp: "1700000000000" }, timestamp: 1700000000000 },
    ]);
  }, TIMEOUT_MS);

  test("slow history queries do not hold up writes", async () => {
    await initPersistence(db.config);
    const slow = Array.from({ length: 12 }, () => queryHistory((sql) => sql`SELECT pg_sleep(1)`));
    const start = Date.now();
    expect(await persistMessage(STREAM, {}, "1-0")).toEqual(SAVED);
    expect(Date.now() - start).toBeLessThan(900);
    await Promise.all(slow);
  }, TIMEOUT_MS);

  test("invalid times are the caller's mistake", async () => {
    await initPersistence(db.config);
    const query = { stream: STREAM, from: 1e300 };
    await expect(appRouter.createCaller({}).history.byStream(query)).rejects.toMatchObject({
      code: "BAD_REQUEST",
    });
  }, TIMEOUT_MS);
});
