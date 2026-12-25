import { afterEach, beforeEach, describe, expect, spyOn, test } from "bun:test";
import {
  ensureSql,
  initPersistence,
  persistMessage,
  resolveTable,
  RETRY_COOLDOWN_MS,
  StreamLog,
} from "./persist";
import { appRouter, normalizeHistoryData, streamPatternToSqlLike } from "./trpc";

describe("resolveTable", () => {
  test("maps implied-rate calc streams for catch-all persistence", () => {
    expect(resolveTable("calc:implied_rate:TY")).toBe("calculated_implied_rates");
  });
});

describe("normalizeHistoryData", () => {
  test("parses JSON strings returned from postgres", () => {
    expect(normalizeHistoryData('{"price":"111.25","timestamp":"123"}')).toEqual({
      price: "111.25",
      timestamp: "123",
    });
  });

  test("passes through object data", () => {
    expect(normalizeHistoryData({ status: "ok" })).toEqual({ status: "ok" });
  });
});

describe("streamPatternToSqlLike", () => {
  test("converts all glob wildcards to SQL wildcards", () => {
    expect(streamPatternToSqlLike("market:*:*")).toBe("market:%:%");
  });

  test("leaves exact stream names unchanged", () => {
    expect(streamPatternToSqlLike("market:futures:TY")).toBe("market:futures:TY");
  });

  test("escapes LIKE metacharacters so underscores match literally", () => {
    expect(streamPatternToSqlLike("calc:implied_rate:TY")).toBe("calc:implied\\_rate:TY");
    expect(streamPatternToSqlLike("odd%name")).toBe("odd\\%name");
  });

  test("escapes metacharacters while translating wildcards", () => {
    expect(streamPatternToSqlLike("calc:implied_rate:*")).toBe("calc:implied\\_rate:%");
  });
});

