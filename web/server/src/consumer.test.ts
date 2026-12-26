import { afterEach, beforeEach, describe, expect, spyOn, test } from "bun:test";
import {
  compareIds,
  StreamConsumer,
  type PersistResult,
  type StreamClient,
} from "./consumer";

const SAVED: PersistResult = { persisted: true, retryable: false };
const RETRY: PersistResult = { persisted: false, retryable: true };

/** In-memory model of the Redis consumer-group commands the consumer uses. */
class FakeRedis implements StreamClient {
  streams = new Map<string, [string, string[]][]>();
  /** Keys that do not hold a stream. */
  otherKeys = new Set<string>();
  groups = new Map<string, { delivered: number; pending: Set<string> }>();
  acked: string[] = [];
  failNext: Partial<Record<"scan" | "xreadgroup" | "xack", Error>> = {};
  /** Records are marked delivered but the reply never arrives. */
  loseNextReply = false;
  /** Called after a read has been processed, before its reply is returned. */
  beforeReply: (() => void) | null = null;
  private seq = 0;

  add(stream: string, value: string): string {
    const id = `${1000 + this.seq++}-0`;
    this.streams.set(stream, [...(this.streams.get(stream) ?? []), [id, ["v", value]]]);
    return id;
  }

  private maybeFail(command: "scan" | "xreadgroup" | "xack") {
    const err = this.failNext[command];
    delete this.failNext[command];
    if (err) throw err;
  }

  async scan(...args: any[]): Promise<[string, string[]]> {
    this.maybeFail("scan");
    const glob: string = args[args.indexOf("MATCH") + 1];
    const type = args.includes("TYPE") ? args[args.indexOf("TYPE") + 1] : null;
    const keys = [...this.streams.keys(), ...(type === "stream" ? [] : this.otherKeys)];
    return ["0", keys.filter((k) => k.startsWith(glob.slice(0, -1)))];
  }

  async xgroup(_create: string, stream: string, _group: string, _id: string, option?: string) {
    if (this.otherKeys.has(stream)) throw new Error("WRONGTYPE Operation against a key");
    if (!this.streams.has(stream)) {
      if (option !== "MKSTREAM") {
        throw new Error("ERR The XGROUP subcommand requires the key to exist.");
      }
      this.streams.set(stream, []);
    }
    if (this.groups.has(stream)) throw new Error("BUSYGROUP Consumer Group name already exists");
    this.groups.set(stream, { delivered: 0, pending: new Set() });
    return "OK";
  }

  async xreadgroup(...args: any[]) {
    this.maybeFail("xreadgroup");
    const count = args[args.indexOf("COUNT") + 1];
    const rest = args.slice(args.indexOf("STREAMS") + 1);
    const streams = rest.slice(0, rest.length / 2);
    const ids = rest.slice(rest.length / 2);
    if (streams.some((s: string) => this.otherKeys.has(s))) {
      throw new Error("WRONGTYPE Operation against a key holding the wrong kind of value");
    }
    const missing = streams.find((s: string) => !this.groups.has(s));
    if (missing) throw new Error(`NOGROUP No such key '${missing}' or consumer group`);

    const reply = streams.map((stream: string, i: number) => {
      const entries = this.streams.get(stream) ?? [];
      const group = this.groups.get(stream)!;
      if (ids[i] === ">") {
        const fresh = entries.slice(group.delivered, group.delivered + count);
        group.delivered += fresh.length;
        fresh.forEach(([id]) => group.pending.add(id));
        return [stream, fresh];
      }
      const fields = new Map(entries);
      const page = [...group.pending]
        .filter((id) => compareIds(id, ids[i] === "0" ? "0-0" : ids[i]) > 0)
        .sort(compareIds)
        .slice(0, count);
      return [stream, page.map((id) => [id, fields.get(id) ?? null])];
    });
    if (this.loseNextReply) {
      this.loseNextReply = false;
      throw new Error("Connection is closed.");
    }
    this.beforeReply?.();
    return ids[0] === ">" && reply.every(([, e]: any) => e.length === 0) ? null : reply;
  }

