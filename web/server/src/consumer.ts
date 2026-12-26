/**
 * Redis Streams consumer-group loops, independent of the Redis client library
 * so they can be tested with a fake.
 *
 * Two loops share one consumer. The live loop reads new messages and offers
 * each to `deliver` once. The persistence loop writes them with `persist` and
 * ACKs those that settled. The live loop never waits for the persistence loop.
 *
 * The queue between them is the group's pending entries list (PEL) in Redis: a
 * message is in it from the moment it is read until it is ACKed. So this
 * process holds at most one page of unsaved messages, however long the database
 * is down, and a crash or kill at any point loses none. The queue is bounded by
 * the trimming of the streams (publishers use MAXLEN ~10000): when a backlog
 * outgrows that, its oldest messages are gone from history, which is logged.
 *
 * `persist` must be idempotent: a message is written again if the process dies
 * or Redis fails between the write and the ACK. For the same reason, messages
 * still pending from a previous run are delivered live again at startup.
 */

type Entry = [id: string, fields: string[] | null];
type ReadReply = [stream: string, entries: Entry[]][] | null;

/** The subset of ioredis used here. */
export interface StreamClient {
  scan(...args: any[]): Promise<[cursor: string, keys: string[]]>;
  xgroup(...args: any[]): Promise<unknown>;
  xreadgroup(...args: any[]): Promise<unknown>;
  xack(...args: any[]): Promise<number>;
}

export type StreamData = Record<string, string>;

export interface PersistResult {
  persisted: boolean;
  /** The write may succeed later: keep the message pending and try again. */
  retryable: boolean;
}

export interface MessageHandlers {
  deliver(stream: string, data: StreamData): void;
  persist(stream: string, data: StreamData, id: string): Promise<PersistResult>;
}

export interface ConsumerOptions {
  /** Connection for non-blocking commands. */
  client: StreamClient;
  /** Separate connection for the live loop, which blocks in XREADGROUP. */
  blockingClient: StreamClient;
  prefixes: string[];
  group: string;
  consumer: string;
  handlers: MessageHandlers;
}

const READ_COUNT = 100;
const BLOCK_MS = 1_000;
const IDLE_DELAY_MS = 1_000;
const ERROR_DELAY_MS = 2_000;
/** Delay before retrying after a message could not be persisted. */
const PERSIST_RETRY_MS = 5_000;

const sleep = (ms: number) => new Promise<void>((resolve) => setTimeout(resolve, ms));

/** Order two stream entry ids ("<ms>-<seq>"). */
export function compareIds(a: string, b: string): number {
  const [aMs, aSeq] = a.split("-").map(Number);
  const [bMs, bSeq] = b.split("-").map(Number);
  return aMs - bMs || aSeq - bSeq;
}

/** Convert [key, value, key, value, ...] to an object. */
function parseFields(fields: string[]): StreamData {
  const data: StreamData = {};
  for (let i = 0; i + 1 < fields.length; i += 2) {
    data[fields[i]] = fields[i + 1];
  }
  return data;
}

/** Whether a read failed because of the streams named, not the connection. */
function isStreamGone(err: unknown): boolean {
  return /NOGROUP|WRONGTYPE/.test(String(err));
}

export class StreamConsumer {
  /** Streams whose consumer group exists. */
  private readonly knownStreams = new Set<string>();
  /** Highest id offered to `deliver`; later pending ids have yet to be. */
  private readonly lastDelivered = new Map<string, string>();
  /** The PEL may hold messages the live loop never saw. */
  private catchUpNeeded = false;
  /** Streams that may have pending messages to persist, next first. */
  private readonly unsaved = new Set<string>();
  /** Wakes the persistence loop. */
  private wake: (() => void) | null = null;
  private discovery: Promise<void> | null = null;

  constructor(private readonly options: ConsumerOptions) {}

  /**
   * Look for messages that were assigned to this consumer in a reply it never
   * received, before delivering anything newer.
   */
  requestCatchUp() {
    this.catchUpNeeded = true;
  }

