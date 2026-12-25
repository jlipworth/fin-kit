/**
 * Redis Streams consumer-group loop, independent of the Redis client library
 * so it can be tested with a fake.
 *
 * Delivery contract: every message is offered to `deliver` (live fan-out) once
 * and to `persist` until it settles. A message is ACKed only once settled;
 * until then it stays in the group's pending entries list (PEL) and is retried.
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
  /** Separate connection for blocking XREADGROUP. */
  blockingClient: StreamClient;
  prefixes: string[];
  group: string;
  consumer: string;
  handlers: MessageHandlers;
  now?: () => number;
}

const READ_COUNT = 100;
const BLOCK_MS = 1_000;
const IDLE_DELAY_MS = 1_000;
const ERROR_DELAY_MS = 2_000;
/** Delay before retrying messages whose persistence failed. */
export const PERSIST_RETRY_MS = 5_000;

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

export class StreamConsumer {
  private readonly now: () => number;
  /** Streams whose consumer group exists. */
  private readonly knownStreams = new Set<string>();
  /** Highest id passed to `deliver`, so PEL retries are not fanned out again. */
  private readonly lastDelivered = new Map<string, string>();
  /** Settled ids whose XACK has not succeeded yet. */
  private readonly unacked = new Map<string, Set<string>>();
  /** When to next read the PEL; null when nothing is known to be pending. */
  private drainAt: number | null = 0;
  private discovery: Promise<void> | null = null;

  constructor(private readonly options: ConsumerOptions) {
    this.now = options.now ?? Date.now;
  }

  /** Reprocess pending messages before reading new ones. */
  requestDrain() {
    this.drainAt = this.now();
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
          } catch (err) {
            // Deleted since the scan. Without MKSTREAM it is not resurrected.
            if (String(err).includes("requires the key to exist")) continue;
            if (!String(err).includes("BUSYGROUP")) {
              console.error(`[redis] group create failed for ${key}:`, err);
              continue; // retry on the next scan
            }
            // A previous run may have left messages pending in this group.
            this.requestDrain();
          }
          this.knownStreams.add(key);
          console.log(`[redis] discovered stream: ${key}`);
        }
      } while (cursor !== "0");
    }
  }

  /** Run forever, recovering from errors. */
  async run(): Promise<never> {
    while (true) {
      try {
        if (!(await this.step())) await sleep(IDLE_DELAY_MS);
      } catch (err) {
        await this.recover(err);
        await sleep(ERROR_DELAY_MS);
      }
    }
  }

  /** One iteration: drain pending messages if due, then read new ones. False if idle. */
  async step(): Promise<boolean> {
    if (this.knownStreams.size === 0) return false;
    const streams = [...this.knownStreams];

    if (this.drainAt !== null && this.now() >= this.drainAt) {
      this.drainAt = null; // cleared first: processing may schedule another
      await this.drain(streams);
    }

    const reply = await this.read(streams, streams.map(() => ">"));
    this.deliverAll(reply);
    for (const [stream, entries] of reply) {
      await this.settleEntries(stream, entries);
    }
    await this.flushAcks();
    return true;
  }

  /** Restore a consistent state after a failed step. */
  async recover(err: unknown) {
    console.error("[redis] consumer error:", err);
    // The failed read may have moved messages to the PEL without us seeing them.
    this.requestDrain();
    if (!String(err).includes("NOGROUP")) return;

    // Redis restarted without its state, or a stream was deleted. One missing
    // group fails the whole read, so rebuild the list from what exists now. A
    // scan already running may have skipped streams it thinks are known, so let
    // it finish and start another.
    while (this.discovery) await this.discovery.catch(() => {});
    this.knownStreams.clear();
    this.lastDelivered.clear();
    this.unacked.clear();
    try {
      await this.discover();
    } catch (discoverErr) {
      console.error("[redis] rediscovery failed:", discoverErr);
    }
  }

  private async read(streams: string[], ids: string[]) {
    const reply = (await this.options.blockingClient.xreadgroup(
      "GROUP", this.options.group, this.options.consumer,
      "COUNT", READ_COUNT,
      "BLOCK", BLOCK_MS, // ignored by Redis when reading the PEL
      "STREAMS", ...streams, ...ids,
    )) as ReadReply;
    return reply ?? [];
  }

  /**
   * Page through this consumer's PEL. Each stream's cursor only moves forward,
   * so this terminates; a stream is abandoned once a write fails, because the
   * rest would fail too. Those messages are retried by the next drain.
   */
  private async drain(streams: string[]) {
    let cursors = new Map<string, string>(streams.map((s) => [s, "0"]));
    while (cursors.size > 0) {
      const reply = await this.read([...cursors.keys()], [...cursors.values()]);
      this.deliverAll(reply);
      const next = new Map<string, string>();
      for (const [stream, entries] of reply) {
        if (entries.length === 0) continue;
        if (await this.settleEntries(stream, entries, true)) {
          next.set(stream, entries[entries.length - 1][0]);
        }
      }
      await this.flushAcks();
      cursors = next;
    }
  }

  /** Fan out a whole read before persisting, so a slow database adds no latency. */
  private deliverAll(reply: NonNullable<ReadReply>) {
    for (const [stream, entries] of reply) {
      for (const [id, fields] of entries) {
        if (!fields) continue;
        const last = this.lastDelivered.get(stream);
        if (last !== undefined && compareIds(id, last) <= 0) continue;
        this.lastDelivered.set(stream, id);
        try {
          this.options.handlers.deliver(stream, parseFields(fields));
        } catch (err) {
          console.error(`[redis] delivery failed for ${stream} ${id}:`, err);
        }
      }
    }
  }

  /** Persist entries, marking those settled for ACK. False if any must be retried. */
  private async settleEntries(stream: string, entries: Entry[], stopOnRetry = false) {
    let allSettled = true;
    const settled = this.unacked.get(stream) ?? new Set<string>();
    this.unacked.set(stream, settled);
    for (const [id, fields] of entries) {
      // Already persisted, but the ACK failed: only the ACK is outstanding.
      if (settled.has(id)) continue;
      // Pending entries trimmed from the stream have no fields left to process.
      if (fields && (await this.persist(stream, parseFields(fields), id)).retryable) {
        allSettled = false;
        this.drainAt ??= this.now() + PERSIST_RETRY_MS;
        if (stopOnRetry) break;
        continue;
      }
      settled.add(id);
    }
    return allSettled;
  }

  private async persist(stream: string, data: StreamData, id: string): Promise<PersistResult> {
    try {
      return await this.options.handlers.persist(stream, data, id);
    } catch (err) {
      console.error(`[redis] persistence failed for ${stream} ${id}:`, err);
      return { persisted: false, retryable: true };
    }
  }

  private async flushAcks() {
    for (const [stream, ids] of this.unacked) {
      if (ids.size > 0) await this.options.client.xack(stream, this.options.group, ...ids);
      this.unacked.delete(stream);
    }
  }
}
