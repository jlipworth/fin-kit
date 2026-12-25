import { afterEach, beforeEach, describe, expect, spyOn, test } from "bun:test";
import { getSql, persistMessage, resolveTable, RETRY_COOLDOWN_MS, StreamLog } from "./persist";
import { normalizeHistoryData, streamPatternToSqlLike } from "./trpc";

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

describe("StreamLog", () => {
  const logs: ReturnType<typeof spyOn>[] = [];
  beforeEach(() => {
    logs.push(spyOn(console, "error").mockImplementation(() => {}));
    logs.push(spyOn(console, "log").mockImplementation(() => {}));
  });
  afterEach(() => {
    logs.splice(0).forEach((l) => l.mockRestore());
  });

  function setup() {
    const state = { clock: 0, error: null as unknown, inserts: [] as unknown[][], attempts: 0 };
    const sql = async (strings: TemplateStringsArray, ...values: unknown[]) => {
      state.attempts++;
      if (state.error) throw state.error;
      if (strings[0].includes("INSERT")) state.inserts.push(values);
    };
    return { state, log: new StreamLog(sql as any, () => state.clock) };
  }
  const pgError = (code: string) => Object.assign(new Error(code), { code });

  test("inserts with the time Redis received the message", async () => {
    const { state, log } = setup();
    const result = await log.persist("market:futures:TY", { price: "1" }, "1700000000000-3");
    expect(result).toEqual({ persisted: true, retryable: false });
    expect(state.inserts).toEqual([
      ["market:futures:TY", "futures_treasury", '{"price":"1"}', new Date(1700000000000)],
    ]);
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
    expect(log.isReady).toBe(false);
    const attempts = state.attempts;

    state.error = null;
    expect(await persist()).toEqual({ persisted: false, retryable: true });
    expect(state.attempts).toBe(attempts); // still cooling down

    state.clock += RETRY_COOLDOWN_MS;
    expect((await persist()).persisted).toBe(true); // creates the schema late
    expect(log.isReady).toBe(true);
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
    expect(getSql()).toBeNull();
  });
});
