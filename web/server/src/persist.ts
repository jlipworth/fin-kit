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

/** Limits for the connections of one pool. */
interface PoolLimits {
  max: number;
  /** The server cancels a statement running longer than this. */
  statementTimeoutMs: number;
  /** The server gives up waiting for a table lock after this. */
  lockTimeoutMs?: number;
}

type Connect = (limits: PoolLimits) => Sql;

const CONNECT_TIMEOUT_S = 5;
/** Time for connecting and for a cancelled statement to be reported. */
const DEADLINE_MARGIN_MS = CONNECT_TIMEOUT_S * 1_000 + 2_000;

const WRITE_LIMITS: PoolLimits = { max: 1, statementTimeoutMs: 5_000 };
/** History is separate so that slow queries cannot hold up writes. */
const HISTORY_LIMITS: PoolLimits = { max: 4, statementTimeoutMs: 10_000 };
/**
 * Indexing a large existing table takes a while. Waiting for its lock must not:
 * other sessions, such as an older server still writing, queue behind us.
 */
const MIGRATION_LIMITS: PoolLimits = {
  max: 1,
  statementTimeoutMs: 600_000,
  lockTimeoutMs: 5_000,
};

const SAVED: PersistResult = { persisted: true, retryable: false };
const SETTLED_UNSAVED: PersistResult = { persisted: false, retryable: false };
const RETRY_LATER: PersistResult = { persisted: false, retryable: true };

/** Reject if a promise takes longer than `ms`. It keeps running unobserved. */
function withDeadline<T>(promise: PromiseLike<T>, ms: number): Promise<T> {
  let timer: ReturnType<typeof setTimeout>;
  const deadline = new Promise<never>((_, reject) => {
    timer = setTimeout(() => reject(new DeadlineError(ms)), ms);
  });
  return Promise.race([promise, deadline]).finally(() => clearTimeout(timer));
}

class DeadlineError extends Error {
  constructor(ms: number) {
    super(`no answer from the database within ${ms} ms`);
  }
}

/**
 * A connection pool that is replaced when it stops answering. The server's own
 * statement timeout covers slow queries and locks; the deadline covers a server
 * or network that has gone silent, which would otherwise block for minutes.
 */
export class Database {
  private sql: Sql | null = null;

  constructor(
    private readonly connect: () => Sql,
    private readonly deadlineMs: number,
    /** How long other queries on a replaced pool may take to finish. */
    private readonly graceMs = 0,
  ) {}

  async run<T>(work: (sql: Sql) => PromiseLike<T>): Promise<T> {
    const sql = (this.sql ??= this.connect());
    try {
      return await withDeadline(work(sql), this.deadlineMs);
    } catch (err) {
      if (err instanceof DeadlineError && this.sql === sql) await this.close();
      throw err;
    }
  }

  /** Close the pool without waiting. The next run() opens another. */
  async close() {
    const sql = this.sql;
    this.sql = null;
    sql?.end({ timeout: this.graceMs / 1_000 }).catch(() => {});
  }
}

function openDatabase(connect: Connect, limits: PoolLimits, graceMs = 0): Database {
  const deadlineMs = limits.statementTimeoutMs + DEADLINE_MARGIN_MS;
  return new Database(() => connect(limits), deadlineMs, graceMs);
}

/** SQLSTATE of a server error, or a client error code such as ECONNREFUSED. */
function errorCode(err: unknown): string {
  const code = (err as { code?: unknown } | null)?.code;
  return typeof code === "string" ? code : "";
}

/** SQLSTATE class 42: e.g. the table, a column or an index does not exist. */
const isSchemaError = (err: unknown) => /^42[0-9A-Z]{3}$/.test(errorCode(err));

/** SQLSTATE class 22: a value in the query is invalid. */
export const isDataError = (err: unknown) => /^22[0-9A-Z]{3}$/.test(errorCode(err));

/**
 * Whether the database rejected the data itself, so that retrying the same
 * insert can never succeed: SQLSTATE class 22 (data exception, e.g. a NUL in
 * JSON) or 23 (constraint violation).
 */