describe("persistence", () => {
  const logs: ReturnType<typeof spyOn>[] = [];
  beforeEach(() => {
    logs.push(spyOn(console, "error").mockImplementation(() => {}));
    logs.push(spyOn(console, "log").mockImplementation(() => {}));
  });
  afterEach(() => {
    logs.splice(0).forEach((l) => l.mockRestore());
    return initPersistence(undefined);
  });

  /** A fake database that enforces the (stream, entry_id, ts) unique index. */
  function setup() {
    const state = {
      clock: 0,
      error: null as unknown,
      statements: [] as string[],
      rows: new Map<string, unknown[]>(),
      /** The next insert commits, but its reply never arrives. */
      loseNextReply: false,
      get attempts() {
        return this.statements.length;
      },
    };
    const sql = async (strings: TemplateStringsArray, ...values: unknown[]) => {
      const statement = strings.join("?").replace(/\s+/g, " ").trim();
      state.statements.push(statement);
      if (state.error) throw state.error;
      if (!statement.startsWith("INSERT")) return [];
      const [stream, entryId, , , ts] = values;
      const key = JSON.stringify([stream, entryId, ts]);
      if (!state.rows.has(key)) state.rows.set(key, values);
      else if (!statement.includes("ON CONFLICT (stream, entry_id, ts) DO NOTHING")) {
        throw pgError("23505");
      }
      if (state.loseNextReply) {
        state.loseNextReply = false;
        throw pgError("CONNECTION_CLOSED");
      }
      return [];
    };
    return { state, sql: sql as any, log: new StreamLog(sql as any, () => state.clock) };
  }
  const pgError = (code: string) => Object.assign(new Error(code), { code });

  test("inserts with the time Redis received the message", async () => {
    const { state, log } = setup();
    const result = await log.persist("market:futures:TY", { price: "1" }, "1700000000000-3");
    expect(result).toEqual({ persisted: true, retryable: false });
    expect([...state.rows.values()]).toEqual([
      [
        "market:futures:TY",
        "1700000000000-3",
        "futures_treasury",
        '{"price":"1"}',
        new Date(1700000000000),
      ],
    ]);
  });

  test("writes a redelivered message only once", async () => {
    const { state, log } = setup();
    const persist = (id: string) => log.persist("market:futures:TY", { price: "1" }, id);
    state.loseNextReply = true;
    expect(await persist("1-0")).toEqual({ persisted: false, retryable: true });
    state.clock += RETRY_COOLDOWN_MS;
    expect(await persist("1-0")).toEqual({ persisted: true, retryable: false }); // retry
    expect(await persist("1-0")).toEqual({ persisted: true, retryable: false }); // group reset
    expect(state.rows.size).toBe(1);

    await persist("1-1"); // same millisecond, different message
    await log.persist("market:futures:US", { price: "1" }, "1-0"); // different stream
    expect(state.rows.size).toBe(3);
  });

  test("adds entry_id to an existing table before indexing it", async () => {
    const { state, log } = setup();
    await log.ensureReady();
    const position = (text: string) => state.statements.findIndex((s) => s.includes(text));
    expect(position("CREATE TABLE IF NOT EXISTS stream_log")).toBe(0);
    expect(position("ADD COLUMN IF NOT EXISTS entry_id")).toBe(1);
    expect(position("CREATE UNIQUE INDEX")).toBeGreaterThan(1);
  });

  test("concurrent callers share one schema setup", async () => {
    const { state, log } = setup();
    await log.ensureReady();
    const { state: shared, log: other } = setup();
    await Promise.all([other.ensureReady(), other.ensureReady(), other.ensureReady()]);
    expect(shared.attempts).toBe(state.attempts);

    await other.ensureReady(); // already done
    expect(shared.attempts).toBe(state.attempts);
  });

  test("settles unmapped streams without touching the database", async () => {
    const { state, log } = setup();
    expect(await log.persist("heartbeat:x", {}, "1-0")).toEqual({
      persisted: false,
      retryable: false,
    });
    expect(state.attempts).toBe(0);
  });

  test("reports outages as retryable, backs off, then recovers", async () => {
    const { state, log } = setup();
    const persist = () => log.persist("market:futures:TY", {}, "1-0");
    state.error = pgError("ECONNREFUSED");
    expect(await persist()).toEqual({ persisted: false, retryable: true });
    const attempts = state.attempts;

    state.error = null;
    expect(await persist()).toEqual({ persisted: false, retryable: true });
    expect(state.attempts).toBe(attempts); // still cooling down

    state.clock += RETRY_COOLDOWN_MS;
    expect((await persist()).persisted).toBe(true); // creates the schema late
    expect(state.rows.size).toBe(1);
  });

  test("does not retry data the database rejects", async () => {
    const { state, log } = setup();
    await log.ensureReady();
    state.error = pgError("22P05"); // untranslatable character
    expect(await log.persist("market:futures:TY", {}, "1-0")).toEqual({
      persisted: false,
      retryable: false,
    });
    state.error = null; // and it does not trigger the cooldown
    expect((await log.persist("market:futures:TY", {}, "2-0")).persisted).toBe(true);
  });

  test("is disabled without configuration", async () => {
    expect(await persistMessage("market:futures:TY", {}, "1-0")).toEqual({
      persisted: false,
      retryable: false,
    });
    expect(await ensureSql()).toBeNull();
    await expect(history()).rejects.toMatchObject({ code: "PRECONDITION_FAILED" });
  });

  const history = () =>
    appRouter.createCaller({}).history.byStream({ stream: "market:futures:TY" });

  test("history recovers after an outage at startup without a live message", async () => {
    const { state, sql } = setup();
    const config = { host: "db", port: 5432, database: "d", username: "u", password: "" };
    state.error = pgError("ECONNREFUSED");
    await initPersistence(config, (() => sql) as any);
    await expect(ensureSql()).rejects.toThrow("ECONNREFUSED");
    await expect(history()).rejects.toMatchObject({ code: "SERVICE_UNAVAILABLE" });

    state.error = null;
    expect(await history()).toEqual([]);
    expect(await ensureSql()).toBe(sql);
  });
});
