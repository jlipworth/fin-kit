import { afterEach, beforeEach, describe, expect, spyOn, test } from "bun:test";
import type { ServerWebSocket } from "bun";
import {
  addClient,
  fanOut,
  handleSubscribe,
  matchesPattern,
  MAX_PATTERN_LENGTH,
  MAX_PATTERNS,
  removeClient,
  type WsData,
} from "./ws";

type Client = ServerWebSocket<WsData>;

function fakeClient(patterns: unknown = [], send?: (msg: string) => void) {
  const sent: any[] = [];
  const ws = {
    data: { patterns, lastId: "0" },
    send: send ?? ((msg: string) => sent.push(JSON.parse(msg))),
  } as unknown as Client;
  return { ws, sent };
}

describe("matchesPattern glob semantics", () => {
  test("treats regex metacharacters literally", () => {
    expect(matchesPattern("a.b", "a.b")).toBe(true);
    expect(matchesPattern("axb", "a.b*")).toBe(false);
    expect(matchesPattern("a(b)[c]+d", "a(b)*+d")).toBe(true);
  });

  test("wildcard matches the empty string and newlines", () => {
    expect(matchesPattern("market:", "market:*")).toBe(true);
    expect(matchesPattern("a\nb", "a*b")).toBe(true);
    expect(matchesPattern("", "*")).toBe(true);
    expect(matchesPattern("ab", "a**b")).toBe(true);
  });

  test("prefix and suffix may not overlap", () => {
    expect(matchesPattern("aba", "ab*ba")).toBe(false);
    expect(matchesPattern("abba", "ab*ba")).toBe(true);
    expect(matchesPattern("abc", "a*bc*c")).toBe(false);
  });

  test("segments match in order, skipping false starts", () => {
    expect(matchesPattern("aXbYaZc", "a*Y*c")).toBe(true);
    expect(matchesPattern("aZbYc", "a*Y*Z*c")).toBe(false);
    expect(matchesPattern("abcabd", "*abd")).toBe(true);
  });

  test("agrees with a reference matcher on all short inputs", () => {
    const words = (alphabet: string, max: number): string[] => {
      let level = [""];
      const all = [""];
      for (let i = 0; i < max; i++) {
        level = level.flatMap((w) => [...alphabet].map((c) => w + c));
        all.push(...level);
      }
      return all;
    };
    const reference = (s: string, p: string): boolean =>
      p === ""
        ? s === ""
        : p[0] === "*"
          ? reference(s, p.slice(1)) || (s !== "" && reference(s.slice(1), p))
          : s[0] === p[0] && reference(s.slice(1), p.slice(1));
    const mismatches: string[] = [];
    for (const p of words("ab*", 5)) {
      for (const s of words("ab", 5)) {
        if (matchesPattern(s, p) !== reference(s, p)) mismatches.push(`${s} ~ ${p}`);
      }
    }
    expect(mismatches).toEqual([]);
  });

  test("does not backtrack on adversarial patterns", () => {
    const pattern = "a*".repeat(MAX_PATTERN_LENGTH / 2 - 1) + "b";
    const start = performance.now();
    expect(matchesPattern("a".repeat(5_000), pattern)).toBe(false);
    expect(performance.now() - start).toBeLessThan(100);
  });
});

describe("handleSubscribe", () => {
  const subscribe = (payload: unknown, initial: string[] = []) => {
    const { ws } = fakeClient(initial);
    handleSubscribe(ws, typeof payload === "string" ? payload : JSON.stringify(payload));
    return ws.data.patterns;
  };

  test("accepts and deduplicates string patterns", () => {
    expect(subscribe({ subscribe: ["market:*", "calc:*", "market:*"] })).toEqual([
      "market:*",
      "calc:*",
    ]);
  });

  test("drops entries that are not usable strings", () => {
    expect(subscribe({ subscribe: [123] })).toEqual([]);
    expect(subscribe({ subscribe: [null, {}, ["x"], true, "", "ok"] })).toEqual(["ok"]);
  });

  test("bounds pattern length and count", () => {
    const longest = "a".repeat(MAX_PATTERN_LENGTH);
    expect(subscribe({ subscribe: [longest, `${longest}a`] })).toEqual([longest]);
    const many = Array.from({ length: MAX_PATTERNS + 10 }, (_, i) => `s${i}`);
    expect(subscribe({ subscribe: many })).toEqual(many.slice(0, MAX_PATTERNS));
  });

  test("ignores messages without a subscribe array", () => {
    for (const payload of ["not json", "null", "5", '{"subscribe":"*"}', "{}"]) {
      expect(subscribe(payload, ["keep"])).toEqual(["keep"]);
    }
  });

  test("an empty list unsubscribes", () => {
    expect(subscribe({ subscribe: [] }, ["old"])).toEqual([]);
  });
});

describe("fanOut", () => {
  const added: Client[] = [];
  const connect = (...args: Parameters<typeof fakeClient>) => {
    const client = fakeClient(...args);
    addClient(client.ws);
    added.push(client.ws);
    return client;
  };
  let errorLog: ReturnType<typeof spyOn>;

  beforeEach(() => {
    errorLog = spyOn(console, "error").mockImplementation(() => {});
  });
  afterEach(() => {
    added.splice(0).forEach(removeClient);
    errorLog.mockRestore();
  });

  test("sends only to clients with a matching pattern", () => {
    const market = connect(["market:*"]);
    const calc = connect(["calc:*"]);
    const none = connect([]);
    fanOut("market:futures:TY", { price: "110.5", timestamp: "1700000000000" });
    expect(market.sent).toEqual([
      { stream: "market:futures:TY", data: { price: "110.5" }, timestamp: 1700000000000 },
    ]);
    expect(calc.sent).toEqual([]);
    expect(none.sent).toEqual([]);
  });

  test("one failing client does not affect the others", () => {
    connect(["*"], () => {
      throw new Error("socket closed");
    });
    connect([123]); // corrupt state: would throw inside matchesPattern
    connect(undefined);
    const healthy = connect(["*"]);
    expect(() => fanOut("s", { timestamp: "1" })).not.toThrow();
    expect(healthy.sent).toHaveLength(1);
  });

  test("replaces unusable timestamps with the current time", () => {
    const { ws: _, sent } = connect(["*"]);
    const before = Date.now();
    for (const timestamp of ["garbage", "NaN", "Infinity", "", "0", "-5"]) {
      fanOut("s", { timestamp });
    }
    fanOut("s", {});
    expect(sent).toHaveLength(7);
    for (const msg of sent) {
      expect(msg.timestamp).toBeGreaterThanOrEqual(before);
      expect(msg.timestamp).toBeLessThanOrEqual(Date.now());
    }
  });
});
