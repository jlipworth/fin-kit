import { initTRPC, TRPCError } from "@trpc/server";
import * as v from "valibot";
import { isDataError, isPersistenceEnabled, queryHistory } from "./persist";

// Never send stack traces to clients, whatever NODE_ENV is.
const t = initTRPC.create({ isDev: false });

export function normalizeHistoryData(data: unknown): Record<string, string> {
  if (typeof data === "string") {
    try {
      const parsed = JSON.parse(data);
      if (parsed && typeof parsed === "object") {
        return parsed as Record<string, string>;
      }
    } catch {
      // Fall through and wrap the raw string below.
    }
    return { value: data };
  }

  if (data && typeof data === "object") {
    return data as Record<string, string>;
  }

  return {};
}

/**
 * Convert a stream glob pattern to a SQL LIKE pattern. LIKE metacharacters
 * in the input (stream names contain `_`) are escaped so an exact name only
 * matches itself; only `*` becomes a wildcard.
 */
export function streamPatternToSqlLike(pattern: string): string {
  return pattern.replace(/[\\_%]/g, (c) => `\\${c}`).replace(/\*/g, "%");
}

export const appRouter = t.router({
  history: t.router({
    /**
     * Fetch historical stream data from TimescaleDB.
     * Replaces: GET /api/history/:stream?from=<ts>&to=<ts>&limit=1000
     * Returns same { stream, data, timestamp } shape as WebSocket messages.
     */
    byStream: t.procedure
      .input(
        v.parser(
          v.object({
            stream: v.string(),
            from: v.optional(v.number()),
            to: v.optional(v.number()),
            limit: v.optional(v.pipe(v.number(), v.integer(), v.minValue(1), v.maxValue(10_000))),
          }),
        ),
      )
      .query(async ({ input }) => {
        if (!isPersistenceEnabled()) {
          throw new TRPCError({
            code: "PRECONDITION_FAILED",
            message: "TimescaleDB not configured",
          });
        }

        const limit = input.limit ?? 1000;

        const rows = await queryHistory(
          (sql) => sql`
            SELECT stream, data, ts
            FROM stream_log
            WHERE stream LIKE ${streamPatternToSqlLike(input.stream)}
              ${input.from !== undefined ? sql`AND ts >= to_timestamp(${input.from} / 1000.0)` : sql``}
              ${input.to !== undefined ? sql`AND ts <= to_timestamp(${input.to} / 1000.0)` : sql``}
            ORDER BY ts DESC
            LIMIT ${limit}
          `,
        ).catch((err) => {
          // Details, such as the database's address, are only for the log.
          console.error("[trpc] history query failed:", err);
          throw isDataError(err)
            ? new TRPCError({ code: "BAD_REQUEST", message: "Invalid history query" })
            : new TRPCError({ code: "SERVICE_UNAVAILABLE", message: "TimescaleDB unavailable" });
        });

        return rows.map((r: any) => {
          const data = normalizeHistoryData(r.data);
          // Prefer the message's own event time over the row's ingest time so
          // historical points share a time base with live WebSocket messages.
          const eventTs = Number(data.timestamp);
          return {
            stream: r.stream as string,
            data,
            timestamp: Number.isFinite(eventTs) && eventTs > 0 ? eventTs : new Date(r.ts).getTime(),
          };
        });
      }),
  }),
});

/** Export the router type for the dashboard client */
export type AppRouter = typeof appRouter;
