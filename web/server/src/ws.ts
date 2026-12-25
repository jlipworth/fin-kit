import type { ServerWebSocket } from "bun";

/** Per-connection state attached via ws.data */
export interface WsData {
  patterns: string[];
  lastId: string;
}

/** Limits on what one client may subscribe to; the excess is ignored. */
export const MAX_PATTERNS = 64;
export const MAX_PATTERN_LENGTH = 256;

/** Largest message accepted from a client; Bun closes the socket beyond it. */
const MAX_PAYLOAD_BYTES = 64 * 1024;

/** All active WebSocket connections */
const clients = new Set<ServerWebSocket<WsData>>();

/**
 * Test whether a Redis stream name matches a subscription glob pattern.
 * Supports * as a wildcard anywhere in the pattern (including the middle);
 * all other characters match literally.
 *
 * Patterns come from untrusted clients, so this must not backtrack: each
 * literal segment is matched at its leftmost position, which is always
 * sufficient when * is the only wildcard, and the scan only moves forward.
 */
export function matchesPattern(stream: string, pattern: string): boolean {
  let star = pattern.indexOf("*");
  if (star === -1) return stream === pattern;
  if (!stream.startsWith(pattern.slice(0, star))) return false;

  let pos = star; // everything before this in `stream` is matched
  while (true) {
    const segmentStart = star + 1;
    star = pattern.indexOf("*", segmentStart);
    if (star === -1) {
      // The last segment is anchored to the end, without overlapping the rest.
      const suffix = pattern.slice(segmentStart);
      return stream.length - suffix.length >= pos && stream.endsWith(suffix);
    }
    const segment = pattern.slice(segmentStart, star);
    const found = stream.indexOf(segment, pos);
    if (found === -1) return false;
    pos = found + segment.length;
  }
}

/** Register a new WebSocket connection */
export function addClient(ws: ServerWebSocket<WsData>) {
  clients.add(ws);
}

/** Remove a disconnected WebSocket */
export function removeClient(ws: ServerWebSocket<WsData>) {
  clients.delete(ws);
}

/** Keep the valid, distinct patterns from an untrusted list, up to the limit. */
function sanitizePatterns(candidates: unknown[]): string[] {
  const patterns = new Set<string>();
  for (const p of candidates) {
    if (patterns.size >= MAX_PATTERNS) break;
    if (typeof p === "string" && p.length > 0 && p.length <= MAX_PATTERN_LENGTH) {
      patterns.add(p);
    }
  }
  return [...patterns];
}

/**
 * Handle incoming subscription message from a client. A `subscribe` array
 * replaces the client's subscriptions; its invalid entries are dropped.
 */
export function handleSubscribe(ws: ServerWebSocket<WsData>, msg: string) {
  try {
    const parsed = JSON.parse(msg);
    if (Array.isArray(parsed?.subscribe)) {
      ws.data.patterns = sanitizePatterns(parsed.subscribe);
    }
  } catch {
    // Ignore malformed messages
  }
}

/**
 * Fan out a stream message to all clients whose subscription patterns match.
 * Message shape follows the design spec: { stream, data, timestamp }
 */
export function fanOut(stream: string, data: Record<string, string>) {
  const { timestamp: rawTimestamp, ...fields } = data;
  const parsed = Number(rawTimestamp);
  // NaN would be serialized as null; fall back to arrival time instead.
  const timestamp = Number.isFinite(parsed) && parsed > 0 ? parsed : Date.now();
  const msg = JSON.stringify({ stream, data: fields, timestamp });

  for (const ws of clients) {
    // One bad client (half-closed socket, corrupt state) must not abort
    // delivery to the others or the caller's processing of the message.
    try {
      if (ws.data.patterns.some((p) => matchesPattern(stream, p))) {
        ws.send(msg);
      }
    } catch (err) {
      console.error("[ws] send failed:", err);
    }
  }
}

/** Bun WebSocket handler config */
export const websocketHandler = {
  maxPayloadLength: MAX_PAYLOAD_BYTES,
  open(ws: ServerWebSocket<WsData>) {
    addClient(ws);
    console.log(`[ws] client connected (${clients.size} total)`);
  },
  message(ws: ServerWebSocket<WsData>, msg: string | Buffer) {
    handleSubscribe(ws, typeof msg === "string" ? msg : msg.toString());
  },
  close(ws: ServerWebSocket<WsData>) {
    removeClient(ws);
    console.log(`[ws] client disconnected (${clients.size} total)`);
  },
};
