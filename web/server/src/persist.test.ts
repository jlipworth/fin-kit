import { afterEach, beforeEach, describe, expect, spyOn, test } from "bun:test";
import { Database, initPersistence, persistMessage, resolveTable, StreamLog } from "./persist";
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

  const pgError = (code: string) => Object.assign(new Error(`secret detail ${code}`), { code });
  const SAVED = { persisted: true, retryable: false };
  const DROPPED = { persisted: false, retryable: false };
  const RETRY = { persisted: false, retryable: true };

  /** A fake database. SQL semantics are covered by storage.integration.test.ts. */
  function setup() {
    const state = {
      /** Error for each statement, or null to run it. */
      fail: (_statement: string): unknown => null,
      /** The database stops answering. */
      hung: false,
      statements: [] as string[],
      rows: [] as unknown[][],
      /** Options of each pool opened, and those ended. */
      opened: [] as any[],
      ended: 0,
      count(text: string) {
        return this.statements.filter((s) => s.includes(text)).length;
      },
    };
    const connect = (options?: any) => {
      state.opened.push(options);
      const run = async (strings: TemplateStringsArray, values: unknown[]) => {
        const statement = strings.join("?").replace(/\s+/g, " ").trim();
        state.statements.push(statement);
        if (state.hung) await new Promise(() => {});
        const error = state.fail(statement);
        if (error) throw error;
        if (statement.startsWith("INSERT")) state.rows.push(values);
        return [];
      };
      // Like the real library, run a query only when awaited, not when it is
      // embedded in another as a fragment.
      const sql = (strings: TemplateStringsArray, ...values: unknown[]) => ({
        then: (resolve: any, reject: any) => run(strings, values).then(resolve, reject),
      });
      return Object.assign(sql, {
        json: (value: unknown) => ({ json: value }),
        end: async () => void state.ended++,
      }) as any;
    };
    return { state, connect, log: new StreamLog(connect) };
  }

  test("inserts with the time Redis received the message", async () => {
    const { state, log } = setup();
    expect(await log.persist("market:futures:TY", { price: "1" }, "1700000000000-3")).toEqual(SAVED);
    expect(state.rows).toEqual([
      [
        "market:futures:TY",
        "1700000000000-3",
        "futures_treasury",
        { json: { price: "1" } },
        new Date(1700000000000),
      ],
    ]);
  });

  test("concurrent callers share one schema setup", async () => {
    const { state, log } = setup();
    await Promise.all([log.ensureReady(), log.ensureReady(), log.ensureReady()]);
    await log.ensureReady(); // already done
    expect(state.count("CREATE TABLE")).toBe(1);
  });

  test("settles unmapped streams without touching the database", async () => {
    const { state, log } = setup();
    expect(await log.persist("heartbeat:x", {}, "1-0")).toEqual(DROPPED);
    expect(state.statements).toEqual([]);
  });

  test("reports outages as retryable, then recovers", async () => {
    const { state, log } = setup();
    const persist = () => log.persist("market:futures:TY", {}, "1-0");
    state.fail = () => pgError("ECONNREFUSED");
    expect(await persist()).toEqual(RETRY);
    state.fail = () => null;
    expect(await persist()).toEqual(SAVED); // creates the schema late
  });

  test("does not retry data the database rejects", async () => {
    const { state, log } = setup();
    state.fail = (s) => (s.startsWith("INSERT") ? pgError("22P05") : null);
    expect(await log.persist("market:futures:TY", {}, "1-0")).toEqual(DROPPED);
  });

  test("does not retry an id that is not a valid time", async () => {
    const { log, state } = setup();
    // In nanoseconds, by a publisher that sets ids itself: beyond the range of Date
    const id = "1790000000000000000-0";
    expect(await log.persist("market:futures:TY", {}, id)).toEqual(DROPPED);
    expect(state.count("INSERT")).toBe(0);
  });

  test("does not blame the message for a failed schema setup", async () => {
    const { state, log } = setup();
    // Two servers creating the table at once can hit a unique violation.
    state.fail = (s) => (s.startsWith("CREATE TABLE") ? pgError("23505") : null);
    expect(await log.persist("market:futures:TY", {}, "1-0")).toEqual(RETRY);
  });

  test("repairs a schema that disappears while running", async () => {
    const { state, log } = setup();
    const persist = () => log.persist("market:futures:TY", {}, "1-0");
    await persist();
    expect(state.count("CREATE TABLE")).toBe(1);
    state.fail = (s) => (s.startsWith("INSERT") ? pgError("42P01") : null);
    expect(await persist()).toEqual(RETRY);
    state.fail = () => null;
    expect(await persist()).toEqual(SAVED);
    expect(state.count("CREATE TABLE")).toBe(2);
  });

  test("abandons a database that stops answering, and reconnects", async () => {
    const { state, connect } = setup();
    const db = new Database(() => connect(), 20);
    state.hung = true;
    await expect(db.run((sql) => sql`SELECT 1`)).rejects.toThrow("no answer from the database");
    expect(state.ended).toBe(1);
    state.hung = false;
    await db.run((sql) => sql`SELECT 1`);
    expect(state.opened).toHaveLength(2);
  });

  test("concurrent timeouts replace the pool once", async () => {
    const { state, connect } = setup();
    const db = new Database(() => connect(), 20);
    state.hung = true;
    const query = () => db.run((sql) => sql`SELECT 1`).catch(() => {});
    await Promise.all([query(), query(), query()]);
    expect(state.ended).toBe(1);
    state.hung = false;
    await query();
    expect(state.opened).toHaveLength(2);
  });

  const config = { host: "db", port: 5432, database: "d", username: "u", password: "" };
  const history = (input = {}) =>
    appRouter.createCaller({}).history.byStream({ stream: "market:futures:TY", ...input });

  test("is disabled without configuration", async () => {
    expect(await persistMessage("market:futures:TY", {}, "1-0")).toEqual(DROPPED);
    await expect(history()).rejects.toMatchObject({ code: "PRECONDITION_FAILED" });
  });

  test("history has its own pool, and every pool limits statement time", async () => {
    const { state, connect } = setup();
    await initPersistence(config, connect as any);
    const before = state.opened.length;
    await history();
    expect(state.opened).toHaveLength(before + 1);
    for (const options of state.opened) {
      expect(options.connection.statement_timeout).toBeGreaterThan(0);
    }
  });

  test("history recovers after an outage at startup without a live message", async () => {
    const { state, connect } = setup();
    state.fail = () => pgError("ECONNREFUSED");
    await initPersistence(config, connect as any);
    await expect(history()).rejects.toMatchObject({ code: "SERVICE_UNAVAILABLE" });
    state.fail = () => null;
    expect(await history()).toEqual([]);
  });

  test("history reports an outage after startup without leaking details", async () => {
    const { state, connect } = setup();
    await initPersistence(config, connect as any);
    expect(await history()).toEqual([]);
    state.fail = () => pgError("ECONNREFUSED");
    const err = await history().catch((e) => e);
    expect(err).toMatchObject({ code: "SERVICE_UNAVAILABLE", message: "TimescaleDB unavailable" });
    expect(String(err.cause)).not.toContain("secret");
  });

  test("history repairs a missing schema", async () => {
    const { state, connect } = setup();
    await initPersistence(config, connect as any);
    const created = state.count("CREATE TABLE");
    state.fail = (s) =>
      s.includes("ORDER BY ts DESC LIMIT") && state.count("CREATE TABLE") === created
        ? pgError("42P01")
        : null;
    expect(await history()).toEqual([]);
    expect(state.count("CREATE TABLE")).toBe(created + 1);
  });

  test("history rejects invalid input as the caller's mistake", async () => {
    const { state, connect } = setup();
    await initPersistence(config, connect as any);
    for (const limit of [1.5, 0, 10_001]) {
      await expect(history({ limit })).rejects.toMatchObject({ code: "BAD_REQUEST" });
    }
    state.fail = () => pgError("22008"); // e.g. a time out of range
    await expect(history({ from: 1e300 })).rejects.toMatchObject({
      code: "BAD_REQUEST",
      message: "Invalid history query",
    });
  });
});