  /** Discover streams by prefix and create their groups. Concurrent calls share one scan. */
  discover(): Promise<void> {
    this.discovery ??= this.scanStreams().finally(() => {
      this.discovery = null;
    });
    return this.discovery;
  }

  private async scanStreams() {
    const { client, prefixes, group } = this.options;
    for (const prefix of prefixes) {
      let cursor = "0";
      do {
        const [next, keys] = await client.scan(
          cursor, "MATCH", `${prefix}*`, "COUNT", 100, "TYPE", "stream",
        );
        cursor = next;
        for (const key of keys) {
          if (this.knownStreams.has(key)) continue;
          // Create the consumer group BEFORE advertising the stream to the
          // consumer loop — otherwise XREADGROUP races the creation and the
          // whole multi-stream read fails with NOGROUP.
          try {
            await client.xgroup("CREATE", key, group, "0");
            // A new stream, whose ids may start again from a lower value.
            this.lastDelivered.delete(key);
          } catch (err) {
            // Deleted since the scan. Without MKSTREAM it is not resurrected.
            if (String(err).includes("requires the key to exist")) continue;
            if (!String(err).includes("BUSYGROUP")) {
              console.error(`[redis] group create failed for ${key}:`, err);
              continue; // retry on the next scan
            }
            // A previous run may have left messages pending in this group.
            this.requestCatchUp();
          }
          this.knownStreams.add(key);
          console.log(`[redis] discovered stream: ${key}`);
        }
      } while (cursor !== "0");
    }
  }

  /** Run both loops forever, recovering from errors. */
  async run(): Promise<never> {
    await Promise.all([this.runLive(), this.runPersistence()]);
    throw new Error("unreachable");
  }

  private async runLive(): Promise<never> {
    while (true) {
      try {
        if (!(await this.step())) await sleep(IDLE_DELAY_MS);
      } catch (err) {
        await this.recover(err);
        await sleep(ERROR_DELAY_MS);
      }
    }
  }

  private async runPersistence(): Promise<never> {
    while (true) {
      if (this.unsaved.size === 0) {
        await new Promise<void>((resolve) => (this.wake = resolve));
      }
      try {
        if (!(await this.persistPending())) await sleep(PERSIST_RETRY_MS);
      } catch (err) {
        console.error("[redis] persistence loop error:", err);
        await sleep(ERROR_DELAY_MS);
      }
    }
  }

  /** One iteration of the live loop: read and deliver new messages. False if idle. */
  async step(): Promise<boolean> {
    if (this.knownStreams.size === 0) return false;
    if (this.catchUpNeeded) await this.catchUp();

    const streams = [...this.knownStreams];
    const reply = await this.readLive(streams, streams.map(() => ">"));
    // The client may have reconnected and resent this read, losing an earlier
    // reply. Everything in this one is pending too, so this delivers it in order.
    if (this.catchUpNeeded) await this.catchUp();
    this.deliverAll(reply);
    return true;
  }

  /** Restore a consistent state after the live loop failed. */
  async recover(err: unknown) {
    console.error("[redis] consumer error:", err);
    // The failed read may have moved messages to the PEL without us seeing them.
    this.requestCatchUp();
    if (!isStreamGone(err)) return;

    // Redis restarted without its state, or a stream was deleted or replaced.
    // One bad key fails the whole read, so rebuild the list from what exists
    // now. A scan already running may have skipped streams it thinks are known,
    // so let it finish and start another.
    while (this.discovery) await this.discovery.catch(() => {});
    this.knownStreams.clear();
    try {
      await this.discover();
    } catch (discoverErr) {
      console.error("[redis] rediscovery failed:", discoverErr);
    }
  }

  private async readLive(streams: string[], ids: string[]) {
    const reply = (await this.options.blockingClient.xreadgroup(
      "GROUP", this.options.group, this.options.consumer,
      "COUNT", READ_COUNT,
      "BLOCK", BLOCK_MS, // ignored by Redis when reading the PEL
      "STREAMS", ...streams, ...ids,
    )) as ReadReply;
    return reply ?? [];
  }