function isPermanentError(err: unknown): boolean {
  return isDataError(err) || /^23[0-9A-Z]{3}$/.test(errorCode(err));
}

/** Time of a Redis stream entry id ("<ms>-<seq>"). Invalid if out of range. */
function idToDate(id: string): Date {
  return new Date(Number(id.split("-")[0]));
}

/** Run a schema change that is an improvement but not required. */
async function attempt(what: string, change: PromiseLike<unknown>, tolerated: string[]) {
  try {
    await change;
  } catch (err) {
    if (!tolerated.includes(errorCode(err))) throw err;
    console.warn(`[persist] continuing without: ${what}:`, String(err));
  }
}

const FEATURE_NOT_SUPPORTED = "0A000";
const UNIQUE_VIOLATION = "23505";

/** Writes stream messages to the stream_log table. */
export class StreamLog {
  private ready = false;
  private setup: Promise<void> | null = null;
  private readonly db: Database;

  constructor(private readonly connect: Connect) {
    this.db = openDatabase(connect, WRITE_LIMITS);
  }

  /**
   * Set up the schema if this has not succeeded yet. Throws on failure, after
   * which the next call tries again. Concurrent calls share one attempt.
   */
  async ensureReady() {
    if (this.ready) return;
    this.setup ??= this.setUpSchema().finally(() => {
      this.setup = null;
    });
    await this.setup;
  }

  /** Check the schema again before the next write, because a query found it broken. */
  invalidate() {
    this.ready = false;
  }

  private async setUpSchema() {
    if (!(await this.isSchemaCurrent())) {
      const db = openDatabase(this.connect, MIGRATION_LIMITS);
      try {
        await db.run((sql) => this.migrate(sql));
      } finally {
        await db.close();
      }
    }
    this.ready = true;
    console.log("[persist] stream_log ready");
  }

  /** The usual case at startup, checked without locking the table. */
  private async isSchemaCurrent(): Promise<boolean> {
    const rows = await this.db.run(
      (sql) => sql`
        SELECT 1 FROM pg_attribute
        WHERE attrelid = to_regclass('stream_log') AND attname = 'entry_id' AND NOT attnotnull
          AND to_regclass('idx_stream_log_stream_ts') IS NOT NULL
          AND to_regclass('idx_stream_log_entry') IS NOT NULL
      `,
    );
    return rows.length > 0;
  }

  /**
   * Bring the table up to date. Safe while older servers are writing to it:
   * they either provide entry_id or are not required to.
   */
  private async migrate(sql: Sql) {
    // Create the catch-all stream log table if it doesn't exist.
    // This is a PoC approach — typed per-table inserts are a follow-up.
    //
    // entry_id is the message's Redis id. It is NULL in rows written before the
    // column existed. They are not backfilled, which would rewrite the whole
    // table and is not possible on large compressed hypertables.
    await sql`
      CREATE TABLE IF NOT EXISTS stream_log (
        id BIGINT GENERATED ALWAYS AS IDENTITY,
        stream TEXT NOT NULL,
        entry_id TEXT,
        table_name TEXT NOT NULL,
        data JSONB NOT NULL,
        ts TIMESTAMPTZ NOT NULL DEFAULT NOW()
      )
    `;
    await sql`ALTER TABLE stream_log ADD COLUMN IF NOT EXISTS entry_id TEXT`;
    // An earlier version made the column NOT NULL, which makes inserts by
    // servers that predate it fail. Some TimescaleDB versions (2.17, not 2.32)
    // cannot change this, or add a unique index, once compression is enabled.
    await attempt(
      "nullable entry_id",
      sql`ALTER TABLE stream_log ALTER COLUMN entry_id DROP NOT NULL`,
      [FEATURE_NOT_SUPPORTED],
    );
    await sql`
      CREATE INDEX IF NOT EXISTS idx_stream_log_stream_ts ON stream_log (stream, ts DESC)
    `;
    // ts is derived from entry_id, so it adds nothing to the key, but a
    // hypertable's unique indexes must include it. Without the index, persist()
    // still skips duplicates, except when two servers write one at once.
    await attempt(
      "unique index on stream_log",
      sql`
        CREATE UNIQUE INDEX IF NOT EXISTS idx_stream_log_entry
        ON stream_log (stream, entry_id, ts)
      `,
      [FEATURE_NOT_SUPPORTED, UNIQUE_VIOLATION],
    );
  }

