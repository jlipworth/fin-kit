import postgres from "postgres";
import type { PersistResult } from "./consumer";

/**
 * Stream name → TimescaleDB table mapping, per design spec.
 */
const STREAM_TABLE_MAP: Record<string, string> = {
  "market:fx:": "fx_spot",
  "market:rates:sofr": "rates_sofr_fixings",
  "market:rates:ois:": "rates_ois_quotes",
  "market:bonds:": "bonds_prices",
  "market:futures:": "futures_treasury",
  "calc:implied_rate:": "calculated_implied_rates",
  "calc:fed_probs:": "calculated_fed_probs",
  "calc:basis:bond:": "calculated_basis",
  "calc:basis:cip:": "calculated_basis",
  "calc:curves:sofr": "calculated_curves",
};

export interface PersistenceConfig {
  host: string;
  port: number;
  database: string;
  username: string;
  password: string;
}

/** Resolve a stream name to its TimescaleDB table */
export function resolveTable(stream: string): string | null {
  for (const [prefix, table] of Object.entries(STREAM_TABLE_MAP)) {
    if (stream === prefix || stream.startsWith(prefix)) return table;
  }
  return null;
}

type Sql = ReturnType<typeof postgres>;

/** After a transient failure, skip the database for this long. */
export const RETRY_COOLDOWN_MS = 4_000;

const SETTLED_UNSAVED: PersistResult = { persisted: false, retryable: false };
const RETRY_LATER: PersistResult = { persisted: false, retryable: true };

/**
 * Whether the database rejected the data itself, so that retrying the same
 * insert can never succeed: SQLSTATE class 22 (data exception, e.g. a NUL in
 * JSON) or 23 (constraint violation).
 */
function isPermanentError(err: unknown): boolean {
  const code = (err as { code?: unknown } | null)?.code;
  return typeof code === "string" && /^2[23][0-9A-Z]{3}$/.test(code);
}

/** Milliseconds part of a Redis stream entry id ("<ms>-<seq>"). */
function idToDate(id: string): Date {
  return new Date(Number(id.split("-")[0]));
}

/** Writes stream messages to the stream_log table. */
export class StreamLog {
  private ready = false;
  private setup: Promise<void> | null = null;
  private retryAt = 0;

  constructor(
    readonly sql: Sql,
    private readonly now: () => number = Date.now,
  ) {}

  /**
   * Create the schema if this has not succeeded yet. Throws on failure, after
   * which the next call tries again. Concurrent calls share one attempt.
   */
  async ensureReady() {
    if (this.ready) return;
    this.setup ??= this.createSchema().finally(() => {
      this.setup = null;
    });
    await this.setup;
  }

  private async createSchema() {
    // Create the catch-all stream log table if it doesn't exist.
    // This is a PoC approach — typed per-table inserts are a follow-up.
    await this.sql`
      CREATE TABLE IF NOT EXISTS stream_log (
        id BIGINT GENERATED ALWAYS AS IDENTITY,
        stream TEXT NOT NULL,
        entry_id TEXT NOT NULL,
        table_name TEXT NOT NULL,
        data JSONB NOT NULL,
        ts TIMESTAMPTZ NOT NULL DEFAULT NOW()
      )
    `;
    // Tables created before entry_id existed: the Redis ids of their rows are
    // unknown, so give each a unique placeholder. A DO block is atomic, and its
    // ALTER locks out writers until the backfill is done.
    await this.sql`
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
      $$
    `;
    await this.sql`
      CREATE INDEX IF NOT EXISTS idx_stream_log_stream_ts ON stream_log (stream, ts DESC)
    `;
    // Makes writes idempotent. ts is derived from entry_id, so it adds nothing
    // to the key, but a hypertable's unique indexes must include it.
    await this.sql`
      CREATE UNIQUE INDEX IF NOT EXISTS idx_stream_log_entry ON stream_log (stream, entry_id, ts)
    `;
    this.ready = true;
    console.log("[persist] stream_log ready");
  }

  /**
   * Insert one message, once: a message redelivered after a crash, a lost reply
   * or a consumer-group reset is recognized by its id. Never throws: a transient failure is reported as
   * retryable, and the database is then left alone for RETRY_COOLDOWN_MS so an
   * outage does not stall the consumer on every message.
   */
  async persist(stream: string, data: Record<string, string>, id: string): Promise<PersistResult> {
    const table = resolveTable(stream);
    if (!table) return SETTLED_UNSAVED;
    if (this.now() < this.retryAt) return RETRY_LATER;

    try {
      await this.ensureReady();
      // Use the time Redis received the message: a retried write lands late.
      await this.sql`
        INSERT INTO stream_log (stream, entry_id, table_name, data, ts)
        VALUES (${stream}, ${id}, ${table}, ${JSON.stringify(data)}, ${idToDate(id)})
        ON CONFLICT (stream, entry_id, ts) DO NOTHING
      `;
      return { persisted: true, retryable: false };
    } catch (err) {
      if (isPermanentError(err)) {
        console.error(`[persist] dropping ${stream} ${id}, rejected by the database:`, err);
        return SETTLED_UNSAVED;
      }
      console.error(`[persist] error writing to ${table}, will retry:`, err);
      this.retryAt = this.now() + RETRY_COOLDOWN_MS;
      return RETRY_LATER;
    }
  }
}

let log: StreamLog | null = null;

/**
 * Initialize TimescaleDB persistence. With no config it is disabled. If the
 * database is unreachable the server still starts, and messages stay pending
 * in Redis until it comes back (bounded by stream trimming).
 */
export async function initPersistence(config?: PersistenceConfig, connect = postgres) {
  if (!config) {
    log = null;
    console.log("[persist] TSDB_HOST not set — persistence disabled");
    return;
  }

  log = new StreamLog(
    connect({
      ...config,
      connect_timeout: 5,
      // StreamLog spaces out retries; don't add the library's (up to 20s).
      backoff: () => 0,
    }),
  );
  try {
    await log.ensureReady();
    console.log(`[persist] connected to TimescaleDB at ${config.host}`);
  } catch (err) {
    console.error("[persist] init failed, will retry on the next message or query:", err);
  }
}

/** Persist a stream message, if persistence is configured and the stream is mapped. */
export async function persistMessage(
  stream: string,
  data: Record<string, string>,
  id: string,
): Promise<PersistResult> {
  return log ? log.persist(stream, data, id) : SETTLED_UNSAVED;
}

/**
 * Get the postgres connection for historical queries, or null if persistence is
 * not configured. Sets up the schema if that failed at startup; throws if the
 * database is still unreachable.
 */
export async function ensureSql(): Promise<Sql | null> {
  if (!log) return null;
  await log.ensureReady();
  return log.sql;
}