  /**
   * Deliver pending messages newer than the last one delivered. Terminates
   * because deliverAll() moves each stream's position past what it is given.
   */
  private async catchUp() {
    this.catchUpNeeded = false; // cleared first: it may be requested again
    let streams = [...this.knownStreams];
    while (streams.length > 0) {
      const reply = await this.readLive(
        streams, streams.map((s) => this.lastDelivered.get(s) ?? "0"),
      );
      this.deliverAll(reply);
      streams = reply.filter(([, entries]) => entries.length > 0).map(([stream]) => stream);
    }
  }

  /** Fan out a read, skipping what was already delivered, and queue it for persistence. */
  private deliverAll(reply: NonNullable<ReadReply>) {
    for (const [stream, entries] of reply) {
      for (const [id, fields] of entries) {
        const last = this.lastDelivered.get(stream);
        if (last !== undefined && compareIds(id, last) <= 0) continue;
        this.lastDelivered.set(stream, id);
        if (!fields) continue; // trimmed while pending
        try {
          this.options.handlers.deliver(stream, parseFields(fields));
        } catch (err) {
          console.error(`[redis] delivery failed for ${stream} ${id}:`, err);
        }
      }
      if (entries.length > 0) this.unsaved.add(stream);
    }
    if (this.unsaved.size > 0) this.wake?.();
  }

  /**
   * One iteration of the persistence loop: save and ACK pending messages, a
   * page at a time from each stream in turn. False if one must be retried
   * later; that stream then goes last, so that it cannot starve the others.
   */
  async persistPending(): Promise<boolean> {
    // Streams added during the iteration, even again, are visited at its end.
    for (const stream of this.unsaved) {
      this.unsaved.delete(stream);
      try {
        const { more, retry } = await this.persistPage(stream);
        if (more || retry) this.unsaved.add(stream);
        if (retry) return false;
      } catch (err) {
        // The pending list went with the group. The live loop rediscovers it.
        if (isStreamGone(err)) continue;
        this.unsaved.add(stream);
        throw err;
      }
    }
    return true;
  }

  /**
   * Persist the oldest pending messages of a stream, stopping at the first
   * failure, or at one not delivered live yet because the reply was lost: once
   * ACKed it could not be. The live loop queues the stream again when it is.
   */
  private async persistPage(stream: string): Promise<{ more: boolean; retry: boolean }> {
    const { client, group, consumer } = this.options;
    const reply = (await client.xreadgroup(
      "GROUP", group, consumer, "COUNT", READ_COUNT, "STREAMS", stream, "0",
    )) as ReadReply;
    const entries = reply?.[0]?.[1] ?? [];

    const settled: string[] = [];
    let trimmed = 0;
    let more = entries.length === READ_COUNT;
    let retry = false;
    for (const [id, fields] of entries) {
      const delivered = this.lastDelivered.get(stream);
      if (delivered === undefined || compareIds(id, delivered) > 0) {
        more = false;
        break;
      }
      if (!fields) {
        trimmed++; // removed from the stream while pending: nothing left to save
      } else if ((await this.persist(stream, parseFields(fields), id)).retryable) {
        retry = true;
        break;
      }
      settled.push(id);
    }
    if (trimmed > 0) {
      console.error(`[redis] ${trimmed} unsaved messages of ${stream} were trimmed and are lost to history`);
    }
    if (settled.length > 0) await client.xack(stream, group, ...settled);
    return { more, retry };
  }

  private async persist(stream: string, data: StreamData, id: string): Promise<PersistResult> {
    try {
      return await this.options.handlers.persist(stream, data, id);
    } catch (err) {
      console.error(`[redis] persistence failed for ${stream} ${id}:`, err);
      return { persisted: false, retryable: true };
    }
  }
}