  /**
   * Insert one message, once: a message redelivered after a crash, a lost reply
   * or a consumer-group reset is recognized by its id. Never throws, and always
   * settles within a bounded time: a transient failure is reported as retryable.
   */
  async persist(stream: string, data: Record<string, string>, id: string): Promise<PersistResult> {
    const table = resolveTable(stream);
    if (!table) return SETTLED_UNSAVED;

    const ts = idToDate(id);
    if (Number.isNaN(ts.getTime())) {
      console.error(`[persist] dropping ${stream} ${id}: the id is not a valid time`);
      return SETTLED_UNSAVED;
    }

    try {
      await this.ensureReady();
    } catch (err) {
      console.error("[persist] stream_log is not available, will retry:", err);
      return RETRY_LATER;
    }

    try {
      // Use the time Redis received the message: a retried write lands late.
      await this.db.run(
        (sql) => sql`
          INSERT INTO stream_log (stream, entry_id, table_name, data, ts)
          SELECT m.stream, m.entry_id, m.table_name, m.data, m.ts
          FROM (
            VALUES (
              ${stream}::text, ${id}::text, ${table}::text,
              ${sql.json(data)}::jsonb, ${ts}::timestamptz
            )
          ) AS m (stream, entry_id, table_name, data, ts)
          WHERE NOT EXISTS (
            SELECT 1 FROM stream_log l
            WHERE l.stream = m.stream AND l.entry_id = m.entry_id AND l.ts = m.ts
          )
          ON CONFLICT DO NOTHING
        `,
      );
      return SAVED;
    } catch (err) {
      if (isPermanentError(err)) {
        console.error(`[persist] dropping ${stream} ${id}, rejected by the database:`, err);
        return SETTLED_UNSAVED;
      }
      console.error(`[persist] error writing ${stream} ${id}, will retry:`, err);
      if (isSchemaError(err)) this.invalidate();
      return RETRY_LATER;
    }
  }
}

let log: StreamLog | null = null;
let history: Database | null = null;

/**
 * Initialize TimescaleDB persistence. With no config it is disabled: messages
 * are ACKed without being saved, and enabling it later does not recover them.
 * If the database is unreachable the server still runs, and messages stay
 * pending in Redis until it comes back (bounded by stream trimming).
 *
 * Persistence is usable as soon as this is called; the returned promise only
 * reports that the first connection attempt has finished, and never rejects.
 */
export async function initPersistence(config?: PersistenceConfig, connect = postgres) {
  if (!config) {
    log = null;
    history = null;
    console.log("[persist] TSDB_HOST not set — persistence disabled");
    return;
  }

  const open: Connect = ({ max, statementTimeoutMs, lockTimeoutMs = 0 }) =>
    connect({
      ...config,
      max,
      connect_timeout: CONNECT_TIMEOUT_S,
      // The consumer spaces out retries; don't add the library's (up to 20s).
      backoff: () => 0,
      onnotice: () => {}, // "already exists, skipping"
      connection: { statement_timeout: statementTimeoutMs, lock_timeout: lockTimeoutMs },
    });
  log = new StreamLog(open);
  history = openDatabase(open, HISTORY_LIMITS, HISTORY_LIMITS.statementTimeoutMs);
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

export const isPersistenceEnabled = () => log !== null;

/**
 * Run a historical query on connections separate from the writer's, setting up
 * the schema if it is missing. Throws within a bounded time if the database is
 * unreachable, overloaded or not configured.
 */
export async function queryHistory<T>(query: (sql: Sql) => PromiseLike<T>): Promise<T> {
  if (!log || !history) throw new Error("persistence is not configured");
  try {
    return await history.run(query);
  } catch (err) {
    if (!isSchemaError(err)) throw err;
    log.invalidate();
    // A migration may take longer than anyone waits for a query.
    await withDeadline(log.ensureReady(), HISTORY_LIMITS.statementTimeoutMs);
    return await history.run(query);
  }
}