  async xack(stream: string, _group: string, ...ids: string[]) {
    this.maybeFail("xack");
    ids.forEach((id) => this.groups.get(stream)?.pending.delete(id));
    this.acked.push(...ids);
    return ids.length;
  }

  pending(stream: string) {
    return this.groups.get(stream)?.pending.size;
  }
}

function setup(redis = new FakeRedis()) {
  const state = {
    redis,
    delivered: [] as string[],
    persisted: [] as string[],
    persistResult: (_value: string): PersistResult | Promise<PersistResult> => SAVED,
    consumer: undefined as unknown as StreamConsumer,
    /** One iteration of the live loop, then one of the persistence loop. */
    async cycle() {
      await this.consumer.step();
      return this.consumer.persistPending();
    },
  };
  state.consumer = new StreamConsumer({
    client: redis,
    blockingClient: redis,
    prefixes: ["market:"],
    group: "g",
    consumer: "c",
    handlers: {
      deliver: (_stream, data) => void state.delivered.push(data.v),
      persist: async (_stream, data) => {
        const result = await state.persistResult(data.v);
        if (result.persisted) state.persisted.push(data.v);
        return result;
      },
    },
  });
  return state;
}

describe("StreamConsumer", () => {
  const logs: ReturnType<typeof spyOn>[] = [];
  beforeEach(() => {
    logs.push(spyOn(console, "error").mockImplementation(() => {}));
    logs.push(spyOn(console, "log").mockImplementation(() => {}));
  });
  afterEach(() => {
    logs.splice(0).forEach((l) => l.mockRestore());
  });

  test("compareIds orders numerically by time then sequence", () => {
    expect(compareIds("9-0", "10-0")).toBeLessThan(0);
    expect(compareIds("5-10", "5-9")).toBeGreaterThan(0);
    expect(compareIds("5-1", "5-1")).toBe(0);
  });

  test("delivers, persists and acks new messages", async () => {
    const s = setup();
    s.redis.add("market:a", "1");
    s.redis.add("market:b", "2");
    expect(await s.consumer.step()).toBe(false); // nothing discovered yet
    await s.consumer.discover();
    expect(await s.consumer.step()).toBe(true);
    expect(s.delivered).toEqual(["1", "2"]);
    expect(await s.consumer.persistPending()).toBe(true);
    expect(s.persisted).toEqual(["1", "2"]);
    expect(s.redis.pending("market:a")).toBe(0);
    expect(s.redis.pending("market:b")).toBe(0);
  });

  test("live delivery does not wait for a hung database", async () => {
    const s = setup();
    s.redis.add("market:a", "1");
    await s.consumer.discover();
    let release = (_: PersistResult) => {};
    s.persistResult = () => new Promise((resolve) => (release = resolve));
    await s.consumer.step();
    const persisting = s.consumer.persistPending();
    for (let i = 2; i <= 5; i++) {
      s.redis.add("market:a", `${i}`);
      await s.consumer.step();
    }
    expect(s.delivered).toEqual(["1", "2", "3", "4", "5"]);
    expect(s.redis.acked).toEqual([]);

    s.persistResult = () => SAVED;
    release(SAVED);
    expect(await persisting).toBe(true);
    expect(s.persisted).toEqual(["1", "2", "3", "4", "5"]); // in order, once each
    expect(s.redis.pending("market:a")).toBe(0);
    expect(s.delivered).toHaveLength(5);
  });

  test("holds one page of a backlog in memory and leaves the rest in Redis", async () => {
    const s = setup();
    for (let i = 0; i < 250; i++) s.redis.add("market:a", `${i}`);
    await s.consumer.discover();
    s.persistResult = () => RETRY;
    for (let i = 0; i < 3; i++) await s.cycle();
    expect(s.delivered).toHaveLength(250);

    const pages: number[] = [];
    const read = s.redis.xreadgroup.bind(s.redis);
    spyOn(s.redis, "xreadgroup").mockImplementation(async (...args) => {
      const reply = await read(...args);
      pages.push(reply?.[0][1].length ?? 0);
      return reply;
    });
    s.persistResult = () => SAVED;
    await s.consumer.persistPending();
    expect(pages).toEqual([100, 100, 50]);
    expect(s.persisted).toHaveLength(250);
    expect(s.redis.pending("market:a")).toBe(0);
  });

  test("recovers everything left pending by a previous run", async () => {
    const first = setup();
    for (let i = 0; i < 250; i++) first.redis.add("market:a", `old${i}`);
    await first.consumer.discover();
    for (let i = 0; i < 3; i++) await first.consumer.step(); // crash before persisting
    expect(first.redis.pending("market:a")).toBe(250);

    const second = setup(first.redis);
    second.redis.add("market:a", "new");
    await second.consumer.discover();
    await second.cycle();
    expect(second.persisted).toHaveLength(251);
    expect(second.persisted[0]).toBe("old0");
    expect(second.persisted[250]).toBe("new");
    expect(second.redis.pending("market:a")).toBe(0);
    // This process cannot know what the previous one delivered.
    expect(second.delivered).toEqual(second.persisted);
  });

  test("keeps messages pending through a database outage without losing or re-sending them", async () => {
    const s = setup();
    s.redis.add("market:a", "1");
    await s.consumer.discover();
    s.persistResult = () => RETRY;
    expect(await s.cycle()).toBe(false);
    s.redis.add("market:a", "2");
    expect(await s.cycle()).toBe(false);
    expect(s.delivered).toEqual(["1", "2"]); // live view keeps working
    expect(s.redis.acked).toEqual([]);

    s.persistResult = () => SAVED;
    expect(await s.cycle()).toBe(true);
    expect(s.persisted).toEqual(["1", "2"]);
    expect(s.redis.pending("market:a")).toBe(0);
    expect(s.delivered).toEqual(["1", "2"]);
  });

  test("one stream that cannot be saved does not starve the others", async () => {
    const s = setup();
    s.redis.add("market:a", "bad");
    s.redis.add("market:b", "1");
    s.redis.add("market:c", "2");
    await s.consumer.discover();
    s.persistResult = (v) => (v === "bad" ? RETRY : SAVED);
    await s.cycle();
    await s.consumer.persistPending();
    expect(s.persisted).toEqual(["1", "2"]);
    expect(s.redis.pending("market:a")).toBe(1);
  });

  test("acks what was saved before a failure", async () => {
    const s = setup();
    for (let i = 0; i < 3; i++) s.redis.add("market:a", `${i}`);
    await s.consumer.discover();
    s.persistResult = (v) => (v === "1" ? RETRY : SAVED);
    for (let i = 0; i < 3; i++) await s.cycle();
    expect(s.persisted).toEqual(["0"]); // stops at the failure, and is not repeated
    expect(s.redis.pending("market:a")).toBe(2);
  });

  test("acks messages that are intentionally not persisted", async () => {
    const s = setup();
    s.redis.add("market:a", "1");
    await s.consumer.discover();
    s.persistResult = () => ({ persisted: false, retryable: false });
    await s.cycle();
    expect(s.redis.pending("market:a")).toBe(0);
  });

  test("treats a throwing persist handler as retryable", async () => {
    const s = setup();
    s.redis.add("market:a", "1");
    await s.consumer.discover();
    s.persistResult = () => {
      throw new Error("boom");
    };
    expect(await s.cycle()).toBe(false);
    expect(s.redis.pending("market:a")).toBe(1);
  });

  test("acks and reports pending entries that were trimmed from the stream", async () => {
    const s = setup();
    for (let i = 0; i < 3; i++) s.redis.add("market:a", `${i}`);
    await s.consumer.discover();
    s.persistResult = () => RETRY;
    await s.cycle();
    s.redis.streams.set("market:a", s.redis.streams.get("market:a")!.slice(2));
    await s.cycle(); // the database is still down
    expect(s.redis.pending("market:a")).toBe(1);
    expect(console.error).toHaveBeenCalledWith(expect.stringMatching(/2 .*market:a.*trimmed/));
  });

  test("recovers from NOGROUP by recreating groups and dropping deleted streams", async () => {
    const s = setup();
    s.redis.add("market:a", "1");
    s.redis.add("market:gone", "x");
    await s.consumer.discover();
    await s.cycle();

    s.redis.streams.clear(); // Redis restarted without persistence
    s.redis.groups.clear();
    s.redis.add("market:a", "2");
    const err = await s.consumer.step().catch((e) => e);
    expect(String(err)).toContain("NOGROUP");
    await s.consumer.recover(err);
    await s.cycle();
    expect(s.persisted).toEqual(["1", "x", "2"]);
  });

  test("recovery survives a failing rediscovery", async () => {
    const s = setup();
    s.redis.add("market:a", "1");
    s.redis.failNext.scan = new Error("LOADING");
    await s.consumer.recover(new Error("NOGROUP"));
    await s.consumer.discover(); // the next periodic scan
    await s.cycle();
    expect(s.persisted).toEqual(["1"]);
  });

  test("recovery rescans after a discovery that was already running", async () => {
    const s = setup();
    s.redis.add("market:a", "1");
    await s.consumer.discover();
    await s.cycle();

    // A periodic scan has listed the keys but not yet received the reply, so it
    // will skip market:a as already known.
    const scan = s.redis.scan.bind(s.redis);
    let release = () => {};
    const gate = new Promise<void>((resolve) => (release = resolve));
    const spy = spyOn(s.redis, "scan").mockImplementationOnce(async (...args) => {
      const reply = await scan(...args);
      await gate;
      return reply;
    });
    const inFlight = s.consumer.discover();
    s.redis.groups.clear();
    s.redis.add("market:a", "2");
    const recovery = s.consumer.recover(new Error("NOGROUP"));
    release();
    await Promise.all([inFlight, recovery]);
    expect(spy).toHaveBeenCalledTimes(2);

    await s.cycle();
    expect(s.persisted).toEqual(["1", "1", "2"]); // the new group starts at 0
  });

  test("recovery survives the failure of a discovery that was already running", async () => {
    const s = setup();
    s.redis.add("market:a", "1");
    s.redis.failNext.scan = new Error("LOADING");
    const inFlight = s.consumer.discover().catch((e) => e);
    await s.consumer.recover(new Error("NOGROUP"));
    expect(String(await inFlight)).toContain("LOADING");
    await s.cycle();
    expect(s.persisted).toEqual(["1"]);
  });

  test("ignores keys that are not streams", async () => {
    const s = setup();
    s.redis.otherKeys.add("market:config");
    s.redis.add("market:a", "1");
    const xgroup = spyOn(s.redis, "xgroup");
    await s.consumer.discover();
    expect(xgroup.mock.calls.map(([, key]) => key)).toEqual(["market:a"]);
  });

  test("does not recreate a stream deleted between the scan and the group creation", async () => {
    const s = setup();
    s.redis.add("market:a", "1");
    spyOn(s.redis, "scan").mockImplementationOnce(async () => ["0", ["market:gone", "market:a"]]);
    await s.consumer.discover();
    expect([...s.redis.streams.keys()]).toEqual(["market:a"]);
    expect(console.error).not.toHaveBeenCalled();
    await s.cycle();
    expect(s.persisted).toEqual(["1"]);
  });

  test("recovers messages whose reply was lost", async () => {
    const s = setup();
    s.redis.add("market:a", "1");
    await s.consumer.discover();
    await s.cycle();
    s.redis.add("market:a", "2");
    s.redis.loseNextReply = true;
    await s.consumer.recover(await s.consumer.step().catch((e) => e));
    await s.cycle();
    expect(s.delivered).toEqual(["1", "2"]);
    expect(s.persisted).toEqual(["1", "2"]);
  });

  test("delivers a message whose reply was lost before a newer one", async () => {
    const s = setup();
    s.redis.add("market:a", "1");
    await s.consumer.discover();
    await s.cycle();
    // The client reconnects and resends the interrupted read by itself, so the
    // consumer only sees the second reply.
    s.redis.add("market:a", "lost");
    s.redis.loseNextReply = true;
    await s.redis.xreadgroup("COUNT", 100, "STREAMS", "market:a", ">").catch(() => {});
    s.redis.add("market:a", "newer");
    s.redis.beforeReply = () => {
      s.redis.beforeReply = null;
      s.consumer.requestCatchUp();
    };
    await s.cycle();
    expect(s.delivered).toEqual(["1", "lost", "newer"]);
    expect(s.persisted).toEqual(["1", "lost", "newer"]);
  });

  test("a message whose reply was lost is not settled before it is delivered", async () => {
    const s = setup();
    s.redis.add("market:a", "1");
    await s.consumer.discover();
    s.persistResult = () => RETRY;
    await s.cycle();
    s.redis.add("market:a", "lost");
    s.redis.loseNextReply = true;
    const err = await s.consumer.step().catch((e) => e);
    s.persistResult = () => SAVED;
    await s.consumer.persistPending(); // before the live loop has caught up
    expect(s.persisted).toEqual(["1"]);
    await s.consumer.recover(err);
    await s.cycle();
    expect(s.delivered).toEqual(["1", "lost"]);
    expect(s.persisted).toEqual(["1", "lost"]);
    expect(s.redis.pending("market:a")).toBe(0);
  });

  test("a stream replaced by another type does not block the others", async () => {
    const s = setup();
    s.redis.add("market:a", "1");
    s.redis.add("market:b", "1");
    await s.consumer.discover();
    await s.cycle();
    s.redis.streams.delete("market:a");
    s.redis.groups.delete("market:a");
    s.redis.otherKeys.add("market:a");
    s.redis.add("market:b", "2");
    const err = await s.consumer.step().catch((e) => e);
    expect(String(err)).toContain("WRONGTYPE");
    await s.consumer.recover(err);
    await s.cycle();
    expect(s.delivered).toEqual(["1", "1", "2"]);
  });

  test("rediscovery does not re-send pending messages of healthy streams", async () => {
    const s = setup();
    s.redis.add("market:a", "1");
    s.redis.add("market:gone", "x");
    await s.consumer.discover();
    s.persistResult = () => RETRY;
    await s.cycle();
    s.redis.streams.delete("market:gone");
    s.redis.groups.delete("market:gone");
    await s.consumer.recover(await s.consumer.step().catch((e) => e));
    await s.cycle();
    expect(s.delivered).toEqual(["1", "x"]);
    s.persistResult = () => SAVED;
    await s.consumer.persistPending();
    expect(s.persisted).toEqual(["1"]);
  });

  test("persistence forgets a stream whose group is gone", async () => {
    const s = setup();
    s.redis.add("market:gone", "x");
    s.redis.add("market:a", "1");
    await s.consumer.discover();
    await s.consumer.step();
    s.redis.streams.delete("market:gone");
    s.redis.groups.delete("market:gone");
    expect(await s.consumer.persistPending()).toBe(true);
    expect(s.persisted).toEqual(["1"]);
  });

  test("a failed ack is retried", async () => {
    const s = setup();
    s.redis.add("market:a", "1");
    await s.consumer.discover();
    s.redis.failNext.xack = new Error("READONLY");
    await expect(s.cycle()).rejects.toThrow("READONLY");
    expect(s.redis.pending("market:a")).toBe(1);
    await s.cycle();
    expect(s.redis.pending("market:a")).toBe(0);
    // Written again; the handler must be idempotent, as after a crash.
    expect(s.persisted).toEqual(["1", "1"]);
  });

  test("a throwing deliver handler does not prevent persistence", async () => {
    const s = setup();
    s.redis.add("market:a", "1");
    await s.consumer.discover();
    s.delivered.push = () => {
      throw new Error("boom");
    };
    await s.cycle();
    expect(s.persisted).toEqual(["1"]);
  });

  test("concurrent discovery shares one scan", async () => {
    const s = setup();
    const scan = spyOn(s.redis, "scan");
    await Promise.all([s.consumer.discover(), s.consumer.discover()]);
    expect(scan).toHaveBeenCalledTimes(1);
    await s.consumer.discover();
    expect(scan).toHaveBeenCalledTimes(2);
  });
});
